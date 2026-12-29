/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_config.c -- thread-safe in-process config store (zero setenv() calls).
 * ==========================================================================*/
#include "shim_config.h"

typedef struct {
    int  inUse;
    int  fromFile;
    char key[SHIM_CONFIG_KEY_MAX];
    char value[SHIM_CONFIG_VAL_MAX];
} configEntry;

static volatile int config_lock = 0;
static configEntry  config_entries[SHIM_CONFIG_MAX_ENTRIES];
static word64       last_config_hash = 0;
static const char  *config_file_path = SHIM_CONFIG_DEFAULT_PATH;

static int key_is_shim_knob(const char *key)
{
    if (!key) return 0;
    return key[0] == 'M' && key[1] == 'I' && key[2] == 'B'
        && key[3] == '3' && key[4] == '_' && key[5] == 'S'
        && key[6] == 'H' && key[7] == 'I' && key[8] == 'M'
        && key[9] == '_';
}

static void copy_string_bounded(char *dst, unsigned long cap, const char *src)
{
    unsigned long i = 0;
    if (!dst || cap == 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int store_entry_locked(const char *key, const char *value, int fromFile)
{
    int i;
    int freeSlot = -1;

    if (!key_is_shim_knob(key)) return 0;
    if (strlen(key) >= SHIM_CONFIG_KEY_MAX) return 0;

    for (i = 0; i < SHIM_CONFIG_MAX_ENTRIES; i++) {
        if (config_entries[i].inUse) {
            if (strcmp(config_entries[i].key, key) == 0) {
                copy_string_bounded(config_entries[i].value, SHIM_CONFIG_VAL_MAX,
                                    value ? value : "");
                config_entries[i].fromFile = fromFile;
                return 1;
            }
        } else if (freeSlot < 0) {
            freeSlot = i;
        }
    }
    if (freeSlot < 0) return 0;

    config_entries[freeSlot].inUse = 1;
    config_entries[freeSlot].fromFile = fromFile;
    copy_string_bounded(config_entries[freeSlot].key, SHIM_CONFIG_KEY_MAX, key);
    copy_string_bounded(config_entries[freeSlot].value, SHIM_CONFIG_VAL_MAX,
                        value ? value : "");
    return 1;
}

void shim_config_load_if_changed(void)
{
    char raw[4096];
    int fd;
    long n;
    long i;
    word64 hash = 14695981039346656037ULL;

    fd = open(config_file_path, 0 /* O_RDONLY */);
    if (fd < 0) return;
    n = read(fd, raw, sizeof(raw) - 1);
    close(fd);
    if (n <= 0) return;
    raw[n] = '\0';

    for (i = 0; i < n; i++) {
        hash ^= (word64)(unsigned char)raw[i];
        hash *= 1099511628211ULL;
    }

    shim_spin_lock(&config_lock);
    if (hash == last_config_hash) {
        shim_spin_unlock(&config_lock);
        return;
    }
    last_config_hash = hash;

    /* Clear entries previously loaded from the file so removed keys disappear,
     * while preserving runtime overrides unless the new file explicitly sets them. */
    for (i = 0; i < SHIM_CONFIG_MAX_ENTRIES; i++) {
        if (config_entries[i].inUse && config_entries[i].fromFile)
            config_entries[i].inUse = 0;
    }

    i = 0;
    while (i < n) {
        long start = i;
        long end;
        long eq = -1;
        long p;

        while (i < n && raw[i] != '\n') i++;
        end = i;
        if (i < n && raw[i] == '\n') i++;
        while (end > start && (raw[end - 1] == '\r' || raw[end - 1] == ' '
                               || raw[end - 1] == '\t'))
            end--;
        while (start < end && (raw[start] == ' ' || raw[start] == '\t')) start++;
        if (start >= end || raw[start] == '#') continue;

        for (p = start; p < end; p++) {
            if (raw[p] == '=') { eq = p; break; }
        }
        if (eq <= start) continue;

        raw[eq] = '\0';
        raw[end] = '\0';
        (void)store_entry_locked(&raw[start], &raw[eq + 1], 1);
    }
    shim_spin_unlock(&config_lock);
}

#if !defined(SHIM_HOST_TEST)
__attribute__((constructor))
static void mib3shim_on_load(void)
{
    shim_config_load_if_changed();
}
#endif

int shim_config_set(const char *key, const char *value)
{
    int ok;
    shim_spin_lock(&config_lock);
    ok = store_entry_locked(key, value, 0);
    shim_spin_unlock(&config_lock);
    return ok;
}

int shim_config_get(const char *key, char *outBuf, unsigned long outCap)
{
    int i;
    const char *envValue;

    if (!key || !outBuf || outCap == 0) return 0;
    outBuf[0] = '\0';

    shim_spin_lock(&config_lock);
    for (i = 0; i < SHIM_CONFIG_MAX_ENTRIES; i++) {
        if (config_entries[i].inUse && strcmp(config_entries[i].key, key) == 0) {
            copy_string_bounded(outBuf, outCap, config_entries[i].value);
            shim_spin_unlock(&config_lock);
            return 1;
        }
    }
    shim_spin_unlock(&config_lock);

    /* Read-only fallback to initial process environment (never mutated by us). */
    envValue = getenv(key);
    if (!envValue) return 0;
    copy_string_bounded(outBuf, outCap, envValue);
    return 1;
}

int shim_config_has(const char *key)
{
    char scratch[8];
    return shim_config_get(key, scratch, sizeof(scratch));
}

int shim_config_flag(const char *key, int defaultValue)
{
    char text[32];
    if (!shim_config_get(key, text, sizeof(text)) || !text[0])
        return defaultValue;
    return (text[0] == '1' || text[0] == 'y' || text[0] == 'Y'
            || text[0] == 't' || text[0] == 'T');
}

word64 shim_config_number(const char *key, word64 defaultValue)
{
    char text[64];
    const char *p;
    word64 value = 0;
    int sawAnyDigit = 0;

    if (!shim_config_get(key, text, sizeof(text)))
        return defaultValue;
    p = text;
    while (*p >= '0' && *p <= '9') {
        value = value * 10 + (word64)(*p - '0');
        p++;
        sawAnyDigit = 1;
    }
    return sawAnyDigit ? value : defaultValue;
}

static int marker_exists_in_directory(const char *directory)
{
    char path[256];
    unsigned long length = 0;
    const char *suffix = "/PART1/mib3shim.enable";

    while (*directory && length < sizeof(path) - 32) path[length++] = *directory++;
    while (*suffix && length < sizeof(path) - 1) path[length++] = *suffix++;
    path[length] = '\0';

    return access(path, 0 /* F_OK */) == 0;
}

int activation_gate_is_open(void)
{
    char forced[16];
    int portNumber;

    if (shim_config_get("MIB3_SHIM_GATE", forced, sizeof(forced))) {
        if (forced[0] == '0') return 0;
        if (forced[0] == '1') return 1;
    }

    for (portNumber = 1; portNumber <= 8; portNumber++) {
        char candidate[32];
        unsigned long length = 0;
        const char *base = "/tmp/USB/PORT";

        while (*base && length < sizeof(candidate) - 1) candidate[length++] = *base++;
        if (portNumber >= 10) candidate[length++] = (char)('0' + portNumber / 10);
        candidate[length++] = (char)('0' + portNumber % 10);
        candidate[length] = '\0';
        if (marker_exists_in_directory(candidate)) return 1;
    }
    return 0;
}

#if defined(SHIM_HOST_TEST)
void shim_config_set_path_for_test(const char *path)
{
    shim_spin_lock(&config_lock);
    config_file_path = path ? path : SHIM_CONFIG_DEFAULT_PATH;
    last_config_hash = 0;
    shim_spin_unlock(&config_lock);
}

void shim_config_reset_for_test(void)
{
    shim_spin_lock(&config_lock);
    memset(config_entries, 0, sizeof(config_entries));
    last_config_hash = 0;
    config_file_path = SHIM_CONFIG_DEFAULT_PATH;
    shim_spin_unlock(&config_lock);
}
#endif
