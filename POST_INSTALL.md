# Post-Install, OTA, & Home Assistant Guide (`echoroot-doppler` v0.3.1)

This guide documents the complete, real-hardware-verified journey on an **Amazon Echo 1st Generation (`SK705DI` / `doppler`, TI DM3725 / OMAP3)** from the moment the firmware is placed on the device through permanent standalone eMMC boot, live OTA self-updates (`v0.3.0` → `v0.3.1`), hardware LP5523 LED ring control, Home Assistant `2026.9+` voice pipeline setup, and Media / Radio Browser streaming.

---

## 1. Flashing & Permanent Standalone eMMC Install (Including Fragile 1-Bit SD Recovery)

If you have solid SD card wiring, the standard [INSTALL.md](INSTALL.md) and [kit/README.md](kit/README.md) sequence works directly. However, hand-soldered 1-bit SD wiring (or repurposed microSD breakouts) can occasionally read reliably while dropping ext3 **writes** (`mmcblk0: error -84` / `-110`, causing the kernel to remount the SD rootfs read-only).

You can still back up stock eMMC and install permanently to internal flash with **zero writes to the SD card**:

### 1.1 Read-Only Rescue Boot + Watchdog Trick
Copy `uImage-1bit` onto the SD card's FAT32 partition 1 (`mmc 0:1`), connect over serial (`115200 8N1`), interrupt U-Boot, and boot the clean partition 3 rootfs read-only into a shell:

```sh
fatload mmc 0:1 0x82000000 uImage-1bit
setenv bootargs console=ttyO0,115200n8 root=/dev/mmcblk0p3 ro rootfstype=ext3 rootwait mem=200M@0x80000000 mpurate=1000 earlyprintk init=/bin/sh
bootm 0x82000000
```

> **Important (OMAP3 Hardware Watchdog):** When booting with `init=/bin/sh`, the normal init scripts do not feed `/dev/watchdog`, so the SoC will hard-reset after ~60 seconds unless you immediately start the watchdog daemon:
> ```sh
> /sbin/watchdog -t 10 /dev/watchdog
> ```

*(Note: Linux 2.6.37's `ext3` driver rejects `rootflags=noload`; plain `ro` mounts cleanly.)*

### 1.2 Bring Up Wi-Fi & Back Up Stock eMMC (Verified MD5)
Bring up Wi-Fi (`wpa_supplicant` + `udhcpc`) and SSH (`dropbear`) from the read-only shell (writing temporary configs to `/tmp` on tmpfs), then take a full bit-for-bit backup of the internal 3.69 GiB eMMC (`/dev/mmcblk1`) to your PC and verify the checksum:

```sh
# On your PC:
ssh root@<ECHO_IP> dd if=/dev/mmcblk1 bs=8M | dd of=EchoBackup_SK705DI.dd bs=8M
md5sum EchoBackup_SK705DI.dd

# On the Echo (note: md5sum is via busybox):
busybox md5sum /dev/mmcblk1
```

Confirm both MD5 checksums match **byte-for-byte** before modifying internal flash.

### 1.3 Write Clean Rootfs + Headless `bootdelay=0` U-Boot to Internal eMMC
1. Stream the clean Buildroot rootfs (`p3`, `1,048,576,000` bytes) onto internal eMMC partition 6 (`/dev/mmcblk1p6`) and verify its MD5 matches.
2. Mount `/dev/mmcblk1p6`, write your `/etc/wpa_supplicant.conf` (and verify `/boot/uImage` matches the stock kernel).
3. Mount internal boot partition `/dev/mmcblk1p3`:
   - Back up Amazon's stock bootloader: `cp /tmp/boot/u-boot.bin /tmp/boot/u-boot.bin.amazon`
   - Install `MISTO_INT` built with `CONFIG_BOOTDELAY=0` (`u-boot-int0.bin` from [INSTALL.md §8](INSTALL.md#8-bootloader-that-starts-without-a-serial-cable)) as `/tmp/boot/u-boot.bin` and verify its MD5.
   - `sync && umount` all mounted partitions.
4. Power off, **remove the microSD card and disconnect all temporary SD/UART wires**, and power on. The Echo boots standalone from internal eMMC, joins Wi-Fi, and opens:
   - **Web UI:** `http://<ECHO_IP>:8080`
   - **ESPHome Native API:** TCP port `6053`
   - **SSH:** port `22` (`root` / `echo`; note the Echo has no `sftp-server`, so always pass `scp -O` or `pscp -scp`)

---

## 2. First Boot Configuration, NTP Clock Sync & Live OTA Self-Updates

### 2.1 Web UI Setup (`http://<ECHO_IP>:8080`)
From any browser on your LAN:
- Set **Home Assistant Allowed IPs (`allow`)** to your Home Assistant IP (e.g., `192.168.1.y`) so only your HA server can open the microphone.
- Pick your offline **Wake Word** (`Alexa`, `Computer`, `Echo`, or `Amazon`) and tune **Mic Gain (dB)** (default `20`), **Even Volume**, and **Wake/Done Chimes** (browse and live-preview all **93 stock Amazon earcons** in `/usr/local/share/earcon/doppler/base/`).
- Control the **LP5523 LED Ring** directly:
  - **Hardware Brightness (`0–100%`)** via `/sys/class/leds/lp5523:{0..3}:channel{0..8}/led_current` (`0–150`) — persists across `ledd` animations!
  - **24-bit Solid RGB** via `/sys/bus/i2c/devices/2-0032..0035/all_leds` (`G B G B G B R R R` channel order across the 4 LP5523 drivers, applied via an 80 ms deferred timer after `ledd` `Pattern=off`).
  - **Night Mode** (silences all LED ring output) and per-state animation overrides.
- Confirm **Room Audio Monitor** is disabled unless you explicitly want to listen to the live 16 kHz room stream (leaving it active holds the ring lit in its monitor pattern).
- Advanced users can edit `/etc/echo-satellite.conf` directly via the built-in **Raw Config Editor** (`/api/config/raw`).

### 2.2 NTP Time Sync & OTA TLS Fix (`v0.3.0+`)
The Echo 1st Gen has **no battery-backed RTC**, so on cold boot its clock starts at `1970-01-01`. Without NTP sync, `libcurl` rejects GitHub's TLS certificate (`SSL peer certificate or SSH remote key was not OK`) during OTA checks.

As of **`v0.3.0`**, this is fixed automatically in three places:
1. `/etc/init.d/S45ntp` syncs the clock on boot via `ntpdate -b -u pool.ntp.org`.
2. `main.c` triggers a startup clock sanity check.
3. `ota.c` runs `ensure_clock_sane()` right before any HTTPS manifest/binary fetch, and the Web UI provides a manual **Sync NTP** button (`POST /api/ntp/sync`).

> **Upgrading an existing pre-`v0.3.0` unit:** Copy `rootfs/additional/S45ntp` onto the Echo with `scp -O` (or `pscp -scp`), `chmod 755 /etc/init.d/S45ntp`, run `/etc/init.d/S45ntp start`, and then trigger OTA from the Web UI or Home Assistant's `Firmware` `Update` entity.

### 2.3 Live OTA Upgrade Verification (`v0.3.0` → `v0.3.1`)
Live OTA upgrades pull `manifest.json` + `echo-satellite-armv7` from GitHub Releases, verify SHA-256 and ARM32 ELF headers, back up `.prev`, exec the new binary, and automatically roll back in `S60satellite` if 3 trial starts fail. On real `SK705DI` hardware, a full OTA upgrade (`POST /api/ota/check` → `POST /api/ota/install`) completes and reconnects to Home Assistant in **~4–6 seconds**.

---

## 3. Home Assistant Integration (`v0.3.1`, Tested on HA Core `2026.9.0`)

### 3.1 Adding the Echo in Home Assistant
1. Open Home Assistant → **Settings → Devices & services → Add integration → ESPHome**.
2. Enter your Echo's IP address (port `6053`) with **no encryption key** (plaintext native API, access-controlled by `allow` in `/etc/echo-satellite.conf`).
3. If your Echo logs show repeated `disconnected (client uses Noise encryption, which this server does not support)` messages every 60 seconds, check **Settings → Devices & services → ESPHome** for a stale/offline ESPHome entry that previously held the same DHCP IP address.

### 3.2 Entities Exposed by `echoroot-doppler` (`v0.3.1`)
Reloading the integration registers **26–28 entities** natively in Home Assistant:

| Category | Entities |
|---|---|
| **Assist** | `Assist satellite` (voice pipeline, timers, announcements, multi-turn `start_conversation`, wake word, finished-speaking detection) |
| **Controls** | `LED Ring` (RGB + brightness + 12 stock effects `light`), `Media player` (`PLAY_MEDIA`, `STOP`, `VOLUME_SET`, `VOLUME_MUTE`, `VOLUME_STEP`, `MEDIA_ANNOUNCE`, **`BROWSE_MEDIA`**), `Mute` (hardware mic cut), `Room monitor`, `Bluetooth discoverable`, `Bluetooth pairing`, `Sendspin unpaired`, `Stop ringing` |
| **Configuration** | `LED brightness` (`0–100%` LP5523 current), `Night mode (LEDs off)`, `Idle LED pattern`, `Microphone gain` (dB), `Voice ducking` (dB), `Even volume`, `Wake chime`, `Wake word`, `Firmware` (OTA `Update` entity), `Restart satellite`, `Reboot Echo` |
| **Sensors & Diagnostics** | `Timer ringing` (`binary_sensor`), `Test chime` (`button`), `Sendspin pairing token` (`text_sensor`) |

### 3.3 Media Playback & Radio Browser in HA `2026.x` (`v0.3.1` Fix)
In Home Assistant `2025.6`, ESPHome `media_player` entities implicitly exposed media browsing. Starting in Home Assistant `2026.x`, the frontend strictly checks `MediaPlayerEntityFeature.BROWSE_MEDIA` (`1 << 17`).

**`v0.3.1`** adds `MP_BROWSE_MEDIA (1 << 17)` to `ListEntitiesMediaPlayerResponse.feature_flags` in `satellite/api.c` (bringing `supported_features` from `1054220` to **`1185292`**). After upgrading to `v0.3.1` and reloading the ESPHome entry:
- The **Browse media** button appears on the Echo's Media player card.
- **Media → Radio Browser** lists `Echo-<id> Media player` in the playback target selector and streams stations cleanly through Home Assistant's `ffmpeg_proxy` (`WAV, mono, 16-bit, 48 kHz`).

---

## 4. Home Assistant Assist Voice Pipeline: Real-World Lessons & Recommended Setup

When setting up Assist on a real Home Assistant instance, several subtle pitfalls come up depending on your server CPU and HA Core version:

### 4.1 `Speech-to-Phrase` vs Open Speech-to-Text
- **`Speech-to-Phrase`** (Kaldi grammar recognizer) is blazing fast (~0.25s) for **exact Home Assistant intent phrases and exposed entity names**, but any free-form or conversational sentence returns `stt-no-text-recognized` and silence.
- **Local `faster-whisper`** supports open speech, **but watch for non-AVX CPUs/VMs**: if Whisper logs `WARNING: Your CPU does not support Advanced Vector Extensions (AVX)`, `base-int8` can exceed Home Assistant's 60-second STT timeout on a 5–6s clip (`ConnectionResetError: Connection lost`), causing the Echo to hit `think_timeout_ms` (`request failed: no response from Home Assistant`). Either switch to `tiny-int8`, run Whisper/Parakeet on an AVX/GPU host ([ha/README.md](ha/README.md)), or use cloud STT below.

### 4.2 Free-Tier Google Gemini Pipeline (Tested on HA Core `2026.9.0`)
If you want fast, accurate open speech recognition + full AI conversation + multi-turn smart home control without a local GPU, Google AI Studio offers a free API key tier (no billing account required):

1. **Require Home Assistant Core `2026.x` (`2026.9.0` tested):**
   - Older HA Core versions (e.g., `2025.6.3`) fail after Gemini 3.x executes a smart-home tool (`HassTurnOn` / `GetLiveContext`) with `400 Bad Request` (`Function call is missing a thought_signature`). Updating HA Core to `2026.9.0` resolves `thought_signature` handling cleanly and also unlocks **`Google AI STT`** and **`Google AI TTS`**.
2. **Add the `Google Gemini` integration** (`Settings → Devices & services → Add integration → Google Gemini`) with your free Google AI Studio API key.
3. **Recommended model settings (avoiding deprecated / incompatible defaults):**
   - **Conversation agent (`Google Generative AI`):**
     - Enable **Control Home Assistant → Assist**.
     - Uncheck *Recommended model settings* and select **`gemini-3.5-flash-lite`** (legacy `gemini-2.5-flash` returns `404` on new keys).
     - Set **Thinking level** to **`Minimal`** for low voice latency (~0.7–1.5s).
     - Set **Maximum tokens to return** to **`1024`** and all 4 safety filters to **`Block none`** (prevents false-positive `"The message got blocked due to content violations, reason: unknown"` aborts when listing smart-home entity names).
   - **Speech-to-Text (`Google AI STT`):**
     - Uncheck *Recommended model settings* and select **`gemini-3.5-flash-lite`** with **Thinking level: `Minimal`** (~1.5s STT).
     - *(Avoid `gemini-3.5-transcribe` here — HA sends `thinkingConfig` for Gemini 3.x models, which `gemini-3.5-transcribe` rejects with `400 INVALID_ARGUMENT: Thinking is not enabled for this model`.)*
4. **Configure your Assist Pipeline (`Settings → Voice assistants`):**
   - **Conversation agent:** `Google Generative AI` with **`Prefer handling commands locally` ON** (keeps simple commands like *"turn on switch"* or *"set a timer"* instant and local, while routing fuzzy/multi-turn requests and general Q&A to Gemini!).
   - **Speech-to-text:** `Google AI STT` (or local Whisper/Parakeet on an AVX/GPU machine).
   - **Text-to-speech:** local **`Piper`** (e.g. `en_US`, `amy (low)`).

Verified live behavior on `SK705DI` + HA `2026.9.0`:
- Exact device command (*"Echo, turn on the living room switch"*) → handled locally in `<1s` after STT (`"Turned on the switch"`).
- Ambiguous command (*"Echo, turn off the output switch"*) → Gemini asks a clarifying question → Echo automatically continues listening without wake word (`start_conversation`) → user clarifies which switch → Gemini calls `HassTurnOff` and confirms `"I've turned off the switch."`

---

## 5. Hardware FAQ

- **Does the Echo 1st Gen (`SK705DI`) have a built-in Zigbee radio or BLE 4.0 (Bluetooth Proxy)?**
  - **Zigbee:** No (`AR6004` Wi-Fi + `AR3002` BT only; built-in Zigbee hubs started on Echo Plus / Echo 4th Gen). You can still control HA Zigbee devices by voice.
  - **Bluetooth Proxy (BLE):** Verified directly on `hci0` hardware: `SK705DI`'s Qualcomm/Atheros `AR3002` (`hci_version = 5`, firmware `ar3k/1020200`) is **Classic Bluetooth 3.0 + HS only** and returns `0x01 Unknown HCI Command` for all BLE (`OGF 0x08`) opcodes. Classic Bluetooth A2DP speaker streaming works great, while `echo-satellite` automatically detects `hci_version < 6` and disables the BLE Proxy cleanly.
- **Does it have a Wi-Fi captive portal if I move networks?**
  Yes (`v0.4.0+`)! If `wlan0` has no IPv4 address for 90 seconds — or if you press the top **Action button 5× rapidly** (or click **Start Setup AP** in the Web UI) — the Echo broadcasts an open **`Echo-Setup-XXXX`** hotspot on `192.168.4.1` with automatic captive portal pop-up (`dnsmasq` + `iptables` `80 → 8080`). It also auto-retries saved Wi-Fi after 10 minutes so a router reboot never traps it in setup mode.
- **Can I keep the classic Home Assistant Overview dashboard after updating to HA `2026.9.0`?**
  Yes — go to **Settings → Dashboards → Add dashboard → Overview (Legacy)**, then use its overflow menu to click **Set as default**.
