# MIB3 CarPlay Cluster

Apple Maps on the VW Digital Cockpit Pro, rendered by CarPlay instead of the
car's own nav.

![Apple Maps on the instrument cluster](docs/images/cluster.JPG)

This is for the LG MIB3 head unit. Tested on versions R8830L and
R9410L. This mod has dynamic discovery of any necessary components and *should* be applicable to any **LG** head unit version. Specific versions have yet to be tested. 

**Preh** head unit support is coming very soon.

## Features

- Native Carplay Maps on your instrument cluster. (Apple Maps, Waze, Google Maps, etc.)
- Custom Settings Menu to toggle features. 
- Steering wheel control support for Zoom In and Zoom Out. 

## Install

You need a single-partition MBR/FAT32 USB stick.

```sh
git clone https://github.com/aslaniar/mib3-carplay-cluster.git
cd mib3-carplay-cluster
bash installer/build_usb.sh /path/to/usb
```

Once ready, plug the USB stick into your center console. Make sure Developer Mode is enabled. This requires an OBD Adaptation.

Once Developer Mode is enabled:

1. Hold **MENU** for about five seconds to enter Service Mode.
2. Go to **Software update / versions** → **Update**. The unit reboots into
   red Engineering Mode.
3. Pick the USB that is highlighted and start the update. 
4. Wait for the Summary screen (`MIB3OI_POST_SCRIPT OK`), then tap
   **Resume**. The head unit will then reboot.
5. Connect your phone and enjoy! :) 

## Uninstall

To uninstall, build an uninstall stick and run it through the same Service Mode update flow:

```sh
cd mib3-carplay-cluster
bash installer/build_usb.sh /path/to/usb --uninstall
```

## Custom Settings

Open `Vehicle → Settings → Instrument cluster`. You will see a new section labeled `Carplay Settings`.

- **Cluster map** toggles the cluster CarPlay map on or off. Turning it off gives
  the cluster back to the car's native map.
- **Guidance cards** chooses where Apple's guidance card appears on the cluster
  map: Off, Left, Center, or Right.
- **ETA card** toggles Apple's ETA card.

## How it works

CarPlay already supports a second, simpler display for the instrument cluster,
but the head unit never asks the phone for it. This mod makes the head unit
advertise that display, receives the phone's cluster video, and feeds it to the
instrument cluster in place of the car's own map. It also hides the car's
navigation text so it doesn't draw over the CarPlay map.

```text
iPhone
  │  CarPlay (main + cluster H.264 stream)
  ▼
carplay + mib3shim.so
  │  cluster stream          ┌─────────────────────┐
  ├──────────────────────────► mib3clusterstream   │
  │                          │  paced MPEG-TS/RTP  │──► instrument cluster
  │  session events          └──────────▲──────────┘
  ▼                                     │ bind / unbind
pathb_daemon.sh ── park / hand-back ──► multi-screen-server
  ▲
  └── config, pause / release / resume ── Carplay Settings

steering wheel ──► mib3wheel ── zoom ──► mib3shim.so
```

## Repo layout

```
installer/       USB builder and install/start/uninstall scripts
src/shim/        CarPlay interposer, stream receiver, nav-text gate, PPID patch
src/sender/      Path B MPEG-TS/RTP muxer and pacer
src/wheel/       steering-wheel maprenderer watcher
src/control/     supervisor, CLI, event bridge, delivery controller, discovery
src/inject/      ptrace + dlopen + GOT-slot injector
src/hmi/         Carplay Settings Java agent and watcher
bin/             pinned field-verified binaries and JARs
tools/           build helpers and analysis tools
tests/           host benches, fixtures, VM installer tests
```

## Building

The unit is aarch64 with glibc 2.23; the on-unit binaries are freestanding
(`-nostdlib`, Clang + LLD).

```sh
sh src/shim/build.sh                                      # bin/mib3shim.so
bash tools/build.sh                                       # mib3wheel + mib3clusterstream
HMI_JAR=/path/to/MIBHMI-STD.jar sh src/hmi/build.sh       # HMI agent + attach client
```

Changing a binary means updating its MD5 pin in `up.sh`,
`installer/build_usb.sh`, `installer/start_mod.sh`,
`src/inject/run_inject.sh`, and `src/control/push_kit.sh`.

## License

GPL-3.0, see [LICENSE](LICENSE).

Not affiliated with Volkswagen, LG, or Apple. 