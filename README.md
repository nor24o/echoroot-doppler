# echoroot-doppler

An Amazon Echo of the first generation (`SK705DI` / `doppler`, 2016 or earlier)
that runs without Amazon: a local, self-upgradable voice satellite and multi-room
audio speaker for [Home Assistant](https://www.home-assistant.io/).
The wake word is recognised on the Echo, the LED ring behaves like the
original, and speech goes to and from a Home Assistant on your own network.

This repository (`nor24o/echoroot-doppler`) builds on
[`crimeofheart/echoroot2026`](https://github.com/crimeofheart/echoroot2026),
[`pzbitskiy/echoroot2026`](https://github.com/pzbitskiy/echoroot2026), and
André Hentschel's original [`echoroot`](https://gitlab.com/AndreRH/echoroot).

### Added in `echoroot-doppler` (`v0.2.0` – `v0.5.0`)
- **Classic Bluetooth 3.0 Room Presence Detection (`v0.5.0`)** — uses the Echo
  1st Gen's `AR3002` Classic BT 3.0 radio (`hcitool con/name` + `l2ping`
  fallback on a dedicated background thread) to track up to 4 phones, watches,
  or laptops by BT MAC address **even when non-discoverable**, exposing native
  Home Assistant `presence` `binary_sensor`s (`BT Presence (Any)`, per-device
  `BT Presence 1..4`), `BT Presence Names`, `BT Presence scan` switch, and a
  1-click nearby BT discovery & management card in the Web UI.
- **Wi-Fi Fallback Captive Portal (`v0.4.0+`)** — if `wlan0` loses Wi-Fi for
  90 seconds (or on **5× rapid Action button press** / Web UI), the Echo opens
  an `Echo-Setup-XXXX` hotspot (`192.168.4.1`) using its built-in
  `wpa_supplicant` AP mode, `dnsmasq`, and `iptables` port `80 → 8080` redirect
  with automatic phone/OS captive portal detection, cached Wi-Fi scan results,
  and 10-minute auto-retry back to saved Wi-Fi.
- **Direct LP5523 Hardware LED Ring Engine (`v0.3.0` – `v0.4.1`)** — hardware
  `0–100%` global brightness via LP5523 `led_current`, direct 24-bit solid RGB
  (`SIGSTOP`/`SIGCONT` on `ledd` so `ledd`'s background loop never overwrites
  solid colors, resuming instantaneously for voice animations/alarms), Night
  Mode, per-state animation overrides, and an RGB + brightness + effects
  `LED Ring` `light` entity in Home Assistant.
- **Bluetooth LE Proxy (auto-gated by hardware HCI version, `v0.4.0+`)** — raw
  Linux HCI BLE advertisement proxy (`BluetoothLERawAdvertisementsResponse`) for
  BT 4.0+ controllers (`hci_version >= 6`); automatically detects and cleanly
  disables on stock Echo 1st Gen `AR3002` (`hci_version = 5`, Classic BT 3.0 +
  HS only, which rejects BLE `OGF 0x08` commands in silicon).
- **Expanded Home Assistant Integration (`v0.3.0` – `v0.3.1`, 26–28 entities)**
  — native `LED Ring` light, `Night mode`, `LED brightness`, `Microphone gain`,
  `Voice ducking`, `Even volume`, `Wake chime`, `Wake word`, `Idle LED pattern`,
  `Test chime`, `Restart satellite`, `Reboot Echo`, `Firmware` OTA `Update`
  entity, and `Media player` with **`MP_BROWSE_MEDIA` (`1 << 17`)** support for
  Home Assistant `2026.x` Media & Radio Browser.
- **Built-in Web UI (`http://<echo>.local:8080`)** — manage Wi-Fi, Home Assistant
  allowlist IP, wake word, volume, hardware mic mute, RGB ring color/brightness,
  Night Mode, 93 stock earcon sounds with live preview, Sendspin pairing, local
  alarms, LED ring studio (~200 animations), opt-in room audio monitor,
  AirPlay/Snapcast, NTP clock sync, raw `/etc/echo-satellite.conf` editor, live
  logs, and 1-click OTA updates from any browser with zero SSH required.
- **OTA Self-Updates + NTP Sync + Automatic Rollback (`v0.2.0` – `v0.3.0`)** —
  `/etc/init.d/S45ntp` + `ensure_clock_sane()` fix TLS verification on boot
  (no RTC on Echo gen1), pulling `manifest.json` from GitHub Releases, verifying
  SHA-256 and ARM32 ELF headers, backing up `.prev`, and rolling back
  automatically in `S60satellite` after 3 failed trial starts.
- **Standalone Local Alarms** — one-shot and recurring weekday alarms persisted
  in `/etc/echo-satellite.alarms` (work offline even if Home Assistant is down).
- **Opt-In Room Audio Monitor** — live 16 kHz WAV stream over HTTP, off by
  default, synced with a Home Assistant `Room monitor` switch and hard-gated off
  whenever the hardware mic-mute button is active.
- **AirPlay (`shairport-sync`) & Snapcast (`snapclient`) Multi-Room Extras** —
  cross-compile recipes and init scripts in [extras/README.md](extras/README.md)
  routing into PulseAudio `lab126-sink` so hardware echo cancellation keeps
  working over music.
- **Reusable Conversion Kit & Field Guide** — annotated 18-pad debug pinout
  photo, 1-bit & 4-bit wiring guide, parametric 3D-printable OpenSCAD pogo-pin
  jig (`kit/pogo-jig.scad`), safety-checked one-step eMMC installer
  ([kit/README.md](kit/README.md)), and complete post-install / HA `2026.9`
  setup guide ([POST_INSTALL.md](POST_INSTALL.md)).

## AI disclaimer

SD card 1-bit mode, satellite service, documentation are Fable 5.2 - assisted.

## What it does

- "Alexa, what time is it", "Alexa, start a 4 minute timer", "Alexa, turn off
  the kitchen fan": answered by Home Assistant through the Echo's speaker.
  The wake word can also be "Computer", "Echo" or "Amazon".
- The ring shows listening, thinking, speaking, errors, a ringing timer and
  the muted microphones with the original animations.
- The mute button and the volume ring work as on the original. The action
  button starts a request without the wake word and stops an answer or a
  ringing timer.
- Home Assistant can make the Echo speak or play a sound (announcements,
  media player), sees and sets the microphone mute, and sees and stops a
  ringing timer.
- Speech-to-text, text-to-speech and an optional language model run on
  machines of your own.

## How it works

The system is a hybrid. Amazon's kernel (2.6.37), DSP firmware, wake-word
engine and its audio, LED and button daemons stay. A newer base system from
Buildroot replaces the rest, and one small C daemon, the satellite, replaces
the Alexa client.

```
mics -> ADCs -> audioproxyd -> DSP (beamforming + echo cancelling) -> /BMicsOut.shm
                                                          |
                              asrd (Amazon wake word) ----+---- echo-satellite
                                   | FoundKeyword              |  ESPHome native API
                                   +---------------------------+------> Home Assistant
                                                               |         STT -> intents/LLM -> TTS
speaker <- DSP <- /QSpeakerIn.shm <- PulseAudio lab126-sink <--+
LED ring <- ledd <- Pattern (D-Bus) <--------------------------+
buttons -> buttond -> button signal (D-Bus) ------------------->+
```

What the satellite reuses from Amazon's software:

| Function | Interface | Notes |
|---|---|---|
| Microphones | `/BMicsOut.shm` through `libshmbuffer.so` | 16 kHz mono, already beamformed and echo-cancelled by the DSP. A ring of about 65 s; the read position can be set, so streaming starts exactly where the wake word ended |
| Wake word | `asrd` with `libpryon.so`, D-Bus signals | Models for Alexa, Computer, Echo and Amazon. Runs with no other Amazon service and no network |
| Speaker | PulseAudio `lab126-sink` | Also the echo canceller's reference signal |
| LED ring | `ledd`, property `Pattern` | About 200 stock animations in `/usr/local/etc/ledd` |
| Buttons, volume ring | `buttond`, `audioCtrl` | Action button, mute (a hardware cut of the microphones), volume |

Why this shape:

- No open firmware exists for this Echo. Mainline Linux has a device tree for
  it but no microphone support and no driver for the DSP, and software
  beamforming is far too slow on its CPU. The DSP is only reachable on the
  stock kernel.
- Kernel 2.6.37 limits glibc to 2.23, so current Python, Go and Rust programs
  do not run. The satellite is therefore written in C and built with the
  Buildroot toolchain of this repository.
- Home Assistant's ESPHome integration gives a device timers, announcements
  and streamed answers. The satellite speaks that protocol, so Home Assistant
  needs nothing installed for it.

## Documentation

Getting an Echo running, in this order:

| Document | Content |
|---|---|
| [page/CIRCUIT.md](page/CIRCUIT.md) | What you need and how to wire the SD card and the serial port to the Echo's debug pads |
| [BUILD.md](BUILD.md) | Building `sdcard.img` in Docker, what the build depends on, how to add software to the image |
| [page/SETUP.md](page/SETUP.md) | Overview of the software: writing the card, login, WiFi, backup, the satellite's one setting, Bluetooth, MPD |
| [mmc/README.md](mmc/README.md) | Booting from the card in 1-bit mode, for wiring that cannot carry fast transfers |
| [INSTALL.md](INSTALL.md) | The whole sequence with its checks: satellite, Home Assistant, install to internal storage, a bootloader that starts without a serial cable |
| [POST_INSTALL.md](POST_INSTALL.md) | Real-hardware post-install field guide: read-only 1-bit SD recovery, NTP/OTA TLS fix, LP5523 RGB LEDs, Home Assistant `2026.9` + Gemini + Radio Browser setup |

Voice:

| Document | Content |
|---|---|
| [page/VOICE.md](page/VOICE.md) | Voice input and output on the Echo: the satellite, and the original Porcupine tools |
| [satellite/README.md](satellite/README.md) | The satellite daemon: configuration, behaviour, entities in Home Assistant, interfaces to Amazon's daemons, tests |
| [ASRD.md](ASRD.md) | Amazon's wake-word engine: how to run it alone and how it reports results |

Home Assistant side:

| Document | Content |
|---|---|
| [HA.md](HA.md) | How the satellite fits into Home Assistant: timers, announcements, streamed answers, commands without a language model, latency settings |
| [ha/README.md](ha/README.md) | Speech-to-text and text-to-speech services on your own machine, with measurements |
| [ha/LLM.md](ha/LLM.md) | Spoken questions answered by a local language model under llama.cpp, behind trigger words |
| [HA-ASSIST-DEBUG.md](HA-ASSIST-DEBUG.md) | Finding out what Home Assistant understood, without speaking to the Echo |

Background:

| Document | Content |
|---|---|
| [page/README.md](page/README.md) | The original author's account of how the project came about |

## Repository layout

| Path | Content |
|---|---|
| `rootfs/` | Fetches Amazon's firmware packages, builds the Buildroot base system and merges both |
| `u-boot/`, `x-load/` | Bootloaders (U-Boot is a submodule, X-Loader a prebuilt binary) |
| `sdcard/` | Assembles the card image |
| `mmc/` | Patch and script for the 1-bit card boot |
| `satellite/` | The Home Assistant satellite and its tests |
| `voice/` | The original Porcupine demos (Porcupine is a submodule) |
| `ha/` | Speech services, the trigger-word gate and service files for the Home Assistant side |
| `docker/` | The build container |
| `page/` | The original project page |

## Open points

- `asrd` is a closed binary from 2020 that links Amazon's download and
  metrics libraries. It opened no internet connection under emulation; this
  has not been confirmed on the device.
- The connection between Home Assistant and the Echo is not encrypted. The
  satellite restricts clients by address instead (`allow`).
- Amazon's package server is the one input of the build that cannot be
  replaced. Keep a copy of `rootfs/dl`; see BUILD.md.

## References

- Original project: <https://gitlab.com/AndreRH/echoroot>, <https://andrerh.gitlab.io/echoroot/>
- Clinton, Cook, Banik, "A Survey of Various Methods for Analyzing the Amazon
  Echo": <https://vanderpot.com/Clinton_Cook_Paper.pdf>
- echohacking wiki: <https://github.com/echohacking/wiki/wiki/Echo>
- Koyyle/EchoRooting, notes on lipc and D-Bus: <https://github.com/Koyyle/EchoRooting>
- echo-dot-assist, the same idea for the MediaTek-based Echos:
  <https://github.com/Gamer92000/echo-dot-assist>
- Mainline device tree: `arch/arm/boot/dts/ti/omap/omap3-echo.dts`

## Licence

GPL version 2, see [COPYING](COPYING). Amazon's firmware packages, which the
build downloads, and the Porcupine library and models keep their own terms
and are not part of this repository's licence.
