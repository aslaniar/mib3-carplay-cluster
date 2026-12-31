/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_cf.c -- dlsym table, CoreFoundation Lite wrappers, detached thread
 *              helper, and PPID arming glue.
 * ==========================================================================*/
#include "shim_cf.h"
#include "shim_config.h"
#include "shim_log.h"

createThreadFunction          create_thread;
detachThreadFunction          detach_thread;
createStringFunction          create_string_from_characters;
getStringFunction             read_string_characters;
arrayCountFunction            array_count;
arrayValueFunction            array_value_at;
createArrayFunction           create_array;
arrayAppendFunction           array_append;
arrayAppendIntegerFunction    array_append_integer;
dictionarySetFunction         dictionary_set;
dictionaryGetFunction         dictionary_get;
dictionarySetIntegerFunction  dictionary_set_integer;
createDictionaryFunction      create_dictionary;
dictionaryGetIntegerFunction  dictionary_get_integer;
objectTypeFunction            object_type;
constantTypeFunction          array_type_identifier;
constantTypeFunction          dictionary_type_identifier;
releaseFunction               release_object;
void                         *array_callbacks;
void                         *dictionary_key_callbacks;
void                         *dictionary_value_callbacks;
void                         *boolean_true_variable;
void                         *boolean_false_variable;
deriveStreamKeyFunction       derive_stream_key_for_screen;
pairingDeriveKeyFunction      pairing_session_derive_key;
cipherInitFunction            chaCha_initialise;
cipherHeaderFunction          chaCha_authenticate_header;
cipherDecryptFunction         chaCha_decrypt;
cipherVerifyFunction          chaCha_verify;
aesInitialiseFunction         aes_counters_initialise;
aesUpdateFunction             aes_counters_advance;
sendCommandFunction           send_command_to_phone;
mprotectFunction              mprotect_memory;
void                         *the_real_add_screen_display;
void                         *the_real_session_setup;
void                         *the_real_session_set_delegate;
void                         *the_real_copy_server_info;
void                         *the_real_session_set_night_mode;

cachedKeyStrings              keys;

static int symbols_have_been_resolved = 0;
static int key_strings_are_cached = 0;

void *lookup_symbol(const char *symbolName)
{
#if defined(SHIM_HOST_TEST)
    (void)symbolName;
    return 0;
#else
    void *address = dlsym(LOOKUP_NEXT_OBJECT, symbolName);
    if (!address) address = dlsym(LOOKUP_ANY_OBJECT, symbolName);
    return address;
#endif
}

/* ---- mapped-ELF dynsym substring lookup ---------------------------------
 * Used only when the exact dlsym() name misses (a rebuilt/recompiled
 * framework).  The unit build is -nostdlib and has no lseek/pread on the
 * libc allowlist, so a 64-bit little-endian AArch64 ELF is read through
 * open/read/close with a small sequential skip. */
static unsigned int cf_rd16(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static unsigned int cf_rd32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8)
         | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned long cf_rd64(const unsigned char *p)
{
    return (unsigned long)cf_rd32(p)
         | ((unsigned long)cf_rd32(p + 4) << 32);
}

static int cf_read_at(const char *path, unsigned long offset,
                      void *buffer, unsigned long length)
{
    unsigned char scratch[512];
    unsigned char *out = (unsigned char *)buffer;
    unsigned long done = 0;
    int fd = open(path, 0 /* O_RDONLY */);
    if (fd < 0) return 0;
    while (offset > 0) {
        unsigned long chunk = offset > sizeof(scratch) ? sizeof(scratch) : offset;
        long got = read(fd, scratch, chunk);
        if (got <= 0) { close(fd); return 0; }
        offset -= (unsigned long)got;
    }
    while (done < length) {
        long got = read(fd, out + done, length - done);
        if (got <= 0) { close(fd); return 0; }
        done += (unsigned long)got;
    }
    close(fd);
    return 1;
}

static int cf_string_contains(const char *text, const char *needle)
{
    unsigned long i, j;
    if (!needle || !needle[0]) return 1;
    if (!text) return 0;
    for (i = 0; text[i]; i++) {
        for (j = 0; needle[j] && text[i + j] == needle[j]; j++) {}
        if (!needle[j]) return 1;
    }
    return 0;
}

static int cf_buffer_contains(const char *text, unsigned long textLength,
                              const char *needle)
{
    unsigned long needleLength = 0;
    unsigned long i, j;
    if (!needle || !needle[0]) return 1;
    while (needle[needleLength]) needleLength++;
    if (textLength < needleLength) return 0;
    for (i = 0; i + needleLength <= textLength; i++) {
        for (j = 0; j < needleLength && text[i + j] == needle[j]; j++) {}
        if (j == needleLength) return 1;
    }
    return 0;
}

static unsigned long cf_bounded_strlen(const char *text, unsigned long max)
{
    unsigned long length = 0;
    while (length < max && text[length]) length++;
    return length;
}

static int cf_elf_find_symbol(const char *path,
                              const char *substringA, const char *substringB,
                              unsigned long *valueOut,
                              char *nameOut, unsigned long nameCap)
{
    unsigned char header[64];
    unsigned char *sections = 0;
    unsigned char *symbols = 0;
    char *strings = 0;
    unsigned long sectionOffset, sectionBytes;
    unsigned int sectionEntrySize, sectionCount;
    unsigned int index, dynIndex = 0, linkIndex;
    int foundDyn = 0, found = 0;

    if (!cf_read_at(path, 0, header, sizeof(header))) return 0;
    if (header[0] != 0x7f || header[1] != 'E' || header[2] != 'L'
        || header[3] != 'F') return 0;
    if (header[4] != 2 || header[5] != 1) return 0;          /* ELF64 LSB */
    if (cf_rd16(header + 0x12) != 183) return 0;             /* AArch64 */
    sectionOffset = cf_rd64(header + 0x28);
    sectionEntrySize = cf_rd16(header + 0x3a);
    sectionCount = cf_rd16(header + 0x3c);
    if (sectionEntrySize < 64 || sectionCount == 0 || sectionCount > 4096)
        return 0;
    sectionBytes = (unsigned long)sectionCount * sectionEntrySize;
    if (sectionBytes > (8UL << 20)) return 0;
    sections = (unsigned char *)malloc(sectionBytes);
    if (!sections) return 0;
    if (!cf_read_at(path, sectionOffset, sections, sectionBytes))
        goto done;

    for (index = 0; index < sectionCount; index++) {
        unsigned char *section = sections + (unsigned long)index * sectionEntrySize;
        if (cf_rd32(section + 4) == 11 /* SHT_DYNSYM */) {
            dynIndex = index;
            foundDyn = 1;
            break;
        }
    }
    if (!foundDyn) goto done;
    {
        unsigned char *dyn = sections + (unsigned long)dynIndex * sectionEntrySize;
        unsigned long symbolOffset = cf_rd64(dyn + 24);
        unsigned long symbolSize = cf_rd64(dyn + 32);
        unsigned long symbolEntrySize = cf_rd64(dyn + 56);
        unsigned long stringOffset, stringSize, symbolCursor;
        unsigned char *str;
        linkIndex = cf_rd32(dyn + 40);
        if (linkIndex >= sectionCount || symbolSize == 0
            || symbolSize > (8UL << 20)) goto done;
        if (symbolEntrySize < 24) symbolEntrySize = 24;
        str = sections + (unsigned long)linkIndex * sectionEntrySize;
        if (cf_rd32(str + 4) != 3 /* SHT_STRTAB */) goto done;
        stringOffset = cf_rd64(str + 24);
        stringSize = cf_rd64(str + 32);
        if (stringSize == 0 || stringSize > (8UL << 20)) goto done;

        symbols = (unsigned char *)malloc(symbolSize);
        strings = (char *)malloc(stringSize);
        if (!symbols || !strings) goto done;
        if (!cf_read_at(path, symbolOffset, symbols, symbolSize)) goto done;
        if (!cf_read_at(path, stringOffset, strings, stringSize)) goto done;

        for (symbolCursor = 0; symbolCursor + 24 <= symbolSize;
             symbolCursor += symbolEntrySize) {
            unsigned char *entry = symbols + symbolCursor;
            unsigned int nameOffset = cf_rd32(entry);
            unsigned int sectionIndex = cf_rd16(entry + 6);
            unsigned long value = cf_rd64(entry + 8);
            const char *name;
            unsigned long maxLength, nameLength;
            if (nameOffset >= stringSize || value == 0 || sectionIndex == 0)
                continue;
            name = strings + nameOffset;
            maxLength = stringSize - nameOffset;
            nameLength = cf_bounded_strlen(name, maxLength);
            if (nameLength == maxLength) continue;
            if (!cf_buffer_contains(name, nameLength, substringA)
                || !cf_buffer_contains(name, nameLength, substringB))
                continue;
            if (nameOut && nameCap > 0) {
                unsigned long copyLength = nameLength < nameCap - 1
                                         ? nameLength : nameCap - 1;
                unsigned long k;
                for (k = 0; k < copyLength; k++) nameOut[k] = name[k];
                nameOut[copyLength] = '\0';
            }
            *valueOut = value;
            found = 1;
            break;
        }
    }

done:
    if (symbols) free(symbols);
    if (strings) free(strings);
    if (sections) free(sections);
    return found;
}

static const char *cf_next_maps_token(char **cursor)
{
    char *p = *cursor;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) { *cursor = p; return 0; }
    {
        char *token = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (*p) { *p = '\0'; p++; }
        *cursor = p;
        return token;
    }
}

static unsigned long cf_hex_value(const char *text)
{
    unsigned long value = 0;
    unsigned int index = 0;
    while (text && text[index]) {
        char c = text[index];
        int nibble;
        if (c >= '0' && c <= '9') nibble = c - '0';
        else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') nibble = c - 'A' + 10;
        else break;
        value = (value << 4) | (unsigned long)nibble;
        index++;
    }
    return value;
}

void *shim_lookup_symbol_substrings(const char *preferredPathPart,
                                    const char *substringA,
                                    const char *substringB,
                                    char *matchedNameOut,
                                    unsigned long matchedNameCap)
{
    int pass;

    if (matchedNameOut && matchedNameCap > 0) matchedNameOut[0] = '\0';
    if (!substringA) substringA = "";
    if (!substringB) substringB = "";
    for (pass = 0; pass < 2; pass++) {
        char line[512];
        unsigned long lineLength = 0;
        int descriptor = open("/proc/self/maps", 0 /* O_RDONLY */);
        if (descriptor < 0) return 0;
        for (;;) {
            char chunk[1024];
            long received = read(descriptor, chunk, sizeof(chunk));
            long index;
            if (received <= 0) break;
            for (index = 0; index < received; index++) {
                if (chunk[index] != '\n') {
                    if (lineLength < sizeof(line) - 1)
                        line[lineLength++] = chunk[index];
                    continue;
                }
                line[lineLength] = '\0';
                lineLength = 0;
                {
                    char *cursor = line;
                    const char *range = cf_next_maps_token(&cursor);
                    const char *perms = cf_next_maps_token(&cursor);
                    const char *offsetText = cf_next_maps_token(&cursor);
                    const char *device = cf_next_maps_token(&cursor);
                    const char *inode = cf_next_maps_token(&cursor);
                    const char *mappedPath;
                    unsigned long base;
                    int isPreferred;
                    while (*cursor == ' ' || *cursor == '\t') cursor++;
                    mappedPath = *cursor ? cursor : 0;
                    (void)device; (void)inode;
                    if (!range || !perms || !offsetText || !mappedPath) continue;
                    if (cf_hex_value(offsetText) != 0) continue;
                    if (mappedPath[0] != '/') continue;
                    if (!cf_string_contains(range, "-")) continue;
                    base = cf_hex_value(range);
                    if (!base) continue;
                    isPreferred = preferredPathPart
                                && cf_string_contains(mappedPath, preferredPathPart);
                    if (pass == 0 && !isPreferred) continue;
                    if (pass == 1 && isPreferred) continue;
                    {
                        unsigned long value = 0;
                        char name[192];
                        name[0] = '\0';
                        if (cf_elf_find_symbol(mappedPath, substringA, substringB,
                                               &value, name, sizeof(name))) {
                            close(descriptor);
                            if (matchedNameOut && matchedNameCap > 0) {
                                unsigned long k = 0;
                                while (name[k] && k < matchedNameCap - 1) {
                                    matchedNameOut[k] = name[k];
                                    k++;
                                }
                                matchedNameOut[k] = '\0';
                            }
                            return (void *)(base + value);
                        }
                    }
                }
            }
        }
        close(descriptor);
    }
    return 0;
}

void resolve_all_symbols(void)
{
    shim_config_load_if_changed();
    if (symbols_have_been_resolved) return;
    symbols_have_been_resolved = 1;

    create_string_from_characters = (createStringFunction)lookup_symbol("CFStringCreateWithCString");
    read_string_characters        = (getStringFunction)lookup_symbol("CFStringGetCString");
    array_count                   = (arrayCountFunction)lookup_symbol("CFArrayGetCount");
    array_value_at                = (arrayValueFunction)lookup_symbol("CFArrayGetValueAtIndex");
    create_array                  = (createArrayFunction)lookup_symbol("CFArrayCreateMutable");
    array_append                  = (arrayAppendFunction)lookup_symbol("CFArrayAppendValue");
    array_append_integer          = (arrayAppendIntegerFunction)lookup_symbol("CFArrayAppendInt64");
    dictionary_set                = (dictionarySetFunction)lookup_symbol("CFDictionarySetValue");
    dictionary_get                = (dictionaryGetFunction)lookup_symbol("CFDictionaryGetValue");
    dictionary_set_integer        = (dictionarySetIntegerFunction)lookup_symbol("CFDictionarySetInt64");
    create_dictionary             = (createDictionaryFunction)lookup_symbol("CFDictionaryCreateMutable");
    dictionary_get_integer        = (dictionaryGetIntegerFunction)lookup_symbol("CFDictionaryGetInt64");
    object_type                   = (objectTypeFunction)lookup_symbol("CFGetTypeID");
    array_type_identifier         = (constantTypeFunction)lookup_symbol("CFArrayGetTypeID");
    dictionary_type_identifier    = (constantTypeFunction)lookup_symbol("CFDictionaryGetTypeID");
    release_object                = (releaseFunction)lookup_symbol("CFRelease");

    array_callbacks            = lookup_symbol("kCFLArrayCallBacksCFLTypes");
    dictionary_key_callbacks   = lookup_symbol("kCFLDictionaryKeyCallBacksCFLTypes");
    dictionary_value_callbacks = lookup_symbol("kCFLDictionaryValueCallBacksCFLTypes");
    boolean_true_variable      = lookup_symbol("kCFLBooleanTrue");
    boolean_false_variable     = lookup_symbol("kCFLBooleanFalse");

    create_thread = (createThreadFunction)lookup_symbol("pthread_create");
    detach_thread = (detachThreadFunction)lookup_symbol("pthread_detach");

    derive_stream_key_for_screen = (deriveStreamKeyFunction)
        lookup_symbol("AirPlay_DeriveAESKeySHA512ForScreen");
    pairing_session_derive_key   = (pairingDeriveKeyFunction)
        lookup_symbol("PairingSessionDeriveKey");
    chaCha_initialise            = (cipherInitFunction)lookup_symbol("chacha20_poly1305_init_64x64");
    chaCha_authenticate_header   = (cipherHeaderFunction)lookup_symbol("chacha20_poly1305_add_aad");
    chaCha_decrypt               = (cipherDecryptFunction)lookup_symbol("chacha20_poly1305_decrypt");
    chaCha_verify                = (cipherVerifyFunction)lookup_symbol("chacha20_poly1305_verify");
    aes_counters_initialise      = (aesInitialiseFunction)lookup_symbol("AES_CTR_Init");
    aes_counters_advance         = (aesUpdateFunction)lookup_symbol("AES_CTR_Update");
    send_command_to_phone        = (sendCommandFunction)lookup_symbol("AirPlayReceiverSessionSendCommand");
    mprotect_memory              = (mprotectFunction)lookup_symbol("mprotect");

    the_real_add_screen_display   = lookup_symbol("AirPlayInfoArrayAddScreenDisplay");
    the_real_session_setup        = lookup_symbol("AirPlayReceiverSessionSetup");
    the_real_session_set_delegate = lookup_symbol("AirPlayReceiverSessionSetDelegate");
    the_real_copy_server_info     = lookup_symbol("AirPlayCopyServerInfo");
    the_real_session_set_night_mode = lookup_symbol("AirPlayReceiverSessionSetNightMode");
}

int shim_spawn_detached(void *(*entry)(void *), void *argument)
{
    void *thread = 0;

    if (!create_thread) return -1;
    if (create_thread(&thread, 0, entry, argument) != 0) return -1;
    if (detach_thread) (void)detach_thread(thread);
    return 0;
}

static unsigned long parse_hex_address(const char *line)
{
    unsigned long value = 0;
    int index = 0;

    while (line[index]) {
        char c = line[index];
        int nibble;
        if (c >= '0' && c <= '9')      nibble = c - '0';
        else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') nibble = c - 'A' + 10;
        else break;
        value = (value << 4) | (unsigned long)nibble;
        index++;
    }
    return value;
}

unsigned long shim_mapping_end_for_address(const void *addr)
{
    unsigned long target = (unsigned long)addr;
    char line[320];
    unsigned long lineLength = 0;
    int fd;
    unsigned long result = 0;

    if (!target) return 0;
    fd = open("/proc/self/maps", 0 /* O_RDONLY */);
    if (fd < 0) return 0;

    for (;;) {
        char chunk[1024];
        long got = read(fd, chunk, sizeof(chunk));
        long i;
        if (got <= 0) break;
        for (i = 0; i < got; i++) {
            if (chunk[i] != '\n') {
                if (lineLength < sizeof(line) - 1) line[lineLength++] = chunk[i];
                continue;
            }
            line[lineLength] = '\0';
            lineLength = 0;
            {
                unsigned long start = parse_hex_address(line);
                unsigned long end = 0;
                const char *dash = line;
                while (*dash && *dash != '-') dash++;
                if (*dash == '-') end = parse_hex_address(dash + 1);
                if (target >= start && target < end) {
                    result = end;
                    break;
                }
            }
        }
        if (result) break;
    }
    close(fd);
    return result;
}

/* ---- PPID bridge (calls into mib3ppid.c with zero setenv) ---------------- */
static void ppid_log_bridge(const char *message)
{
    log_message("ppid", message);
}

static int ppid_mprotect_bridge(void *address, unsigned long length, int protection)
{
    if (!mprotect_memory) return -1;
    return mprotect_memory(address, length, protection);
}

void shim_ensure_ppid(void)
{
    mib3_ppid_ensure(ppid_log_bridge, ppid_mprotect_bridge,
                     shim_config_get, shim_config_set);
}

/* ---- CoreFoundation Lite wrappers ---------------------------------------- */
coreFoundationString make_string(const char *text)
{
    return create_string_from_characters
         ? create_string_from_characters(0, text, STRING_ENCODING_UTF8) : 0;
}

static void cache_key_strings(void)
{
    if (key_strings_are_cached) return;
    keys.identifier                   = make_string("uid");
    keys.uniqueIdentifier             = make_string("uuid");
    keys.name                         = make_string("name");
    keys.type                         = make_string("type");
    keys.properties                   = make_string("properties");
    keys.initialVideoStreams          = make_string("initialVideoStreams");
    keys.adjacentViewAreas            = make_string("adjacentViewAreas");
    keys.cornerMasks                  = make_string("cornerMasks");
    keys.nightMode                    = make_string("nightMode");
    keys.limitedUserInterface         = make_string("limitedUI");
    keys.limitedUserInterfaceElements = make_string("limitedUIElements");
    keys.displayPanels                = make_string("displayPanels");
    keys.extendedFeatures             = make_string("extendedFeatures");
    keys.displays                     = make_string("displays");
    keys.viewAreas                    = make_string("viewAreas");
    keys.initialViewArea              = make_string("initialViewArea");
    keys.initialAddress               = make_string("initialURL");
    keys.safeArea                     = make_string("safeArea");
    keys.originXInPixels              = make_string("originXPixels");
    keys.originYInPixels              = make_string("originYPixels");
    keys.widthInPixels                = make_string("widthPixels");
    keys.heightInPixels               = make_string("heightPixels");
    keys.widthInMillimetres           = make_string("widthPhysical");
    keys.heightInMillimetres          = make_string("heightPhysical");
    keys.maximumFramesPerSecond       = make_string("maxFPS");
    keys.streams                      = make_string("streams");
    keys.dataPort                     = make_string("dataPort");
    keys.streamConnectionIdentifier   = make_string("streamConnectionID");
    keys.instrumentClusterName        = make_string("Instrument Cluster");
    keys.altScreenFeature             = make_string("altScreen");
    keys.viewAreasFeature             = make_string("viewAreas");
    keys.showsInstruments             = make_string("showsInstruments");

    key_strings_are_cached = keys.identifier && keys.uniqueIdentifier && keys.streams
                          && keys.displayPanels && keys.viewAreas;
}

int object_is_dictionary(coreFoundationObject value)
{
    return value && object_type && dictionary_type_identifier
        && object_type(value) == dictionary_type_identifier();
}

int object_is_array(coreFoundationObject value)
{
    return value && object_type && array_type_identifier
        && object_type(value) == array_type_identifier();
}

static const struct {
    const char *text;
    coreFoundationString *storage;
} knownKeys[] = {
    { "uid",                 &keys.identifier },
    { "uuid",                &keys.uniqueIdentifier },
    { "name",                &keys.name },
    { "type",                &keys.type },
    { "properties",          &keys.properties },
    { "initialVideoStreams", &keys.initialVideoStreams },
    { "adjacentViewAreas",   &keys.adjacentViewAreas },
    { "cornerMasks",         &keys.cornerMasks },
    { "nightMode",           &keys.nightMode },
    { "limitedUI",           &keys.limitedUserInterface },
    { "limitedUIElements",   &keys.limitedUserInterfaceElements },
    { "displayPanels",       &keys.displayPanels },
    { "extendedFeatures",    &keys.extendedFeatures },
    { "displays",            &keys.displays },
    { "viewAreas",           &keys.viewAreas },
    { "initialViewArea",     &keys.initialViewArea },
    { "initialURL",          &keys.initialAddress },
    { "safeArea",            &keys.safeArea },
    { "originXPixels",       &keys.originXInPixels },
    { "originYPixels",       &keys.originYInPixels },
    { "widthPixels",         &keys.widthInPixels },
    { "heightPixels",        &keys.heightInPixels },
    { "widthPhysical",       &keys.widthInMillimetres },
    { "heightPhysical",      &keys.heightInMillimetres },
    { "maxFPS",              &keys.maximumFramesPerSecond },
    { "streams",             &keys.streams },
    { "dataPort",            &keys.dataPort },
    { "streamConnectionID",  &keys.streamConnectionIdentifier },
};

static coreFoundationString cached_key_for(const char *text)
{
    int index;
    int count = (int)(sizeof(knownKeys) / sizeof(knownKeys[0]));

    if (!text || !key_strings_are_cached) return 0;
    for (index = 0; index < count; index++) {
        if (knownKeys[index].text[0] != text[0]) continue;
        if (!strcmp(text, knownKeys[index].text)) return *knownKeys[index].storage;
    }
    return 0;
}

static coreFoundationString acquire_key(const char *text, int *mustRelease)
{
    coreFoundationString key = cached_key_for(text);

    if (key) { *mustRelease = 0; return key; }
    *mustRelease = 1;
    return make_string(text);
}

static void release_borrowed_key(coreFoundationString key, int mustRelease)
{
    if (mustRelease && key && release_object) release_object(key);
}

int runtime_is_ready(void)
{
    resolve_all_symbols();
    cache_key_strings();
    return create_string_from_characters && create_array && array_append
        && create_dictionary && dictionary_set && dictionary_set_integer
        && dictionary_get && dictionary_get_integer && release_object
        && array_callbacks && dictionary_key_callbacks && dictionary_value_callbacks
        && key_strings_are_cached;
}

void dictionary_put_integer(mutableCoreFoundationDictionary dictionary,
                            const char *keyText, signedWord value)
{
    int mustRelease = 0;
    coreFoundationString key = acquire_key(keyText, &mustRelease);

    if (dictionary && key) dictionary_set_integer(dictionary, key, value);
    release_borrowed_key(key, mustRelease);
}

void dictionary_put_text(mutableCoreFoundationDictionary dictionary,
                         const char *keyText, const char *valueText)
{
    int mustRelease = 0;
    coreFoundationString key = acquire_key(keyText, &mustRelease);
    coreFoundationString value = make_string(valueText);

    if (dictionary && key && value) dictionary_set(dictionary, key, value);
    if (value && release_object) release_object(value);
    release_borrowed_key(key, mustRelease);
}

void dictionary_put_object(mutableCoreFoundationDictionary dictionary,
                           const char *keyText, const void *value)
{
    int mustRelease = 0;
    coreFoundationString key = acquire_key(keyText, &mustRelease);

    if (dictionary && key && value) dictionary_set(dictionary, key, value);
    release_borrowed_key(key, mustRelease);
}

void *dictionary_read_by_name(coreFoundationDictionary dictionary, const char *keyText)
{
    int mustRelease = 0;
    coreFoundationString key = acquire_key(keyText, &mustRelease);
    void *value = (dictionary && key) ? (void *)dictionary_get(dictionary, key) : 0;

    release_borrowed_key(key, mustRelease);
    return value;
}

signedWord dictionary_read_integer(coreFoundationDictionary dictionary,
                                   const char *keyText, signedWord defaultValue)
{
    int mustRelease = 0;
    coreFoundationString key = acquire_key(keyText, &mustRelease);
    signedWord value = defaultValue;

    /* CFDictionaryGetInt64's third argument is an error-output pointer, not a
     * default value. Check presence first and pass NULL so a miss never writes
     * through a bogus pointer. */
    if (dictionary && key && dictionary_get && dictionary_get(dictionary, key))
        value = dictionary_get_integer(dictionary, key, 0);

    release_borrowed_key(key, mustRelease);
    return value;
}

mutableCoreFoundationArray make_empty_array(void)
{
    return create_array(0, 0, array_callbacks);
}
