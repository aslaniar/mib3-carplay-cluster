/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_control.c -- ARM64 acquire/release SPSC work queues, detached control
 *                   socket listener with POLLHUP/POLLERR cleanup, and live
 *                   drain_queues (zero setenv()).
 * ==========================================================================*/
#include "shim_control.h"
#include "shim_advert.h"
#include "shim_cf.h"
#include "shim_commands.h"
#include "shim_config.h"
#include "shim_log.h"

typedef struct {
    int entries[QUEUE_CAPACITY];
    volatile int writeIndex;
    volatile int readIndex;
    volatile int droppedCount;
} workQueue;

static workQueue zoomStepQueue;
static workQueue viewAreaQueue;
static workQueue appearanceQueue;

static char sceneAddressQueue[SCENE_QUEUE_CAPACITY][SCENE_ADDRESS_MAX];
static volatile int sceneAddressWriteIndex = 0;
static volatile int sceneAddressReadIndex = 0;
static volatile int sceneAddressDropped = 0;

/* ---- wakeup pipe (wakes receiver_thread immediately on any enqueued cmd) -- */
static volatile int wake_pipe_init_lock = 0;
static volatile int wake_pipe_inited = 0;
static int wake_pipe_read_fd = -1;
static int wake_pipe_write_fd = -1;

static void set_fd_nonblocking(int fd)
{
    int flags;
    if (fd < 0) return;
    flags = fcntl(fd, FCNTL_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, FCNTL_SETFL, flags | FLAG_NONBLOCKING);
}

static void ensure_wake_pipe(void)
{
    int fds[2];
    int rc = -1;

    if (__atomic_load_n(&wake_pipe_inited, __ATOMIC_ACQUIRE)) return;
    shim_spin_lock(&wake_pipe_init_lock);
    if (!wake_pipe_inited) {
        fds[0] = -1; fds[1] = -1;
#if defined(SHIM_HOST_TEST)
        rc = pipe(fds);
#else
        {
            typedef int (*pipeFunction)(int[2]);
            pipeFunction realPipe = (pipeFunction)dlsym(LOOKUP_ANY_OBJECT, "pipe");
            if (realPipe) rc = realPipe(fds);
        }
#endif
        if (rc == 0 && fds[0] >= 0 && fds[1] >= 0) {
            set_fd_nonblocking(fds[0]);
            set_fd_nonblocking(fds[1]);
            wake_pipe_read_fd = fds[0];
            wake_pipe_write_fd = fds[1];
        }
        __atomic_store_n(&wake_pipe_inited, 1, __ATOMIC_RELEASE);
    }
    shim_spin_unlock(&wake_pipe_init_lock);
}

static void shim_control_wake_signal(void)
{
    int wfd;
    ensure_wake_pipe();
    wfd = wake_pipe_write_fd;
    if (wfd >= 0) {
        unsigned char b = 'w';
        (void)write(wfd, &b, 1);
    }
}

int shim_control_wake_fd(void)
{
    ensure_wake_pipe();
    return wake_pipe_read_fd;
}

void shim_control_wake_drain(void)
{
    int rfd = wake_pipe_read_fd;
    unsigned char scratch[64];
    if (rfd < 0) return;
    while (read(rfd, scratch, sizeof(scratch)) > 0) {
        /* drain coalesced wakeup bytes */
    }
}

/* ARM64-safe SPSC push/pop with explicit acquire/release barriers. */
static int scene_address_push(const char *text, int length)
{
    int w = __atomic_load_n(&sceneAddressWriteIndex, __ATOMIC_RELAXED);
    int r = __atomic_load_n(&sceneAddressReadIndex, __ATOMIC_ACQUIRE);
    int nextWrite = (w + 1) % SCENE_QUEUE_CAPACITY;
    int index = 0;

    while (length > 0 && (text[length - 1] == ' ' || text[length - 1] == '\t')) length--;
    if (length >= SCENE_ADDRESS_MAX) {
        log_message("scene", "address too long - ignored");
        return 0;
    }
    if (nextWrite == r) {
        __atomic_fetch_add(&sceneAddressDropped, 1, __ATOMIC_RELAXED);
        return 0;
    }
    while (index < length) {
        sceneAddressQueue[w][index] = text[index];
        index++;
    }
    sceneAddressQueue[w][index] = '\0';
    __atomic_store_n(&sceneAddressWriteIndex, nextWrite, __ATOMIC_RELEASE);
    shim_control_wake_signal();
    return 1;
}

static int scene_address_pop(char *outBuf, int outCap)
{
    int r = __atomic_load_n(&sceneAddressReadIndex, __ATOMIC_RELAXED);
    int w = __atomic_load_n(&sceneAddressWriteIndex, __ATOMIC_ACQUIRE);
    int index = 0;

    if (r == w) return 0;
    while (index < outCap - 1 && sceneAddressQueue[r][index]) {
        outBuf[index] = sceneAddressQueue[r][index];
        index++;
    }
    outBuf[index] = '\0';
    __atomic_store_n(&sceneAddressReadIndex, (r + 1) % SCENE_QUEUE_CAPACITY, __ATOMIC_RELEASE);
    return 1;
}

static int queue_push(workQueue *queue, int value)
{
    int w = __atomic_load_n(&queue->writeIndex, __ATOMIC_RELAXED);
    int r = __atomic_load_n(&queue->readIndex, __ATOMIC_ACQUIRE);
    int nextWrite = (w + 1) % QUEUE_CAPACITY;

    if (nextWrite == r) {
        __atomic_fetch_add(&queue->droppedCount, 1, __ATOMIC_RELAXED);
        return 0;
    }
    queue->entries[w] = value;
    __atomic_store_n(&queue->writeIndex, nextWrite, __ATOMIC_RELEASE);
    shim_control_wake_signal();
    return 1;
}

static int queue_pop(workQueue *queue, int *valueOut)
{
    int r = __atomic_load_n(&queue->readIndex, __ATOMIC_RELAXED);
    int w = __atomic_load_n(&queue->writeIndex, __ATOMIC_ACQUIRE);

    if (r == w) return 0;
    *valueOut = queue->entries[r];
    __atomic_store_n(&queue->readIndex, (r + 1) % QUEUE_CAPACITY, __ATOMIC_RELEASE);
    return 1;
}

static int token_equals(const char *text, int length, const char *expected)
{
    int index;
    for (index = 0; index < length; index++) {
        char actual = text[index];
        char wanted = expected[index];
        if (!wanted) return 0;
        if (actual >= 'A' && actual <= 'Z') actual = (char)(actual - 'A' + 'a');
        if (wanted >= 'A' && wanted <= 'Z') wanted = (char)(wanted - 'A' + 'a');
        if (actual != wanted) return 0;
    }
    return expected[length] == '\0';
}

static void handle_control_line(const char *text, int length)
{
    int index = 0;

    if (length <= 0) return;

    {
        int tokenStart = 0;
        int tokenEnd;
        int tokenLength;
        int isSceneCommand;

        while (tokenStart < length && (text[tokenStart] == ' ' || text[tokenStart] == '\t'))
            tokenStart++;
        tokenEnd = tokenStart;
        while (tokenEnd < length && text[tokenEnd] != ' ' && text[tokenEnd] != '\t')
            tokenEnd++;
        tokenLength = tokenEnd - tokenStart;
        isSceneCommand = (tokenLength == 1 && (text[tokenStart] == 'u' || text[tokenStart] == 'U'))
                      || token_equals(text + tokenStart, tokenLength, "url")
                      || token_equals(text + tokenStart, tokenLength, "showui")
                      || token_equals(text + tokenStart, tokenLength, "scene");
        if (isSceneCommand) {
            int argumentStart = tokenEnd;
            while (argumentStart < length
                   && (text[argumentStart] == ' ' || text[argumentStart] == '\t'))
                argumentStart++;
            if (scene_address_push(text + argumentStart, length - argumentStart))
                log_message("scene", "address queued");
            else
                log_message("scene", "queue full or bad address - dropped");
            return;
        }
    }

    if (text[0] == 'a' || text[0] == 'A') {
        int isMap = 0;
        int values[2] = { -1, -1 };
        int valueCount = 0;

        index = 1;
        while (index < length && (text[index] == ' ' || text[index] == '\t')) index++;
        if (index < length && (text[index] == 'm' || text[index] == 'M')) {
            isMap = 1;
            while (index < length && text[index] != ' ' && text[index] != '\t') index++;
        } else if (index < length && (text[index] == 'u' || text[index] == 'U')) {
            while (index < length && text[index] != ' ' && text[index] != '\t') index++;
        }
        while (index < length && valueCount < 2) {
            while (index < length && (text[index] == ' ' || text[index] == '\t'
                                      || text[index] == ',')) index++;
            if (index >= length) break;
            if (text[index] < '0' || text[index] > '9') { index++; continue; }
            {
                int parsed = 0;
                while (index < length && text[index] >= '0' && text[index] <= '9') {
                    parsed = parsed * 10 + (text[index] - '0');
                    index++;
                }
                values[valueCount++] = parsed;
            }
        }
        if (valueCount == 0) { log_message("appearance", "no mode or setting - ignored"); return; }
        if (values[1] < 0) values[1] = 0;
        queue_push(&appearanceQueue, ((isMap & 0xff) << 24) | ((values[0] & 0xfff) << 12)
                                     | (values[1] & 0xfff));
        return;
    }

    if (text[0] == 'v' || text[0] == 'V') {
        int areaIndex = 0;
        int sawAnyDigit = 0;
        for (index = 1; index < length; index++) {
            if (text[index] >= '0' && text[index] <= '9') {
                areaIndex = areaIndex * 10 + (text[index] - '0');
                sawAnyDigit = 1;
            }
        }
        if (sawAnyDigit) queue_push(&viewAreaQueue, areaIndex);
        else log_message("view-areas", "no index given - ignored");
        return;
    }
    if (token_equals(text, length, "next")) {
        queue_push(&viewAreaQueue, VIEW_AREA_REQUEST_NEXT);
        return;
    }
    if (token_equals(text, length, "prev")) {
        queue_push(&viewAreaQueue, VIEW_AREA_REQUEST_PREVIOUS);
        return;
    }

    if ((text[0] == 'p' || text[0] == 'P')
        && length >= 4 && token_equals(text + 1, 3, "pid")) {
        shim_ensure_ppid();
        mib3_ppid_handle_command(text, length);
        return;
    }

    {
        int direction = 0;
        int sign = 0;
        for (; index < length; index++) {
            char character = text[index];
            if (character == ' ' || character == '\t') continue;
            if (character == 'i' || character == 'I') { direction = 1;  continue; }
            if (character == 'o' || character == 'O') { direction = -1; continue; }
            if (character == '+') { if (!sign) sign = 1;  continue; }
            if (character == '-') { sign = -1; continue; }
            if (character >= '0' && character <= '9') { if (!sign && !direction) sign = 1; continue; }
        }
        if (shim_config_flag("MIB3_SHIM_ZOOM_INVERT", 0)) { direction = -direction; sign = -sign; }
        if (direction) queue_push(&zoomStepQueue, direction);
        else if (sign) queue_push(&zoomStepQueue, sign);
    }
}

static void *control_socket_thread(void *argument)
{
    const char *socketPath = (const char *)argument;
    struct { unsigned short family; char path[108]; } address;
    struct { int descriptor; char line[256]; int length; } clients[8];
    int listener;
    int clientIndex;

    log_message("control-socket", "starting");
    unlink(socketPath);
    listener = socket(SOCKET_DOMAIN_UNIX, SOCKET_STREAM, 0);
    if (listener < 0) { log_message("control-socket", "socket() failed"); return 0; }

    memset(&address, 0, sizeof(address));
    address.family = ADDRESS_FAMILY_UNIX;
    {
        unsigned long length = 0;
        while (socketPath[length] && length < sizeof(address.path) - 1) {
            address.path[length] = socketPath[length];
            length++;
        }
    }
    if (bind(listener, SHIM_CSOCKADDR(&address), (unsigned int)sizeof(address)) != 0) {
        log_message("control-socket", "bind failed");
        close(listener);
        return 0;
    }
    if (listen(listener, 4) != 0) {
        log_message("control-socket", "listen failed");
        close(listener);
        return 0;
    }
    log_message("control-socket/ready", socketPath);

    for (clientIndex = 0; clientIndex < 8; clientIndex++) {
        clients[clientIndex].descriptor = -1;
        clients[clientIndex].length = 0;
    }

    for (;;) {
        struct { int descriptor; short events; short returnedEvents; } polled[9];
        int polledCount = 1;
        int clientOf[9];

        polled[0].descriptor = listener;
        polled[0].events = POLL_READABLE;
        polled[0].returnedEvents = 0;
        clientOf[0] = -1;
        for (clientIndex = 0; clientIndex < 8; clientIndex++) {
            if (clients[clientIndex].descriptor >= 0) {
                polled[polledCount].descriptor = clients[clientIndex].descriptor;
                polled[polledCount].events = POLL_READABLE;
                polled[polledCount].returnedEvents = 0;
                clientOf[polledCount] = clientIndex;
                polledCount++;
            }
        }
        if (poll(SHIM_POLLFD(polled), (unsigned long)polledCount, -1) < 0) continue;

        if (polled[0].returnedEvents & POLL_READABLE) {
            int accepted = accept(listener, 0, 0);
            if (accepted >= 0) {
                int freeSlot = -1;
                for (clientIndex = 0; clientIndex < 8; clientIndex++)
                    if (clients[clientIndex].descriptor < 0) { freeSlot = clientIndex; break; }
                if (freeSlot >= 0) {
                    clients[freeSlot].descriptor = accepted;
                    clients[freeSlot].length = 0;
                } else {
                    close(accepted);
                }
            }
        }

        for (clientIndex = 1; clientIndex < polledCount; clientIndex++) {
            int slot = clientOf[clientIndex];
            short revents = polled[clientIndex].returnedEvents;
            char incoming[64];
            long received;
            long byteIndex;

            if (!(revents & (POLL_READABLE | POLL_HANGUP | POLL_ERROR | POLL_INVALID))) continue;
            if (clients[slot].descriptor < 0) continue;

            /* Close dead peers on POLLERR/POLLNVAL or pure POLLHUP without data */
            if ((revents & (POLL_ERROR | POLL_INVALID))
                || ((revents & POLL_HANGUP) && !(revents & POLL_READABLE))) {
                if (clients[slot].length > 0)
                    handle_control_line(clients[slot].line, clients[slot].length);
                close(clients[slot].descriptor);
                clients[slot].descriptor = -1;
                clients[slot].length = 0;
                continue;
            }

            received = read(clients[slot].descriptor, incoming, sizeof(incoming));
            if (received <= 0) {
                if (clients[slot].length > 0)
                    handle_control_line(clients[slot].line, clients[slot].length);
                close(clients[slot].descriptor);
                clients[slot].descriptor = -1;
                clients[slot].length = 0;
                continue;
            }
            for (byteIndex = 0; byteIndex < received; byteIndex++) {
                char character = incoming[byteIndex];
                if (character == '\n' || character == '\r') {
                    if (clients[slot].length > 0) {
                        handle_control_line(clients[slot].line, clients[slot].length);
                        clients[slot].length = 0;
                    }
                    continue;
                }
                if (clients[slot].length < (int)sizeof(clients[slot].line) - 1) {
                    clients[slot].line[clients[slot].length++] = character;
                } else {
                    handle_control_line(clients[slot].line, clients[slot].length);
                    clients[slot].length = 0;
                }
            }
        }
    }
    return 0;
}

static volatile int control_socket_has_started = 0;

void start_control_socket(void)
{
    static char socketPath[128];

    if (__atomic_load_n(&control_socket_has_started, __ATOMIC_ACQUIRE)) return;
    if (!shim_config_flag("MIB3_SHIM_ZOOM", 1)) return;

    if (!shim_config_get("MIB3_SHIM_ZOOM_SOCK", socketPath, sizeof(socketPath))
        || !socketPath[0]) {
        const char *def = MIB3_CONTROL_SOCK_DEFAULT;
        unsigned long i = 0;
        while (def[i] && i < sizeof(socketPath) - 1) { socketPath[i] = def[i]; i++; }
        socketPath[i] = '\0';
    }
    if (shim_spawn_detached(control_socket_thread, socketPath) != 0) {
        log_message("control-socket", "thread creation failed");
        return;
    }
    __atomic_store_n(&control_socket_has_started, 1, __ATOMIC_RELEASE);
}

void drain_queues(void *session)
{
    int value;
    char address[SCENE_ADDRESS_MAX];

    shim_commands_drain_ack_logs();

    while (queue_pop(&zoomStepQueue, &value)) command_zoom(session, value > 0);
    while (queue_pop(&viewAreaQueue, &value)) {
        int areaIndex = value;
        int cur = shim_advert_current_view_area();
        int count = declared_view_area_count();
        if (value == VIEW_AREA_REQUEST_NEXT)
            areaIndex = (cur + 1) % count;
        else if (value == VIEW_AREA_REQUEST_PREVIOUS)
            areaIndex = (cur + count - 1) % count;
        command_switch_view_area(session, areaIndex, "control socket");
    }
    while (queue_pop(&appearanceQueue, &value)) {
        command_set_appearance(session, (value >> 24) & 0xff,
                               (value >> 12) & 0xfff, value & 0xfff);
    }
    while (scene_address_pop(address, (int)sizeof(address))) {
        if (address[0]) {
            shim_advert_set_scene_address(address);
            shim_config_set("MIB3_SHIM_URL", address);
        } else {
            char configured[SCENE_ADDRESS_MAX];
            if (shim_config_get("MIB3_SHIM_URL", configured, sizeof(configured)) && configured[0])
                shim_advert_set_scene_address(configured);
        }
        log_message("scene", "resending scene to phone");
        command_show_scene(session, "control socket scene");
        command_request_keyframe(session, "control socket scene");
    }
    command_pump_night_mode(session);
    {
        int dropped = __atomic_exchange_n(&sceneAddressDropped, 0, __ATOMIC_RELAXED);
        if (dropped) log_number("scene", "requests dropped", (word64)dropped, 0);
    }
}
