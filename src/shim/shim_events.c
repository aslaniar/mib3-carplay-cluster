/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_events.c -- Seam 4 (AirPlayReceiverSessionSetDelegate) with dynamic
 *                  delegate-table byte-count discovery, session-edge datagrams
 *                  for pathb_daemon, and BUG #3 fix (invalidates
 *                  current_command_session on finalize/fail).
 * ==========================================================================*/
#include "shim_events.h"
#include "shim_cf.h"
#include "shim_commands.h"
#include "shim_log.h"
#include "shim_receiver.h"

#define EVENT_SOCKET_PATH "/dev/shm/pathb_event.sock"
#define ASK_SOCKET_PATH   "/dev/shm/pathb_ask.sock"
#define FAILED_CALLBACK_NAME \
    "_ZN22CarPlayServerCallbacks19handleSessionFailedEP28AirPlayReceiverServerPrivateiPv"
#define STARTED_CALLBACK_NAME \
    "_ZN23CarPlaySessionCallbacks20handleSessionStartedEP29AirPlayReceiverSessionPrivatePv"
#define FINALIZED_CALLBACK_NAME \
    "_ZN23CarPlaySessionCallbacks22handleSessionFinalizedEP29AirPlayReceiverSessionPrivatePv"
#define FAILED_CALLBACK_XOR_KEY 0x6d69623342534849ULL

static int      event_socket_descriptor = -1;
static volatile int session_is_up = 0;
static volatile int session_events_are_armed = 0;
static void    *original_session_started = 0;
static void    *original_session_finalized = 0;
static word64   original_session_failed_xor = 0;
static void    *delegate_table[DELEGATE_TABLE_MAX_ENTRIES];
static unsigned long discovered_delegate_bytes = 0;

/* Scan AirPlayReceiverSessionSetDelegate up to ret (max 64 insns) for the last
 * non-zero `mov x2/w2, #imm` right before the first `bl` (memcpy@plt). */
unsigned long shim_probe_delegate_bytes(const word32 *instructions,
                                        unsigned long instructionCount)
{
    unsigned long idx;
    unsigned long limit;
    unsigned long lastX2 = 0;

    if (!instructions || instructionCount < 4) return 0;
    limit = instructionCount < 64 ? instructionCount : 64;

    for (idx = 0; idx < limit; idx++) {
        word32 insn = instructions[idx];
        if (insn == 0xd65f03c0u) break; /* ret */
        if ((insn & 0xffe0001fu) == 0xd2800002u || (insn & 0xffe0001fu) == 0x52800002u) {
            unsigned long imm = (unsigned long)((insn >> 5) & 0xffffu);
            if (imm != 0) lastX2 = imm;
        } else if ((insn & 0xfc000000u) == 0x94000000u) { /* bl */
            if (lastX2 >= 32UL && lastX2 <= (unsigned long)(DELEGATE_TABLE_MAX_ENTRIES * 8)
                && (lastX2 % 8UL) == 0)
                return lastX2;
            break;
        }
    }
    return 0;
}

static unsigned long resolve_delegate_bytes(void)
{
    if (!discovered_delegate_bytes) {
        unsigned long probed = 0;
        if (the_real_session_set_delegate) {
            unsigned long maxInsns = 64UL;
            unsigned long mapEnd = shim_mapping_end_for_address(the_real_session_set_delegate);
            if (mapEnd > (unsigned long)the_real_session_set_delegate) {
                unsigned long avail = (mapEnd - (unsigned long)the_real_session_set_delegate) / 4UL;
                if (avail < maxInsns) maxInsns = avail;
            }
            probed = shim_probe_delegate_bytes((const word32 *)the_real_session_set_delegate,
                                               maxInsns);
        }
        if (probed) {
            discovered_delegate_bytes = probed;
            log_number("session-delegate", "delegate table bytes (probed)",
                       (word64)probed, 0);
        } else {
            discovered_delegate_bytes = DELEGATE_TABLE_DEFAULT_BYTES;
            log_number("session-delegate", "delegate table bytes (fallback)",
                       (word64)discovered_delegate_bytes, 0);
        }
    }
    return discovered_delegate_bytes;
}

static void send_event(const char *text)
{
    struct { unsigned short family; char path[108]; } address;

    if (event_socket_descriptor < 0) {
        event_socket_descriptor = socket(SOCKET_DOMAIN_UNIX, SOCKET_DATAGRAM, 0);
        if (event_socket_descriptor < 0) return;
    }
    memset(&address, 0, sizeof(address));
    address.family = ADDRESS_FAMILY_UNIX;
    {
        unsigned long index = 0;
        while (EVENT_SOCKET_PATH[index] && index < sizeof(address.path) - 1) {
            address.path[index] = EVENT_SOCKET_PATH[index];
            index++;
        }
    }
    sendto(event_socket_descriptor, text, strlen(text),
           SEND_FLAG_NO_SIGNAL | SEND_FLAG_DO_NOT_WAIT,
           SHIM_CSOCKADDR(&address), (unsigned int)sizeof(address));
}

static void shim_session_started(void *session, void *context)
{
    __atomic_store_n(&session_is_up, 1, __ATOMIC_RELEASE);
    send_event("session_started");
    if (original_session_started)
        ((void (*)(void *, void *))original_session_started)(session, context);
}

/* BUG #3 FIX: clear current_command_session & bump generation immediately so
 * receiver_thread cannot fire forceKeyFrame into a finalized/freed session! */
static void shim_session_finalized(void *session, void *context)
{
    __atomic_store_n(&session_is_up, 0, __ATOMIC_RELEASE);
    shim_commands_invalidate_session();
    shim_receiver_clear_keepalive_port();
    send_event("session_finalized");
    if (original_session_finalized)
        ((void (*)(void *, void *))original_session_finalized)(session, context);
}

static void shim_session_failed(void *server, int status, void *context)
{
    void *original = (void *)(original_session_failed_xor ^ FAILED_CALLBACK_XOR_KEY);

    __atomic_store_n(&session_is_up, 0, __ATOMIC_RELEASE);
    shim_commands_invalidate_session();
    shim_receiver_clear_keepalive_port();
    send_event("session_failed");
    if (original)
        ((void (*)(void *, int, void *))original)(server, status, context);
}

static unsigned long maps_hex_address(const char *line)
{
    unsigned long value = 0;
    int index = 0;
    while (line[index]) {
        char c = line[index];
        int nibble;
        if (c >= '0' && c <= '9')      nibble = c - '0';
        else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
        else break;
        value = (value << 4) | (unsigned long)nibble;
        index++;
    }
    return value;
}

static unsigned long maps_second_address(const char *line)
{
    while (line[0] && line[0] != '-') line++;
    if (line[0] != '-') return 0;
    return maps_hex_address(line + 1);
}

static int maps_contains(const char *line, const char *needle)
{
    unsigned long i = 0;
    while (line[i]) {
        unsigned long j = 0;
        while (needle[j] && line[i + j] == needle[j]) j++;
        if (!needle[j]) return 1;
        i++;
    }
    return 0;
}

static int maps_is_safe_rw_private(const char *line)
{
    unsigned long index = 0;
    while (line[index] && line[index] != ' ') index++;
    if (!line[index]) return 0;
    if (line[index + 1] != 'r' || line[index + 2] != 'w'
        || line[index + 3] != '-' || line[index + 4] != 'p')
        return 0;
    if (maps_contains(line, "/dev/")
        || maps_contains(line, "/persist/")
        || maps_contains(line, "/tmp/")
        || maps_contains(line, "[stack")
        || maps_contains(line, "[vvar]")
        || maps_contains(line, "[vdso]"))
        return 0;
    return 1;
}

static void scan_writable_for_value(word64 target, word64 replacement)
{
    char line[320];
    char stackProbe;
    unsigned long lineLength = 0;
    unsigned long replacements = 0;
    int descriptor;

    descriptor = open("/proc/self/maps", 0 /* O_RDONLY */);
    if (descriptor < 0) return;

    for (;;) {
        char chunk[1024];
        long received = read(descriptor, chunk, sizeof(chunk));
        long index;

        if (received <= 0) break;
        for (index = 0; index < received; index++) {
            if (chunk[index] != '\n') {
                if (lineLength < sizeof(line) - 1) line[lineLength++] = chunk[index];
                continue;
            }
            line[lineLength] = '\0';
            lineLength = 0;
            if (maps_is_safe_rw_private(line)) {
                unsigned long start = maps_hex_address(line);
                unsigned long end = maps_second_address(line);
                if (start && end > start && end - start <= (64UL << 20)
                    && !((unsigned long)&stackProbe >= start
                         && (unsigned long)&stackProbe < end)) {
                    word64 *scan = (word64 *)start;
                    unsigned long count = (end - start) / 8;
                    while (count--) {
                        if (*scan == target) { *scan = replacement; replacements++; }
                        scan++;
                    }
                }
            }
        }
    }
    close(descriptor);
    if (replacements)
        log_number("session-events", "failed-callback slots repointed", replacements, 0);
}

static void *ask_socket_thread(void *argument)
{
    struct { unsigned short family; char path[108]; } address;
    int descriptor;

    (void)argument;
    unlink(ASK_SOCKET_PATH);
    descriptor = socket(SOCKET_DOMAIN_UNIX, SOCKET_DATAGRAM, 0);
    if (descriptor < 0) return 0;

    memset(&address, 0, sizeof(address));
    address.family = ADDRESS_FAMILY_UNIX;
    {
        unsigned long index = 0;
        while (ASK_SOCKET_PATH[index] && index < sizeof(address.path) - 1) {
            address.path[index] = ASK_SOCKET_PATH[index];
            index++;
        }
    }
    if (bind(descriptor, SHIM_CSOCKADDR(&address), (unsigned int)sizeof(address)) != 0) {
        close(descriptor);
        return 0;
    }

    for (;;) {
        struct { int descriptor; short events; short returnedEvents; } polled[1];
        struct { unsigned short family; char path[108]; } sender;
        char incoming[32];
        unsigned int senderLength = (unsigned int)sizeof(sender);
        long received;

        polled[0].descriptor = descriptor;
        polled[0].events = POLL_READABLE;
        polled[0].returnedEvents = 0;
        if (poll(SHIM_POLLFD(polled), 1, -1) < 0) continue;

        memset(&sender, 0, sizeof(sender));
        received = recvfrom(descriptor, incoming, sizeof(incoming) - 1, 0,
                            SHIM_SOCKADDR(&sender), &senderLength);
        if (received <= 0) continue;
        incoming[received] = '\0';
        if (strcmp(incoming, "describe") == 0
            && __atomic_load_n(&session_is_up, __ATOMIC_ACQUIRE)) {
            sendto(descriptor, "session_started", strlen("session_started"),
                   SEND_FLAG_NO_SIGNAL | SEND_FLAG_DO_NOT_WAIT,
                   SHIM_CSOCKADDR(&sender), senderLength);
        }
    }
    return 0;
}

static void *resolve_session_callback(const char *exactName,
                                      const char *substringA,
                                      const char *substringB)
{
    char matchedName[192];
    void *address = lookup_symbol(exactName);

    if (address) return address;
    matchedName[0] = '\0';
    address = shim_lookup_symbol_substrings("CarPlayAppFramework",
                                            substringA, substringB,
                                            matchedName, sizeof(matchedName));
    if (address) {
        char line[256];
        textBuffer buffer = { line, sizeof(line) - 1, 0 };
        line[0] = '\0';
        text_buffer_append_string(&buffer, "resolved by dynsym substring: ");
        text_buffer_append_string(&buffer, matchedName);
        line[buffer.length] = '\0';
        log_message("session-events", line);
    }
    return address;
}

static void ensure_session_events(void)
{
    void *failedCallback;

    if (__atomic_exchange_n(&session_events_are_armed, 1, __ATOMIC_ACQ_REL)) return;

    failedCallback = resolve_session_callback(FAILED_CALLBACK_NAME,
                                              "ServerCallbacks",
                                              "handleSessionFailed");
    if (failedCallback) {
        original_session_failed_xor = (word64)failedCallback ^ FAILED_CALLBACK_XOR_KEY;
        scan_writable_for_value((word64)failedCallback,
                                (word64)(unsigned long)&shim_session_failed);
    } else {
        log_message("session-events",
                    "the failed callback was not found - failures stay unreported");
    }

    if (shim_spawn_detached(ask_socket_thread, 0) != 0)
        log_message("session-events", "ask socket thread creation failed");
}

void AirPlayReceiverSessionSetDelegate(void *session, void *table)
{
    int replaced = 0;

    resolve_all_symbols();
    shim_ensure_ppid();
    ensure_session_events();

    if (table) {
        unsigned long tableBytes = resolve_delegate_bytes();
        unsigned long entryCount = tableBytes / sizeof(void *);
        unsigned long index;

        if (entryCount > DELEGATE_TABLE_MAX_ENTRIES)
            entryCount = DELEGATE_TABLE_MAX_ENTRIES;

        if (!original_session_started)
            original_session_started = resolve_session_callback(STARTED_CALLBACK_NAME,
                                                                "SessionCallbacks",
                                                                "handleSessionStarted");
        if (!original_session_finalized)
            original_session_finalized = resolve_session_callback(FINALIZED_CALLBACK_NAME,
                                                                  "SessionCallbacks",
                                                                  "handleSessionFinalized");

        memcpy(delegate_table, table, entryCount * sizeof(void *));
        for (index = 0; index < entryCount; index++) {
            if (original_session_started
                && delegate_table[index] == original_session_started) {
                delegate_table[index] = (void *)&shim_session_started;
                replaced++;
            } else if (original_session_finalized
                       && delegate_table[index] == original_session_finalized) {
                delegate_table[index] = (void *)&shim_session_finalized;
                replaced++;
            }
        }
        table = delegate_table;
    }

    if (the_real_session_set_delegate)
        ((void (*)(void *, void *))the_real_session_set_delegate)(session, table);

    if (replaced) log_message("session-delegate", "session delegate hooked");
    else          log_message("session-delegate", "no session callbacks in the delegate table");
}
