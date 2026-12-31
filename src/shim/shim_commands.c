/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_commands.c -- command sender, zero-I/O completion handler + lock-free
 *                    ack log ring, throttled keyframe logging, and fixed
 *                    setNightMode (no longer dereferences session as CFDict).
 * ==========================================================================*/
#include "shim_commands.h"
#include "shim_advert.h"
#include "shim_cf.h"
#include "shim_config.h"
#include "shim_log.h"

typedef struct {
    volatile unsigned generation;
    volatile int viewAreaIndex;      /* -1 when not a view-area switch */
    volatile int isKeyframe;
    char typeName[24];
} commandAnswerSlot;

typedef struct {
    int  status;
    int  stale;
    int  viewAreaIndex;
    char typeName[24];
} ackLogRecord;

#define ACK_LOG_RING_CAPACITY 16

static void *volatile current_command_session = 0;
static volatile unsigned current_command_generation = 0;

static commandAnswerSlot answerSlots[COMMAND_ANSWER_SLOT_COUNT];
static volatile int nextAnswerSlot = 0;

static volatile long acceptedCommandCount = 0;
static volatile long refusedCommandCount = 0;
static volatile long staleAnswerCount = 0;
static volatile long keyframeAckCount = 0;
static unsigned long periodicKeyframeSentCount = 0;
static volatile int live_night_mode = -1;   /* -1 = unknown until reported */
static volatile int night_mode_pending = 0;

/* Lock-free SPSC-ish ring written by command_acknowledged (libAirPlay HTTP
 * thread, ZERO file I/O) and drained on the receiver thread. */
static ackLogRecord ackLogRing[ACK_LOG_RING_CAPACITY];
static volatile unsigned ackLogWriteIndex = 0;
static volatile unsigned ackLogReadIndex = 0;

void shim_commands_set_session(void *session)
{
    __atomic_store_n(&current_command_session, session, __ATOMIC_RELEASE);
    __atomic_fetch_add(&current_command_generation, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&night_mode_pending, 1, __ATOMIC_RELEASE);
}

void shim_commands_invalidate_session(void)
{
    __atomic_store_n(&current_command_session, (void *)0, __ATOMIC_RELEASE);
    __atomic_fetch_add(&current_command_generation, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&night_mode_pending, 0, __ATOMIC_RELEASE);
}

int shim_commands_session_is_current(void *session)
{
    if (!session) return 0;
    return __atomic_load_n(&current_command_session, __ATOMIC_ACQUIRE) == session;
}

static void copy_name(char *dst, unsigned long cap, const char *src)
{
    unsigned long i = 0;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static commandAnswerSlot *claim_answer_slot(const char *commandType, int viewAreaIndex)
{
    unsigned slotIndex = (unsigned)__atomic_fetch_add(&nextAnswerSlot, 1, __ATOMIC_RELAXED)
                         % COMMAND_ANSWER_SLOT_COUNT;
    commandAnswerSlot *slot = &answerSlots[slotIndex];

    copy_name(slot->typeName, sizeof(slot->typeName), commandType);
    slot->viewAreaIndex = viewAreaIndex;
    slot->isKeyframe = (commandType && strcmp(commandType, "forceKeyFrame") == 0) ? 1 : 0;
    __atomic_store_n(&slot->generation,
                     __atomic_load_n(&current_command_generation, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    return slot;
}

static void push_ack_log_record(int status, int stale, int viewAreaIndex, const char *typeName)
{
    unsigned w = __atomic_load_n(&ackLogWriteIndex, __ATOMIC_RELAXED);
    unsigned nextW = (w + 1u) % ACK_LOG_RING_CAPACITY;
    if (nextW == __atomic_load_n(&ackLogReadIndex, __ATOMIC_ACQUIRE))
        return; /* drop log record rather than block libAirPlay's HTTP thread */
    ackLogRing[w].status = status;
    ackLogRing[w].stale = stale;
    ackLogRing[w].viewAreaIndex = viewAreaIndex;
    copy_name(ackLogRing[w].typeName, sizeof(ackLogRing[w].typeName), typeName);
    __atomic_store_n(&ackLogWriteIndex, nextW, __ATOMIC_RELEASE);
}

/* Runs on libAirPlay's HTTP thread: touches NO CoreFoundation objects, takes
 * NO locks, and performs ZERO file I/O. */
static void command_acknowledged(int status, void *response, void *context)
{
    commandAnswerSlot *slot = (commandAnswerSlot *)context;
    unsigned curGen;
    unsigned slotGen;

    (void)response;
    if (!slot) return;

    curGen = __atomic_load_n(&current_command_generation, __ATOMIC_ACQUIRE);
    slotGen = __atomic_load_n(&slot->generation, __ATOMIC_ACQUIRE);
    if (slotGen != curGen) {
        __atomic_fetch_add(&staleAnswerCount, 1, __ATOMIC_RELAXED);
        push_ack_log_record(status, 1, slot->viewAreaIndex, slot->typeName);
        return;
    }

    if (status == 0) __atomic_fetch_add(&acceptedCommandCount, 1, __ATOMIC_RELAXED);
    else             __atomic_fetch_add(&refusedCommandCount, 1, __ATOMIC_RELAXED);

    if (slot->viewAreaIndex >= 0 && status == 0)
        shim_advert_set_current_view_area(slot->viewAreaIndex);

    /* Throttle successful forceKeyFrame acks: count them silently (first 3 and
     * every 60th, or any failure, get queued for logging on the receiver thread). */
    if (slot->isKeyframe && status == 0) {
        long n = __atomic_add_fetch(&keyframeAckCount, 1, __ATOMIC_RELAXED);
        if (n <= 3 || (n % 60) == 0)
            push_ack_log_record(status, 0, -1, slot->typeName);
    } else {
        push_ack_log_record(status, 0, slot->viewAreaIndex, slot->typeName);
    }
}

void shim_commands_drain_ack_logs(void)
{
    for (;;) {
        unsigned r = __atomic_load_n(&ackLogReadIndex, __ATOMIC_RELAXED);
        unsigned w = __atomic_load_n(&ackLogWriteIndex, __ATOMIC_ACQUIRE);
        ackLogRecord rec;

        if (r == w) break;
        rec = ackLogRing[r];
        __atomic_store_n(&ackLogReadIndex, (r + 1u) % ACK_LOG_RING_CAPACITY, __ATOMIC_RELEASE);

        if (rec.stale) {
            log_number("command-ack/stale", "status", (word64)(word32)rec.status, 0);
            log_message("command-ack/stale/type", rec.typeName);
            continue;
        }
        log_number("command-ack", "status (0 = accepted)", (word64)(word32)rec.status, 0);
        log_message("command-ack/type", rec.typeName);
        if (rec.viewAreaIndex >= 0) {
            if (rec.status == 0)
                log_number("view-areas", "applied index", (word64)(word32)rec.viewAreaIndex, 0);
            else
                log_number("view-areas", "refused index", (word64)(word32)rec.viewAreaIndex, 0);
        }
    }
}

static mutableCoreFoundationDictionary make_parameters_with_display_identifier(void)
{
    mutableCoreFoundationDictionary parameters;
    char displayId[64];

    if (!create_dictionary || !dictionary_key_callbacks || !dictionary_value_callbacks) return 0;
    parameters = create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
    if (!parameters) return 0;
    shim_advert_get_display_id(displayId, sizeof(displayId));
    if (displayId[0])
        dictionary_put_text(parameters, "uuid", displayId);
    return parameters;
}

static int send_command_with_acknowledgement(void *session, const char *commandType,
                                             mutableCoreFoundationDictionary parameters,
                                             int viewAreaIndex)
{
    mutableCoreFoundationDictionary command;
    int result = -1;

    if (!session || !send_command_to_phone || !create_dictionary) return -1;

    if (!shim_commands_session_is_current(session)) {
        log_message("commands", "skipped: superseded or finalized session");
        log_number("commands", "current generation",
                   (word64)__atomic_load_n(&current_command_generation, __ATOMIC_ACQUIRE), 0);
        return -2;
    }

    command = create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
    if (!command) return -1;
    {
        coreFoundationString typeKey   = make_string("type");
        coreFoundationString paramsKey = make_string("params");
        coreFoundationString typeValue = make_string(commandType);

        if (typeKey && paramsKey && typeValue && parameters) {
            dictionary_set(command, typeKey, typeValue);
            dictionary_set(command, paramsKey, parameters);
            if (shim_config_flag("MIB3_SHIM_CMDACK", 1)) {
                result = send_command_to_phone(session, command,
                                               (void *)command_acknowledged,
                                               claim_answer_slot(commandType, viewAreaIndex));
            } else {
                result = send_command_to_phone(session, command, 0, 0);
            }
        }
        if (release_object) {
            if (typeValue) release_object(typeValue);
            if (paramsKey) release_object(paramsKey);
            if (typeKey)   release_object(typeKey);
        }
    }
    if (release_object) release_object(command);
    return result;
}

static int send_command(void *session, const char *commandType,
                        mutableCoreFoundationDictionary parameters)
{
    return send_command_with_acknowledgement(session, commandType, parameters, -1);
}

void command_show_scene(void *session, const char *reason)
{
    mutableCoreFoundationDictionary parameters;
    char displayId[64];
    char sceneAddress[160];

    if (!shim_config_flag("MIB3_SHIM_CMDS", 1) || !session) return;
    shim_advert_get_display_id(displayId, sizeof(displayId));
    if (!displayId[0]) return;

    parameters = make_parameters_with_display_identifier();
    if (!parameters) return;
    shim_advert_get_scene_address(sceneAddress, sizeof(sceneAddress));
    dictionary_put_text(parameters, "url", sceneAddress);
    log_message("commands/show-scene-url", sceneAddress);
    log_number("commands", "show scene result",
               (word64)(word32)send_command(session, "showUI", parameters), 0);
    log_message("commands/show-scene-reason", reason ? reason : "?");
    if (release_object) release_object(parameters);
}

void command_request_keyframe(void *session, const char *reason)
{
    mutableCoreFoundationDictionary parameters;
    char displayId[64];
    int result;
    int isPeriodic = (reason && strcmp(reason, "periodic recovery point") == 0);

    if (!shim_config_flag("MIB3_SHIM_CMDS", 1) || !session) return;
    shim_advert_get_display_id(displayId, sizeof(displayId));
    if (!displayId[0]) return;

    parameters = make_parameters_with_display_identifier();
    if (!parameters) return;
    result = send_command(session, "forceKeyFrame", parameters);
    if (release_object) release_object(parameters);

    if (!isPeriodic || result != 0) {
        log_number("commands", "keyframe request shipped", (word64)(word32)result, 0);
        log_message("commands/keyframe-reason", reason ? reason : "?");
    } else {
        periodicKeyframeSentCount++;
        if (periodicKeyframeSentCount <= 3 || (periodicKeyframeSentCount % 60) == 0)
            log_number("commands", "periodic keyframe requests shipped",
                       (word64)periodicKeyframeSentCount, 0);
    }
}

void command_note_night_mode(int night)
{
    int value = night ? 1 : 0;
    int previous = __atomic_exchange_n(&live_night_mode, value, __ATOMIC_ACQ_REL);
    if (previous != value)
        __atomic_store_n(&night_mode_pending, 1, __ATOMIC_RELEASE);
}

/* Send setNightMode only from the receiver thread (stream start or the
 * queued-command pump).  Never called synchronously from the framework seam. */
void command_set_night_mode(void *session)
{
    mutableCoreFoundationDictionary parameters;
    char displayId[64];
    char nightSetting[32];
    int nightModeValue;

    if (!shim_config_flag("MIB3_SHIM_CMDS", 1) || !session) return;
    if (shim_config_get("MIB3_SHIM_NIGHT", nightSetting, sizeof(nightSetting))
        && nightSetting[0]) {
        nightModeValue = shim_config_flag("MIB3_SHIM_NIGHT", 0);
    } else {
        nightModeValue = __atomic_load_n(&live_night_mode, __ATOMIC_ACQUIRE);
        if (nightModeValue < 0) return;
    }
    __atomic_store_n(&night_mode_pending, 0, __ATOMIC_RELEASE);
    shim_advert_get_display_id(displayId, sizeof(displayId));
    if (!displayId[0]) return;

    parameters = make_parameters_with_display_identifier();
    if (!parameters) return;
    dictionary_put_integer(parameters, "nightMode", nightModeValue ? 1 : 0);
    log_number("commands", "set night mode result",
               (word64)(word32)send_command(session, "setNightMode", parameters), 0);
    if (release_object) release_object(parameters);
}

void command_pump_night_mode(void *session)
{
    if (!session) return;
    if (__atomic_exchange_n(&night_mode_pending, 0, __ATOMIC_ACQ_REL))
        command_set_night_mode(session);
}

void command_switch_view_area(void *session, int areaIndex, const char *reason)
{
    mutableCoreFoundationDictionary parameters;
    mutableCoreFoundationArray adjacent;

    if (!shim_config_flag("MIB3_SHIM_CMDS", 1) || !session) return;
    if (!shim_config_flag("MIB3_SHIM_VIEWAREAS", 0)) return;
    if (!shim_config_flag("MIB3_SHIM_VA_CMD", 1)) return;
    if (areaIndex < 0 || areaIndex >= declared_view_area_count()) return;

    parameters = make_parameters_with_display_identifier();
    if (!parameters) return;
    dictionary_put_integer(parameters, "viewAreaIndex", (signedWord)areaIndex);
    dictionary_put_integer(parameters, "animationDurationMillis", 250);

    adjacent = make_empty_array();
    if (adjacent) {
        if (areaIndex != 0 && array_append_integer) array_append_integer(adjacent, 0);
        dictionary_put_object(parameters, "adjacentViewAreas", adjacent);
        if (release_object) release_object(adjacent);
    }
    log_number("view-areas", "switch requested", (word64)(word32)areaIndex, 0);
    log_number("view-areas", "switch result",
               (word64)(word32)send_command_with_acknowledgement(
                   session, "updateViewArea", parameters, areaIndex), 0);
    log_message("view-areas/switch-reason", reason ? reason : "?");
    if (release_object) release_object(parameters);
}

void command_zoom(void *session, int zoomingIn)
{
    mutableCoreFoundationDictionary parameters;
    char displayId[64];

    if (!shim_config_flag("MIB3_SHIM_CMDS", 1) || !session) return;
    shim_advert_get_display_id(displayId, sizeof(displayId));
    if (!displayId[0]) return;

    parameters = make_parameters_with_display_identifier();
    if (!parameters) return;
    dictionary_put_integer(parameters, "zoomDirection", zoomingIn ? 0 : 1);
    log_number("zoom", "zoom result",
               (word64)(word32)send_command(session, "changeMapZoomLevel", parameters), 0);
    if (release_object) release_object(parameters);
}

void command_set_appearance(void *session, int isMap,
                            int appearanceMode, int appearanceSetting)
{
    mutableCoreFoundationDictionary parameters;

    if (!shim_config_flag("MIB3_SHIM_CMDS", 1) || !session) return;
    if (!shim_config_flag("MIB3_SHIM_APPEARANCE", 0)) return;

    parameters = make_parameters_with_display_identifier();
    if (!parameters) return;
    dictionary_put_integer(parameters, "appearanceMode", (signedWord)appearanceMode);
    dictionary_put_integer(parameters, "appearanceSetting", (signedWord)appearanceSetting);
    log_number("appearance", "appearance result",
               (word64)(word32)send_command(
                   session, isMap ? "mapAppearanceUpdate" : "uiAppearanceUpdate", parameters), 0);
    if (release_object) release_object(parameters);
}
