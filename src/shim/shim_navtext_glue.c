/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_navtext_glue.c -- thin glue between carplay's three patched libc GOT
 *                        slots (mib3_nt_connect/send/close) and the frozen
 *                        navigation-text gate in mib3navtext.c.
 * ==========================================================================*/
#include "shim_config.h"
#include "shim_log.h"
#include "shim_platform.h"

typedef void *(*versionedLookupFunction)(void *, const char *, const char *);

static void navigation_text_log(const char *message)
{
    log_message("navigation-text", message);
}

/* The gate's ring of knob sources (MIB3_SHIM_NAVTEXT, _DROP, _PATH).  The boot
 * scripts write all of them to /dev/shm/mib3shim.cfg since the 2026-12-28
 * rewrite dropped target_env.py, so reload the file on every read: a live mode
 * change (carplay_mode_watch.sh rewriting the cfg) lands on the next record.
 * shim_config_get() itself still falls back to the read-only environment. */
static int navigation_text_knob(const char *key, char *outBuf, unsigned long outCap)
{
    shim_config_load_if_changed();
    return shim_config_get(key, outBuf, outCap);
}

static void *resolve_real_libc_symbol(const char *symbolName, void *linkedSymbol)
{
    static versionedLookupFunction versionedLookup;
    static int alreadyTried = 0;
    void *resolved = 0;

    if (!alreadyTried) {
        alreadyTried = 1;
        versionedLookup = (versionedLookupFunction)dlsym(LOOKUP_ANY_OBJECT, "dlvsym");
    }
    /* carplay's own relocations are GLIBC_2.17 */
    if (versionedLookup) resolved = versionedLookup(LOOKUP_ANY_OBJECT, symbolName, "GLIBC_2.17");
    if (!resolved) resolved = dlsym(LOOKUP_ANY_OBJECT, symbolName);
    if (!resolved) resolved = linkedSymbol;
    return resolved;
}

static void arm_navigation_text_gate(void)
{
    static volatile int isArmed = 0;
    void *realConnect;
    void *realSend;
    void *realClose;

    if (__atomic_load_n(&isArmed, __ATOMIC_ACQUIRE)) return;

    realConnect = resolve_real_libc_symbol("connect", (void *)connect);
    realSend    = resolve_real_libc_symbol("send", (void *)send);
    realClose   = resolve_real_libc_symbol("close", (void *)close);

    if (!realConnect) realConnect = (void *)connect;
    if (!realSend)    realSend    = (void *)send;
    if (!realClose)   realClose   = (void *)close;

    mib3_navtext_set_knob_lookup(navigation_text_knob);
    mib3_navtext_install(navigation_text_log,
                         (int (*)(int, const void *, unsigned int))realConnect,
                         (long (*)(int, const void *, unsigned long, int))realSend,
                         (int (*)(int))realClose);
    __atomic_store_n(&isArmed, 1, __ATOMIC_RELEASE);
}

int mib3_nt_connect(int descriptor, const void *address, unsigned int addressLength)
{
    arm_navigation_text_gate();
    return mib3_navtext_connect(descriptor, address, addressLength);
}

long mib3_nt_send(int descriptor, const void *buffer, unsigned long length, int flags)
{
    arm_navigation_text_gate();
    return mib3_navtext_send(descriptor, buffer, length, flags);
}

int mib3_nt_close(int descriptor)
{
    arm_navigation_text_gate();
    return mib3_navtext_close(descriptor);
}
