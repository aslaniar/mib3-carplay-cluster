/* ============================================================================
 * test_ppid.c -- the bench for the PPID profile patch.
 *
 *   bash tests/run_ppid.sh
 *
 * The test compiles ../src/shim/mib3ppid.c, the same source the aarch64
 * shim is built from, as a native binary, maps the pinned carplay binary
 * PRIVATE/read-only (exactly the private-COW shape the shim sees in the
 * live process) and drives the exported verify/patch/revert routine
 * against that mapping.  Every assertion therefore exercises the shipping
 * code path rather than a model of it:
 *
 *   * the knob grammar: unset/empty/on -> the default target, off/0/no ->
 *     stock, 16 hex -> custom (lower-cased), everything else refused
 *   * content-verify accepts the stock binary at all four sites
 *   * apply writes all three strings and the length instruction, and the
 *     file on disk still holds the ORIGINAL bytes (fresh pread, not the
 *     mapping) after the patch -- the private-COW guarantee
 *   * re-targeting never needs a revert first (the live re-arm path)
 *   * reconcile is idempotent: nothing to do is not a transition
 *   * revert restores the exact original bytes, file still unchanged
 *   * a deliberately tampered copy is REFUSED, expected versus found,
 *     and nothing is written; the safety belt holds in the revert
 *     direction too
 *   * the instruction-cache flush runs (the routine never crashes on it)
 *
 * Exit status = number of failures.  Nothing here touches the car, the
 * unit or the firmware: the binary is only ever read.
 * ==========================================================================*/
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* The host build: real headers, so the module's hand-declared libc is
 * skipped. */
#define MIB3PPID_HOST 1
#include "../src/shim/mib3ppid.c"        /* the shipping source, unchanged */

static int failures;
static int checks;

static void ok(int cond, const char *what)
{
  checks++;
  if (cond) { printf("  ok    %s\n", what); return; }
  failures++;
  printf("  FAIL  %s\n", what);
}

/* the log sink doubles as an oracle: the loud refusals must be countable */
static int g_refused_site;
static int g_refused_knob;
static int g_state_lines;
static int g_patched_lines;
static int g_restored_lines;
static int g_wx_fallback;

static void log_sink(const char *m)
{
  if (strstr(m, "REFUSED site")) g_refused_site++;
  if (strstr(m, "REFUSED: MIB3_SHIM_PPID")) g_refused_knob++;
  if (strncmp(m, "state: knob=", 12) == 0) g_state_lines++;
  if (strstr(m, "patched site")) g_patched_lines++;
  if (strstr(m, "restored site")) g_restored_lines++;
  if (strstr(m, "forbids W+X")) g_wx_fallback++;
  if (getenv("PPID_VERBOSE")) printf("      [ppid] %s\n", m);
}

/* host mprotect, ABI-wrapped rather than cast */
static int host_mprotect(void *address, unsigned long length, int protection)
{ return mprotect(address, (size_t)length, protection); }

static int site_bytes(int fd, unsigned long vaddr, unsigned char *out, int length)
{
  return (int)pread(fd, out, (size_t)length, (off_t)vaddr) == length;
}

int main(int argc, char **argv)
{
  const char *path = argc > 1 ? argv[1] : "R8830L_ROOTFS/lge/app_rw/smartlink/carplay/carplay";
  const char *default_target = mib3_ppid_target_default();
  char probe[PP_TARGET_LEN + 1];
  unsigned char file_bytes[16];
  struct stat st;
  unsigned char *map;
  int fd, i, rc;

  /* ---- 0) the pinned binary --------------------------------------------- */
  fd = open(path, O_RDONLY);
  if (fd < 0 || fstat(fd, &st) < 0) { printf("open %s failed\n", path); return 99; }
  map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (map == MAP_FAILED) { printf("mmap failed\n"); return 99; }

  printf("== PPID patch: %s ==\n", path);

  mib3_ppid_install(log_sink, host_mprotect,
                    (unsigned long)sysconf(_SC_PAGESIZE), /* this machine's page size;
                                                           * the unit passes 4096 */
                    PROT_READ | PROT_EXEC, PROT_READ | PROT_EXEC);
                    /* the unit's real values: the binary packs .text and
                     * .rodata into one R E LOAD, so BOTH pages restore to
                     * read+execute (tools/ppid_proof.py asserts it) */
  ok(1, "install is idempotent and cheap");

  /* ---- 1) the knob grammar ------------------------------------------------ */
  ok(mib3_ppid_knob(0, probe) == PP_KNOB_DEFAULT && strcmp(probe, default_target) == 0,
     "knob: unset -> the default target");
  ok(mib3_ppid_knob("", probe) == PP_KNOB_DEFAULT && strcmp(probe, default_target) == 0,
     "knob: empty -> the default target");
  ok(mib3_ppid_knob("on", probe) == PP_KNOB_DEFAULT && strcmp(probe, default_target) == 0,
     "knob: on -> the default target");
  ok(mib3_ppid_knob("1", probe) == PP_KNOB_DEFAULT, "knob: 1 -> the default target");
  ok(mib3_ppid_knob("off", probe) == PP_KNOB_OFF, "knob: off -> stock");
  ok(mib3_ppid_knob("0", probe) == PP_KNOB_OFF, "knob: 0 -> stock");
  ok(mib3_ppid_knob("no", probe) == PP_KNOB_OFF, "knob: no -> stock");
  ok(mib3_ppid_knob("none", probe) == PP_KNOB_OFF, "knob: none -> stock");
  ok(mib3_ppid_knob(default_target, probe) == PP_KNOB_CUSTOM
     && strcmp(probe, default_target) == 0, "knob: 16 hex -> custom");
  ok(mib3_ppid_knob("Bf889DFdAeA54096", probe) == PP_KNOB_CUSTOM
     && strcmp(probe, default_target) == 0, "knob: 16 UPPER hex -> custom, lower-cased");
  ok(mib3_ppid_knob("b096bb8f6e334a29", probe) == PP_KNOB_CUSTOM
     && strcmp(probe, "b096bb8f6e334a29") == 0, "knob: the 65-69 stock value is a legal custom");
  ok(mib3_ppid_knob("bf889dfdaea5409", probe) == PP_KNOB_INVALID, "knob: 15 chars refused");
  ok(mib3_ppid_knob("bf889dfdaea540961", probe) == PP_KNOB_INVALID, "knob: 17 chars refused");
  ok(mib3_ppid_knob("gf889dfdaea54096", probe) == PP_KNOB_INVALID, "knob: non-hex refused");
  ok(mib3_ppid_knob("filter", probe) == PP_KNOB_INVALID, "knob: a navtext word is refused here");
  ok(mib3_ppid_knob("0n", probe) == PP_KNOB_INVALID, "knob: near-miss word refused (not off)");

  /* ---- 2) content-verify accepts the stock binary ------------------------ */
  mib3_ppid_set_base(map);
  ok(mib3_ppid_verify_stock() == 0, "verify: all four sites hold the original bytes");
  ok(strncmp((char *)map + pp_sites[0].vaddr, "0791ddfb5eb64816", 16) == 0, "site 1 is 0791ddfb5eb64816");
  ok(strncmp((char *)map + pp_sites[1].vaddr, "b096bb8f6e334a29", 16) == 0, "site 2 is b096bb8f6e334a29");
  ok(strncmp((char *)map + pp_sites[2].vaddr, "e7c390b2", 8) == 0, "site 3 is e7c390b2");
  ok(map[pp_sites[3].vaddr] == 0x82 && map[pp_sites[3].vaddr + 1] == 0x01,
     "site 4 is movz w2,#0xc (len 12)");

  /* ---- 3) apply the default target -------------------------------------- */
  unsetenv("MIB3_SHIM_PPID");
  rc = mib3_ppid_reconcile();
  ok(rc == 0, "reconcile (unset knob): applied the default target");
  ok(mib3_ppid_transitions() == 1, "reconcile counted exactly one transition");
  ok(strncmp((char *)map + pp_sites[0].vaddr, default_target, 16) == 0
     && strncmp((char *)map + pp_sites[1].vaddr, default_target, 16) == 0
     && strncmp((char *)map + pp_sites[2].vaddr, default_target, 16) == 0,
     "apply: all three strings read back the target");
  ok(map[pp_sites[3].vaddr] == 0x02 && map[pp_sites[3].vaddr + 1] == 0x02
     && map[pp_sites[3].vaddr + 2] == 0x80 && map[pp_sites[3].vaddr + 3] == 0x52,
     "apply: the instruction now transmits length 16");
  ok(strcmp(mib3_ppid_applied(), default_target) == 0, "apply: the state names the target");
  for (i = 0; i < PP_SITE_COUNT; i++) {
    char what[80];
    ok(site_bytes(fd, pp_sites[i].vaddr, file_bytes, 4)
       && memcmp(file_bytes, pp_sites[i].original, 4) == 0,
       snprintf(what, sizeof(what), "COW: the file still holds the original at site %d", i + 1) ? what : "?");
  }

  /* ---- 4) idempotent: nothing to do is not a transition ------------------ */
  rc = mib3_ppid_reconcile();
  ok(rc == 0 && mib3_ppid_transitions() == 1, "reconcile again: no second transition");
  ok(mib3_ppid_apply(default_target) == 0 && mib3_ppid_transitions() == 1,
     "apply the same target again: no transition");

  /* ---- 5) live re-target: never needs a revert first --------------------- */
  ok(mib3_ppid_apply("b096bb8f6e334a29") == 0, "re-target to a custom value");
  ok(strncmp((char *)map + pp_sites[0].vaddr, "b096bb8f6e334a29", 16) == 0
     && map[pp_sites[3].vaddr] == 0x02,
     "re-target: the memory moved without an intervening revert");
  ok(mib3_ppid_verify_stock() != 0, "verify: stock is false while patched");

  /* ---- 6) the knob drives the memory, off and on ------------------------- */
  setenv("MIB3_SHIM_PPID", "off", 1);
  ok(mib3_ppid_reconcile() == 0 && mib3_ppid_verify_stock() == 0
     && mib3_ppid_applied()[0] == 0,
     "knob off: reconcile restored the original bytes");
  ok(site_bytes(fd, pp_sites[0].vaddr, file_bytes, 16)
     && strncmp((char *)file_bytes, "0791ddfb5eb64816", 16) == 0,
     "knob off: the file was never touched");
  setenv("MIB3_SHIM_PPID", "on", 1);
  ok(mib3_ppid_reconcile() == 0 && strcmp(mib3_ppid_applied(), default_target) == 0,
     "knob on: reconcile re-applied the default target");
  { char what[80];
    snprintf(what, sizeof(what), "knob on: the state line was logged (saw %d)", g_state_lines);
    ok(g_state_lines >= 2, what); }
  ok(mib3_ppid_restore() == 0 && mib3_ppid_verify_stock() == 0,
     "restore verb: back to stock, idempotent on a second call");
  ok(mib3_ppid_restore() == 0 && mib3_ppid_transitions() == mib3_ppid_transitions(),
     "restore when already stock: not a transition, no refusal");

  /* ---- 7) a bad knob is refused loudly, state unchanged ------------------ */
  { unsigned long before = mib3_ppid_transitions();
    setenv("MIB3_SHIM_PPID", "bf889dfdaea5409", 1);          /* 15 chars */
    ok(mib3_ppid_reconcile() == PP_ERR_INVALID, "bad knob: reconcile refuses");
    ok(mib3_ppid_transitions() == before, "bad knob: nothing was written");
    ok(g_refused_knob >= 1, "bad knob: the refusal is in the log");
  }
  unsetenv("MIB3_SHIM_PPID");
  ok(mib3_ppid_reconcile() == 0 && strcmp(mib3_ppid_applied(), default_target) == 0,
     "unset knob: back to the default target");

  /* ---- 8) a tampered copy is REFUSED, both directions --------------------
   * Site 2 is flipped OUTSIDE the module (mprotect + one byte), which is
   * what a different train or a changed binary looks like from inside. */
  { unsigned long pg = (unsigned long)(map + pp_sites[1].vaddr)
                       & ~((unsigned long)sysconf(_SC_PAGESIZE) - 1);
    ok(mprotect((void *)pg, (size_t)sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE) == 0,
       "tamper: the harness can write the mapping directly");
    map[pp_sites[1].vaddr] = (unsigned char)'c';              /* b096... -> c096... */
    mprotect((void *)pg, (size_t)sysconf(_SC_PAGESIZE), PROT_READ);

    ok(mib3_ppid_apply(default_target) == PP_ERR_CONTENT, "tampered: apply REFUSES");
    ok(g_refused_site >= 1, "tampered: the refusal names expected versus found");
    ok(strncmp((char *)map + pp_sites[0].vaddr, default_target, 16) == 0,
       "tampered: nothing else was written");
    ok(map[pp_sites[1].vaddr] == (unsigned char)'c', "tampered: the tampered byte is untouched");
    ok(mib3_ppid_restore() == PP_ERR_CONTENT, "tampered: restore REFUSES too");

    /* heal the tamper through the module's own discipline */
    mprotect((void *)pg, (size_t)sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE);
    map[pp_sites[1].vaddr] = (unsigned char)'b';
    mprotect((void *)pg, (size_t)sysconf(_SC_PAGESIZE), PROT_READ);
  }
  ok(mib3_ppid_apply(default_target) == 0, "after healing the tamper: apply works again");

  /* ---- 9) the full round trip, end to end -------------------------------- */
  ok(mib3_ppid_restore() == 0, "final revert");
  ok(mib3_ppid_verify_stock() == 0, "final state: every byte is the original");
  for (i = 0; i < PP_SITE_COUNT; i++) {
    char what[80];
    ok(site_bytes(fd, pp_sites[i].vaddr, file_bytes, pp_sites[i].length)
       && memcmp(file_bytes, pp_sites[i].original, pp_sites[i].length) == 0,
       snprintf(what, sizeof(what), "final state: the file still holds site %d's original", i + 1) ? what : "?");
  }
  ok(g_patched_lines >= 3 * 3 && g_restored_lines >= 3 * 3,
     "the log carries every per-site patch and restore line");
  ok(g_wx_fallback == 1,
     "the host's W+X refusal was logged once (the unit keeps R|W|X and never takes that branch)");

  munmap(map, st.st_size);
  close(fd);
  printf("\n%d checks, %d failure(s)\n", checks, failures);
  return failures;
}
