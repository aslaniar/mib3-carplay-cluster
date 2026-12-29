/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_receiver.c -- data listener, detached per-session receiver_thread,
 *                    idle keepalive forwarder, and Seam 2
 *                    (AirPlayReceiverSessionSetup).
 *
 * BUG #6 & #7 FIXES:
 *   - receiver_thread is spawned detached (zero ~8 MB stack leaks per reconnect)
 *   - receiverContext is always freed, including when listener is superseded
 *   - listenerDescriptor ownership is serialized by listener_lock so a closed
 *     fd can NEVER be double-closed after carplay reuses the fd number
 *   - all per-session timers, keepalive state, and SPS/PPS buffers live inside
 *     receiverContext so overlapping reconnect threads never stomp each other
 *   - bodyBuffer growth drops the pointless memcpy of previous frame garbage
 *   - MIB3_SHIM_PORT supports a comma-separated port chain (default 5000,6031,0)
 * ==========================================================================*/
#include "shim_receiver.h"
#include "shim_advert.h"
#include "shim_cf.h"
#include "shim_commands.h"
#include "shim_config.h"
#include "shim_control.h"
#include "shim_crypto.h"
#include "shim_delivery.h"
#include "shim_log.h"

typedef struct {
    int            listenerDescriptor;
    unsigned       listenerGeneration;
    void          *session;
    unsigned char  key[32];
    int            cipherKind;
    signedWord     frameCounter;
    int            aesHasBeenInitialised;

    /* Per-session runtime state (never shared across overlapping threads) */
    word64         lastFrameMs;
    word64         lastRecoveryPointMs;
    word64         lastRequestMs;
    word64         delayedActivationMs;
    word64         lastSceneEdgeMs;
    int            frameFlowHasPaused;

    word64         lastKeepaliveSentMs;
    word64         lastRxActivityMs;
    int            keepaliveLogged;

    unsigned char  parameterSetsAnnexb[4096];
    unsigned long  parameterSetsLength;
    unsigned char  nalLengthSize;
    int            parameterSetsDirty;
} receiverContext;

/* ---- listener ownership (serialized against concurrent reconnects) ------- */
static volatile int listener_lock = 0;
static int          data_listener_descriptor = -1;
static unsigned     data_listener_generation = 0;

static volatile unsigned newest_receiver_generation = 0;

/* ---- idle-state keepalive port & shared UDP send sockets ----------------- */
static volatile int active_keepalive_port = 0;
static volatile int keepalive_sock_lock = 0;
static int          keepalive_v4_descriptor = -1;
static int          keepalive_v6_descriptor = -1;

void shim_receiver_clear_keepalive_port(void)
{
    __atomic_store_n(&active_keepalive_port, 0, __ATOMIC_RELEASE);
}

static void append_unique_port(unsigned long *chain, int *count, int maxCount, unsigned long port)
{
    int i;
    if (*count >= maxCount) return;
    for (i = 0; i < *count; i++) {
        if (chain[i] == port) return;
    }
    chain[(*count)++] = port;
}

static int parse_port_chain(unsigned long *chain, int maxCount)
{
    char configured[128];
    int count = 0;
    int hasComma = 0;

    if (shim_config_get("MIB3_SHIM_PORT", configured, sizeof(configured)) && configured[0]) {
        const char *p = configured;
        while (*p) {
            if (*p == ',') { hasComma = 1; break; }
            p++;
        }
        p = configured;
        while (*p && count < maxCount) {
            unsigned long portVal = 0;
            int sawDigit = 0;
            while (*p == ' ' || *p == '\t' || *p == ',') p++;
            if (!*p) break;
            while (*p >= '0' && *p <= '9') {
                portVal = portVal * 10 + (unsigned long)(*p - '0');
                p++;
                sawDigit = 1;
            }
            if (sawDigit && portVal <= 65535UL)
                append_unique_port(chain, &count, maxCount, portVal);
            while (*p && *p != ',') p++;
        }
    }

    if (count == 0 || !hasComma) {
        append_unique_port(chain, &count, maxCount, 5000UL);
        append_unique_port(chain, &count, maxCount, 6031UL);
        append_unique_port(chain, &count, maxCount, 0UL);
    }
    return count;
}

static int open_data_listener(int *portOut, unsigned *generationOut)
{
    struct {
        unsigned short family;
        unsigned short port;
        unsigned int   flowInformation;
        unsigned char  address[16];
        unsigned int   scope;
    } address, boundAddress;
    unsigned long portChain[8];
    int chainLength;
    int descriptor;
    int reuseAddress = 1;
    unsigned int boundLength = (unsigned int)sizeof(boundAddress);
    int chainIndex;
    int didBind = 0;

    chainLength = parse_port_chain(portChain, 8);

    /* Close any earlier listener under listener_lock before re-binding port 5000. */
    shim_spin_lock(&listener_lock);
    if (data_listener_descriptor >= 0) {
        close(data_listener_descriptor);
        data_listener_descriptor = -1;
        data_listener_generation++;
    }
    shim_spin_unlock(&listener_lock);

    descriptor = socket(SOCKET_DOMAIN_INET6, SOCKET_STREAM, 0);
    if (descriptor < 0) return -1;

    setsockopt(descriptor, SOCKET_LEVEL_BASE, SOCKET_OPTION_REUSE_ADDRESS,
               &reuseAddress, sizeof(reuseAddress));
    {
        int acceptOnlyIPv6 = 0;
        setsockopt(descriptor, SOCKET_LEVEL_IPV6, SOCKET_OPTION_IPV6_ONLY_V6,
                   &acceptOnlyIPv6, sizeof(acceptOnlyIPv6));
    }

    memset(&address, 0, sizeof(address));
    address.family = ADDRESS_FAMILY_INET6;
    for (chainIndex = 0; chainIndex < chainLength && !didBind; chainIndex++) {
        unsigned long port = portChain[chainIndex];
        address.port = (unsigned short)(((port & 0xffu) << 8) | ((port >> 8) & 0xffu));
        if (bind(descriptor, &address, (unsigned int)sizeof(address)) == 0) didBind = 1;
        log_number("listener", "tried port", (word64)port, 0);
    }
    if (!didBind) { close(descriptor); return -1; }
    if (listen(descriptor, 8) != 0) { close(descriptor); return -1; }

    shim_spin_lock(&listener_lock);
    if (data_listener_descriptor >= 0) close(data_listener_descriptor);
    data_listener_descriptor = descriptor;
    data_listener_generation++;
    if (generationOut) *generationOut = data_listener_generation;
    shim_spin_unlock(&listener_lock);

    *portOut = 0;
    if (getsockname(descriptor, &boundAddress, &boundLength) == 0) {
        *portOut = (int)(((boundAddress.port & 0xffu) << 8) | ((boundAddress.port >> 8) & 0xffu));
        log_number("listener", "bound port", (word64)(word32)(*portOut), 0);
        if (*portOut == 5000 || *portOut == 5001)
            log_message("listener", "port is allowed by the car firewall");
        else
            log_message("listener", "port is blocked by the car firewall - needs a rule");
    }
    return descriptor;
}

static void close_owned_listener(receiverContext *context)
{
    int toClose = -1;

    if (!context || context->listenerDescriptor < 0) return;
    shim_spin_lock(&listener_lock);
    if (data_listener_generation == context->listenerGeneration
        && data_listener_descriptor == context->listenerDescriptor) {
        toClose = data_listener_descriptor;
        data_listener_descriptor = -1;
        data_listener_generation++;
    }
    shim_spin_unlock(&listener_lock);

    if (toClose >= 0) close(toClose);
    context->listenerDescriptor = -1;
}

static int listener_is_still_ours(const receiverContext *context)
{
    int ours;
    shim_spin_lock(&listener_lock);
    ours = (data_listener_generation == context->listenerGeneration
            && data_listener_descriptor == context->listenerDescriptor);
    shim_spin_unlock(&listener_lock);
    return ours;
}

/* ---- idle keepalive forwarder -------------------------------------------- */
static void pet_idle_keepalive(receiverContext *context, word64 now)
{
    int port = __atomic_load_n(&active_keepalive_port, __ATOMIC_ACQUIRE);
    long interval = (long)shim_config_number("MIB3_SHIM_KEEPALIVE_MS", 10000);
    unsigned char heartbeat[4] = { 0, 0, 0, 0 };
    unsigned short netPort;

    if (interval <= 0 || port <= 0 || port > 65535) return;
    if (!context->lastRxActivityMs || (now - context->lastRxActivityMs) > 15000) return;
    if (context->lastKeepaliveSentMs
        && (now - context->lastKeepaliveSentMs) < (word64)interval)
        return;

    netPort = (unsigned short)(((unsigned)port << 8) | ((unsigned)port >> 8));

    shim_spin_lock(&keepalive_sock_lock);
    if (keepalive_v4_descriptor < 0)
        keepalive_v4_descriptor = socket(SOCKET_DOMAIN_INET, SOCKET_DATAGRAM, 0);
    if (keepalive_v4_descriptor >= 0) {
        struct {
            unsigned short family;
            unsigned short port;
            unsigned char  address[4];
            unsigned char  zero[8];
        } v4;
        memset(&v4, 0, sizeof(v4));
        v4.family = ADDRESS_FAMILY_INET;
        v4.port = netPort;
        v4.address[0] = 127;
        v4.address[3] = 1;
        sendto(keepalive_v4_descriptor, heartbeat, sizeof(heartbeat),
               SEND_FLAG_NO_SIGNAL | SEND_FLAG_DO_NOT_WAIT,
               &v4, (unsigned int)sizeof(v4));
    }

    if (keepalive_v6_descriptor < 0)
        keepalive_v6_descriptor = socket(SOCKET_DOMAIN_INET6, SOCKET_DATAGRAM, 0);
    if (keepalive_v6_descriptor >= 0) {
        struct {
            unsigned short family;
            unsigned short port;
            unsigned int   flowInformation;
            unsigned char  address[16];
            unsigned int   scope;
        } v6;
        memset(&v6, 0, sizeof(v6));
        v6.family = ADDRESS_FAMILY_INET6;
        v6.port = netPort;
        v6.address[15] = 1;
        sendto(keepalive_v6_descriptor, heartbeat, sizeof(heartbeat),
               SEND_FLAG_NO_SIGNAL | SEND_FLAG_DO_NOT_WAIT,
               &v6, (unsigned int)sizeof(v6));
    }
    shim_spin_unlock(&keepalive_sock_lock);

    context->lastKeepaliveSentMs = now;
    if (!context->keepaliveLogged) {
        context->keepaliveLogged = 1;
        log_number("keepalive", "heartbeat forwarded to udp port", (word64)(word32)port, 0);
    }
}

static int wait_for_frame_or_run_pump(int descriptor, receiverContext *context, int waitMilliseconds)
{
    struct { int descriptor; short events; short returnedEvents; } waiting[2];
    int wakeFd = shim_control_wake_fd();
    unsigned long nfds = 1;
    int ready;
    word64 now;

    waiting[0].descriptor = descriptor;
    waiting[0].events = POLL_READABLE;
    waiting[0].returnedEvents = 0;
    if (wakeFd >= 0) {
        waiting[1].descriptor = wakeFd;
        waiting[1].events = POLL_READABLE;
        waiting[1].returnedEvents = 0;
        nfds = 2;
    }
    ready = poll(SHIM_POLLFD(waiting), nfds, waitMilliseconds);

    /* Drain any queued zoom / view-area / scene commands IMMEDIATELY on wakeup
     * (or tick), even when the map is static and zero video frames are arriving. */
    if (nfds == 2 && (waiting[1].returnedEvents & POLL_READABLE))
        shim_control_wake_drain();
    drain_queues(context->session);

    shim_delivery_reconnect_periodically();
    now = monotonic_milliseconds();
    pet_idle_keepalive(context, now);

    if (!shim_commands_session_is_current(context->session))
        return (ready > 0 && waiting[0].returnedEvents != 0);

    if (context->delayedActivationMs && now >= context->delayedActivationMs) {
        context->delayedActivationMs = 0;
        command_show_scene(context->session, "delayed activation");
    }
    if (context->lastRecoveryPointMs) {
        int interval = (int)shim_config_number("MIB3_SHIM_IDR_MS", 500);
        int isQuiet = context->lastFrameMs && (now - context->lastFrameMs) > 2000;
        if (interval > 0 && !isQuiet
            && (now - context->lastRecoveryPointMs) >= (word64)interval
            && (!context->lastRequestMs || (now - context->lastRequestMs) >= (word64)interval)) {
            context->lastRequestMs = now;
            command_request_keyframe(context->session, "periodic recovery point");
        }
    }
    return (ready > 0 && waiting[0].returnedEvents != 0);
}

static void *receiver_thread(void *argument)
{
    receiverContext *context = (receiverContext *)argument;
    unsigned myGeneration;
    int connectionDescriptor = -1;
    unsigned char *bodyBuffer = 0;
    unsigned long bodyCapacity = 0;
    unsigned char *expandBuffer = 0;
    unsigned long expandCapacity = 0;
    unsigned char cipherScratch[512];
    long frameCount = 0;
    long recoveryPointCount = 0;
    long otherOpcodeCount = 0;
    int firstRecoveryPointSeen = 0;
    int shouldStop = 0;

    if (!context) return 0;
    myGeneration = __atomic_add_fetch(&newest_receiver_generation, 1u, __ATOMIC_ACQ_REL);
    log_message("receiver", "waiting for the phone");

    while (context->listenerDescriptor >= 0 && connectionDescriptor < 0) {
        struct { int descriptor; short events; short returnedEvents; } waiting;
        int ready;

        if (!listener_is_still_ours(context)) {
            log_message("receiver", "listener superseded - abandoning it");
            break;
        }
        waiting.descriptor = context->listenerDescriptor;
        waiting.events = POLL_READABLE;
        waiting.returnedEvents = 0;
        ready = poll(&waiting, 1, 250);
        if (!listener_is_still_ours(context)) {
            log_message("receiver", "listener superseded - abandoning it");
            break;
        }
        if (ready < 0) continue;
        if (ready > 0 && (waiting.returnedEvents & POLL_READABLE))
            connectionDescriptor = accept(context->listenerDescriptor, 0, 0);
        if (ready > 0 && (waiting.returnedEvents & ~POLL_READABLE) && connectionDescriptor < 0)
            break;
    }

    close_owned_listener(context);

    if (connectionDescriptor < 0) {
        log_message("receiver", "no connection");
        free(context);
        return 0;
    }

    log_message("receiver", "stream connected");
    (void)shim_delivery_connect();

    command_request_keyframe(context->session, "stream start");
    command_show_scene(context->session, "stream connected");
    command_set_night_mode(context->session);

    context->lastRxActivityMs = monotonic_milliseconds();
    {
        long delay = (long)shim_config_number("MIB3_SHIM_SHOWUI_MS", 1800);
        context->delayedActivationMs = (delay > 0)
            ? context->lastRxActivityMs + (word64)delay : 0;
    }

    while (!shouldStop) {
        unsigned char frameHeader[128];
        long received = 0;
        unsigned bodyLength;
        unsigned opcode;

        if (__atomic_load_n(&newest_receiver_generation, __ATOMIC_ACQUIRE) != myGeneration) {
            log_message("receiver", "superseded by newer receiver - stopping");
            break;
        }

        drain_queues(context->session);

        if (context->frameFlowHasPaused) {
            word64 now = monotonic_milliseconds();
            context->frameFlowHasPaused = 0;
            if (now - context->lastSceneEdgeMs > 1000) {
                context->lastSceneEdgeMs = now;
                command_request_keyframe(context->session, "scene edge");
                command_show_scene(context->session, "scene edge");
            }
        }

        while (received < 128) {
            long got;
            if (__atomic_load_n(&newest_receiver_generation, __ATOMIC_ACQUIRE) != myGeneration) {
                shouldStop = 1;
                break;
            }
            if (received == 0 && !wait_for_frame_or_run_pump(connectionDescriptor, context, 100))
                continue;
            got = read(connectionDescriptor, frameHeader + received, (unsigned long)(128 - received));
            if (got <= 0) { shouldStop = 1; break; }
            received += got;
        }
        if (shouldStop) break;

        bodyLength = (unsigned)frameHeader[0] | ((unsigned)frameHeader[1] << 8)
                   | ((unsigned)frameHeader[2] << 16) | ((unsigned)frameHeader[3] << 24);
        opcode = frameHeader[4];
        if (bodyLength > MIB3_HELP_MAXLEN) {
            log_number("receiver", "body too large", (word64)bodyLength, 0);
            break;
        }

        /* Grow buffer without copying previous frame's garbage. */
        if (bodyLength > bodyCapacity) {
            unsigned long newCapacity = bodyCapacity ? bodyCapacity : 65536UL;
            unsigned char *replacement;
            while (newCapacity < bodyLength) newCapacity <<= 1;
            replacement = (unsigned char *)malloc(newCapacity);
            if (!replacement) { log_message("receiver", "out of memory"); break; }
            if (bodyBuffer) free(bodyBuffer);
            bodyBuffer = replacement;
            bodyCapacity = newCapacity;
        }

        received = 0;
        while (received < (long)bodyLength) {
            long got = read(connectionDescriptor, bodyBuffer + received,
                            (unsigned long)bodyLength - (unsigned long)received);
            if (got <= 0) { shouldStop = 1; break; }
            received += got;
        }
        if (shouldStop) break;

        {
            word64 rxNow = monotonic_milliseconds();
            context->lastRxActivityMs = rxNow;
            pet_idle_keepalive(context, rxNow);
        }

        if (opcode == 1) {
            unsigned char annexb[4096];
            unsigned annexbLength = 0;
            unsigned detectedLengthSize;

            detectedLengthSize = shim_extract_parameter_sets(bodyBuffer, bodyLength, annexb,
                                                             sizeof(annexb), &annexbLength);
            if (detectedLengthSize) {
                context->nalLengthSize = (unsigned char)detectedLengthSize;
                if (annexbLength > sizeof(context->parameterSetsAnnexb))
                    annexbLength = sizeof(context->parameterSetsAnnexb);
                memcpy(context->parameterSetsAnnexb, annexb, annexbLength);
                context->parameterSetsLength = annexbLength;
                context->parameterSetsDirty = 1;
                shim_delivery_mark_parameter_sets_dirty(1);
                log_number("receiver", "parameter sets in bytes",
                           (word64)context->parameterSetsLength, 0);
            }
        } else if (opcode == 0) {
            long plainLength = 0;
            int decrypted = 0;

            if (context->cipherKind == CIPHER_CHACHA && chaCha_initialise) {
                if (bodyLength >= 16) {
                    unsigned char nonce[8];
                    unsigned long long counter = (unsigned long long)context->frameCounter;
                    int index;
                    for (index = 0; index < 8; index++)
                        nonce[index] = (unsigned char)(counter >> (index * 8));

                    chaCha_initialise(cipherScratch, context->key, nonce);
                    chaCha_authenticate_header(cipherScratch, frameHeader, 128);
                    {
                        long decryptedLength = chaCha_decrypt(cipherScratch, bodyBuffer,
                                                              (long)bodyLength - 16, bodyBuffer);
                        int verificationResult = -1;
                        long tagLength = 0;
                        if (chaCha_verify)
                            tagLength = chaCha_verify(cipherScratch,
                                                      bodyBuffer + decryptedLength,
                                                      bodyBuffer + (long)bodyLength - 16,
                                                      &verificationResult);
                        if (verificationResult == 0
                            && decryptedLength + tagLength == (long)bodyLength - 16) {
                            plainLength = (long)bodyLength - 16;
                            decrypted = 1;
                        } else {
                            log_number("receiver", "authentication failed", 0, 0);
                        }
                    }
                }
            } else if (context->cipherKind == CIPHER_AES_COUNTER && aes_counters_initialise) {
                if (!context->aesHasBeenInitialised) {
                    aes_counters_initialise(cipherScratch, context->key, context->key + 16);
                    context->aesHasBeenInitialised = 1;
                }
                aes_counters_advance(cipherScratch, bodyBuffer, (long)bodyLength, bodyBuffer);
                plainLength = (long)bodyLength;
                decrypted = 1;
            } else if (context->cipherKind == CIPHER_NONE) {
                plainLength = (long)bodyLength;
                decrypted = 1;
            }

            context->frameCounter++;
            frameCount++;

            if (decrypted && plainLength > 0) {
                unsigned char *annexbFrame = 0;
                unsigned long annexbLen = 0;
                int isRecoveryPoint = 0;

                if (shim_convert_avcc_to_annexb(bodyBuffer, (unsigned long)plainLength,
                                                context->nalLengthSize,
                                                &expandBuffer, &expandCapacity,
                                                &annexbFrame, &annexbLen,
                                                &isRecoveryPoint) == 0) {
                    word64 now = monotonic_milliseconds();

                    if (context->lastFrameMs && now - context->lastFrameMs > 800)
                        context->frameFlowHasPaused = 1;
                    context->lastFrameMs = now;

                    if (isRecoveryPoint) {
                        recoveryPointCount++;
                        context->lastRecoveryPointMs = now;
                        if (!firstRecoveryPointSeen) {
                            firstRecoveryPointSeen = 1;
                            log_number("receiver", "first recovery point at frame",
                                       (word64)frameCount, 0);
                            command_show_scene(context->session, "first recovery point");
                            command_request_keyframe(context->session, "first recovery point");
                        }
                    }

                    if (__atomic_load_n(&newest_receiver_generation, __ATOMIC_ACQUIRE) == myGeneration) {
                        int wasConnected = shim_delivery_is_connected();
                        if (context->parameterSetsLength > 0
                            && (context->parameterSetsDirty
                                || shim_delivery_parameter_sets_dirty()
                                || isRecoveryPoint || !wasConnected)) {
                            if (shim_delivery_send_record(context->parameterSetsAnnexb,
                                                          context->parameterSetsLength) == 0) {
                                context->parameterSetsDirty = 0;
                                shim_delivery_mark_parameter_sets_dirty(0);
                            }
                        }
                        shim_delivery_send_record(annexbFrame, annexbLen);
                        if (!wasConnected && shim_delivery_is_connected())
                            command_request_keyframe(context->session, "consumer connected");
                    }
                }
            }
        } else {
            otherOpcodeCount++;
        }
    }

    shim_commands_drain_ack_logs();
    log_number("receiver", "frames", (word64)frameCount, 0);
    log_number("receiver", "recovery points", (word64)recoveryPointCount, 0);
    log_number("receiver", "other opcodes", (word64)otherOpcodeCount, 0);
    log_number("receiver", "records sent to consumer", (word64)shim_delivery_sent_count(), 0);
    log_number("receiver", "records dropped on the way", (word64)shim_delivery_dropped_count(), 0);

    if (bodyBuffer)   free(bodyBuffer);
    if (expandBuffer) free(expandBuffer);
    close(connectionDescriptor);

    if (__atomic_load_n(&newest_receiver_generation, __ATOMIC_ACQUIRE) == myGeneration) {
        shim_delivery_close();
        log_message("receiver", "frame consumer disconnected");
    }
    free(context);
    return 0;
}

/* ---- Seam 2: AirPlayReceiverSessionSetup --------------------------------- */
static int setup_cluster_stream(void *session, void *streamDictionary, void *response)
{
    long connectionIdentifier;
    unsigned char streamKey[32];
    int cipherKind;
    int port = 0;
    unsigned listenerGeneration = 0;
    int listenerDescriptor;
    receiverContext *context;

    if (!session || !streamDictionary || !response) return -1;
    if (!runtime_is_ready()) {
        log_message("setup", "the CoreFoundation runtime is unavailable");
        return -1;
    }

    connectionIdentifier = dictionary_read_integer((coreFoundationDictionary)streamDictionary,
                                                   "streamConnectionID", 0);
    log_number("setup", "stream connection identifier", (word64)connectionIdentifier, 0);

    cipherKind = shim_derive_session_stream_key(session, connectionIdentifier, streamKey);
    log_number("setup", "cipher", (word64)(word32)cipherKind, 0);

    listenerDescriptor = open_data_listener(&port, &listenerGeneration);
    if (listenerDescriptor < 0) {
        log_message("setup", "could not open the data listener");
        return -1;
    }

    if (create_dictionary && array_append && dictionary_set) {
        mutableCoreFoundationDictionary descriptor =
            create_dictionary(0, 0, dictionary_key_callbacks, dictionary_value_callbacks);
        if (descriptor) {
            mutableCoreFoundationArray streamList = 0;
            int createdList = 0;

            dictionary_put_integer(descriptor, "type", 111);
            dictionary_put_integer(descriptor, "dataPort", (signedWord)port);
            if (shim_config_flag("MIB3_SHIM_CONNID", 0) && connectionIdentifier)
                dictionary_put_integer(descriptor, "streamConnectionID", connectionIdentifier);

            streamList = (mutableCoreFoundationArray)dictionary_get(
                             (coreFoundationDictionary)response, keys.streams);
            if (!streamList) {
                streamList = make_empty_array();
                if (streamList) {
                    dictionary_put_object(response, "streams", streamList);
                    createdList = 1;
                }
            }
            if (streamList) array_append(streamList, descriptor);
            if (release_object) release_object(descriptor);
            if (createdList && release_object) release_object(streamList);
            log_message("setup", "cluster stream added to the answer");
        }
    }

    context = (receiverContext *)malloc(sizeof(receiverContext));
    if (!context) {
        shim_spin_lock(&listener_lock);
        if (data_listener_generation == listenerGeneration
            && data_listener_descriptor == listenerDescriptor) {
            close(data_listener_descriptor);
            data_listener_descriptor = -1;
            data_listener_generation++;
        }
        shim_spin_unlock(&listener_lock);
        return -1;
    }
    memset(context, 0, sizeof(*context));
    context->listenerDescriptor = listenerDescriptor;
    context->listenerGeneration = listenerGeneration;
    context->session = session;
    context->cipherKind = cipherKind;
    context->nalLengthSize = 4;
    context->parameterSetsDirty = 1;
    memcpy(context->key, streamKey, sizeof(context->key));

    shim_commands_set_session(session);
    start_control_socket();

    if (shim_spawn_detached(receiver_thread, context) != 0) {
        log_message("setup", "receiver thread creation failed");
        close_owned_listener(context);
        free(context);
        return -1;
    }
    return 0;
}

int AirPlayReceiverSessionSetup(void *session,
                                void *requestDictionary,
                                void **responseDictionaryOut,
                                int fourthArgument)
{
    int realResult = 0;

    resolve_all_symbols();
    log_message("session-setup", "entered");
    shim_ensure_ppid();

    if (the_real_session_setup && !shim_config_flag("MIB3_SHIM_SKIP_REAL", 0))
        realResult = ((int (*)(void *, void *, void **, int))the_real_session_setup)(
                         session, requestDictionary, responseDictionaryOut, fourthArgument);

    log_number("session-setup", "real result", (word64)(word32)realResult, 0);

    if (responseDictionaryOut && *responseDictionaryOut) {
        long kaPort = dictionary_read_integer((coreFoundationDictionary)*responseDictionaryOut,
                                              "keepAlivePort", 0);
        if (kaPort > 0 && kaPort <= 65535) {
            __atomic_store_n(&active_keepalive_port, (int)kaPort, __ATOMIC_RELEASE);
            log_number("keepalive", "captured udp port", (word64)(word32)kaPort, 0);
        }
    }

    if (shim_config_flag("MIB3_SHIM_ADD", 1) && activation_gate_is_open()
        && session && requestDictionary && responseDictionaryOut && *responseDictionaryOut) {
        coreFoundationObject streamsValue =
            (coreFoundationObject)dictionary_read_by_name(
                (coreFoundationDictionary)requestDictionary, "streams");

        if (streamsValue && object_is_array(streamsValue)) {
            coreFoundationArray requestedStreams = (coreFoundationArray)streamsValue;
            long streamCount = array_count(requestedStreams);
            long streamIndex;
            int handledClusterStream = 0;

            for (streamIndex = 0; streamIndex < streamCount; streamIndex++) {
                void *streamEntry = (void *)array_value_at(requestedStreams, streamIndex);
                if (!object_is_dictionary((coreFoundationObject)streamEntry)) continue;
                if (dictionary_read_integer((coreFoundationDictionary)streamEntry, "type", 0) == 111) {
                    if (setup_cluster_stream(session, streamEntry, *responseDictionaryOut) == 0)
                        handledClusterStream = 1;
                }
            }
            if (handledClusterStream && realResult != 0) realResult = 0;
        }
    }

    if (shim_config_flag("MIB3_SHIM_ENABLEDFEAT", 1) && activation_gate_is_open()
        && shim_advert_was_advertised() && responseDictionaryOut && *responseDictionaryOut) {
        coreFoundationObject proposedFeatures =
            (coreFoundationObject)dictionary_read_by_name(
                (coreFoundationDictionary)requestDictionary, "features");

        if (proposedFeatures) {
            coreFoundationString enabledFeaturesKey = make_string("enabledFeatures");
            if (enabledFeaturesKey
                && !dictionary_get((coreFoundationDictionary)*responseDictionaryOut,
                                   enabledFeaturesKey)) {
                mutableCoreFoundationArray accepted = make_empty_array();
                if (accepted) {
                    array_append(accepted, keys.viewAreasFeature);
                    array_append(accepted, keys.altScreenFeature);
                    dictionary_set((mutableCoreFoundationDictionary)*responseDictionaryOut,
                                   enabledFeaturesKey, accepted);
                    if (release_object) release_object(accepted);
                    log_message("session-setup", "alt screen and view areas claimed");
                }
            }
            if (release_object && enabledFeaturesKey) release_object(enabledFeaturesKey);
        }
    }
    return realResult;
}
