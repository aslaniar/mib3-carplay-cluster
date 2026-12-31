/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_cf.h -- dlsym table, detached thread launcher, CoreFoundation Lite
 *              wrappers, cached key strings, and PPID arming glue.
 * ==========================================================================*/
#ifndef MIB3_SHIM_CF_H
#define MIB3_SHIM_CF_H

#include "shim_platform.h"

#define STRING_ENCODING_UTF8 0x08000100u

typedef const void *coreFoundationString;
typedef const void *coreFoundationArray;
typedef void       *mutableCoreFoundationArray;
typedef const void *coreFoundationDictionary;
typedef void       *mutableCoreFoundationDictionary;
typedef const void *coreFoundationObject;

typedef int  (*createThreadFunction)(void **, const void *, void *(*)(void *), void *);
typedef int  (*detachThreadFunction)(void *);

typedef coreFoundationString (*createStringFunction)(const void *, const char *, word32);
typedef unsigned char (*getStringFunction)(coreFoundationString, char *, long, word32);
typedef long          (*arrayCountFunction)(coreFoundationArray);
typedef coreFoundationObject (*arrayValueFunction)(coreFoundationArray, long);
typedef mutableCoreFoundationArray (*createArrayFunction)(const void *, long, const void *);
typedef void          (*arrayAppendFunction)(mutableCoreFoundationArray, const void *);
typedef void          (*arrayAppendIntegerFunction)(mutableCoreFoundationArray, signedWord);
typedef void          (*dictionarySetFunction)(mutableCoreFoundationDictionary,
                                               const void *, const void *);
typedef coreFoundationObject (*dictionaryGetFunction)(coreFoundationDictionary, const void *);
typedef void          (*dictionarySetIntegerFunction)(mutableCoreFoundationDictionary,
                                                      const void *, signedWord);
typedef mutableCoreFoundationDictionary (*createDictionaryFunction)(const void *, long,
                                                                    const void *, const void *);
typedef signedWord    (*dictionaryGetIntegerFunction)(coreFoundationDictionary,
                                                      const void *, signedWord);
typedef word64        (*objectTypeFunction)(coreFoundationObject);
typedef word64        (*constantTypeFunction)(void);
typedef void          (*releaseFunction)(coreFoundationObject);

typedef int  (*deriveStreamKeyFunction)(void *, int, signedWord, void *, void *);
typedef int  (*pairingDeriveKeyFunction)(void *, const void *, unsigned long,
                                         const void *, unsigned long,
                                         unsigned long, void *);
typedef void (*cipherInitFunction)(void *, const void *, const void *);
typedef void (*cipherHeaderFunction)(void *, const void *, unsigned long);
typedef long (*cipherDecryptFunction)(void *, const void *, long, void *);
typedef long (*cipherVerifyFunction)(void *, const void *, const void *, int *);
typedef int  (*aesInitialiseFunction)(void *, const void *, const void *);
typedef int  (*aesUpdateFunction)(void *, const void *, long, void *);
typedef int  (*sendCommandFunction)(void *, void *, void *, void *);
typedef int  (*mprotectFunction)(void *, unsigned long, int);

typedef struct {
    coreFoundationString identifier;
    coreFoundationString uniqueIdentifier;
    coreFoundationString name;
    coreFoundationString type;
    coreFoundationString properties;
    coreFoundationString initialVideoStreams;
    coreFoundationString adjacentViewAreas;
    coreFoundationString cornerMasks;
    coreFoundationString nightMode;
    coreFoundationString limitedUserInterface;
    coreFoundationString limitedUserInterfaceElements;
    coreFoundationString displayPanels;
    coreFoundationString extendedFeatures;
    coreFoundationString displays;
    coreFoundationString viewAreas;
    coreFoundationString initialViewArea;
    coreFoundationString initialAddress;
    coreFoundationString safeArea;
    coreFoundationString originXInPixels;
    coreFoundationString originYInPixels;
    coreFoundationString widthInPixels;
    coreFoundationString heightInPixels;
    coreFoundationString widthInMillimetres;
    coreFoundationString heightInMillimetres;
    coreFoundationString maximumFramesPerSecond;
    coreFoundationString streams;
    coreFoundationString dataPort;
    coreFoundationString streamConnectionIdentifier;
    coreFoundationString instrumentClusterName;
    coreFoundationString altScreenFeature;
    coreFoundationString viewAreasFeature;
    coreFoundationString showsInstruments;
} cachedKeyStrings;

/* ---- extern borrowed symbol table (defined once in shim_cf.c) ------------ */
extern createThreadFunction          create_thread;
extern detachThreadFunction          detach_thread;
extern createStringFunction          create_string_from_characters;
extern getStringFunction             read_string_characters;
extern arrayCountFunction            array_count;
extern arrayValueFunction            array_value_at;
extern createArrayFunction           create_array;
extern arrayAppendFunction           array_append;
extern arrayAppendIntegerFunction    array_append_integer;
extern dictionarySetFunction         dictionary_set;
extern dictionaryGetFunction         dictionary_get;
extern dictionarySetIntegerFunction  dictionary_set_integer;
extern createDictionaryFunction      create_dictionary;
extern dictionaryGetIntegerFunction  dictionary_get_integer;
extern objectTypeFunction            object_type;
extern constantTypeFunction          array_type_identifier;
extern constantTypeFunction          dictionary_type_identifier;
extern releaseFunction               release_object;
extern void                         *array_callbacks;
extern void                         *dictionary_key_callbacks;
extern void                         *dictionary_value_callbacks;
extern void                         *boolean_true_variable;
extern void                         *boolean_false_variable;
extern deriveStreamKeyFunction       derive_stream_key_for_screen;
extern pairingDeriveKeyFunction      pairing_session_derive_key;
extern cipherInitFunction            chaCha_initialise;
extern cipherHeaderFunction          chaCha_authenticate_header;
extern cipherDecryptFunction         chaCha_decrypt;
extern cipherVerifyFunction          chaCha_verify;
extern aesInitialiseFunction         aes_counters_initialise;
extern aesUpdateFunction             aes_counters_advance;
extern sendCommandFunction           send_command_to_phone;
extern mprotectFunction              mprotect_memory;
extern void                         *the_real_add_screen_display;
extern void                         *the_real_session_setup;
extern void                         *the_real_session_set_delegate;
extern void                         *the_real_copy_server_info;
extern void                         *the_real_session_set_night_mode;

extern cachedKeyStrings              keys;

/* ---- symbol resolution & helpers ----------------------------------------- */
void *lookup_symbol(const char *symbolName);
/* Fallback for a build whose C++ export names moved: parse /proc/self/maps,
 * map each file-backed ELF64 (preferring one whose path contains
 * preferredPathPart), walk its .dynsym/.dynstr and return load_base + st_value
 * for the first symbol containing both substrings.  Fills matchedNameOut with
 * the raw symbol name; returns 0 when nothing matches. */
void *shim_lookup_symbol_substrings(const char *preferredPathPart,
                                    const char *substringA,
                                    const char *substringB,
                                    char *matchedNameOut,
                                    unsigned long matchedNameCap);
void  resolve_all_symbols(void);
int   runtime_is_ready(void);
void  shim_ensure_ppid(void);

/* Spawns a detached pthread (calls pthread_create + pthread_detach so stacks
 * are never leaked on reconnect). Returns 0 on success, -1 on failure. */
int   shim_spawn_detached(void *(*entry)(void *), void *argument);

/* Safe upper bound of the mapped region containing `addr` (from /proc/self/maps).
 * Returns 0 if not found. */
unsigned long shim_mapping_end_for_address(const void *addr);

/* ---- CoreFoundation Lite wrappers ---------------------------------------- */
coreFoundationString make_string(const char *text);
int   object_is_dictionary(coreFoundationObject value);
int   object_is_array(coreFoundationObject value);
void  dictionary_put_integer(mutableCoreFoundationDictionary dictionary,
                             const char *keyText, signedWord value);
void  dictionary_put_text(mutableCoreFoundationDictionary dictionary,
                          const char *keyText, const char *valueText);
void  dictionary_put_object(mutableCoreFoundationDictionary dictionary,
                            const char *keyText, const void *value);
void *dictionary_read_by_name(coreFoundationDictionary dictionary, const char *keyText);
signedWord dictionary_read_integer(coreFoundationDictionary dictionary,
                                   const char *keyText, signedWord defaultValue);
mutableCoreFoundationArray make_empty_array(void);

#endif /* MIB3_SHIM_CF_H */
