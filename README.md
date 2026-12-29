# MPC Control Map

[![Latest release](https://img.shields.io/github/v/release/leirrhea/mpc-control-map?label=release&color=FF7A1A&style=for-the-badge&sort=semver)](https://github.com/leirrhea/mpc-control-map/releases/latest)
[![Platforms](https://img.shields.io/badge/MPC%20OS%203.11%2B%20%C2%B7%20Launcher%20app%20%C2%B7%20armv7%20%2B%20aarch64-2C2C32?style=for-the-badge)](#launcher-app-app)
[![CI](https://img.shields.io/github/actions/workflow/status/leirrhea/mpc-control-map/ci.yml?branch=main&label=tests&style=for-the-badge)](https://github.com/leirrhea/mpc-control-map/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-2C2C32?style=for-the-badge)](LICENSE)

[**⬇&nbsp;Download**](https://github.com/leirrhea/mpc-control-map/releases/latest) &nbsp;·&nbsp;
[**📖&nbsp;Launcher app**](#launcher-app-app) &nbsp;·&nbsp;
[**🏗&nbsp;Build**](#build) &nbsp;·&nbsp;
[**🧪&nbsp;Test console**](#test-console-virtual-midi--localhost-page) &nbsp;·&nbsp;
[**📦&nbsp;Install**](#install-launcher-app) &nbsp;·&nbsp;
[**☕&nbsp;Support**](https://buymeacoffee.com/leirrhea)

[Download the latest release](https://github.com/leirrhea/mpc-control-map/releases) — `control-map-0.2.1.zip`
(376209 bytes, sha256 `0e9d403f1f7b76c4bbc0b2b9bb305ed9b11f33fb63e14248e2cd7f62100faa63`). Needs MPC OS 3.11, the
Launchers enhancement, and the Open MPC Plugin Manager's display shim (`openmpc-pm-shim.so`, installed and
loaded by the Plugin Manager addin): the app draws its page through that shim and does not take over the
display itself.

A **non-VST2** on-device configurator for MPC OS 3.11: a mode-menu launcher app that maps MIDI CCs
to the Project Crossfader A/B and Q-Link 1–16 **at the same time**. "Apply" writes a controller script
(`MVCControlMap/mvccontrolmap.ini` + `.lua`) into `MPC Documents/Devices/`: the Crossfader on the
configured CC (`CROSSFADER_CC`, `mpc.force.crossfader.Move(value / 127)` via
`mappings.script.AddCCToScript`) and Q-Links 1–16 on the configurable base CC .. +15
(`QLINK_BASE_CC`, native `mappings.controlSurface.qlinks.AddAbsoluteCCToQLink(channel0, cc, index)`).
There is no target switching: every control is live at once, and no reload is needed when changing a
CC. Reload scripts only after Apply / changing the Q-Link base CC.

The launcher app (`app/`) is self-contained: it reads/writes the state and scripts itself (no MPC
addin, no HTTP), and listens to MIDI input with an ALSA sequencer client (libasound, dlopen) for its
LEARN button and live CC monitor. An earlier web-addin prototype is not part of this repository.

## Screenshots

MPC One+ / MPC OS 3.11.0.12 ? the launcher app with the default Q-Link base CC (22; Q-Links 1-16 = CC 22-37):

![MPC Control Map launcher app](docs/screenshots/control-map-app.png)

The Q-Link base CC is configurable, for example base 24 (Q-Links 1-16 = CC 24-39):

![MPC Control Map with Q-Link base CC 24](docs/screenshots/control-map-qlink-base.png)

The localhost MIDI Test Console (`test-console/`, not shipped in the app) sends CCs to test LEARN
and the live input panel:

![MPC Control Map MIDI Test Console](docs/screenshots/control-map-web-console.png)

## Layout

```
mpc-control-map/
  README.md, LICENSE
  app/                         mode-menu launcher app (tile + page drawn over MPC)
    src/cm_page.c, pmframe.h   page daemon: framebuffer UI, page protocol, state/script
                               generation, LEARN + ALSA sequencer MIDI monitor
    src/alsa_seq*.h            minimal ALSA sequencer ABI structs (libasound via dlopen)
    src/stb_truetype.h         TrueType text rendering (Titillium Web)
    fonts/*.ttf                Titillium Web Regular, SemiBold + Bold (OFL, same as Open MPC)
    run.sh, launcher.json      launcher entry + manifest (file32/file64); state.conf in folder
    install.sh, uninstall.sh   install from the release zip or this folder
    armv7/cm-page, arm64/cm-page, button.png
    tools/cm_touch.c, cm_probe test helpers for input.sock and the page protocol
  test-console/                virtual MIDI source + localhost test console (not shipped in the app)
    vmidi.c, page.html, run.sh, start.sh, build_vmidi.py, armv7/vmidi, arm64/vmidi
  build_app.py                 zig build-exe armv7 + aarch64 cm-page (pip install ziglang==0.13.0)
  package_app.py               builds dist/control-map-<version>.zip
```

## Launcher app (app/)

UI: Open MPC dark palette rendered with Titillium Web (stb_truetype): port picker, Crossfader MIDI
channel and CC (manual +/- or **LEARN**), **QLINK BASE CC −/+** (Q-Links 1–16 = CC base .. base+15;
bases whose 16-CC range contains the Crossfader CC are skipped), **APPLY**, **REFRESH**, a live
`MIDI INPUT` panel (last CC: channel, number, value + bar) and EXIT (the display shim's own area).
The sidebar carries an amber warning: "Reload restarts MPC: save your project first! Unsaved work is
lost."
Type sizes are tuned for the 1280×800 MPC screen viewed at arm's length: title 54 px, values 34–46,
buttons 25–28, card labels and status 20–21, sidebar 18–20, live panel label 16 / value 20.

- **Port list**: `MPC.settings` (`MidiDevices.Table`) + a fallback list + **live devices**: the ALSA
  monitor scans the MPC app's own sequencer client (`"MPC <version>"`, input ports = `WRITE`
  without `READ`) every 2 s and feeds those names (e.g. `JUCE Virtual MIDI Input 1`,
  `Control Map Test Out`, newly plugged controllers MPC discovers) into the picker; press
  REFRESH to re-read the list. Verified: 21 → 22 ports after REFRESH (live
  `JUCE Virtual MIDI Input 1`).
- **State** lives in `state.conf` next to the launcher (`channel`, `cc`, `qlink_base`, `port`;
  legacy `target` ignored); written on Learn/Apply and read on start/Refresh. Default when absent:
  `channel=1 cc=21 qlink_base=22 port=Pitch to MIDI`.
- **Apply** writes `mvccontrolmap.ini` (single `input=<port>` line) and `mvccontrolmap.lua` directly
  into `<root>/MPC Documents/Devices/MVCControlMap/`. Reload scripts after Apply: toggle
  **Preferences > Enhancements > UNVERIFIED CONTROLLER SCRIPTS** off/on, or restart MPC (save your
  project first). **Q-Links must be in Project mode**: in Q-Link Edit press `QLINK-MODE-PROJECT`
  (after an MPC restart it comes back in Screen mode; unassigned Q-Links ignore SetPosition).
- **MIDI monitor** (pthread): opens an ALSA sequencer input client `Control Map` (`libasound.so.2`
  via dlopen, minimal seq ABI structs), subscribes with `snd_seq_connect_from` to every port that
  has `READ|SUBS_READ` (hardware/kernel MIDI port, external controllers, virtual MIDI ports).
  Client ids are re-scanned every 2 s so unplug/replug works. Events are filtered to subscribed
  sources (MPC also auto-subscribes its own output port to any new client; that off-bound feed is
  ignored). LEARN arms the next CC event to set channel + CC number.
- Runs `cm-page` with `CM_FONT_DIR`/`CM_STATE` exported from `run.sh`; stops the Plugin Manager page
  daemon while active and restores it on exit. Shown over MPC by the loaded Plugin Manager display
  shim (`openmpc-pm-shim.so`). No VST2, no LD_PRELOAD of our own.

## Build

```
python -m pip install ziglang==0.13.0
python build_app.py                        # app/armv7/cm-page and app/arm64/cm-page (+ tools/cm_touch)
cd test-console && python build_vmidi.py   # optional: the test console's vmidi (Debug build)
```

## Packaging

- Releases: [github.com/leirrhea/mpc-control-map/releases](https://github.com/leirrhea/mpc-control-map/releases)
  (`v0.2.1`: `control-map-0.2.1.zip`, 376209 bytes, sha256
  `0e9d403f1f7b76c4bbc0b2b9bb305ed9b11f33fb63e14248e2cd7f62100faa63`), with the live-port discovery and
  Q-Link base CC changes.
- `python package_app.py [version]` builds `dist/control-map-<version>.zip` containing `control-map/`
  with `install.sh`, `uninstall.sh`, `launcher.json`, `button.png`, `run.sh`, `fonts/`,
  `armv7/cm-page`, `arm64/cm-page`. On the MPC: `unzip control-map-0.2.1.zip` then
  `sh control-map/install.sh` (copies to `/storage/Launchers/control-map`, keeps an existing
  `state.conf`, otherwise writes defaults `channel=1 cc=21 target=0 qlink_base=22 port=Pitch to MIDI`).
  Verified on the device by unzipping and installing to a temporary directory (files, exec bits,
  md5 of both binaries and default state.conf correct).
- Test console: `test-console/start.sh` (run on the MPC after copying the folder to
  `/storage/control-map-test`) copies files and starts the transient `cm-vmidi` unit; `/etc` is
  read-only on MPC OS 3.11 so no persistent systemd unit (re-run after reboot).

## Install (launcher app)

1. Download `control-map-0.2.1.zip` from [Releases](https://github.com/leirrhea/mpc-control-map/releases),
   `unzip` it on the MPC (or copy `app/` over), then run `sh control-map/install.sh` (copies to
   `/storage/Launchers/control-map`, keeps an existing `state.conf`, otherwise writes defaults
   `channel=1 cc=21 target=0 qlink_base=22 port=Pitch to MIDI`).
2. Enable the official Launchers enhancement (`Preferences > Enhancements`) and make sure the Open MPC
   Plugin Manager's display shim (`openmpc-pm-shim.so`) is loaded — the **Control Map** tile appears
   in the Mode menu, and the app draws its page through that shim.
3. No MPC addin, no `LD_PRELOAD` hook of its own: the app writes the controller script and listens to
   ALSA MIDI itself. In Q-Link Edit press `QLINK-MODE-PROJECT` to assign the Q-Links; after an MPC
   restart Q-Link Edit returns to Screen mode (unassigned Q-Links ignore SetPosition). Save your
   project before reloading controller scripts, as reloading restarts MPC.

## Test console (virtual MIDI + localhost page)

`test-console/` is the test rig for the Control Map app without physical hardware:

- `vmidi.c` (armv7 + arm64 build in `test-console/armv7/`, `arm64/`) — a small daemon on the MPC:
  creates an ALSA sequencer source client **Control Map Test** / port **Out**; MPC discovers it like
  an external controller and exposes it as the MIDI input **Control Map Test Out**. An embedded
  HTTP server on `127.0.0.1:6732` serves the console page and `POST /api/cc` (JSON `channel`, `cc`,
  `value`), which sends a real MIDI CC event to subscribers (the MPC device port and the Control Map
  app's monitor/LEARN).
- `page.html` — the localhost console: shows the app's current configuration (`state.conf` port /
  channel / CC / `qlink_base`), the generated `.ini` input line and `.lua` handler line (polled from
  the device), a **Crossfader** slider (configured CC) and a **Q-Links 1–16** grid of sliders (live
  CC labels from `QLINK_BASE_CC`; all live at once), a **Raw MIDI CC** sender (channel 1–16, any
  CC/value), a sent log, a **Debug log** card and the two-step **Confirm reload** pill with the
  unsaved-progress warning.
- `run.sh`, `build_vmidi.py` (Zig; use `-O Debug`: Zig armv7 release builds of this minimal
  dlopen/seq program crashed at load, Debug and ReleaseSafe cm-page run fine).

Deploy / start on the MPC (test only, not persistent across reboot):

```
scp test-console/* (page.html, run.sh, armv7/vmidi, arm64/vmidi) -> /storage/control-map-test/
ssh root@<mpc> systemd-run --unit=cm-vmidi --collect \
    --property=WorkingDirectory=/storage/control-map-test \
    --setenv=CM_VMIDI_DIR=/storage/control-map-test /bin/sh /storage/control-map-test/run.sh
```

Reach the console from the PC: `ssh -N -L 16732:127.0.0.1:6732 root@<mpc>` (after a device reboot reopen
the tunnels, e.g. one ssh with `-L 16720:…6720 -L 16730:…6730 -L 16731:…6731 -L 16732:…6732`),
then open **http://127.0.0.1:16732/**.

Console API: `GET /api/state` (app state + generated script + `qlinkBase`, `needsReload`,
`reloading` flags), `POST /api/cc` (send CC), `POST /api/reload` (explicit, user-triggered: restart
the MPC app in the background so the script runner reloads controller scripts; the MPC comes back
on its Select Project screen within ~15 s), `GET /api/debug` (ring buffer of the last 80 events,
newest first, with a `reloading` flag) and `POST /api/log` (UI lines). `POST /api/target` is a
legacy endpoint kept for compatibility; the console UI no longer switches targets (Crossfader and
Q-Links are live together). `needsReload` is detected by comparing an FNV hash of the current `.lua`
with the hash captured at the last successful reload and is persisted with the legacy target fields
in `/storage/control-map-test/status.conf` across vmidi restarts. The page shows an amber banner
saying the written script is not loaded on the MPC yet, and the reload pill asks for confirmation
(unsaved project progress will be lost).

**Default CC map (all controls at once, no target switching / no reload between controls):**
the generated script registers **Crossfader on the configured CC** (`CROSSFADER_CC`, default 21)
via `mappings.script.AddCCToScript` + `HandleMIDICC`, and **Q-Link 1–16 on the configurable base
CC .. +15** (`QLINK_BASE_CC`, default 22, editable in the app with the **QLINK BASE CC −/+**
buttons; bases whose 16-CC range contains the Crossfader CC are skipped, and changing the
Crossfader CC into the range re-picks a free base, stored as `qlink_base` in `state.conf`) through
MPC's native Q-Link CC mapping:
`mvccontrolmap.mappings.controlSurface.qlinks.AddAbsoluteCCToQLink(channel0, cc, qlinkIndex)` (0-based
channel/QLink; found by probing on the device — argument order is channel0, cc, qlinkIndex;
`IsQLinkMappedAbsolute(i)` confirms the mapping, `SetQLinkFineAdjust`/`AddInfiniteCCToQLink` also
exist). `AddCCToScript` only keeps one CC per script (repeated calls overwrite; the last CC is the
only one that fires), which is why Q-Links use the native mapping. **Q-Links must be assigned in
Project Q-Link mode**: in Q-Link Edit press `QLINK-MODE-PROJECT` (Project 1 assigns Q-Link 1–16,
e.g. Q-Link 1 = Out 1/2 Volume, Q-Link 8 = Out 7/8 Pan). After an MPC restart Q-Link Edit comes back
in Screen mode (unassigned Q-Links ignore SetPosition) — press `QLINK-MODE-PROJECT` again.
Verified simultaneously and without any reload: CC 22 → Q-Link 1 (+6.00 dB / -INF / 0.00 dB),
CC 29 → Q-Link 8 pan, CC 21 → Crossfader B / A (`_probe/native_cc22_127.png`, `native_cf_127.png`,
`native_q8_127.png`). Q-Link base CC editing verified too: set base 24 in the app (−/+ → 24,
APPLY, reload) → `ready ... qlinks=CC24-39`, website grid followed to CC 24–39, CC 24 drove
Q-Link 1 (+6.00 dB / 0.00 dB) while CC 21 still drove the Crossfader; restored to base 22
(`_probe/app_qbase22.png`, `app_qbase24.png`, `qbase24_q1_127.png`).

The website shows a **Crossfader** slider (configured CC) and a **Q-Links 1–16** grid of 16
sliders (each shows its CC); all are live at the same time. **Reload MPC scripts now** is a
two-step confirmation and explicitly warns that restarting the MPC app discards unsaved project
progress (save your project first); it is only needed when the script itself changes (e.g. after
APPLY in the app — detected by a hash of the `.lua` compared with the hash captured at the last
successful reload).

The Control Map app's port list includes `Control Map Test Out` (fallback entry) so it can be
selected directly. Saved state for testing: `port=Control Map Test Out, channel=16, cc=21,
target=0`; the script is written for that input.

Verified end-to-end on the MPC (after the UNVERIFIED CONTROLLER SCRIPTS toggle and after a clean
`systemctl restart acvs` with the old addin unloaded; the target-switch notes below are from before
the simultaneous default-CC-map change):

- Console CC → app live `MIDI INPUT` panel (`ch 16 CC 33 100`); **LEARN** captured `ch 1 · CC 48 ·
  69` and `ch 16 · CC 21 · 127` from the console; APPLY wrote `input=Control Map Test Out` + Lua.
- **Project Crossfader**: mapped slider / `/api/cc` value 127 → handle at **B**, 0 → **A**, 64/96
  → intermediate positions (verified on MPC's Q-Link Edit > CROSSFADER page: `_probe/final_cf_127.png`,
  `final_cf_0.png`).
- **Q-Link 1**: switch the Q-Link Edit page to Project mode (`QLINK-MODE-PROJECT` hardware button;
  Project 1 has Q-Links assigned by default, Q-Link 1 = Out 1/2 Volume) → value 127 → **+6.00 dB**
  and full ring; 0 → **-INF dB** and empty ring (`_probe/ql_proj_127.png`, `ql_proj_0.png`).
  On an unassigned Q-Link (Screen mode / no parameter) `SetPosition` + `GetPosition` reads back 0,
  so the target only shows an effect once the Q-Link is assigned to a parameter.
- MPC Lua API (from `/usr/bin/MPC` strings): `mpc.controlSurface.qlinks[i]` is a 0-based table of
  16 knobs (`qlinks.GetNumQLinks()`, `Touch()`, `fineAdjust(delta, fine)`, `SetPosition(0-127)`,
  `GetPosition()`, `SetValue(un-normalised float)`, `GetValue()`, read-only `TargetName`,
  `ValueString`). The generated Q-Link handler calls `qlinks[TARGET - 1].SetPosition(value)`.
- Console-driven target switching (`POST /api/target` + `POST /api/reload`): Q-Link 1 written and
  reloaded from the website (127 → +6.00 dB, 0 → -INF dB), then switched back to Crossfader.
- **Full device reboot** (`systemctl reboot`): MPC boots without the prototype addin (reverted
  `launch.sh` persists), PM display shim present, script autoloads for `Control Map Test Out`
  (`mvccontrolmap: ready channel=16 cc=21 target=0`), launcher/state persisted. After the reboot the
  transient `cm-vmidi` unit and the SSH tunnels were restarted; crossfader from the console verified
  again (127 → B, 0 → A, `_probe/boot_cf_127.png`).
- vmidi log `/tmp/cm_vmidi.log`; device folder `/storage/control-map-test/` (`vmidi`, `page.html`,
  `run.sh`, `armv7/`, `arm64/`). The daemon is a transient unit (`cm-vmidi`), restart it after a
  reboot; the SSH tunnel on PC port 16732 must be re-opened if it drops.
- Note: reloading controller scripts from outside the MPC UI requires an MPC app restart (toggling
  UNVERIFIED CONTROLLER SCRIPTS also works); restarting `az01-script-runner` alone does not reload
  the Lua scripts.

## Verified so far (on MPC One+, MPC OS 3.11.0.12)

- Tile in the Mode menu, page drawn over the running MPC (Plugin Manager display shim), precondition
  checks, Apply, EXIT with a real touch (PM daemon restored).
- Direct state/script path (no addin): port list = 20 names from `MPC.settings`; `state.conf` in the
  launcher folder; Apply writes `mvccontrolmap.{ini,lua}` into
  `/storage/MPC Documents/Devices/MVCControlMap/` (crossfader + Q-Link Lua variants generated;
  crossfader moving on the MPC was verified end-to-end with the same script).
- ALSA sequencer monitor: subscribes to `READ|SUBS_READ` ports (`16:0`, `16:2`, `128:0`, `129:2`,
  `129:3`, and a temporary test source client "CM Test Source"); live panel shows
  `ch 16 CC 33 v100` + bar; **LEARN** captured `ch 1, CC 48 (val 69)`, updated `state.conf`, then a
  second LEARN captured `ch 16, CC 21 (127)`; Apply regenerated the script. Event filter ignores
  MPC's own auto-subscribed outbound port ("Control Map In").
- After `systemctl restart acvs`: MPC runs with the prototype addin **fully unloaded** (no process
  maps `mpc_control_map.so`), the Plugin Manager display shim is still present, the launcher tile
  still works from the Mode menu and the script loads for `Control Map Test Out`
  (`mvccontrolmap: ready channel=16 cc=21 target=0`).
- Test tools (not shipped in the app): `test-console/vmidi` (virtual MIDI source + localhost
  console, see above); `/tmp/seqsend` user seq client; `/tmp/cm_touch` page touch injector.
- Not yet: real hardware controller plugged in (monitor/controller path verified with the virtual
  MIDI source instead); automatic script reload after Apply (toggle/restart needed); packaging;
  aarch64 device test.
