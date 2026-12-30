# MIB3 CarPlay Cluster

Extend Apple CarPlay navigation onto the VW Digital Cockpit Pro instrument cluster alongside the centre screen — complete with a native **Carplay Settings** section inside **Vehicle → Settings → Instrument cluster** and a zero-exploit, zero-system-partition USB installer.

![](docs/images/cluster.JPG)

## Features

- **Cluster Apple Maps / CarPlay navigation** — advertises CarPlay's type-111 instrument cluster display, intercepts the H.264 stream, filters out the car's overlapping native nav-text bars, boosts the Maps cluster canvas via the PPID profile patch, and paces the MPEG-TS/RTP stream cleanly onto the cluster Ethernet bus.
- **Automatic takeover & hand-back** — one resident supervisor (`pathb_daemon.sh`) takes the cluster when CarPlay starts streaming and hands it back to the car's native map on disconnect.
- **Native "Carplay Settings" HMI menu** — appends a stock-styled **Carplay Settings** section to the bottom of **Vehicle → Settings → Instrument cluster** with:
  - **Cluster map:** master boolean toggle for the mod; when off the controls below are disabled and greyed out
  - **Guidance cards:** `Off` (map-only), `Left` (side-column turn card, left), `Center` (centred turn card), `Right` (side-column turn card, right)
  - **ETA card:** `On` / `Off` toggle
  - Settings apply live and **persist across reboots** in `/data/mib3carplay/state/`.
- **USB Factory-Update Installer (no Bluetooth exploit, no SSH, no `p19`/`/vw` edits)** — installs entirely to `/data/mib3carplay/` (~330 KB) and triggers via ISC `dhcpd`'s `on commit` hook on `/data/lge/wlan/dhcpd.conf` (validated with `dhcpd -t` and locked with `chattr +i`). Zero edits to system partitions and zero `FailureAction=reboot-immediate` services touched.

Tested on VW Arteon MIB3 (LG), train `MOI3_EU_VW_R8830L_MU0883` (`3G8919360AR`), and cross-checked on `MOI3_EU_VW_R9410L_MU1941` (`3G0919360TG`).

---

## Customer Installation (USB stick)

### Requirements
- VW LG MIB3 head unit with Digital Cockpit Pro (Ethernet cluster feed) and **Wireless CarPlay / Wi-Fi hotspot enabled**.
- A **single-partition MBR + FAT32** USB stick.
- A built release package from `installer/build_usb.sh` (contains `Data/`, `Meta/`, `fix_hw_partnumber.sh`, and `mib3carplay/`).

### Install steps (~2 minutes, stationary, engine off, ignition on)
1. Copy `Data/`, `Meta/`, `fix_hw_partnumber.sh`, and `mib3carplay/` to the **root** of your FAT32 USB stick (do not wrap them inside an outer folder).
2. Disconnect your phone and plug the USB stick into either console USB port.
3. **Hold the MENU button (~5 s)** → open **Service Mode** → **Software update / versions** → **Start update** (the unit reboots into the red Engineering Mode).
4. In red Engineering Mode: tap **Update** → **USB 1** (or **USB 2**) → select **`MOI3_EU_SE_E9400L`** (`1.940.2`) → tap **Start update**.
5. Wait a few seconds until the **Summary** screen appears (`MIB3OI_POST_SCRIPT  OK`) — the installer verifies `MANIFEST.md5`, stages `/data/mib3carplay/`, validates `dhcpd.conf` with `dhcpd -t`, and writes `INSTALL_OK.txt` + `INSTALL_REPORT.txt` onto the stick.
6. Pause ~3 seconds, then tap **Resume** (the unit reboots cleanly back to normal).
7. Unplug the USB stick — it is no longer needed. Connect your iPhone over Wireless CarPlay and open **Vehicle → Settings → Instrument cluster**, scroll to the bottom, and use **Carplay Settings** to enable **Cluster map**, choose guidance cards, and toggle the ETA card.

### Upgrading
Re-run the exact same USB install steps with a newer stick. Existing user settings in `/data/mib3carplay/state/` are preserved automatically.

### Uninstalling (100% clean revert)
1. Create an empty file named **`UNINSTALL`** at the root of the USB stick (next to `fix_hw_partnumber.sh`).
2. Run the exact same Service Mode → Software update → Summary → Resume walk.
3. The installer unlocks `/data/lge/wlan/dhcpd.conf`, restores your exact backed-up stock `dhcpd.conf`, deletes `/data/mib3carplay/`, and writes `UNINSTALL_OK.txt`.

*(If you have a root shell, you can also run `sh /data/mib3carplay/uninstall.sh` directly.)*

---

## Manual / RAM-only Bring-up (Developers)

If you already have a root shell on the head unit and want a RAM-only session without installing anything to `/data`:

```sh
sh up.sh
```

`up.sh` stages the pinned binaries into `/tmp/kit`, injects `mib3shim.so` into the live `carplay` process, sets `MIB3_SHIM_GATE=1` + all knobs, starts `pathbctl`, and attaches the **Carplay Settings** HMI menu. A reboot clears everything.

---

## Layout

```
installer/             customer USB REM installer, launch/start_mod/uninstall scripts,
                       and reproducible USB package builder (build_usb.sh)
up.sh                  one-command RAM-only bring-up (root required)
src/shim/              CarPlay interposer: type-111 advert, decrypt, nav-text gate, PPID patch
src/sender/            Path B sender: MPEG-TS/RTP muxer and byte-proportional pacer
src/wheel/             steering-wheel zoom tap (read-only RSI watcher)
src/control/           resident supervisor (pathb_daemon.sh), CLI (pathbctl), RSI handover
src/inject/            ptrace + dlopen + GOT-slot loader for live carplay
src/hmi/               "Carplay Settings" Java attach agent + persistent mode watcher
bin/                   pinned field-verified aarch64 binaries and Java 8 JARs
tools/                 analysis: PES/TS extraction, SPS dump, AU boundary checks, reports
tests/                 benches (navtext, ppid, pathb, daemon, events bridge, installer VM)
docs/                  architecture and refactor notes
```

---

## Building the USB Release Package

```sh
bash installer/build_usb.sh --carrier /path/to/signed-postscript-carrier
```

Outputs `installer/dist/stick/` (ready to copy to a FAT32 USB root) and `installer/dist/mib3-carplay-cluster-usb.zip`. Every binary/JAR MD5 pin, script syntax check (`sh -n`), carrier signature/checksum, and zero-SSH guard is verified before the archive is written.

## Building Binaries from Source

The head unit runs aarch64 glibc (≤ 2.23) without CRT (`-nostdlib`, Clang + LLD).
- Core binaries: `bash tools/build.sh`
- HMI menu JARs (requires JDK 8+ and the unit's `MIBHMI-STD-*.jar`): `HMI_JAR=/path/to/MIBHMI-STD.jar sh src/hmi/build.sh`
