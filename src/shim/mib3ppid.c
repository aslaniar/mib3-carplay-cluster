/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * mib3ppid.c -- overwrite the head unit's baked Apple "Product Plan ID".
 *
 * The phone reads the accessory's PPID (iAP2 IdentificationInformation
 * parameter 34) as the primary match key for its vehicle capability
 * profile, and the selected row decides the rate the Maps
 * instrument-cluster canvas runs at.  Every PPID this unit can stock send
 * selects a row without a rate key, so the canvas stays at its base 15.
 * See MIB3_RE/FINDINGS_PPID_2026-12-14.md (what PPID is and why) and
 * MIB3_RE/FINDINGS_VM_PPID_2026-12-14.md (which PPID our unit sends, the
 * patch table in section 3.5, and the COW mechanics proven twice -- host
 * and the unit's own kernel, file md5 unchanged).
 *
 * The sender is CIAP2Service::SetProductPlanUUID inside the carplay binary
 * itself, the process the shim already lives in, so there is no new
 * injection target.  It reads the hardware board id, picks one of three
 * baked strings and hands the phone pointer+length.  The patch overwrites
 * all three strings (whichever branch a future unit takes) plus ONE
 * instruction: the default branch transmits with a hard-coded length of
 * 12, so without the length flip the phone would receive a 12-of-16-char
 * value that matches no profile row.  Our car is on the default branch
 * (board id H56).
 *
 *   #  vaddr      original                  what the patch writes
 *   1  0x2c8ca0   "0791ddfb5eb64816"        the target
 *   2  0x2c8cb8   "b096bb8f6e334a29"       the target
 *   3  0x2c8cd0   "e7c390b2" + 8 NULs       the target
 *   4  0x25bb8c   movz w2,#0xc  (82018052)  movz w2,#0x10 (02028052)
 *
 * vaddr == file offset in this binary's RX LOAD and the binary is PIE, so
 * a site's runtime address is the load base plus its vaddr; the load base
 * is the process's own file-backed mapping of the executable at file
 * offset 0 (mib3shim.c parses /proc/self/maps for it).  The binary packs
 * .text and .rodata into ONE read+execute LOAD, so both patch pages are
 * r-xp in the live process and both are restored to read+execute, the
 * protections the caller passes at install; site 4 additionally needs the
 * instruction cache flushed over its four bytes after every write and
 * after every revert.  Everything happens in the process's private COW
 * pages: the file on disk never changes, and the revert is the same four
 * writes backwards.
 *
 * Safety belt: before ANY write every site must contain exactly the bytes
 * the shim expects there -- the originals, or the value the shim itself
 * applied last.  A different firmware train bakes different values at
 * different offsets (R9410L does; see FINDINGS_VM_PPID section 5) and a
 * future binary change moves them; either way the patch refuses loudly,
 * expected versus found, and changes nothing.  The pages are made writable
 * by ADDING write to their own protections (R|W|X on the unit), so no
 * permission is ever removed from a page other threads may be executing;
 * a host that forbids W+X falls back to plain R|W, which the bench's
 * private mapping tolerates because nothing executes from it.
 *
 * Modes
 * -----
 * MIB3_SHIM_PPID, read at every reconcile so src/inject/target_env.py can
 * change it between phone plugs without a rebuild:
 *
 *   unset / empty / on / 1    patch with MIB3_PPID_TARGET_DEFAULT
 *                             (mib3_shared.h -- the one-line swap point)
 *   off / 0 / no / none       disabled: the original bytes are restored
 *   exactly 16 hex chars      patch with that value
 *   anything else             refused loudly, the state is unchanged
 *
 * The control inbox (mib3shim.c) accepts the same words as one-off
 * commands: "ppid" (a state line), "ppid off", "ppid on", "ppid <16 hex>".
 * The commands write the knob and then reconcile, so the knob stays the
 * one source of truth and the next plug reproduces the last-commanded
 * state.
 *
 * The contract for the EFFECT is the phone's next identification, i.e.
 * the next plug: the head unit sends the PPID while the phone identifies
 * itself, before any AirPlay seam runs, so a patch applied mid-session
 * takes effect on the reconnect.  Patching mid-session is harmless -- the
 * service object's stored pointer points into the now-patched bytes and
 * the stale length refreshes at the next identification.
 *
 * Build and test
 * --------------
 * Like mib3navtext.c this file is compiled twice: into mib3shim.so
 * (aarch64, -nostdlib) and, by tests/run_ppid.sh, into a native host
 * binary (MIB3PPID_HOST) that maps the pinned carplay binary PRIVATELY
 * and drives this same verify/patch/revert routine against it, so the
 * bench exercises the shipping code path rather than a model of it.
 * ==========================================================================*/

#include "../mib3_shared.h"    /* the API this file implements + MIB3_PPID_TARGET_DEFAULT */

typedef unsigned char  pp_u8;
typedef unsigned short pp_u16;
typedef unsigned int   pp_u32;
typedef unsigned long  pp_u64;

/* Only the libc this file needs.  The shim is built -nostdlib and without
 * headers, so these are declared by hand; the host build defines
 * MIB3PPID_HOST and gets the host's real headers instead
 * (tests/test_ppid.c). */
#if !defined(MIB3PPID_HOST)
extern char *getenv(const char *name);
extern void *dlsym(void *handle, const char *symbol);
extern int   open(const char *path, int flags, ...);
extern long  read(int fd, void *buf, unsigned long count);
extern int   close(int fd);
extern void *malloc(unsigned long size);
extern void  free(void *ptr);
#endif

#define PP_TARGET_LEN 16
#define PP_SITE_COUNT 4
#define PP_ERR_UNINSTALLED 1
#define PP_ERR_NO_BASE     2
#define PP_ERR_CONTENT     3   /* a site did not hold the expected bytes; nothing was written */
#define PP_ERR_PROTECT     4   /* the write landed but a protection restore failed */
#define PP_ERR_INVALID     5   /* the knob value is not one of the grammar's words */

/* ==========================================================================
 * the patch sites, read from the pinned binary
 * (R8830L carplay, md5 94f9a2d02325e98255a281ddd289037a)
 * ========================================================================*/
typedef struct {
  pp_u64 vaddr;
  pp_u8  original[16];
  pp_u8  length;                 /* 16 for the strings, 4 for the instruction */
  pp_u8  is_instruction;
} pp_site;

static const pp_site pp_sites[PP_SITE_COUNT] = {
  /* .rodata, page 0x2c8000: the three baked strings, one per selector branch */
  { 0x2c8ca0UL, { '0','7','9','1','d','d','f','b','5','e','b','6','4','8','1','6' }, 16, 0 },
  { 0x2c8cb8UL, { 'b','0','9','6','b','b','8','f','6','e','3','3','4','a','2','9' }, 16, 0 },
  /* the default string is 8 chars + 8 NULs of padding; the patch writes all
   * 16 so the default branch sends the full target once its length is 16 */
  { 0x2c8cd0UL, { 'e','7','c','3','9','0','b','2', 0,0,0,0,0,0,0,0 },                16, 0 },
  /* .text, page 0x25b000: the default branch's hard-coded length */
  { 0x25bb8cUL, { 0x82,0x01,0x80,0x52, 0,0,0,0,0,0,0,0,0,0,0,0 },                    4, 1 },
};
/* movz w2,#0xc (len 12) -> movz w2,#0x10 (len 16); the marshaling is
 * length-based, not strlen-based, so the 12 would truncate the target */
static const pp_u8 pp_instruction_patched[4] = { 0x02,0x02,0x80,0x52 };

/* ---- host-provided plumbing ---------------------------------------------- */
typedef void (*pp_log_fn)(const char *msg);
typedef int  (*pp_mprotect_fn)(void *address, unsigned long length, int protection);
typedef int  (*pp_cfg_get_fn)(const char *key, char *outBuf, unsigned long outCap);
typedef int  (*pp_cfg_set_fn)(const char *key, const char *value);

static pp_log_fn       g_log;
static pp_mprotect_fn  g_mprotect;
static pp_cfg_get_fn   g_cfg_get;
static pp_cfg_set_fn   g_cfg_set;
static unsigned long   g_page_size;
static int g_data_prot;            /* what a .rodata page is restored to (R or R|X) */
static int g_text_prot;            /* what a .text page is restored to (R|X) */
static volatile int    g_ready;
static int             g_ensure_installed;
static int             g_base_lookup_failed;

static void *g_base;               /* the carplay executable's PIE load base */
static char  g_applied[PP_TARGET_LEN + 1];   /* the value in memory, "" = stock */
static pp_u64 g_transitions;
static char  g_invalid_raw[24];    /* last unparseable knob, logged once per value */
static volatile int g_writing;
static int g_saw_wx_fallback;      /* logged once: the host refused W+X */
static int g_armed_reported;       /* the one state line at the first reconcile */

/* ---- tiny string helpers (no libc) -------------------------------------- */
static int pp_eq(const char *a, const char *b)
{
  int i = 0;
  if (!a || !b) return 0;
  for (;;){ if (a[i] != b[i]) return 0; if (!a[i]) return 1; i++; }
}
static void pp_copy(char *dst, const char *src, int cap)
{
  int i = 0;
  if (cap <= 0) return;
  while (src && src[i] && i < cap - 1){ dst[i] = src[i]; i++; }
  dst[i] = 0;
}
static int pp_is_hex(char c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static void pp_bytes_copy(pp_u8 *dst, const pp_u8 *src, int n)
{
  int i;
  for (i = 0; i < n; i++) dst[i] = src[i];
}
static int pp_bytes_equal(const pp_u8 *a, const pp_u8 *b, int n)
{
  int i;
  for (i = 0; i < n; i++) if (a[i] != b[i]) return 0;
  return 1;
}

/* ---- the instruction-cache flush ------------------------------------------
 * Needed after every write to the .text site, after the patch and after the
 * revert alike.  Written as the instructions themselves rather than
 * __builtin___clear_cache: this clang lowers that builtin to a CALL to
 * __clear_cache, which a -nostdlib .so cannot borrow -- build.sh refuses
 * that symbol.  The stride-4 walk needs no CTR_EL0 read (which some
 * kernels trap from userspace): 4 bytes is the architectural floor for an
 * aarch64 icache line, so a stride of 4 can never SKIP a line, and
 * re-hitting the same line is harmless.  "ic iallu" would trap from
 * userspace; "ic ivau" per address is the EL0 instruction. */
static void pp_flush_instruction_cache(void *begin, unsigned long length)
{
  unsigned long line, end;
  end = (unsigned long)begin + length;
  for (line = (unsigned long)begin; line < end; line += 4)
    __asm__ volatile("ic ivau, %0" : : "r"(line));
  __asm__ volatile("dsb ish");
  __asm__ volatile("isb");
}

/* ---- line building, in the log style of mib3navtext.c -------------------- */
typedef struct { char *p; int cap, n; } pp_buf;
static void ppb_c(pp_buf *b, char c){ if (b->n < b->cap - 1){ b->p[b->n++] = c; b->p[b->n] = 0; } }
static void ppb_s(pp_buf *b, const char *s){ int i = 0; while (s && s[i]) ppb_c(b, s[i++]); }
static void ppb_u(pp_buf *b, pp_u64 v)
{
  char t[24]; int k = 0;
  if (!v){ ppb_c(b, '0'); return; }
  while (v && k < 24){ t[k++] = (char)('0' + (int)(v % 10)); v /= 10; }
  while (k--) ppb_c(b, t[k]);
}
static void ppb_hex2(pp_buf *b, unsigned v)
{
  const char *hx = "0123456789abcdef";
  ppb_c(b, hx[(v >> 4) & 0xf]);
  ppb_c(b, hx[v & 0xf]);
}
static void ppb_hex64(pp_buf *b, pp_u64 v)
{
  char t[24]; int k = 0;
  if (!v) { ppb_c(b, '0'); return; }
  while (v && k < 24){ t[k++] = "0123456789abcdef"[v & 0xf]; v >>= 4; }
  while (k--) ppb_c(b, t[k]);
}

/* ---- logging ------------------------------------------------------------- */
static void pp_log(const char *msg)
{
  pp_log_fn f = g_log;
  if (f) f(msg);
}

/* ==========================================================================
 * Dynamic site discovery (R8830L table above stays the fallback)
 *
 * The sender function is located through its dynamic symbol, its bounded
 * AArch64 instruction stream is decoded to find the three adrp+add string
 * pointers and the movz length store adjacent to the string-pointer field.
 * Every discovered value is verified before it replaces the static table;
 * anything unexpected logs and leaves pp_active_sites on pp_sites.
 * ========================================================================*/
#define PP_SENDER_SYMBOL "_ZN12CIAP2Service18SetProductPlanUUIDEP25IdentficationMsgSelectArg"
#define PP_MAX_LOADS 16
#define PP_MAX_FOUND_STRINGS 8
#define PP_MAX_PTR_STORES 32
#define PP_MAX_IMM_STORES 32
#define PP_MAX_FUNCTION_INSNS 512

typedef struct {
  pp_u64 vaddr;
  pp_u64 memsz;
  pp_u64 filesz;
  pp_u32 flags;
} pp_load_range;

typedef struct {
  int kind;            /* 0 unknown, 1 adrp page, 2 pointer, 3 movz scalar */
  pp_u64 value;
  pp_u64 insn_vaddr;
  pp_u32 insn;
  int immediate;
} pp_reg_state;

typedef struct {
  pp_u64 vaddr;
  pp_u8  bytes[16];
} pp_found_string;

typedef struct {
  int base_reg;
  int field_offset;
  int string_index;
} pp_ptr_store;

typedef struct {
  int base_reg;
  int field_offset;
  int immediate;
  pp_u64 insn_vaddr;
  pp_u32 insn;
} pp_imm_store;

static const pp_site *pp_active_sites = pp_sites;
static pp_site        pp_dynamic_sites[PP_SITE_COUNT];
static int            pp_sites_resolved;
static pp_load_range  pp_loads[PP_MAX_LOADS];
static int            pp_load_count;

static pp_u16 pp_rd16(const pp_u8 *p)
{
  return (pp_u16)((pp_u16)p[0] | ((pp_u16)p[1] << 8));
}
static pp_u32 pp_rd32(const pp_u8 *p)
{
  return (pp_u32)p[0] | ((pp_u32)p[1] << 8)
       | ((pp_u32)p[2] << 16) | ((pp_u32)p[3] << 24);
}
static pp_u64 pp_rd64(const pp_u8 *p)
{
  return (pp_u64)pp_rd32(p) | ((pp_u64)pp_rd32(p + 4) << 32);
}
static void pp_wr32(pp_u8 *p, pp_u32 v)
{
  p[0] = (pp_u8)(v & 0xff); p[1] = (pp_u8)((v >> 8) & 0xff);
  p[2] = (pp_u8)((v >> 16) & 0xff); p[3] = (pp_u8)((v >> 24) & 0xff);
}

/* Read a file offset of the executable's ELF.  The host bench maps the whole
 * pinned carplay privately at g_base (file offset == base + offset); on the
 * unit the section headers live past the mapped LOADs, so read /proc/self/exe
 * sequentially (open/read/close are on the -nostdlib allowlist; no lseek). */
#if defined(MIB3PPID_HOST)
static int pp_elf_read_at(pp_u64 offset, void *buf, unsigned long len)
{
  pp_u8 *out = (pp_u8 *)buf;
  pp_u8 *base = (pp_u8 *)g_base;
  unsigned long i;
  if (!base) return 0;
  for (i = 0; i < len; i++) out[i] = base[(unsigned long)offset + i];
  return 1;
}
#else
static int pp_elf_read_at(pp_u64 offset, void *buf, unsigned long len)
{
  pp_u8 scratch[1024];
  pp_u8 *out = (pp_u8 *)buf;
  unsigned long done = 0;
  int fd = open("/proc/self/exe", 0);
  if (fd < 0) return 0;
  while (offset > 0) {
    unsigned long chunk = offset > sizeof(scratch) ? sizeof(scratch) : (unsigned long)offset;
    long got = read(fd, scratch, chunk);
    if (got <= 0){ close(fd); return 0; }
    offset -= (pp_u64)got;
  }
  while (done < len) {
    long got = read(fd, out + done, len - done);
    if (got <= 0){ close(fd); return 0; }
    done += (unsigned long)got;
  }
  close(fd);
  return 1;
}
#endif

static int pp_elf_prepare(void)
{
  pp_u8 header[64];
  pp_u64 phoff;
  pp_u32 phentsize, phnum, i;
  if (!g_base) return 0;
  if (!pp_elf_read_at(0, header, sizeof(header))) return 0;
  if (header[0] != 0x7f || header[1] != 'E' || header[2] != 'L' || header[3] != 'F')
    return 0;
  if (header[4] != 2 || header[5] != 1) return 0;       /* ELF64 LSB */
  if (pp_rd16(header + 0x12) != 183) return 0;          /* AArch64 */
  phoff = pp_rd64(header + 0x20);
  phentsize = pp_rd16(header + 0x36);
  phnum = pp_rd16(header + 0x38);
  if (phentsize < 56 || phnum == 0 || phnum > PP_MAX_LOADS) return 0;
  pp_load_count = 0;
  for (i = 0; i < phnum; i++){
    pp_u8 ph[56];
    if (!pp_elf_read_at(phoff + (pp_u64)i * phentsize, ph, sizeof(ph))) return 0;
    if (pp_rd32(ph + 0) != 1 /* PT_LOAD */) continue;
    pp_loads[pp_load_count].flags = pp_rd32(ph + 4);
    pp_loads[pp_load_count].vaddr = pp_rd64(ph + 16);
    pp_loads[pp_load_count].filesz = pp_rd64(ph + 32);
    pp_loads[pp_load_count].memsz = pp_rd64(ph + 40);
    pp_load_count++;
  }
  return pp_load_count > 0;
}

static int pp_vaddr_in_load(pp_u64 vaddr, unsigned long length, int need_exec)
{
  int i;
  for (i = 0; i < pp_load_count; i++){
    pp_load_range *l = &pp_loads[i];
    if ((l->flags & 4) == 0) continue;                 /* PF_R */
    if (need_exec && (l->flags & 1) == 0) continue;    /* PF_X */
    if (vaddr < l->vaddr) continue;
    if (vaddr - l->vaddr + length > l->filesz) continue;
    return 1;
  }
  return 0;
}

static int pp_buffer_contains(const char *buf, unsigned long len, const char *needle)
{
  unsigned long nlen = 0, i, j;
  if (!needle || !needle[0]) return 1;
  while (needle[nlen]) nlen++;
  if (len < nlen) return 0;
  for (i = 0; i + nlen <= len; i++){
    for (j = 0; j < nlen && buf[i + j] == needle[j]; j++) {}
    if (j == nlen) return 1;
  }
  return 0;
}

/* Scan this executable's .dynsym/.dynstr for a symbol containing needle.
 * Returns the symbol's st_value and st_size. */
static int pp_elf_find_symbol_substr(const char *needle, pp_u64 *valueOut,
                                     pp_u64 *sizeOut)
{
  pp_u8 header[64];
  pp_u64 shoff;
  pp_u32 shentsize, shnum, i;
  pp_u8 *sections = 0;
  pp_u8 *symbols = 0;
  int found = 0, haveDyn = 0;
  pp_u32 dynIndex = 0;
  pp_u64 sectionBytes;

  if (!pp_elf_read_at(0, header, sizeof(header))) return 0;
  if (header[0] != 0x7f || header[1] != 'E' || header[2] != 'L' || header[3] != 'F')
    return 0;
  if (header[4] != 2 || header[5] != 1) return 0;
  if (pp_rd16(header + 0x12) != 183) return 0;
  shoff = pp_rd64(header + 0x28);
  shentsize = pp_rd16(header + 0x3a);
  shnum = pp_rd16(header + 0x3c);
  if (shentsize < 64 || shnum == 0 || shnum > 256) return 0;
  sectionBytes = (pp_u64)shnum * shentsize;
  if (sectionBytes > (8UL << 20)) return 0;
  sections = (pp_u8 *)malloc((unsigned long)sectionBytes);
  if (!sections) return 0;
  if (!pp_elf_read_at(shoff, sections, (unsigned long)sectionBytes)) goto done;
  for (i = 0; i < shnum; i++){
    pp_u8 *s = sections + (pp_u64)i * shentsize;
    if (pp_rd32(s + 4) == 11 /* SHT_DYNSYM */){ dynIndex = i; haveDyn = 1; break; }
  }
  if (!haveDyn) goto done;
  {
    pp_u8 *dyn = sections + (pp_u64)dynIndex * shentsize;
    pp_u64 symOff = pp_rd64(dyn + 24), symSize = pp_rd64(dyn + 32);
    pp_u64 symEnt = pp_rd64(dyn + 56);
    pp_u32 link = pp_rd32(dyn + 40);
    pp_u64 strOff, strSize, off;
    pp_u8 *strs;
    if (link >= shnum || symSize == 0 || symSize > (8UL << 20)) goto done;
    if (symEnt < 24) symEnt = 24;
    {
      pp_u8 *ss = sections + (pp_u64)link * shentsize;
      if (pp_rd32(ss + 4) != 3 /* SHT_STRTAB */) goto done;
      strOff = pp_rd64(ss + 24);
      strSize = pp_rd64(ss + 32);
    }
    if (strSize == 0 || strSize > (8UL << 20)) goto done;
    symbols = (pp_u8 *)malloc((unsigned long)symSize);
    strs = (pp_u8 *)malloc((unsigned long)strSize);
    if (!symbols || !strs){ if (symbols) free(symbols); if (strs) free(strs); goto done; }
    if (!pp_elf_read_at(symOff, symbols, (unsigned long)symSize)
        || !pp_elf_read_at(strOff, strs, (unsigned long)strSize)){
      free(symbols); free(strs); goto done;
    }
    for (off = 0; off + 24 <= symSize; off += symEnt){
      pp_u8 *e = symbols + off;
      pp_u32 nameOff = pp_rd32(e);
      pp_u16 shndx = pp_rd16(e + 6);
      pp_u64 value = pp_rd64(e + 8);
      pp_u64 size = pp_rd64(e + 16);
      const char *name;
      unsigned long maxLen, nameLen;
      if (nameOff >= strSize || value == 0 || shndx == 0) continue;
      name = (const char *)(strs + nameOff);
      maxLen = (unsigned long)(strSize - nameOff);
      nameLen = 0;
      while (nameLen < maxLen && name[nameLen]) nameLen++;
      if (nameLen == maxLen) continue;
      if (!pp_buffer_contains(name, nameLen, needle)) continue;
      if (valueOut) *valueOut = value;
      if (sizeOut) *sizeOut = size;
      found = 1;
      break;
    }
    free(symbols); free(strs);
  }
done:
  if (sections) free(sections);
  return found;
}

static int pp_string_shape(pp_u64 vaddr, pp_found_string *out)
{
  const pp_u8 *p;
  int i, len = -1;
  if (!pp_vaddr_in_load(vaddr, 17, 0)) return 0;
  p = (const pp_u8 *)((char *)g_base + vaddr);
  for (i = 0; i < 16; i++){
    pp_u8 c = p[i];
    if (c == 0){ len = i; break; }
    if (c < 0x21 || c > 0x7e) return 0;   /* printable ASCII (hex included) */
  }
  if (len < 0){
    if (p[16] != 0) return 0;
    len = 16;
  }
  if (len < 8 || len > 16) return 0;
  out->vaddr = vaddr;
  for (i = 0; i < 16; i++) out->bytes[i] = p[i];
  return 1;
}

static int pp_is_adrp(pp_u32 insn)
{
  return (insn & 0x9f000000u) == 0x90000000u;
}
static pp_u64 pp_adrp_target(pp_u32 insn, pp_u64 runtimePc)
{
  pp_u64 immlo = (insn >> 29) & 3;
  pp_u64 immhi = (insn >> 5) & 0x7ffff;
  pp_u64 imm = (immhi << 2) | immlo;
  if (imm & (1UL << 20)) imm |= ~((1UL << 21) - 1UL);
  return (runtimePc & ~0xfffUL) + (imm << 12);
}
static int pp_is_add_imm64(pp_u32 insn)
{
  return (insn & 0xff800000u) == 0x91000000u;
}
static int pp_is_movz32(pp_u32 insn)
{
  return (insn & 0xff800000u) == 0x52800000u && (insn & 0x00600000u) == 0;
}
static int pp_decode_str(pp_u32 insn, int *is64, int *rt, int *rn, int *imm)
{
  int scale;
  if ((insn & 0xffc00000u) == 0xf9000000u){ *is64 = 1; scale = 8; }
  else if ((insn & 0xffc00000u) == 0xb9000000u){ *is64 = 0; scale = 4; }
  else return 0;
  *rt = insn & 0x1f;
  *rn = (insn >> 5) & 0x1f;
  *imm = (int)((insn >> 10) & 0xfff) * scale;
  return 1;
}
static int pp_decode_ldr_rt(pp_u32 insn, int *rt)
{
  if ((insn & 0xffc00000u) == 0xf9400000u
      || (insn & 0xffc00000u) == 0xb9400000u){
    *rt = insn & 0x1f;
    return 1;
  }
  return 0;
}

static void pp_site_patched_instruction(const pp_site *s, pp_u8 *out)
{
  if (s == &pp_sites[3] && pp_bytes_equal(s->original, pp_sites[3].original, 4)){
    pp_bytes_copy(out, pp_instruction_patched, 4);
    return;
  }
  {
    pp_u32 insn = pp_rd32(s->original);
    insn = (insn & ~(0xffffu << 5)) | ((pp_u32)PP_TARGET_LEN << 5);
    pp_wr32(out, insn);
  }
}

static void pp_resolve_sites(void)
{
  pp_u64 fnVaddr = 0, fnSize = 0, scannedVal = 0, scannedSize = 0;
  pp_found_string found[PP_MAX_FOUND_STRINGS];
  pp_ptr_store ptrStores[PP_MAX_PTR_STORES];
  pp_imm_store immStores[PP_MAX_IMM_STORES];
  int foundCount = 0, ptrStoreCount = 0, immStoreCount = 0;
  int i, j, insnCount, candidateCount = 0;
  pp_imm_store candidate;
  pp_reg_state regs[31];

  if (pp_sites_resolved) return;
  pp_sites_resolved = 1;
  pp_active_sites = pp_sites;
  if (!g_base) return;

  if (!pp_elf_prepare()){
    pp_log("dynamic site discovery: cannot read the executable ELF header/loads -- using the static R8830L site table");
    return;
  }
#if !defined(MIB3PPID_HOST)
  {
    void *sym = dlsym((void *)0, PP_SENDER_SYMBOL);
    if (sym && (unsigned long)sym > (unsigned long)g_base){
      pp_u64 off = (pp_u64)((unsigned long)sym - (unsigned long)g_base);
      if (pp_vaddr_in_load(off, 4, 1)) fnVaddr = off;
    }
  }
#endif
  if (pp_elf_find_symbol_substr("SetProductPlanUUID", &scannedVal, &scannedSize)){
    if (!fnVaddr) fnVaddr = scannedVal;
    if (scannedVal == fnVaddr) fnSize = scannedSize;
  }
  if (!fnVaddr){
    pp_log("dynamic site discovery: SetProductPlanUUID not found via dlsym or .dynsym -- using the static R8830L site table");
    return;
  }
  if (!pp_vaddr_in_load(fnVaddr, 4, 1)){
    pp_log("dynamic site discovery: sender symbol lies outside an executable load -- using the static R8830L site table");
    return;
  }
  insnCount = (fnSize > 0 && fnSize <= 4096) ? (int)(fnSize / 4) : PP_MAX_FUNCTION_INSNS;
  if (insnCount > PP_MAX_FUNCTION_INSNS) insnCount = PP_MAX_FUNCTION_INSNS;
  if (insnCount < 8){
    pp_log("dynamic site discovery: sender symbol size implausible -- using the static R8830L site table");
    return;
  }
  for (i = 0; i < 31; i++){
    regs[i].kind = 0; regs[i].value = 0; regs[i].insn_vaddr = 0;
    regs[i].insn = 0; regs[i].immediate = 0;
  }

  for (i = 0; i < insnCount; i++){
    pp_u64 pcVaddr = fnVaddr + (pp_u64)i * 4;
    pp_u64 runtimePc;
    pp_u32 insn;
    int is64, rt, rn, imm;
    if (!pp_vaddr_in_load(pcVaddr, 4, 1)) break;
    runtimePc = (pp_u64)(unsigned long)g_base + pcVaddr;
    insn = pp_rd32((const pp_u8 *)((char *)g_base + pcVaddr));

    if (pp_is_adrp(insn)){
      int rd = insn & 0x1f;
      if (rd < 31){
        regs[rd].kind = 1;
        regs[rd].value = pp_adrp_target(insn, runtimePc);
        regs[rd].insn_vaddr = pcVaddr;
        regs[rd].insn = insn;
        regs[rd].immediate = 0;
      }
      continue;
    }
    if (pp_is_add_imm64(insn)){
      int rd = insn & 0x1f;
      int src = (insn >> 5) & 0x1f;
      pp_u64 addImm = (insn >> 10) & 0xfff;
      if (insn & 0x00400000u) addImm <<= 12;
      if (rd >= 31) continue;
      if (src < 31 && (regs[src].kind == 1 || regs[src].kind == 2)){
        regs[rd].kind = 2;
        regs[rd].value = regs[src].value + addImm;
        regs[rd].insn_vaddr = pcVaddr;
        regs[rd].insn = insn;
        regs[rd].immediate = 0;
        {
          pp_u64 targetVaddr = regs[rd].value - (pp_u64)(unsigned long)g_base;
          pp_found_string candidateString;
          if (pp_string_shape(targetVaddr, &candidateString)){
            int seen = 0;
            for (j = 0; j < foundCount; j++)
              if (found[j].vaddr == candidateString.vaddr) seen = 1;
            if (!seen && foundCount < PP_MAX_FOUND_STRINGS)
              found[foundCount++] = candidateString;
          }
        }
      } else {
        regs[rd].kind = 0;
      }
      continue;
    }
    if (pp_is_movz32(insn)){
      int rd = insn & 0x1f;
      if (rd < 31){
        regs[rd].kind = 3;
        regs[rd].value = 0;
        regs[rd].insn_vaddr = pcVaddr;
        regs[rd].insn = insn;
        regs[rd].immediate = (int)((insn >> 5) & 0xffff);
      }
      continue;
    }
    if (pp_decode_str(insn, &is64, &rt, &rn, &imm)){
      if (rt < 31 && is64 && regs[rt].kind == 2 && ptrStoreCount < PP_MAX_PTR_STORES){
        pp_u64 targetVaddr = regs[rt].value - (pp_u64)(unsigned long)g_base;
        int idx = -1;
        for (j = 0; j < foundCount; j++)
          if (found[j].vaddr == targetVaddr) idx = j;
        if (idx >= 0){
          ptrStores[ptrStoreCount].base_reg = rn;
          ptrStores[ptrStoreCount].field_offset = imm;
          ptrStores[ptrStoreCount].string_index = idx;
          ptrStoreCount++;
        }
      } else if (rt < 31 && !is64 && regs[rt].kind == 3
                 && immStoreCount < PP_MAX_IMM_STORES){
        immStores[immStoreCount].base_reg = rn;
        immStores[immStoreCount].field_offset = imm;
        immStores[immStoreCount].immediate = regs[rt].immediate;
        immStores[immStoreCount].insn_vaddr = regs[rt].insn_vaddr;
        immStores[immStoreCount].insn = regs[rt].insn;
        immStoreCount++;
      }
      continue;
    }
    if ((insn & 0xff800000u) == 0xd2800000u){   /* movz xD: not a length value */
      int rd = insn & 0x1f;
      if (rd < 31) regs[rd].kind = 0;
      continue;
    }
    if ((insn & 0xffe00000u) == 0xaa000000u){   /* mov xD, xM */
      int rd = insn & 0x1f;
      int src = (insn >> 16) & 0x1f;
      if (rd < 31){
        if (src < 31) regs[rd] = regs[src];
        else regs[rd].kind = 0;
      }
      continue;
    }
    if (pp_decode_ldr_rt(insn, &rt)){
      if (rt < 31) regs[rt].kind = 0;
      continue;
    }
  }

  {
    int storedTotal = 0;
    pp_found_string storedStrings[3];
    for (j = 0; j < foundCount; j++){
      int stored = 0;
      for (i = 0; i < ptrStoreCount; i++)
        if (ptrStores[i].string_index == j) stored = 1;
      /* Only strings actually stored into the struct object are PPID
       * candidates; other 8-16 char literals (log strings) are ignored. */
      if (stored){
        if (storedTotal < 3) storedStrings[storedTotal] = found[j];
        storedTotal++;
      }
    }
    if (storedTotal != 3){
      char ln[160]; pp_buf b = { ln, (int)sizeof(ln), 0 };
      ln[0] = 0;
      ppb_s(&b, "dynamic site discovery: "); ppb_u(&b, (pp_u64)storedTotal);
      ppb_s(&b, " stored PPID string candidates (expected 3) -- using the static R8830L site table");
      pp_log(ln);
      return;
    }
    for (i = 0; i < 3; i++) found[i] = storedStrings[i];
    foundCount = 3;
  }
  for (i = 0; i < immStoreCount; i++){
    int adjacent = 0;
    if (immStores[i].immediate == PP_TARGET_LEN) continue;
    if (immStores[i].immediate <= 0 || immStores[i].immediate > PP_TARGET_LEN) continue;
    for (j = 0; j < ptrStoreCount; j++){
      if (ptrStores[j].base_reg == immStores[i].base_reg
          && ptrStores[j].field_offset == immStores[i].field_offset + 4){
        adjacent = 1;
        break;
      }
    }
    if (adjacent){
      candidate = immStores[i];
      candidateCount++;
    }
  }
  if (candidateCount != 1){
    char ln[160]; pp_buf b = { ln, (int)sizeof(ln), 0 };
    ln[0] = 0;
    ppb_s(&b, "dynamic site discovery: "); ppb_u(&b, (pp_u64)candidateCount);
    ppb_s(&b, " length-site candidates (expected 1) -- using the static R8830L site table");
    pp_log(ln);
    return;
  }
  /* sort the three strings by address so the site numbering matches the
   * static table's ascending .rodata order */
  for (i = 0; i < foundCount; i++)
    for (j = i + 1; j < foundCount; j++)
      if (found[j].vaddr < found[i].vaddr){
        pp_found_string tmp = found[i]; found[i] = found[j]; found[j] = tmp;
      }
  for (i = 0; i < 3; i++){
    pp_dynamic_sites[i].vaddr = found[i].vaddr;
    pp_bytes_copy(pp_dynamic_sites[i].original, found[i].bytes, 16);
    pp_dynamic_sites[i].length = 16;
    pp_dynamic_sites[i].is_instruction = 0;
  }
  pp_dynamic_sites[3].vaddr = candidate.insn_vaddr;
  pp_wr32(pp_dynamic_sites[3].original, candidate.insn);
  pp_dynamic_sites[3].length = 4;
  pp_dynamic_sites[3].is_instruction = 1;

  /* no overlap between any two patch ranges */
  for (i = 0; i < PP_SITE_COUNT; i++){
    if (!pp_vaddr_in_load(pp_dynamic_sites[i].vaddr, pp_dynamic_sites[i].length,
                          pp_dynamic_sites[i].is_instruction)) goto invalid;
    for (j = i + 1; j < PP_SITE_COUNT; j++){
      pp_u64 a0 = pp_dynamic_sites[i].vaddr, a1 = a0 + pp_dynamic_sites[i].length;
      pp_u64 b0 = pp_dynamic_sites[j].vaddr, b1 = b0 + pp_dynamic_sites[j].length;
      if (a0 < b1 && b0 < a1) goto invalid;
    }
  }
  if ((pp_rd32(pp_dynamic_sites[3].original) & 0xff800000u) != 0x52800000u)
    goto invalid;
  if (((pp_rd32(pp_dynamic_sites[3].original) >> 5) & 0xffff) == PP_TARGET_LEN)
    goto invalid;
  {
    char ln[160]; pp_buf b = { ln, (int)sizeof(ln), 0 };
    ln[0] = 0;
    ppb_s(&b, "dynamic site discovery: 3 strings + length insn @0x");
    ppb_hex64(&b, pp_dynamic_sites[3].vaddr); ppb_s(&b, " (using dynamic sites)");
    pp_log(ln);
  }
  pp_active_sites = pp_dynamic_sites;
  return;
invalid:
  pp_log("dynamic site discovery: discovered sites failed bounds/overlap checks -- using the static R8830L site table");
}

/* ==========================================================================
 * the knob grammar.  Pure: bench-tested for every word.  The mode constants
 * live in mib3_shared.h because the control inbox and the bench judge the
 * same words.
 * ========================================================================*/
const char *mib3_ppid_target_default(void){ return MIB3_PPID_TARGET_DEFAULT; }

int mib3_ppid_knob(const char *raw, char *targetOut)
{
  int i;
  if (!targetOut) return PP_KNOB_INVALID;
  if (!raw || !raw[0] || pp_eq(raw, "on") || pp_eq(raw, "1")
      || pp_eq(raw, "yes") || pp_eq(raw, "default")){
    pp_copy(targetOut, MIB3_PPID_TARGET_DEFAULT, PP_TARGET_LEN + 1);
    return PP_KNOB_DEFAULT;
  }
  if (pp_eq(raw, "off") || pp_eq(raw, "0") || pp_eq(raw, "no") || pp_eq(raw, "none"))
    return PP_KNOB_OFF;
  for (i = 0; raw[i]; i++){
    if (i >= PP_TARGET_LEN) return PP_KNOB_INVALID;
    if (!pp_is_hex(raw[i])) return PP_KNOB_INVALID;
  }
  if (i != PP_TARGET_LEN) return PP_KNOB_INVALID;
  for (i = 0; i < PP_TARGET_LEN; i++){
    char c = raw[i];
    targetOut[i] = (char)((c >= 'A' && c <= 'F') ? c - 'A' + 'a' : c);
  }
  targetOut[PP_TARGET_LEN] = 0;
  return PP_KNOB_CUSTOM;
}

/* ==========================================================================
 * the one-line state.  This is the feature's knobs line: everything a car
 * log needs to answer "what PPID is the phone being told, and why" in a
 * single grep.
 * ========================================================================*/
static void pp_report_raw(const char *knobWord)
{
  char ln[192]; pp_buf b = { ln, (int)sizeof(ln), 0 };
  ln[0] = 0;
  ppb_s(&b, "state: knob=");
  ppb_s(&b, knobWord);
  ppb_s(&b, " applied=");
  ppb_s(&b, g_applied[0] ? g_applied : "stock");
  if (g_base){ ppb_s(&b, " base=0x"); ppb_hex64(&b, (pp_u64)(unsigned long)g_base); }
  ppb_s(&b, " transitions=");
  ppb_u(&b, g_transitions);
  pp_log(ln);
}

static int pp_read_knob_raw(char *outBuf, unsigned long outCap)
{
  if (!outBuf || outCap == 0) return 0;
  outBuf[0] = 0;
  if (g_cfg_get) return g_cfg_get("MIB3_SHIM_PPID", outBuf, outCap);
  {
    const char *raw = getenv("MIB3_SHIM_PPID");
    if (!raw) return 0;
    pp_copy(outBuf, raw, (int)outCap);
    return 1;
  }
}

void mib3_ppid_report(void)
{
  char raw[32];
  int has = pp_read_knob_raw(raw, sizeof(raw));
  pp_report_raw((has && raw[0]) ? raw : "(unset)");
}

/* ==========================================================================
 * install + base
 * ========================================================================*/
void mib3_ppid_install(void (*logMessage)(const char *),
                       int (*protectMemory)(void *, unsigned long, int),
                       unsigned long pageSize,
                       int dataRestoreProtection,
                       int textRestoreProtection)
{
  g_log = logMessage;
  g_mprotect = protectMemory;
  if (pageSize < 4096) pageSize = 4096;
  g_page_size = pageSize;
  g_data_prot = dataRestoreProtection ? dataRestoreProtection : 1 /* PROT_READ */;
  g_text_prot = textRestoreProtection ? textRestoreProtection : 5 /* R|X */;
  __sync_synchronize();
  g_ready = 1;
}

int mib3_ppid_set_base(void *loadBase)
{
  if (!g_ready || !loadBase) return PP_ERR_UNINSTALLED;
  if (g_base && g_base != loadBase)
    pp_log("load base re-resolved (the process was not restarted)");
  g_base = loadBase;
  { char ln[96]; pp_buf b = { ln, (int)sizeof(ln), 0 };
    ln[0] = 0;
    ppb_s(&b, "carplay load base 0x"); ppb_hex64(&b, (pp_u64)(unsigned long)loadBase);
    pp_log(ln); }
  pp_resolve_sites();
  return 0;
}

int mib3_ppid_base_known(void){ return g_base != 0; }
const char *mib3_ppid_applied(void){ return g_applied; }
unsigned long mib3_ppid_transitions(void){ return (unsigned long)g_transitions; }

/* ==========================================================================
 * content verification -- the safety belt.  expected = what the shim
 * believes a site holds right now; found = what it really holds.
 * ========================================================================*/
static const pp_u8 *pp_bytes_in_memory(int siteIndex)
{
  return (const pp_u8 *)((char *)g_base + pp_active_sites[siteIndex].vaddr);
}

static void pp_expected_now(int siteIndex, pp_u8 *out)
{
  const pp_site *s = &pp_active_sites[siteIndex];
  if (s->is_instruction){
    if (g_applied[0]) pp_site_patched_instruction(s, out);
    else pp_bytes_copy(out, s->original, s->length);
  } else if (g_applied[0])
    pp_bytes_copy(out, (const pp_u8 *)g_applied, s->length);
  else
    pp_bytes_copy(out, s->original, s->length);
}

static void pp_desired(int siteIndex, const char *target, pp_u8 *out)
{
  const pp_site *s = &pp_active_sites[siteIndex];
  if (s->is_instruction){
    if (target) pp_site_patched_instruction(s, out);
    else pp_bytes_copy(out, s->original, s->length);
  } else if (target)
    pp_bytes_copy(out, (const pp_u8 *)target, s->length);
  else
    pp_bytes_copy(out, s->original, s->length);
}

static int pp_memory_matches_desired(const char *target)
{
  int i;
  for (i = 0; i < PP_SITE_COUNT; i++){
    pp_u8 desired[16];
    pp_desired(i, target, desired);
    if (!pp_bytes_equal(pp_bytes_in_memory(i), desired, pp_active_sites[i].length)) return 0;
  }
  return 1;
}

static int pp_verify_expected(void)
{
  int i;
  for (i = 0; i < PP_SITE_COUNT; i++){
    pp_u8 expected[16];
    const pp_u8 *found = pp_bytes_in_memory(i);
    pp_expected_now(i, expected);
    if (!pp_bytes_equal(found, expected, pp_active_sites[i].length)){
      char ln[224]; pp_buf b = { ln, (int)sizeof(ln), 0 };
      int k;
      ln[0] = 0;
      ppb_s(&b, "REFUSED site"); ppb_u(&b, (pp_u64)(i + 1));
      ppb_s(&b, " @0x"); ppb_hex64(&b, pp_active_sites[i].vaddr);
      ppb_s(&b, ": expected ");
      for (k = 0; k < pp_active_sites[i].length; k++) ppb_hex2(&b, expected[k]);
      ppb_s(&b, " found ");
      for (k = 0; k < pp_active_sites[i].length; k++) ppb_hex2(&b, found[k]);
      ppb_s(&b, " -- nothing written (wrong train or changed binary?)");
      pp_log(ln);
      return PP_ERR_CONTENT;
    }
  }
  return 0;
}

int mib3_ppid_verify_stock(void)
{
  char saved[PP_TARGET_LEN + 1];
  int rc;
  if (!g_ready) return PP_ERR_UNINSTALLED;
  if (!g_base) return PP_ERR_NO_BASE;
  pp_copy(saved, g_applied, sizeof(saved));
  g_applied[0] = 0;                      /* verify against the ORIGINAL bytes */
  rc = pp_verify_expected();
  pp_copy(g_applied, saved, sizeof(saved));
  return rc;
}

/* ==========================================================================
 * the write itself.  One routine serves patch and revert: verify first,
 * make every touched page writable, write every site, flush the
 * instruction cache over the .text bytes, put the protections back.
 * ========================================================================*/
static void *pp_page_of(int siteIndex)
{
  pp_u64 address = (pp_u64)(unsigned long)g_base + pp_active_sites[siteIndex].vaddr;
  return (void *)(address & ~(g_page_size - 1));
}

/* which protection class a page belongs to: the page carrying the one
 * instruction site is "text", every other touched page is data.  The
 * caller supplies each class's restore protection; on this binary both
 * are read+execute because .text and .rodata share one R E LOAD. */
static int pp_page_is_text(void *page)
{
  int i;
  for (i = 0; i < PP_SITE_COUNT; i++)
    if (pp_active_sites[i].is_instruction && pp_page_of(i) == page) return 1;
  return 0;
}

static int pp_write(const char *target /* NULL -> restore the originals */)
{
  void *pages[PP_SITE_COUNT];
  int pageCount = 0;
  int i, j, rc;

  if (!g_ready) return PP_ERR_UNINSTALLED;
  if (!g_base) return PP_ERR_NO_BASE;

  /* two reconciles can race at a seam; the loser would only re-write the
   * same bytes.  One writer at a time, and a write that changes nothing is
   * not a transition. */
  if (__sync_lock_test_and_set(&g_writing, 1)) return 0;
  if (pp_memory_matches_desired(target)
      && pp_eq(target ? target : "", g_applied[0] ? g_applied : "")){
    __sync_lock_release(&g_writing);
    return 0;
  }

  rc = pp_verify_expected();
  if (rc != 0){ __sync_lock_release(&g_writing); return rc; }

  /* make every touched page writable first: a failure here leaves nothing
   * written, and only the pages already flipped have to be put back.  The
   * transient protection ADDS write and keeps everything else -- on the
   * unit that is R|W|X, so no permission is ever taken away from a page
   * that other threads may be executing right now (SetBoardID shares the
   * instruction site's page).  A host that forbids W+X pages gets plain
   * R|W instead: nothing executes inside the bench's private mapping. */
  for (i = 0; i < PP_SITE_COUNT; i++){
    int known = 0;
    for (j = 0; j < pageCount; j++) if (pages[j] == pp_page_of(i)) known = 1;
    if (known) continue;
    pages[pageCount] = pp_page_of(i);
    { int writeProtection = (pp_page_is_text(pages[pageCount]) ? g_text_prot
                                                               : g_data_prot) | 2;
      int mprotectResult = g_mprotect(pages[pageCount], g_page_size, writeProtection);
      if (mprotectResult != 0){
        /* W^X hosts (macOS arm64) refuse the R|W|X transient.  Plain R|W is
         * fine for the bench's private mapping; the unit's Linux takes the
         * first form, so this branch never runs there.  Logged once so the
         * platform difference is visible, never silent. */
        mprotectResult = g_mprotect(pages[pageCount], g_page_size, 1 | 2);
        if (mprotectResult == 0 && !g_saw_wx_fallback){
          g_saw_wx_fallback = 1;
          pp_log("this host forbids W+X pages -- writing with R|W instead "
                 "(the unit keeps R|W|X and never drops execute from live pages)");
        }
      }
      if (mprotectResult != 0){
        char ln[128]; pp_buf b = { ln, (int)sizeof(ln), 0 };
        ln[0] = 0;
        ppb_s(&b, "REFUSED: mprotect RW failed for page 0x");
        ppb_hex64(&b, (pp_u64)(unsigned long)pages[pageCount]);
        ppb_s(&b, " -- nothing written");
        pp_log(ln);
        while (pageCount-- > 0)
          g_mprotect(pages[pageCount], g_page_size,
                     pp_page_is_text(pages[pageCount]) ? g_text_prot : g_data_prot);
        __sync_lock_release(&g_writing);
        return PP_ERR_PROTECT;
      }
    }
    pageCount++;
  }

  for (i = 0; i < PP_SITE_COUNT; i++){
    pp_u8 desired[16];
    const pp_u8 *where = pp_bytes_in_memory(i);
    pp_desired(i, target, desired);
    pp_bytes_copy((pp_u8 *)where, desired, pp_active_sites[i].length);
    { char ln[160]; pp_buf b = { ln, (int)sizeof(ln), 0 };
      int k;
      ln[0] = 0;
      ppb_s(&b, target ? "patched site" : "restored site");
      ppb_u(&b, (pp_u64)(i + 1));
      ppb_s(&b, " @0x"); ppb_hex64(&b, pp_active_sites[i].vaddr);
      ppb_s(&b, ": ");
      if (pp_active_sites[i].is_instruction){
        ppb_s(&b, target ? "movz w2,#0xc (len 12) -> movz w2,#0x10 (len 16)"
                         : "movz w2,#0x10 -> movz w2,#0xc (len 12)");
      } else {
        for (k = 0; k < pp_active_sites[i].length; k++) ppb_hex2(&b, desired[k]);
      }
      pp_log(ln); }
  }

  /* AArch64 needs the instruction cache flushed after self-modifying code,
   * after the write and after the revert alike. */
  for (i = 0; i < PP_SITE_COUNT; i++){
    if (!pp_active_sites[i].is_instruction) continue;
    pp_flush_instruction_cache((char *)g_base + pp_active_sites[i].vaddr,
                               (unsigned long)pp_active_sites[i].length);
  }

  /* the pages go back to exactly what their segment carries -- the caller
   * supplies those protections at install; on this binary every site sits
   * in the single read+execute LOAD */
  rc = 0;
  for (j = 0; j < pageCount; j++){
    int prot = pp_page_is_text(pages[j]) ? g_text_prot : g_data_prot;
    if (g_mprotect(pages[j], g_page_size, prot) != 0){
      char ln[160]; pp_buf b = { ln, (int)sizeof(ln), 0 };
      ln[0] = 0;
      ppb_s(&b, "WARNING: restoring protection failed for page 0x");
      ppb_hex64(&b, (pp_u64)(unsigned long)pages[j]);
      ppb_s(&b, " -- the patch is live but the page is left writable");
      pp_log(ln);
      rc = PP_ERR_PROTECT;
    }
  }

  pp_copy(g_applied, target ? target : "", sizeof(g_applied));
  __sync_synchronize();
  g_transitions++;
  __sync_lock_release(&g_writing);

  { char raw[32];
    int has = pp_read_knob_raw(raw, sizeof(raw));
    pp_report_raw((has && raw[0]) ? raw : "(unset)"); }
  return rc;
}

int mib3_ppid_apply(const char *targetSixteenHex)
{
  char target[PP_TARGET_LEN + 1];
  int mode;
  if (!g_ready) return PP_ERR_UNINSTALLED;
  if (!g_base) return PP_ERR_NO_BASE;
  /* the caller names the target; the grammar still decides if it is a legal
   * one, so a bad argument can never write garbage */
  mode = mib3_ppid_knob(targetSixteenHex, target);
  if (mode == PP_KNOB_INVALID){
    char ln[96]; pp_buf b = { ln, (int)sizeof(ln), 0 };
    ln[0] = 0;
    ppb_s(&b, "REFUSED: not a 16-hex target: ");
    ppb_s(&b, targetSixteenHex ? targetSixteenHex : "(null)");
    pp_log(ln);
    return PP_ERR_INVALID;
  }
  if (mode == PP_KNOB_OFF) return mib3_ppid_restore();
  return pp_write(target);
}

int mib3_ppid_restore(void)
{
  if (!g_ready) return PP_ERR_UNINSTALLED;
  if (!g_base) return PP_ERR_NO_BASE;
  if (!g_applied[0]) return 0;            /* already stock: not a transition */
  return pp_write(0);
}

/* the knob, applied to memory.  The shim calls this from its init path and
 * after every control-inbox command. */
int mib3_ppid_reconcile(void)
{
  char target[PP_TARGET_LEN + 1];
  char rawBuf[32];
  const char *raw;
  int hasRaw;
  int mode;

  if (!g_ready) return PP_ERR_UNINSTALLED;
  if (!g_base) return PP_ERR_NO_BASE;

  hasRaw = pp_read_knob_raw(rawBuf, sizeof(rawBuf));
  raw = hasRaw ? rawBuf : 0;
  mode = mib3_ppid_knob(raw, target);
  if (!g_armed_reported){
    /* once per process: the state is visible in the log even when the knob
     * is off and no transition ever runs */
    g_armed_reported = 1;
    pp_report_raw((raw && raw[0]) ? raw : "(unset)");
  }
  if (mode == PP_KNOB_INVALID){
    /* log once per distinct bad value, not once per plug */
    if (!pp_eq(raw ? raw : "", g_invalid_raw)){
      char ln[112]; pp_buf b = { ln, (int)sizeof(ln), 0 };
      ln[0] = 0;
      pp_copy(g_invalid_raw, raw ? raw : "", (int)sizeof(g_invalid_raw));
      ppb_s(&b, "REFUSED: MIB3_SHIM_PPID must be off, on or 16 hex chars, not: ");
      ppb_s(&b, raw ? raw : "(null)");
      ppb_s(&b, " -- the current state is kept");
      pp_log(ln);
    }
    return PP_ERR_INVALID;
  }
  if (mode == PP_KNOB_OFF) return mib3_ppid_restore();
  if (pp_eq(target, g_applied)) return 0;  /* nothing to do */
  return pp_write(target);
}

/* ==========================================================================
 * Dynamic runtime plumbing (extracted from mib3shim.c section 21).
 *
 * Discovers the running executable path via readlink("/proc/self/exe") (zero
 * hardcoded /lge/app_rw/... path), reads the load base and actual segment
 * permissions from /proc/self/maps, and queries the kernel page size
 * dynamically.  Config reads/writes go through g_cfg_get/g_cfg_set (zero
 * setenv() calls inside multi-threaded carplay).
 * ========================================================================*/
static unsigned long pp_maps_hex(const char *s)
{
  unsigned long v = 0;
  int i = 0;
  while (s[i]){
    char c = s[i];
    int nib;
    if (c >= '0' && c <= '9')      nib = c - '0';
    else if (c >= 'a' && c <= 'f') nib = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') nib = c - 'A' + 10;
    else break;
    v = (v << 4) | (unsigned long)nib;
    i++;
  }
  return v;
}

static unsigned long pp_maps_end(const char *line)
{
  while (*line && *line != '-') line++;
  if (*line != '-') return 0;
  return pp_maps_hex(line + 1);
}

static int pp_maps_prot(const char *line)
{
  int prot = 0;
  while (*line && *line != ' ') line++;
  if (*line != ' ') return 0;
  line++;
  if (line[0] == 'r') prot |= 1;
  if (line[1] == 'w') prot |= 2;
  if (line[2] == 'x') prot |= 4;
  return prot;
}

static int pp_maps_offset_is_zero(const char *line)
{
  int field = 0;
  unsigned long i = 0;
  while (field < 2){
    if (!line[i]) return 0;
    if (line[i] == ' '){
      while (line[i] == ' ') i++;
      field++;
      continue;
    }
    i++;
  }
  if (line[i] != '0') return 0;
  while (line[i] == '0') i++;
  return line[i] == ' ';
}

static const char *pp_maps_path(const char *line)
{
  int field = 0;
  unsigned long i = 0;
  while (field < 5){
    if (!line[i]) return 0;
    if (line[i] == ' '){
      while (line[i] == ' ') i++;
      field++;
      continue;
    }
    i++;
  }
  return line[i] ? (line + i) : 0;
}

static int pp_path_matches_exe(const char *mappedPath, const char *exePath)
{
  unsigned long i = 0;
  if (!mappedPath || !exePath || !exePath[0]) return 0;
  while (exePath[i] && mappedPath[i] == exePath[i]) i++;
  if (exePath[i]) return 0;
  if (mappedPath[i] == '\0') return 1;
  return pp_eq(mappedPath + i, " (deleted)");
}

static int pp_path_looks_like_shared_lib(const char *path)
{
  unsigned long i = 0;
  if (!path) return 1;
  while (path[i]){
    if (path[i] == '.' && path[i + 1] == 's' && path[i + 2] == 'o'
        && (path[i + 3] == '\0' || path[i + 3] == '.' || path[i + 3] == ' '))
      return 1;
    i++;
  }
  return 0;
}

static unsigned long pp_detect_page_size(void)
{
#if defined(MIB3PPID_HOST)
  long ps = sysconf(_SC_PAGESIZE);
  return (ps >= 4096) ? (unsigned long)ps : 4096UL;
#else
  typedef int (*getpagesize_fn)(void);
  getpagesize_fn fn = (getpagesize_fn)dlsym((void *)0, "getpagesize");
  if (fn){
    int ps = fn();
    if (ps >= 4096) return (unsigned long)ps;
  }
  return 4096UL;
#endif
}

static int pp_detect_exe_path(char *outBuf, unsigned long outCap)
{
  long n = -1;
  if (!outBuf || outCap < 2) return 0;
  outBuf[0] = 0;
#if defined(MIB3PPID_HOST)
  n = (long)readlink("/proc/self/exe", outBuf, outCap - 1);
#else
  {
    typedef long (*readlink_fn)(const char *, char *, unsigned long);
    readlink_fn fn = (readlink_fn)dlsym((void *)0, "readlink");
    if (fn) n = fn("/proc/self/exe", outBuf, outCap - 1);
  }
#endif
  if (n <= 0 || (unsigned long)n >= outCap) return 0;
  outBuf[n] = '\0';
  /* strip trailing " (deleted)" if the kernel appended it */
  if (n > 10 && pp_eq(outBuf + n - 10, " (deleted)"))
    outBuf[n - 10] = '\0';
  return outBuf[0] == '/';
}

static int pp_discover_self_layout(unsigned long *baseOut, int *dataProtOut, int *textProtOut)
{
  char exePath[256];
  int haveExe;
  char line[384];
  unsigned long lineLen = 0;
  unsigned long base = 0;
  int foundBase = 0;
  int dataProt = 0;
  int textProt = 0;
  int fd;

  haveExe = pp_detect_exe_path(exePath, sizeof(exePath));

  /* Pass 1: locate the executable's offset-0 mapping (PIE load base). */
  fd = open("/proc/self/maps", 0 /* O_RDONLY */);
  if (fd < 0) return 0;
  for (;;){
    char chunk[1024];
    long got = read(fd, chunk, sizeof(chunk));
    long i;
    if (got <= 0) break;
    for (i = 0; i < got; i++){
      if (chunk[i] != '\n'){
        if (lineLen < sizeof(line) - 1) line[lineLen++] = chunk[i];
        continue;
      }
      line[lineLen] = '\0';
      lineLen = 0;
      if (!foundBase && pp_maps_offset_is_zero(line)){
        const char *mpath = pp_maps_path(line);
        if (haveExe){
          if (pp_path_matches_exe(mpath, exePath)){
            base = pp_maps_hex(line);
            foundBase = 1;
          }
        } else if (mpath && mpath[0] == '/' && !pp_path_looks_like_shared_lib(mpath)){
          int prot = pp_maps_prot(line);
          if (prot & 4){ /* r-xp executable mapping */
            base = pp_maps_hex(line);
            foundBase = 1;
          }
        }
      }
    }
  }
  close(fd);
  if (!foundBase) return 0;

  /* Pass 2: read the actual segment permissions covering the .rodata and .text
   * patch sites (handles both merged r-xp LOAD and split r--p / r-xp LOADs). */
  fd = open("/proc/self/maps", 0 /* O_RDONLY */);
  if (fd >= 0){
    unsigned long dataAddr = base + (unsigned long)pp_sites[0].vaddr;
    unsigned long textAddr = base + (unsigned long)pp_sites[3].vaddr;
    lineLen = 0;
    for (;;){
      char chunk[1024];
      long got = read(fd, chunk, sizeof(chunk));
      long i;
      if (got <= 0) break;
      for (i = 0; i < got; i++){
        if (chunk[i] != '\n'){
          if (lineLen < sizeof(line) - 1) line[lineLen++] = chunk[i];
          continue;
        }
        line[lineLen] = '\0';
        lineLen = 0;
        {
          unsigned long start = pp_maps_hex(line);
          unsigned long end = pp_maps_end(line);
          if (dataAddr >= start && dataAddr < end) dataProt = pp_maps_prot(line);
          if (textAddr >= start && textAddr < end) textProt = pp_maps_prot(line);
        }
      }
    }
    close(fd);
  }

  *baseOut = base;
  if (dataProtOut) *dataProtOut = dataProt ? dataProt : 5;
  if (textProtOut) *textProtOut = textProt ? textProt : 5;
  return 1;
}

void mib3_ppid_ensure(
    void (*logMessage)(const char *),
    int (*protectMemory)(void *, unsigned long, int),
    int (*configGet)(const char *key, char *outBuf, unsigned long outCap),
    int (*configSet)(const char *key, const char *value))
{
  unsigned long base = 0;
  int dataProt = 5;
  int textProt = 5;

  if (configGet) g_cfg_get = configGet;
  if (configSet) g_cfg_set = configSet;

  if (!g_ensure_installed){
    unsigned long pageSize = pp_detect_page_size();
    int found = pp_discover_self_layout(&base, &dataProt, &textProt);
    mib3_ppid_install(logMessage, protectMemory, pageSize, dataProt, textProt);
    g_ensure_installed = 1;
    if (found){
      mib3_ppid_set_base((void *)base);
    } else {
      g_base_lookup_failed = 1;
      pp_log("no /proc/self/maps entry for executable -- the profile patch stays off on this boot");
      return;
    }
  } else if (!mib3_ppid_base_known()){
    if (g_base_lookup_failed) return;
    if (!pp_discover_self_layout(&base, &dataProt, &textProt)){
      g_base_lookup_failed = 1;
      pp_log("no /proc/self/maps entry for executable -- the profile patch stays off on this boot");
      return;
    }
    g_data_prot = dataProt;
    g_text_prot = textProt;
    mib3_ppid_set_base((void *)base);
  }

  (void)mib3_ppid_reconcile();
}

void mib3_ppid_handle_command(const char *text, int length)
{
  char argument[24];
  unsigned long argumentLength = 0;
  unsigned long index = 4;      /* past "ppid" */

  if (!text || length < 4) return;
  while (index < (unsigned long)length && (text[index] == ' ' || text[index] == '\t'))
    index++;
  while (index < (unsigned long)length && argumentLength < sizeof(argument) - 1){
    if (text[index] == ' ' || text[index] == '\t') break;
    argument[argumentLength++] = text[index++];
  }
  argument[argumentLength] = '\0';

  if (!mib3_ppid_base_known()){
    g_base_lookup_failed = 0;
    mib3_ppid_ensure(g_log, g_mprotect, g_cfg_get, g_cfg_set);
  }
  if (!mib3_ppid_base_known()){
    pp_log("command refused: the carplay load base is unknown");
    return;
  }

  if (!argument[0]){ mib3_ppid_report(); return; }
  if (pp_eq(argument, "off") || pp_eq(argument, "0")){
    if (g_cfg_set) (void)g_cfg_set("MIB3_SHIM_PPID", "off");
  } else if (pp_eq(argument, "on") || pp_eq(argument, "1")){
    if (g_cfg_set) (void)g_cfg_set("MIB3_SHIM_PPID", "on");
  } else {
    char probe[17];
    if (mib3_ppid_knob(argument, probe) != PP_KNOB_CUSTOM){
      char message[96];
      pp_buf b = { message, (int)sizeof(message), 0 };
      message[0] = 0;
      ppb_s(&b, "command refused: expected off, on or 16 hex chars, not: ");
      ppb_s(&b, argument);
      pp_log(message);
      return;
    }
    if (g_cfg_set) (void)g_cfg_set("MIB3_SHIM_PPID", argument);
  }

  g_base_lookup_failed = 0;
  (void)mib3_ppid_reconcile();
  pp_log("knob set from the control inbox; the state line follows");
}
