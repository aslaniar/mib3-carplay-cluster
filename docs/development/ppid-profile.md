# The PPID profile patch

Why the shim rewrites the head unit's Apple "Product Plan ID", and exactly how.
The research record lives outside this repo:
`MIB3_RE/FINDINGS_PPID_2026-12-14.md` (what PPID is and why it matters) and
`MIB3_RE/FINDINGS_VM_PPID_2026-12-14.md` — the desk pass that measured which
PPID our unit sends, derived the patch table (its section 3.5), and proved the
RAM-only mechanics twice: 15/15 on this Mac and 15/15 inside the rootkeep VM on
the unit's own 4.4.115 kernel, with the file md5 unchanged both times.

## The mechanism, in one breath

The head unit tells the phone a **Product Plan ID** (iAP2
`IdentificationInformation` parameter 34) every time the phone identifies
itself. The phone uses that value as the **primary match key** for its vehicle
capability profile — a row in the `CarPlayCapabilities` asset — and the selected
row's `mapsRefreshRate` is what the Maps instrument-cluster canvas runs at. The
stock unit can only ever declare one of three baked PPIDs, none of which
selects a rate row, so the canvas stays at its **base 15**. Exactly one row in
the catalogued asset carries `mapsRefreshRate`, its value is **30**, and it
matches the PPID `bf889dfdaea54096` with no other predicates.

The sender is `CIAP2Service::SetProductPlanUUID` **inside the carplay binary
itself** — the process our shim already lives in, so no new injection target
(and `iAP2d`, whose service file reboots the unit on failure, is never
touched). It reads the hardware board id from sysfs and picks one of three
baked strings. Our unit reports `board_id=H56` → the **default branch**, whose
PPID is `e7c390b2` sent with a **hard-coded length of 12** — the length wrinkle
is the reason a string-only patch would not work.

## The patch (four sites, all in carplay's own memory)

| # | vaddr | original | patched to |
|---|---|---|---|
| 1 | 0x2c8ca0 | `0791ddfb5eb64816` | the target |
| 2 | 0x2c8cb8 | `b096bb8f6e334a29` | the target |
| 3 | 0x2c8cd0 | `e7c390b2` + 8 NULs | the target |
| 4 | 0x25bb8c | `movz w2,#0xc` (`82 01 80 52`) | `movz w2,#0x10` (`02 02 80 52`) |

All three strings are overwritten so the patch is **board-id-agnostic**: any
future unit (ours was swapped once already, which silently changed the PPID the
phone sees) still sends the target. Site 4 flips the default branch's transmit
length from 12 to 16; without it the phone would receive a 12-of-16-char
truncated value that matches no profile row. The marshaling is length-based,
not `strlen`-based, which is why the length instruction is load-bearing.

- The binary is PIE with vaddr == file offset in its (single) R-E LOAD, so a
  site's runtime address is the **load base + vaddr**; the load base is the
  process's own file-backed mapping of the executable at file offset 0, which
  the shim parses out of `/proc/self/maps` (`mib3shim.c`, section 21).
- Writes go through the process's **private COW pages**: the file on disk —
  and therefore the p19 partition image — never changes. The write phase
  *adds* `PROT_WRITE` and keeps everything else (R|W|X on the unit), so no
  permission is ever removed from a page other threads may be executing;
  `SetBoardID` shares the instruction site's page.
- The pages are restored to exactly their segment's protection — read+execute
  on this binary, because .text and .rodata share one R-E LOAD
  (`tools/ppid_proof.py` asserts the segment flags).
- The instruction site needs the **instruction cache flushed** after every
  write and every revert: `ic ivau` over the four bytes, `dsb ish`, `isb`,
  written as inline asm because this clang lowers `__builtin___clear_cache`
  to a libcall a `-nostdlib` .so cannot borrow (`build.sh` refuses that symbol).

**Safety belt:** before any write, every site must contain exactly the bytes the
shim expects there — the originals, or the value the shim itself applied last.
A different firmware train bakes different values at different offsets (R9410L
does), and a future binary change moves them; either way the patch refuses
loudly, expected versus found in the log, and **changes nothing**. The belt
holds in the revert direction too.

## The knob

`MIB3_SHIM_PPID`, read at every arming (the three AirPlay seams call
`ensure_ppid_state()` right after symbol resolution), so
`src/inject/target_env.py` can change it between phone plugs:

| value | meaning |
|---|---|
| unset / empty / `on` / `1` | patch with the default target |
| `off` / `0` / `no` / `none` | disabled: the original bytes are restored |
| exactly 16 hex chars | patch with that value |
| anything else | refused loudly, the state is unchanged |

The **target value lives in exactly one place**:
`#define MIB3_PPID_TARGET_DEFAULT "bf889dfdaea54096"` in
`src/mib3_shared.h`. A future PPID discovery is a one-line change there. The
knob lists in `up.sh` (`knobs()`) and `src/control/pathb_daemon.sh`
(`knobs_once`) set the knob word **`on`** — "use the compiled-in default" — so
the lists never carry the value itself and the define is the single source of
truth. `tests/run_ppid.sh` (P9) enforces that shape: the define is one 16-hex
value, both lists say `on`, the pins match this build — a drift fails the
bench instead of silently moving the car.

The **control inbox** takes the same words live, no replug:
`ppid` (a one-line state report), `ppid off`, `ppid on`, `ppid <16 hex>` over
`/dev/shm/mib3zoom.sock`. The commands write the knob and then reconcile, so
the knob stays the one source of truth and the next plug reproduces the
last-commanded state.

## The contract, the proof, the revert

- **Effect:** the head unit sends the PPID while the phone identifies itself,
  *before* any AirPlay seam runs — so a patch applied mid-session takes effect
  on the **next plug**. Patching mid-session is harmless: the service object's
  stored pointer points into the patched bytes, and the stale length refreshes
  at the next identification. On the car, carplay's own log line
  (`HW version : [...] PPID UUID : [...]`) is the read-only proof of which
  value is live; `cl_telemetry.py` in a motion window adjudicates the effect.
- **Bench:** `bash tests/run_ppid.sh` — the *shipping* verify/patch/revert
  routine (`src/shim/mib3ppid.c`, compiled for the host) runs against a
  private mapping of the pinned binary: content-verify, all four sites read
  back, COW (the file's md5 unchanged), revert byte-exact, tamper refused in
  both directions, the knob grammar unit-tested. Plus the dump proof
  (`tools/ppid_proof.py`) and the build fences (reproducible md5, icache
  inline, GLIBC ≤ 2.23, the kit's knob lists and pins).
- **Revert:** `MIB3_SHIM_PPID=off` (or `ppid off` on the inbox) writes the
  original bytes back through the same verified routine and flushes the icache;
  a reboot is also the full undo because nothing is persistent. The phone is
  **not sticky**: a later connection that stops declaring the rate PPID
  reverts the profile by itself.

## Honest limits (from the desk pass)

- Whether a physical iPhone cross-validates the PPID against the MFi
  certificate is unproven; if pairing were refused, that would be the answer,
  and the revert is four writes.
- The delivered fps is a car measurement, not a desk one; the bench proves the
  declaration mechanics.
- The profile row can carry more than the rate key (view-area insets,
  album-art modes); watch for collateral after the patch.
- Declaring another product plan's ID is borrowing a certification identity in
  an identification message; for a personal, non-distributed mod this is a
  16-byte string, flagged for the record.
