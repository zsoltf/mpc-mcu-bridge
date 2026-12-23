# MPC MCU Bridge for Stock MPC 3.11

`MPC MCU Bridge` brings Mackie Control Universal (MCU) mixing and transport to stock MPC 3.11 on Standalone hardware and macOS Desktop. It uses Akai's official Lua controller script API, Standalone Launchers, and a user-space MIDI Pitch Bend bridge. It does not modify MPC firmware or system files.

## Profiles and Hardware Mode

Set your control surface to Mackie Control (`MC`) mode before connecting it. Do not run another controller script or MIDI Learn mapping on the same MCU port at the same time.

- `xtouch` (auto-selected for `X-Touch INT` on macOS and `X-TOUCH_INT` on Standalone): full 9-fader motorized mixing, touch suppression, 8 V-Pots with rings, 2x56 LCD text, 7-segment bar/beat/tick display, and X-Touch RGB scribble strip colors. The bridge ignores `X-Touch EXT` and `X-TOUCH_EXT` by default.
- `generic` (auto-selected when you configure a custom port name): standard MCU faders, V-Pots, buttons, LEDs, 2x56 LCD, and 7-segment display with fader echo enabled and X-Touch RGB SysEx disabled.
- `xtouch-mini` (auto-selected for `X-TOUCH MINI`): non-motorized master fader scaling (`16256` to `16383`), 8 V-Pots with rings, supported Mini button LEDs, and motor/LCD/RGB output suppressed.

## Standalone Setup (Gen2, Live III, and Gen1)

Both static Linux binaries (`aarch64` for Gen2 / Live III and `armhf` for Gen1) ship inside the same launcher folder. `launch.sh` selects the matching binary automatically and stages it in `/tmp/mpc-mcu-bridge/` so `noexec` USB and SD drives work.

1. Copy `Launchers/MPC MCU Bridge` and `Launchers/MPC MCU Stop` into a `Launchers` folder at the root of a USB drive, SD card, or internal `User` drive (`MPC Documents/Launchers/`).
2. Open `Preferences > Enhancements` and enable `Enable Enhancements` and `Launchers`.
3. Open `Menu`, swipe to the last page, and tap `MCU Bridge`. On first run, the launcher installs `mpcMcuBridge.ini` and `mpcMcuBridge.lua` into `MPC Documents/Devices/MPC MCU Bridge/` and starts the `MPC MCU Bridge` MIDI port.
4. Open `Preferences > Enhancements` and enable `Unverified Controller Scripts` so MPC loads the newly installed script. On future boots all three settings stay saved, so you only tap `MCU Bridge` after powering on. (If you later update the script while `Unverified Controller Scripts` is already enabled, toggle `Unverified Controller Scripts` OFF and ON once to reload it.)
5. Open `Preferences > MIDI / Sync` and keep `Track`, `Global`, and `Control` OFF on both your physical MCU ports (such as `X-TOUCH_INT` and `X-TOUCH_EXT`) and `MPC MCU Bridge Port 1`.
6. Tap `MCU Stop` in `Menu` whenever you want to stop the background bridge process.

For a generic MCU surface or custom port name on Standalone, create `Launchers/MPC MCU Bridge/config.ini`:

```ini
port=My MCU Port
profile=generic
```

Tap `MCU Bridge` again to restart the bridge with the updated configuration.

## macOS Desktop Setup (`MPC 3.11`)

`mpc-mcu-bridge-macos` is a universal (`arm64` and `x86_64`) CoreMIDI bridge that exposes the `MPC MCU Bridge` virtual MIDI port to `MPC 3.app`.

1. Clear macOS Gatekeeper quarantine on the extracted `macOS` folder:

```sh
xattr -dr com.apple.quarantine macOS
```

2. Install `mpcMcuBridge.ini` and `mpcMcuBridge.lua` into `~/Library/Application Support/Akai/MPC 3/Devices/MPC MCU Bridge/`:

```sh
./macOS/install-macos.sh
```

3. Start the CoreMIDI bridge and leave it running while using `MPC 3.app`:

```sh
./macOS/mpc-mcu-bridge-macos
```

For a non-default MCU device, pass `--port "<Port Substring>" --profile generic` (or `xtouch` / `xtouch-mini`).

4. Open `MPC 3.app`. If `MPC 3.app` was already running when you installed the script, select `Tools > Reload Controller Scripts`.
5. Open `Preferences > MIDI / Sync` and keep `Track`, `Global`, and `Control` OFF on both your physical MCU ports (such as `X-Touch INT` and `X-Touch EXT` on macOS) and `MPC MCU Bridge`.

To remove the installed macOS controller script later, run `./macOS/install-macos.sh --uninstall`.

## Supported Controls

- Track banking: `Drum`, `Keygroup`, `Plugin`, `Audio`, `MIDI`, and `CV` tracks in `normalTracks` order (`Clip` tracks excluded). `BANK < / >` shifts by 8 tracks. `CH < / >` shifts by 1 track.
- Master fader: Strip 9 controls Volume on the first `Output` track in `masterTracks`.
- Channel strips 1-8: Motorized Volume faders with touch suppression (`104-112`), V-Pot encoders with push reset and LED rings, `REC ARM`, `SOLO`, `MUTE`, and `SELECT`. `MIDI` tracks support Volume (`0-127`), Mute, Solo, RecArm, and Select. `CV` tracks occupy an inactive mixer slot so bank alignment stays predictable.
- Assignment and Flip: `PAN` (`42`) assigns V-Pots to Pan (push resets to center). `SEND` (`41`) cycles `Send 1` through `Send 4` (push resets to `0.0`). `FLIP` (`50`) swaps channel faders and V-Pots between Volume and the active V-Pot parameter.
- Displays: 2x56 LCD shows compacted 6-character track names on Row 0 and `VolumeDB` (`-INF` to `+6.00`), Pan, or Send level on Row 1. X-Touch RGB scribble strips follow track colors on `xtouch`. The 7-segment display shows assignment (`PN`, `S1-S4`) and playhead bar, beat, and tick.
- Transport and utilities: `PLAY`, `STOP`, `REC` (`SHIFT+REC` toggles Overdub), `CYCLE` (Loop), `REW` and `FF` (bar step), `CLICK` (Metronome), `UNDO` (`SHIFT+UNDO` triggers Redo), and Jog wheel (`SHIFT` or `SCRUB` selects fine step).

## Known Limits in MPC 3.11

- No VU level meters, plugin or insert parameter pages, Q-Link pages, or Drum Pad mixer mode. Stock MPC 3.11 does not expose those properties in the Lua controller script API.
- `SELECT` uses `mpc.tracks.SetCurrentTrack` by track name. If two tracks have the exact same name, MPC selects the first matching track. Keep track names unique for unambiguous `SELECT` targeting.
- Bar/beat/tick display assumes 4/4 (`960` pulses per beat) because sequence time-signature numerator and denominator are not exposed to Lua in MPC 3.11.
- Automated bridge and script checks cover the `generic` and `xtouch-mini` profiles, which remain physically untested on third-party hardware.

## Troubleshooting and Logs

- Standalone writes a size-capped log (`64 KiB` maximum, with one `.1` backup) to `Launchers/MPC MCU Bridge/mpc-mcu-bridge.log`, or `/tmp/mpc-mcu-bridge/mpc-mcu-bridge.log` on a read-only launcher drive.
- Each Standalone startup logs the detected CPU architecture, bridge client ID, and full ALSA MIDI port inventory so you can inspect exact port names if a controller does not auto-connect.
- On macOS, run `./macOS/mpc-mcu-bridge-macos --log /tmp/mpc-mcu-bridge.log --verbose` to inspect discovered CoreMIDI source and destination names.
- If faders or buttons trigger synth notes or unexpected MPC actions, re-check `Preferences > MIDI / Sync` and confirm `Track`, `Global`, and `Control` are OFF on both the physical MCU ports and `MPC MCU Bridge`.

## Building from Source

Prebuilt binaries ship in the release archive on the GitHub Releases page. Use the scripts below only when you modify the C or Lua source files.

- `./build.sh` compiles the host C core test, universal macOS CoreMIDI binaries (on macOS with Xcode Command Line Tools), and static `armhf` and `aarch64` Linux binaries (via Docker and `Dockerfile`) into `./package/`.
- `./check.sh` runs the C unit tests, Lua 5.4 controller script tests, static ELF and QEMU self-tests, launcher tests, and macOS CoreMIDI loopback checks.
- `./build-release-zip.sh` packages and verifies `./dist/mpc-mcu-bridge-<version>.zip` and `./dist/SHA256SUMS`. Packaging the multi-platform release archive requires macOS with Xcode Command Line Tools and Docker to build both the universal macOS binary and the static Linux binaries.
