/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * mib3_shared.h -- the contracts more than one binary has to agree on.
 *
 * Four of them, and before this file each existed as a copy on either side:
 *
 *   1. the access-unit frame protocol   shim -> sender
 *   2. the control channel              wheel / mib3ctl -> shim
 *   3. the nav-text gate's API           shim -> mib3navtext.c
 *   4. the PPID profile patch's API     shim -> mib3ppid.c (+ its target value)
 *
 * Every consumer is built -nostdlib with no C library headers, so nothing here
 * may include anything, use a libc type, or declare a variable.
 * ==========================================================================*/
#ifndef MIB3_SHARED_H
#define MIB3_SHARED_H

/* ---- 1. the access-unit frame protocol (shim -> sender) -----------------
 * A 16-byte header, then the payload:
 *
 *   offset 0   u32  magic
 *   offset 4   u32  payload byte length
 *   offset 8   u64  monotone sequence number (diagnostic; a gap is a drop)
 *   offset 16       payload: one Annex-B H.264 access unit
 *
 * Both ends are aarch64 little-endian; the fields are written natively.
 * ---------------------------------------------------------------------- */

#define MIB3_HELP_MAGIC         0x4d334331u      /* "M3C1", native little-endian */
#define MIB3_HELP_HDRLEN        16u
#define MIB3_HELP_MAXLEN        (8u << 20)       /* mirrors the receiver's AU bound */
#define MIB3_HELP_SOCK_DEFAULT  "/dev/shm/mib3cluster.sock"

/* ---- 2. the control channel (wheel / mib3ctl -> shim) -------------------
 * One line per request, newline terminated, parsed by the shim's control
 * socket thread. The grammar, so that a producer and the parser cannot drift:
 *
 *   <signed integer>   zoom step: positive zooms in, negative zooms out
 *                      ("1", "+1", "-1", "in", "out" are all accepted)
 *   next | prev        step the view-area index, wrapping
 *   v<N> | view <N>    select view-area index N
 *   a <map|ui> <mode> <setting>   appearance update
 *   u <url> | url <url>           set MIB3_SHIM_URL live and re-send showUI
 *   showui [<url>]                re-send showUI for the current (or given) url
 *
 * Anything unrecognised is logged and ignored.
 * ---------------------------------------------------------------------- */

#define MIB3_CONTROL_SOCK_DEFAULT "/dev/shm/mib3zoom.sock"

/* ---- 3. the nav-text gate (implemented in mib3navtext.c) ----------------
 * The gate drops the navigation records carplay posts to its own service on
 * /tmp/Simple_Socket, so the cluster stops drawing address and arrival lines
 * around our map. The shim supplies the three real libc entry points when the
 * first hooked call arrives, because they are not resolvable at load time.
 * ---------------------------------------------------------------------- */

extern void mib3_navtext_install(void (*logMessage)(const char *),
                                 int (*realConnect)(int, const void *, unsigned int),
                                 long (*realSend)(int, const void *, unsigned long, int),
                                 int (*realClose)(int));
extern int  mib3_navtext_connect(int, const void *, unsigned int);
extern long mib3_navtext_send(int, const void *, unsigned long, int);
extern int  mib3_navtext_close(int);
extern int  mib3_navtext_mode(void);

/* Optional knob source: the shim installs shim_config_get() here (see
 * shim_navtext_glue.c) so MIB3_SHIM_NAVTEXT / _DROP / _PATH are read from
 * /dev/shm/mib3shim.cfg, which is what every boot script writes since the
 * 2026-12-28 rewrite. shim_config_get() still falls back to the read-only
 * process environment. A null lookup leaves getenv() as the only source
 * (the host bench). */
extern void mib3_navtext_set_knob_lookup(
    int (*lookup)(const char *key, char *outBuf, unsigned long outCap));

/* the three call slots the injector repoints at these, never at connect/send/close */
int  mib3_nt_connect(int descriptor, const void *address, unsigned int addressLength);
long mib3_nt_send(int descriptor, const void *buffer, unsigned long length, int flags);
int  mib3_nt_close(int descriptor);

/* ---- 4. the PPID profile patch (implemented in mib3ppid.c) ----------------
 * The head unit bakes three Apple "Product Plan ID" strings plus one length
 * instruction into its own carplay binary and sends whichever the hardware
 * board id selects to the phone at every identification.  The phone uses that
 * PPID as the match key for its vehicle capability profile, which is what
 * decides the Maps instrument-cluster canvas rate; the stock rows all leave
 * it at the base 15.  The patch overwrites all three strings and the length
 * instruction in the process's private memory with a target that selects the
 * 30-fps row.  RAM-only (private COW pages -- the file never changes),
 * content-verified before any write, and reversible.  Full research record:
 * MIB3_RE/FINDINGS_PPID_2026-12-14.md and
 * MIB3_RE/FINDINGS_VM_PPID_2026-12-14.md (the patch table is its section 3.5).
 *
 * THE TARGET VALUE LIVES HERE, AND ONLY HERE.  A future PPID discovery is a
 * one-line change to the define below; the shim, the bench and the knob
 * lists all read it.
 * ---------------------------------------------------------------------- */
#define MIB3_PPID_TARGET_DEFAULT "bf889dfdaea54096"

/* the knob words (MIB3_SHIM_PPID): unset/empty/on/1 = the default target,
 * off/0/no/none = the original bytes, exactly 16 hex chars = that value,
 * anything else = refused loudly with the state unchanged. */
#define PP_KNOB_DEFAULT 0     /* the MIB3_PPID_TARGET_DEFAULT target */
#define PP_KNOB_OFF     1     /* restore the original bytes */
#define PP_KNOB_CUSTOM  2     /* the 16-hex value in targetOut */
#define PP_KNOB_INVALID 3    /* refused loudly, state unchanged */

extern void mib3_ppid_install(void (*logMessage)(const char *),
                              int (*protectMemory)(void *, unsigned long, int),
                              unsigned long pageSize,
                              int dataRestoreProtection,
                              int textRestoreProtection);
extern int   mib3_ppid_set_base(void *loadBase);
extern int   mib3_ppid_base_known(void);
extern const char *mib3_ppid_applied(void);          /* "" while memory is stock */
extern int   mib3_ppid_verify_stock(void);
extern int   mib3_ppid_apply(const char *targetSixteenHex);
extern int   mib3_ppid_restore(void);
extern int   mib3_ppid_reconcile(void);             /* the knob, applied to memory */
extern void  mib3_ppid_report(void);                /* one state line, to the log */
extern int   mib3_ppid_knob(const char *rawValue, char *targetOut);
extern unsigned long mib3_ppid_transitions(void);
extern const char *mib3_ppid_target_default(void);

/* high-level runtime entry points (owned by mib3ppid.c; zero setenv) */
extern void mib3_ppid_ensure(
    void (*logMessage)(const char *),
    int (*protectMemory)(void *, unsigned long, int),
    int (*configGet)(const char *key, char *outBuf, unsigned long outCap),
    int (*configSet)(const char *key, const char *value));
extern void mib3_ppid_handle_command(const char *text, int length);

#endif /* MIB3_SHARED_H */
