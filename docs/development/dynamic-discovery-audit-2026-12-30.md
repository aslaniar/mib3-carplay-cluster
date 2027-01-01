# Dynamic-Discovery Audit — 2026-12-30

Scope: the whole shipping tree (`up.sh`, `src/`, `installer/`, `bin/` pins excluded as data)
audited for **hard-coded machine / firmware assumptions** vs. values that are discovered at
runtime from the host unit.

The goal of the rewrite was portability across head-unit builds and suppliers (LG MIB3 trains,
then PREH). This note records what is already discovered, what is still hard-coded, what is
cheap to convert, and what structurally cannot be dynamic.

---

## 1. Already dynamic (recap)

### 1.1 Injection & ELF resolution — no baked addresses
`src/inject/inject_shim.py`
- Seam and hook addresses are derived from the on-disk ELF `.dynsym` + the target's runtime load
  bases read from `/proc/<pid>/maps` (never constants). GOT slots are found from
  `R_AARCH64_JUMP_SLOT` relocations (`elf_jumpslots`), not by value-scanning.
- Slot validation is object-relative: `value_is_real()` compares against the dynsym of whichever
  mapped file contains the address (so libc vs libpthread, or a recompiled library, still works).
- Target executable path via `/proc/<pid>/exe` (`exe_path`, line 203) with `/lge/...` only as fallback.
- Mapped library name tolerated through `LIB_ALIASES` (`libc.so.6` ↔ `libc-2.23.so`).
- `src/inject/inject.py` uses `/proc/<pid>/maps` to locate libraries; no hard-coded addresses.
- On-disk dependency names (`libAirPlay.so`, `libCarPlayAppFramework.so`) are fixed; symbols are not.

### 1.2 Runtime structure probing (self-discovering offsets)
- `src/shim/shim_crypto.c`: `shim_probe_session_offsets()` decodes
  `AirPlayReceiverSessionSetup` AArch64 instructions to find `pairVerifySession` and `aesKey`
  offsets; falls back to R8830L constants only if unrecognised (and logs it).
- `src/shim/shim_events.c`: `shim_probe_delegate_bytes()` decodes
  `AirPlayReceiverSessionSetDelegate` to get the delegate-table size; fallback 96 bytes.
- `src/shim/mib3ppid.c`: PPID patch discovers its own PIE base from `/proc/self/exe` +
  `/proc/self/maps`, page size via `getpagesize`, and segment protections from maps.
  **The 4 patch sites themselves are still build-pinned** — see §2.C.1.

### 1.3 Cluster resolution (pixels) — discovered from RSI
- `up.sh` (`knobs`, lines 108–142), `installer/start_mod.sh` (lines 88–123),
  `src/control/pathb_daemon.sh` (`detect_cluster_dims`, lines 676–715) query
  `http://127.0.0.1:49600/displaymanagement/renderingSurfaces` and `/displays`, look for
  `navi-kombi-renderingsurface` / `navi-kombi-display`, read `width`/`height` with bounds
  (320–4096 × 200–2160), fall back to 1280×480.
- Result is written to `MIB3_SHIM_W` / `MIB3_SHIM_H` in `/dev/shm/mib3shim.cfg`.
- `carplay_mode_watch.sh` re-reads the existing cfg to preserve the detected W/H.

### 1.4 Cluster delivery source port — discovered from the kernel
- `src/control/pathb/msport.py` walks `/proc/*/cmdline` for `multi-screen-server`,
  `/proc/<pid>/fd/*` for socket inodes, and `/proc/net/udp{,6}` for port; returns exactly one
  candidate or refuses (exit 3 on ambiguity).
- `pathb_daemon.sh:discover_port()` calls it and caches the result to `/dev/shm/pathb_sport`.
- MS-S UID discovered from `/proc/<pid>/status` in `deliver_ctl.sh:88–94`.

### 1.5 Runtime configuration & knobs
- Every functional constant is overridable through `/dev/shm/mib3shim.cfg` (hot-reloaded) with
  `getenv` fallback: W/H, physical size, FPS, view areas, URL, UUID, port chain, navtext path,
  helper/control socket paths, timeouts, etc.
- Environment-overridable daemon/controller knobs: `PATHB_DST`, `PATHB_GROUP_PORT`,
  `MIB3_DLV_RSI/DMP/MRP/LOGPORT/SPORT/W/H`, etc.
- `src/mib3_shared.h` centralises the cross-binary socket paths and frame protocol.
- Shared UI/state files read from `/dev/shm` or `/data/mib3carplay/state` with legacy aliases
  (`minimal`→`center`, `full`→`left`).

### 1.6 Other targeted discovery
- `src/wheel/mib3wheel.c` fetches `/maprenderer/renderers` and resolves the `kombi` renderer's
  exact URI rather than assuming a fixed ID path; host/port/socket overridable by flags.
- `src/shim/mib3navtext.c` scans up to 1024 fds with `getpeername` to find the target AF_UNIX
  socket; path, event-id list and mode are configurable and `capture` mode exists to rediscover
  event IDs on a new car.
- `src/shim/shim_cf.c` resolves every Apple/LG symbol via `dlsym`, never baked offsets.

---

## 2. Still hard-coded

Severity key: **E** = easy / low risk, **M** = medium (needs a discovery mechanism),
**H** = hard (platform-specific contract), **X** = cannot be dynamic.

### A. Paths and process/environment assumptions

| # | What | Where | Severity | Notes |
|---|---|---|---|---|
| A1 | `libAirPlay.so` dynsym loaded from fixed prefix `"/lge/app_rw/lib64/" + lib` | `src/inject/inject_shim.py:385` | **E** | `lib_syms_for()` (line 280) already implements map-first path resolution but is **dead code**; line 385 bypasses it. Fix = use `lib_syms_for(pid, lib)`. Also `LIBDIRS` (line 220) and fallback exe path (line 209) are LG paths. |
| A2 | Carplay launcher script `/lge/app_rw/smartlink/carplay/carplay.sh` | `installer/LG/fix_hw_partnumber.sh:47,50`; `installer/uninstall.sh:11`; `launch.sh` comments | **H** | Installer injects its boot hook into this file. On another supplier/train the service layout differs. Could partly discover via systemd unit → `ExecStartPre` script, but writing to vendor scripts is platform-specific. |
| A3 | `/data/lge/wlan/dhcpd.conf` (legacy hook migration) | `installer/LG/fix_hw_partnumber.sh:52,68–120` | **M** | Only migration path now; path is LG-specific. Probe service config / dhcpd args instead, or skip when absent. |
| A4 | HMI JVM paths `/lge/hmi/jvm/bin/java`, `.../lib/aarch64`, `.../lib/tools.jar`; process match `MIBMain` | `src/hmi/hmi_menu_up.sh:20–22,36–47` | **E/M** | Discover from the live HMI JVM: `/proc/<pid>/exe`, `/proc/<pid>/maps` for libattach, or scan `/proc/*/cmdline`. |
| A5 | HMI wrapper class `com.lge.mib3oi.dsi.base.ServiceManager` | `src/hmi/src/hmilive/cps/UiImpl.java:130` | **H** | LG namespace. On a different supplier/HMI build the class does not exist. Could probe alternatives, but the whole menu relies on LG's HMI internals. |
| A6 | SMACK labels `carplay::app`, `common::lib`, `wlan::app`; nodes `/smack/load2`, `/sys/fs/smackfs/load2` | `run_inject.sh:56–59,63`, `pathb_daemon.sh:662–674,838–849`, `wheel_zoom.sh:31–43`, `carplay_mode_watch.sh:72–84`, `carplay_mode_watch.sh` smack_setup, `fix_hw_partnumber.sh:87–88,104,115` | **M/H** | Node path is already dual-probed. Labels could be read dynamically from `/proc/<pid>/attr/current` for the carplay process and `/data` label; but the security model differs by supplier (X for non-SMACK platforms). Today failures are mostly `|| true`, hiding the problem. |
| A7 | Busybox-specific helpers: `/bin/busybox start-stop-daemon`, `/bin/usleep`, `/bin/chattr` | `up.sh:230`, `hmi_menu_up.sh:100–102`, `start_mod.sh:198`, `carplay_mode_watch.sh:167` | **E** | Discover via PATH or fall back to `nohup`/`sleep`; `chattr` already tolerates failure. |
| A8 | `/usr/bin/python` / `python` assumptions | `run_inject.sh:73,88,101–105,115,127`, `carplay_mode_watch.sh:36`, `pathb_daemon.sh:493` (`PATHB_MPY`) | **E** | Mostly already overridable (`PATHB_MPY`); use `command -v python2/python3/python`. |
| A9 | Build-time paths: Homebrew LLVM (`/opt/homebrew/opt/llvm/bin/clang`, lld, readelf), `R8830L_ROOTFS` link root, `MIBHMI-STD-H40.272.304-bin.jar` default | `src/shim/build.sh:9–23`, `tools/build.sh:15–28`, `src/inject/build_proof.sh:6–12`, `src/hmi/build.sh:12` | **E** (dev-only) | Not runtime; env-ify for other developers/CI. Build outputs are ABI-checked against glibc 2.17 floor. |
| A10 | Dev stick paths `/tmp/USB/PORT1…8/PART1/mib3shim.enable`, `/tmp/USB/PORT1|2/PART1/...` | `src/shim/shim_config.c:228–243`, `fix_hw_partnumber.sh:36–40`, `deliver_ctl.sh:102` | **E** | Fallback only (production sets `MIB3_SHIM_GATE=1`); harmless, but only 1/2 in the installer and 4 ports in deliver_ctl. |

### B. Network / cluster video transport

| # | What | Where | Severity | Notes |
|---|---|---|---|---|
| B1 | Cluster multicast group + port + VLAN interface `ff14::2:4%eth0.5:42800` | `src/sender/supervisor_io.h:15–16`, `src/sender/supervisor_io.c:138` (interface fallback if no `%`), `src/sender/file_probe.c:98`, `src/control/pathb_daemon.sh:53–54`, `src/control/pathb/send_port.py:18,24` | **M** | Known to vary: R9410L's `multi-screen-server` hard-codes `eth0.3` (`FINDINGS_2026-11-17_R9890L_COMPAT.md` §2b). Only overridable by hand (`PATHB_DST`). Discovery sources: RSI `streamParameters` returns `ip`/`port` (see `LANE_STREAM_INJECT_PATH_B_2026-10-16.md:38`), and the VLAN can be found from the IPv6 route/interface carrying that group or from MS-S's bound socket. |
| B2 | Stale fallback source port `42989` | `src/control/pathb_daemon.sh:519,530`, `src/control/deliver_ctl.sh:83` | **E** | `msport.py` says "never hardcode, never guess", yet my daemon/controller silently fall back to 42989 when discovery fails. Should fail or use the last discovered port only with an explicit warning. |
| B3 | RSI HTTP/WS ports and model: displaymanagement `127.0.0.1:49600`, maprenderer `49500`, trace-daemon `54321` | `up.sh:110`, `installer/start_mod.sh:91`, `pathb_daemon.sh:679`, `deliver_ctl.sh:69–72`, `wheel_zoom.sh:19`, `mib3wheel.c:1964–1965`, probe sweep `mib3wheel.c:1620–1621` (`49500..49510` + `49600`) | **M/H** | Overridable by env, but the service topology itself is LG's RSI. Ports could be discovered from `/proc/net/tcp` + process cmdline; the HTTP API semantics (`renderingSurfaces`, `streamParameters`, resync) are LG-specific and cannot be discovered generically. |
| B4 | MS-S process name `multi-screen-server` | `pathb/msport.py:37`, `deliver_ctl.sh:91` (`pidof multi-screen-server`) | **E/M** | `msport.py` already accepts `--name`; daemon never passes one. Could discover by argv pattern matching `/proc` (e.g. cmdline contains `multi-screen`/`mss`) or add `PATHB_MSS_NAME`. |
| B5 | RSI element names and IDs: `navi-kombi-streamparameters`, `navi-kombi-renderingsurface`, `navi-kombi-display`, our name `test`, our surface id `3000`, (unused) `NAVID=33` | `src/control/deliver_ctl.sh:73–77` | **M/H** | Could discover elements by shape (display dimensions, streamParameters carrying ip/port) instead of exact names. `OURID=3000` is an arbitrary free surface ID and asserted throughout; should be allocated/verified free, or discovered. `NAVID` is dead. On non-LG the RSI element model differs entirely. |
| B6 | View-area boxes 6× 1280×480 duplicated in five places and only emitted when W=1280,H=480 | `up.sh:182–191`, `pathb_daemon.sh:783–792`, `start_mod.sh:150–159`, `carplay_mode_watch.sh:130–137`, plus `installer/dist/stick/mib3carplay/kit/` | **E** (dedupe) / **M** (other resolutions) | Duplication is a maintenance trap (the last commit changed the same numbers in 4 files). Non-1280×480 falls back to `preset_rectangle_for_layout()`, which still divides by hard-coded 1280/480 (`shim_advert.c:225,233–243`) — proportional but tuned only for that aspect. Compute once, or move to a config file/helper. |
| B7 | Physical cluster size defaults: width 292 mm, height 110 mm | `src/shim/shim_advert.c:102–105` | **X / M** | RSI gives pixels, not millimetres. Not reliably discoverable from software; keep as per-install override (`MIB3_SHIM_CWPHY/CHPHY`). |
| B8 | Data listener port chain `5000,6031,0` + assumption 5000/5001 are firewall-allowed | `src/shim/shim_receiver.c:112–113,180–182` | **M** | Chain is already overridable (`MIB3_SHIM_PORT`). Could inspect the unit's netfilter allowlist (root can run `iptables-save`/`ip6tables-save`) or try candidates and rely on the phone connecting. LG firewall proven stable across the two trains. |
| B9 | `mib3wheel` defaults: host `127.0.0.1`, port `49500`, renderer name `kombi`, WS paths `/maprenderer/...` | `src/wheel/mib3wheel.c:1330,1739–1751,1963–1965` | **M** | Renderer URI is discovered, but the name match `kombi` and service port/endpoint names are LG maprenderer conventions. Could make renderer name configurable / pick the renderer with a discreteInput or the highest distancePerPixel; port discovery from `/proc`. |

### C. Firmware-pinned patches and vendor contracts

| # | What | Where | Severity | Notes |
|---|---|---|---|---|
| C1 | PPID patch sites: 4 fixed vaddrs + expected original bytes for R8830L `carplay` md5 `94f9a2d0…` | `src/shim/mib3ppid.c:114–135` | **H** | Safety check refuses loudly on any other build (good). R9410L already differs; newer LG trains almost certainly differ; PREH carplay is another app. Could be made build-agnostic with a signature scan (locate the three baked PPID strings / `movz w2,#0xc` + string refs). Only possible if the target still uses Apple PPID at all. |
| C2 | Session hook callback mangled names `_ZN22CarPlayServerCallbacks19handleSessionFailed…`, `_ZN23CarPlaySessionCallbacks20handleSessionStarted/Finalized…` | `src/shim/shim_events.c:16–22` | **M/H** | LG's `libCarPlayAppFramework` C++ symbols. The framework was 54% recompiled on R9410L; export names were stable there but unverified for newer/PREH. Easy partial fix: search dynsym by prefix (`CarPlaySessionCallbacks`/`handleSession`) instead of exact mangled names, and log clearly when missing. |
| C3 | Seam library names `libAirPlay.so`, `libCarPlayAppFramework.so` and exact Apple seam symbol names | `src/inject/inject_shim.py:43–48`, `src/shim/shim_cf.c:110–113`, `src/shim/shim_platform.h:21–35` | **M / H** | Library names could be discovered by searching all mapped ELFs for the exported symbol; the seam names are Apple's receiver contract (okay on any Apple CarPlay receiver, different app on PREH may not use them). |
| C4 | Nav-text gate chain: `carplay → /tmp/Simple_Socket → simplenav → RSI simplenavigation → navsd → BAP`, event ids 100/101/102 | `src/shim/mib3navtext.c:1–120,416` | **M/H** | Path and id list already configurable, `capture` mode exists. The architecture is LG's; `simplenav` is the most volatile binary (76% diff on R9410L). PREH uses a different nav stack → gate is LG-only. |
| C5 | LG RSI / multi-screen-server handover protocol: park, resync, `internalIdentifier`, streamParameters, oracle strings (`Failed to create transportStream`, `share_surface_id`, etc.) | `src/control/deliver_ctl.sh` (whole file), `src/control/pathb_daemon.sh` `park`/`back` | **X / H** | Reverse-engineered LG delivery lifecycle. Names/IDs could be reduced via discovery, the protocol itself cannot be made generic. On PREH the cluster feed mechanism is presumably a different stack (Renesas R-Car M3, Yocto — `OS_AND_SHIM_PRIMER.md`), so this is a separate port. |
| C6 | Cluster service/process names in scripts: `carplay`, `multi-screen-server`, `maprenderer`, `rsi-display-management` | throughout | **M/H** | `carplay` process name is used as injection target and file name; could scan by executable or unit (`MIB3_CARPLAY_PROC` env). The RSI service names are LG. |

### D. Installer / activation (hard-coded by design on LG)

| # | What | Where | Severity | Notes |
|---|---|---|---|---|
| D1 | Signed LG REM carrier (`MOI3_EU_SE_E9400L 1.940.2`) + `public_swup_key.pem` from R8830L; fixed `.mnf` paths and checkpoint names in verifier | `installer/build_usb.sh:10–15,36–40,130–170` | **X** | Package is an LG-signed post-script carrier; signature check is per-train/vendor. Cannot be generated for another vendor/train without a legitimately signed carrier for that unit. |
| D2 | Boot hook target `/lge/app_rw/smartlink/carplay/carplay.sh`; hook line hardcodes `/data/mib3carplay/launch.sh` | `installer/LG/fix_hw_partnumber.sh:47–50,232–267` | **H** | See A2; plus `/data/mib3carplay` path is fixed in many files (`launch.sh`, `start_mod.sh`, `uninstall.sh`, `fix_hw_partnumber.sh`, watcher state dir). Could be made configurable, but the activation point remains vendor-specific. |
| D3 | systemd 232 behaviours: dynamic unit in `/run/systemd/system`, `ExecStartPre=+`, `--no-block`, `start-stop-daemon` | `installer/launch.sh:32–55`, `up.sh:230` | **M** | Likely similar on other Linux MIB3 units, but PREH init/service manager may differ; discover via presence of `systemctl`. |
| D4 | Carplay Settings HMI menu: target views `CAR_SETUP_MFA_SETTINGS` / `SYSTEM_SETUP_MAIN`, widget names (`ListItem_Title_MFA`, `InactiveArea`, `ListItemDisplay`, `ImageGlowContainer`, `ListItemUnmountSafely`, `DropDown_Unmount`, `Item_SD1/2`, `Item_USB1`, `TextLabel`, `Icon`, …), pixel geometry (ROW_X 30, ROW_W 1139, ROW_H 94, ROW_STEP 91, LIST_WINDOW_H 549, 52×52 boxes, 20/21 offsets, full-screen 1280×640 dropdown overlay), `de.vw.mib.widgets.*` reflection targets | `src/hmi/src/hmilive/cps/UiImpl.java` | **H** | All tied to the HMI skin/layout of this MIB3 generation and LG's HMI runtime. The build also depends on a specific `MIBHMI-STD-*.jar`. Even a different screen size/theme would break the copied metrics. Parameterising the view/widget names and geometry is feasible but there is no generic discovery; a non-VW-MIB HMI would not work at all. |

### E. Smaller hardcodes / duplication

- `CLUSTER_W=1280`, `CLUSTER_H=480` fallbacks in `up.sh`, `start_mod.sh`, `pathb_daemon.sh`,
  `carplay_mode_watch.sh`, `deliver_ctl.sh` — intentional fallbacks, but duplicated.
- Config writing (`MIB3_SHIM_*` + VA boxes + mode/eta mapping + URL grammar) is copy-pasted
  across `up.sh`, `start_mod.sh`, `pathb_daemon.sh`, `carplay_mode_watch.sh` — four places to
  change for any new knob. Extracting one helper would remove drift.
- `pathb_daemon.sh` default `MIB3_DLV_DMP=49600` duplicated; `HERE` defaults `/tmp/kit`.
- `deliver_ctl.sh`: `MSSUID` fallback `961` (discovered normally); dead `NAVID`.
- `pathbctl` / `pathb_daemon.sh`: `/tmp/kit` fallbacks and `/dev/shm` conventions (fine, but
  paths are duplicated across scripts).
- `shim_log.h` `/tmp/mib3shim.log`; `shim_config.h` `/dev/shm/mib3shim.cfg`; internal socket
  paths — protocol conventions, not machine-specific, but only some are env-overridable.
- `MIB3_PPID_TARGET_DEFAULT` in `mib3_shared.h` — intentionally single-line swap.
- `shim_advert.c` classifier constants (`MILLIMETRES_PER_SCALE_UNIT 153`, `WIDE_CLASS_WIDTH 660`,
  `CENTRED_CLASS_HEIGHT 383`, `ETA_CLASS_HEIGHT 202`, `REFERENCE_DENSITY 670`) and default
  CarPlay scene URL — Apple/vehicle-classification conventions, not host-specific.
- `pathb_events.py` hardcodes SMACK label `carplay::app` for chsmack (silently skipped if absent).

---

## 3. Genuinely cannot be dynamic (per design)

1. **Vendor signing / update attestation** (D1). A USB REM installer must be wrapped around a
   carrier signed for that unit's firmware family. The key is not something runtime discovery can
   substitute; bypassing it is outside the mod's model.
2. **PREH (different supplier) architecture as a whole.** PREH MIB3 is a different SoC/OS/stack
   (Renesas R-Car M3, Yocto, different middleware) — not an LG train variant. The LG pieces it
   replaces include the RSI displaymanagement/maprenderer services, multi-screen-server handover,
   SMACK labels, carplay service layout, HMI Java packages, and the CarPlay framework binaries
   themselves. `FINDINGS_2026-11-17_R9890L_COMPAT.md` already showed even an *LG* newer train
   (R9410L) differs in the cluster VLAN, the session struct offsets are only verified on two
   builds, and `simplenav` is 76% different. PREH is a new port (needs a dump of that unit and
   per-component RE), not a config tweak. Observable discovery can reduce the constants, but it
   cannot invent a delivery path where the vendor architecture is different.
3. **Physical cluster dimensions** (B7) — not exposed by any software interface; must be a
   per-install setting.
4. **PPID patch offsets** (C1) are per-build until a signature scan exists; on non-Apple/non-LG
   CarPlay stacks the mechanism may not exist at all.
5. **HMI widget/skin geometry and view names** (D4) are per skin. You can make them configurable,
   but roughly generic dynamic discovery of the widget tree doesn't exist without the framework's
   own metadata; a different HMI would still need re-authoring.
6. **RSI handover protocol** (C5) is reverse-engineered LG behaviour; discovery can find
   element IDs/names, but the park/resync/streamParameters model is vendor-specific.

---

## 4. Suggested priority

**P0 — quick wins, high portability value (all LG-train portable, no new RE):**
1. `inject_shim.py:385` → use `lib_syms_for(pid, lib)` (dead code exists; one-line change).
2. Cluster transport discovery: read `streamParameters` RSI JSON for group/port, derive the VLAN
   from route/socket instead of `eth0.5`; remove the silent `42989` fallback.
3. Centralise config generation + cluster W/H + view-area boxes into one script/helper instead of
   four copies; make safe-area ratios fully proportional; preserve existing 1280×480 values.
4. Discover HMI java/tools paths from the live JVM (`/proc`); don't hardcode `/lge/hmi/jvm/...`.
5. Discover RSI/process names/ports (multi-screen-server, displaymanagement, maprenderer) from
   `/proc` sockets & cmdline; fail loudly when missing.
6. Use `command -v` for python/busybox helpers.

**P1 — medium (LG-train robustness; needs careful validation):**
- PPID signature scan / per-build table lookup (keep refuse-loudly guard).
- Seam library + callback symbol discovery from `/proc/maps` + dynsym pattern (C2/C3).
- Wheel renderer selection without hardcoded `kombi`; port discovery.
- SMACK labels read from `/proc` and optional (detect SMACK presence).
- Allocate/verify our RSI surface ID instead of fixed 3000; remove dead `NAVID`.

**P2 — structural / separate effort:**
- PREH port (delivery pipeline, RSI equivalent, installer carrier, HMI menu, CarPlay target RE).
- Installer activation-point discovery is partial at best; the signed carrier stays a hard dependency.
