# Amazon Echo 1st Gen (`SK705DI` / `doppler`) — Complete Start-to-Finish Flashing & Conversion Guide

Turn a 2015–2016 **Amazon Echo (1st Generation)** (`SK705DI`, FCC ID `ZWJ-0823`, codename `doppler`, TI DM3725 / OMAP3) into a fully local, standalone, self-upgradable **Home Assistant Voice Satellite + Multi-Room Audio Speaker** with zero Amazon cloud dependency.

Every step below has been verified end-to-end on real `SK705DI` hardware running **`echoroot-doppler v0.3.1`** against **Home Assistant Core `2026.9.0`**.

---

## What You Get After Conversion
- **Home Assistant Voice Satellite** (ESPHome native API on port `6053`, 26–28 entities, timers, announcements, multi-turn `start_conversation`)
- **Offline On-Device Wake Word** (`Alexa`, `Computer`, `Echo`, or `Amazon`) + **7-mic C64x+ DSP** beamforming & hardware echo cancellation
- **Direct LP5523 LED Ring Engine (`v0.3.0+`)** — native HA RGB + hardware `0–100%` brightness (`led_current`) + Night Mode + ~200 stock animations
- **Media & Radio Browser Playback (`v0.3.1+`)** — native `MP_BROWSE_MEDIA` support for Home Assistant `2026.x` Media / Radio Browser, **Music Assistant (`Sendspin`)**, **Bluetooth A2DP speaker**, plus optional **AirPlay (`shairport-sync`)** and **Snapcast (`snapclient`)**
- **Built-in Web UI (`http://<echo-ip>:8080`)** — manage Wi-Fi, Home Assistant IP allowlist, wake word, mic gain, volume, mute, RGB ring, 93 stock earcons with live preview, local offline alarms, opt-in room audio monitor, NTP sync, raw config editor, live logs, and 1-click OTA updates in any browser with zero SSH required
- **OTA Self-Updates + NTP Sync + Automatic Rollback** — native Home Assistant `Firmware` `Update` entity + Web UI upgrade pulling `manifest.json` from GitHub Releases, SHA-256 + ELF header verification, automatic clock sync (`S45ntp`), and automatic 3-strike rollback in `S60satellite`
- **Permanent Headless eMMC Install** — once installed to internal 4 GB eMMC with `bootdelay=0` U-Boot, remove the SD card and all temporary wires, re-stick the rubber base, and run completely standalone

---

## Step 1: Verify Your Hardware

1. Check the bottom label: it must say **`MODEL NO: SK705DI`** and **`FCC ID: ZWJ-0823`** (no 3.5 mm audio jack next to the power plug).
2. Gently peel back the rubber foot around the outer edge. You **must** see the exposed **18-pad (`4×5`) debug grid** (2015–2016 hardware revision; 2017 units removed the SD boot pads).

![SK705DI 18-Pad Debug Pinout](doppler-pinout.png)

**Orientation (matching the photo above):** TOP = `RESET` pinhole edge, BOTTOM = power slot / `CE0984` side.

| Row | Col 1 (Left) | Col 2 | Col 3 (Center) | Col 4 | Col 5 (Right) |
|---|---|---|---|---|---|
| **Row 1 (Top — near RESET)** | **UART TX** | SDMMC D3 | SDMMC D1 | SDMMC D2 | **SDMMC Power (3V in)** |
| **Row 2** | Factory Reset | **GND** | *(no pad)* | Network LED | **SDMMC Clock** |
| **Row 3** | **UART RX** | **GND** | *(no pad)* | Power LED | **GND** |
| **Row 4 (Bottom — near power slot)** | **VCC +15V** | **VCC +15V** | **SDMMC CMD** | **SDMMC D0** | **GND** |

> **⚠️ SAFETY FIRST:**
> - **Row 4, Col 1–2 carry `+15V`** (note the three copper vias directly below them). Never short them to neighboring pads or to your USB-UART / SD adapter!
> - Before attaching anything, plug in the Echo's 15V adapter and confirm with a multimeter:
>   - Row 4 Col 1–2 vs `GND` (Row 4 Col 5) ≈ **`+15V`** (confirms board orientation)
>   - Row 1 Col 1 (`UART TX`) vs `GND` idle voltage ≈ **`1.8V–3.3V`**

---

## Step 2: Bill of Materials & Exact 7-Wire Hookup (Recommended: 1-Bit SD Mode)

### Parts Needed
- **MicroSD card: >= 4 GB SDHC** (**8 GB or 16 GB recommended** — uncompressed `sdcard-1bit.img` is **`2,016 MiB`**, so a 2 GB card will **not** fit!)
- **MicroSD-to-SD card adapter** (solder directly to the full-size SD adapter pads so you can pop the microSD in and out freely!)
- **3.3V USB-to-TTL UART adapter** (FT232RL / CP2102 / CH340G set to **3.3V** — its clean `3.3V` output also powers the SD card!)
- Short **30 AWG** wire (< 10–12 cm) + flux, **or** 3D-print [pogo-jig.scad](pogo-jig.scad) with standard `P75-E2` 1.02 mm spring pogo pins for solderless contact

### Minimal 7-Wire Hookup (UART + 1-Bit SD Mode)
1-bit SD mode (`MISTO_SD1BIT` + `uImage-1bit`) dramatically improves signal integrity on hand-soldered wires and requires **only 7 wires total** (leave `D1`, `D2`, `D3` disconnected):

![1-Bit SD Mode 7-Wire Wiring Diagram](1bit-7wire-wiring.png)

| Wire # | Echo Debug Pad | Connects To |
|---|---|---|
| **1** | **Row 1, Col 1 (`UART TX`)** | USB-UART **`RX`** (3.3V) |
| **2** | **Row 3, Col 1 (`UART RX`)** | USB-UART **`TX`** (3.3V) |
| **3** | **Row 1, Col 5 (`SDMMC 3V in`)** | USB-UART **`3.3V OUT`** + SD Adapter **Pin 4 (`VDD`)** |
| **4** | **Row 2, Col 5 (`SDMMC CLK`)** | SD Adapter **Pin 5 (`CLK`)** |
| **5** | **Row 4, Col 3 (`SDMMC CMD`)** | SD Adapter **Pin 2 (`CMD`)** |
| **6** | **Row 4, Col 4 (`SDMMC D0`)** | SD Adapter **Pin 7 (`DAT0`)** |
| **7** | **Row 4, Col 5 (`GND`)** *(or any GND pad)* | USB-UART **`GND`** + SD Adapter **Pin 3 (`VSS`)** & **Pin 6 (`VSS2`)** |

> **Wiring Tips:**
> - Tie **both** SD Adapter Pin 3 (`VSS`) and Pin 6 (`VSS2`) to `GND`.
> - Keep `CLK`, `CMD`, and `D0` wires short (< 10–12 cm).
> - If repurposing a TFT/Arduino microSD shield instead of a plain passive microSD-to-SD adapter, ensure there are no 5V level shifters or series resistors dropping `3.3V` under write load — feed clean `3.3V` directly to the microSD slot `VDD` and `Echo Row 1 Col 5`. *(If your setup reads reliably but fails ext3 writes, see **Step 6 → Path B** below!)*
> - *(Optional 4-bit SD mode with short < 8 cm wires or pogo jig: also wire `D1` → Pin 8, `D2` → Pin 9, `D3` → Pin 1.)*

---

## Step 3: Build or Download the SD Card Image

### Option A — Cloud Build in GitHub Actions (No Local Linux/Docker Needed!)
1. Fork [`nor24o/echoroot-doppler`](https://github.com/nor24o/echoroot-doppler) on GitHub.
2. Open **Actions → `CI, Cloud SD Card Builder & OTA Release` → Run workflow** (with SD card build enabled).
3. Download the workflow artifacts to your PC:
   - `sdcard-1bit.img.xz` (pre-patched 1-bit SD card image with `MISTO_SD1BIT`, `uImage-1bit`, and `bootdelay=0` `MISTO_INT`)
   - `uImage-1bit` (standalone 1-bit kernel — useful for FAT32 rescue boot)
   - `u-boot-int0.bin` (standalone `CONFIG_BOOTDELAY=0` internal eMMC bootloader)

### Option B — Local Docker Build (Linux / macOS / WSL2)
```sh
git clone --recursive https://github.com/nor24o/echoroot-doppler.git
cd echoroot-doppler

# Build the full 3-partition SD card image (sdcard/images/sdcard.img)
docker/build.sh make

# Build 1-bit SD bootloader & kernel (recommended for hand-soldered wires)
git -C u-boot apply ../mmc/u-boot-sd-1bit.patch
docker/build.sh sh -c 'make -C u-boot O=MISTO_SD1BIT misto_sd1bit_defconfig && make -C u-boot O=MISTO_SD1BIT -j$(nproc)'
python3 mmc/slow-sd-kernel.py rootfs/out/boot/uImage sdcard/images

# Build headless bootdelay=0 internal eMMC bootloader (u-boot/MISTO_INT0/u-boot.bin)
docker/build.sh sh -c 'make -C u-boot O=MISTO_INT0 misto_int_defconfig && \
  printf "#undef CONFIG_BOOTDELAY\n#define CONFIG_BOOTDELAY 0\n" >> u-boot/MISTO_INT0/include/config.h && \
  make -C u-boot O=MISTO_INT0 -j$(nproc)'
```

---

## Step 4: Flash the MicroSD Card

1. **Write `sdcard-1bit.img.xz`** (or `sdcard.img`) to your **>= 4 GB microSD card** using:
   - **Windows / macOS:** [Raspberry Pi Imager](https://www.raspberrypi.com/software/) (*Operating System → Use custom*, pick `sdcard-1bit.img.xz`, **skip OS customization**) or BalenaEtcher.
   - **Linux:** `xzcat sdcard-1bit.img.xz | sudo dd of=/dev/sdX bs=4M status=progress conv=fsync`
2. **Copy `uImage-1bit` onto FAT32 Partition 1** (the small visible boot partition on Windows/macOS) alongside `MLO` and `u-boot.bin`.
   - This takes 2 seconds and lets you run the **Zero-SD-Write Read-Only Rescue Boot** (Path B below) directly from U-Boot if your wiring drops SD writes!
   - *(If you built locally from Option B without the pre-patched 1-bit image, also copy `u-boot/MISTO_SD1BIT/u-boot.bin` to partition 1 as `u-boot.bin` and `uImage-1bit` to partition 2 `/boot/uImage`.)*
3. Safely eject the microSD card.

---

## Step 5: Connect Serial Console & Boot from MicroSD

1. Connect your USB-UART adapter to your PC and open a serial terminal at **`115200 8N1`** (no hardware/software flow control):
   - **Windows:** PuTTY (`Serial`, your `COMx`, `115200`)
   - **Linux/macOS:** `screen /dev/ttyUSB0 115200` (or `minicom -D /dev/ttyUSB0 -b 115200`)
2. Insert the flashed microSD card into the wired adapter.
3. Plug in the Echo's **15V power supply**.
4. Watch the serial console:
   - **Success:** X-Loader prints **`mmc-0`** (meaning it found your SD card!), loads U-Boot (`Hit any key to stop autoboot: 2`), boots Linux `2.6.37`, and drops to `login:`. Log in as **`root`** / **`echo`**.
   - **If you see nothing at all:** swap `UART TX` and `UART RX` wires and confirm `GND` is connected.
   - **If it boots stock Amazon firmware (`mmc-1`) instead of `mmc-0`:** the Echo didn't see the SD card — check `SD 3V IN` (Row 1 Col 5), `CLK`, `CMD`, `D0`, and both SD `GND` pins (Pin 3 & Pin 6).

---

## Step 6: Mandatory eMMC Backup & Permanent Standalone eMMC Install

Choose **Path A** if the Echo booted cleanly to `login:` from the SD card, or **Path B** if Linux logged `mmcblk0: error -84` / `-110` and remounted the SD card read-only during boot.

### Path A — Normal SD Boot (Clean RW SD Wiring)

1. **Connect Wi-Fi** on the Echo serial console:
   ```sh
   cat <<'EOF' > /etc/wpa_supplicant.conf
   ctrl_interface=/var/run/wpa_supplicant
   network={
       ssid="YOUR_WIFI_SSID"
       psk="YOUR_WIFI_PASSWORD"
   }
   EOF
   ifdown wlan0 2>/dev/null; ifup wlan0
   ip addr show wlan0
   ```
   Note the Echo's IP address (`<ECHO_IP>`).

2. **Mandatory Full eMMC Backup** (from your PC — keeps a verified byte-for-byte backup of Amazon's original 3.69 GiB flash, **keep it private and out of git!**):
   ```sh
   # On Linux / macOS / Git Bash:
   ssh root@<ECHO_IP> dd if=/dev/mmcblk1 bs=8M | dd of=EchoBackup_SK705DI.dd bs=8M
   md5sum EchoBackup_SK705DI.dd

   # On Windows PowerShell (with PuTTY plink):
   # plink -ssh -pw echo root@<ECHO_IP> "dd if=/dev/mmcblk1 bs=8M" > EchoBackup_SK705DI.dd
   # (Get-FileHash EchoBackup_SK705DI.dd -Algorithm MD5).Hash

   # On the Echo (note: md5sum is via busybox):
   busybox md5sum /dev/mmcblk1
   ```
   **Both MD5 checksums MUST match identically before proceeding!**

3. **Run the One-Step Internal eMMC Installer** on the Echo:
   ```sh
   sh /home/root/one-step-install.sh
   ```
   This verifies `mmcblk0` (SD) + `mmcblk1` (eMMC), copies your Wi-Fi & satellite configs to partition 3, installs the clean rootfs to internal eMMC (`/dev/mmcblk1p6`), backs up Amazon's stock bootloader to `/dev/mmcblk1p3/u-boot.bin.amazon`, and flashes `MISTO_INT` (`bootdelay=0`) to `/dev/mmcblk1p3/u-boot.bin`.

---

### Path B — Zero-SD-Write Read-Only Rescue Install (When 1-Bit SD Reads OK but Writes Fail)

If your 1-bit wiring reads from the SD card cleanly but throws ext3 write errors (`error -84` / `-110`, remounting RO), you can still complete the full verified backup and eMMC install with **zero writes to the SD card**:

1. **Power on the Echo and hit any key in U-Boot** within 2 seconds to get the `uboot >` prompt.
2. **Boot partition 3 read-only into `/bin/sh`** using the `uImage-1bit` you copied onto FAT32 partition 1 in Step 4:
   ```sh
   fatload mmc 0:1 0x82000000 uImage-1bit
   setenv bootargs console=ttyO0,115200n8 root=/dev/mmcblk0p3 ro rootfstype=ext3 rootwait mem=200M@0x80000000 mpurate=1000 earlyprintk init=/bin/sh
   bootm 0x82000000
   ```
   *(Do **not** add `rootflags=noload`; Linux 2.6.37's ext3 driver rejects it.)*
3. **IMMEDIATELY start the OMAP3 watchdog daemon** (within 60 seconds, or the hardware watchdog will reset the Echo!):
   ```sh
   /sbin/watchdog -t 10 /dev/watchdog
   ```
4. **Mount virtual filesystems & tmpfs, and bring up Wi-Fi + SSH in RAM** (zero SD writes):
   ```sh
   mount -t proc proc /proc
   mount -t sysfs sysfs /sys
   mount -t tmpfs tmpfs /tmp
   mkdir -p /dev/pts /tmp/run
   mount -t devpts devpts /dev/pts

   # Load Wi-Fi & connect (config stays in RAM /tmp)
   modprobe ath6kl_sdio 2>/dev/null || true
   ifconfig wlan0 up
   cat <<'EOF' > /tmp/wpa.conf
   ctrl_interface=/tmp/run/wpa_supplicant
   network={
       ssid="YOUR_WIFI_SSID"
       psk="YOUR_WIFI_PASSWORD"
   }
   EOF
   wpa_supplicant -B -i wlan0 -c /tmp/wpa.conf
   udhcpc -i wlan0
   ifconfig wlan0

   # Start Dropbear SSH server
   /usr/sbin/dropbear -R
   ```
5. **Back up the full 3.69 GiB stock eMMC (`/dev/mmcblk1`) over Wi-Fi/SSH and verify MD5** (same commands as Path A Step 2 above — confirm PC MD5 == Echo `busybox md5sum /dev/mmcblk1`).
6. **Write the clean rootfs (`p3`) to internal eMMC `/dev/mmcblk1p6` and verify MD5:**
   ```sh
   # Copy clean p3 directly from SD (read-only) to internal eMMC main-A:
   dd if=/dev/mmcblk0p3 of=/dev/mmcblk1p6 bs=4M
   sync
   busybox md5sum /dev/mmcblk0p3
   busybox md5sum /dev/mmcblk1p6
   ```
   Confirm both MD5 checksums match! *(Alternatively, stream the extracted `p3` image over SSH from your PC if your SD card read speed is very slow.)*
7. **Write your Wi-Fi credentials & NTP init script into internal eMMC (`/dev/mmcblk1p6`):**
   ```sh
   mkdir -p /tmp/emmc_root
   mount /dev/mmcblk1p6 /tmp/emmc_root
   cat <<'EOF' > /tmp/emmc_root/etc/wpa_supplicant.conf
   ctrl_interface=/var/run/wpa_supplicant
   network={
       ssid="YOUR_WIFI_SSID"
       psk="YOUR_WIFI_PASSWORD"
   }
   EOF
   chmod 600 /tmp/emmc_root/etc/wpa_supplicant.conf
   # Verify stock kernel is present on internal eMMC:
   ls -l /tmp/emmc_root/boot/uImage
   sync
   umount /tmp/emmc_root
   ```
8. **Back up Amazon's stock bootloader & install headless `bootdelay=0` U-Boot to `/dev/mmcblk1p3`:**
   ```sh
   # From your PC (note -O for scp / -scp for pscp — Echo has no sftp-server):
   scp -O u-boot-int0.bin root@<ECHO_IP>:/tmp/u-boot-int0.bin
   ```
   Then on the Echo:
   ```sh
   mkdir -p /tmp/emmc_boot
   mount /dev/mmcblk1p3 /tmp/emmc_boot
   ls -la /tmp/emmc_boot                          # must contain u-boot.bin
   cp /tmp/emmc_boot/u-boot.bin /tmp/emmc_boot/u-boot.bin.amazon
   cp /tmp/u-boot-int0.bin /tmp/emmc_boot/u-boot.bin
   sync
   busybox md5sum /tmp/u-boot-int0.bin /tmp/emmc_boot/u-boot.bin
   umount /tmp/emmc_boot
   ```
   Confirm both MD5 sums match!

---

## Step 7: Standalone Boot, Live OTA to `v0.3.1`, & Home Assistant Setup

1. **Power off the Echo**, **remove the microSD card**, **disconnect all 7 SD & UART wires**, and re-stick the rubber base.
2. **Power on the Echo.** It boots directly from internal eMMC (`bootdelay=0`), joins your Wi-Fi automatically, and starts `echo-satellite` + Web UI.
3. **Open the Web UI** at **`http://<ECHO_IP>:8080`**:
   - Set **Home Assistant Allowed IPs (`allow`)** to your Home Assistant IP (e.g., `192.168.1.y`).
   - Click **Sync NTP** (or ensure `/etc/init.d/S45ntp` is installed on pre-`v0.3.0` images) so the clock is accurate for GitHub HTTPS TLS.
   - Click **Check for Updates → Install Update** to live-OTA upgrade to **`v0.3.1`** (takes ~4–6 seconds!).
   - Configure your **Wake Word** (`Alexa`, `Computer`, `Echo`, or `Amazon`), **LP5523 LED Ring** color / brightness / Night Mode, and **Wake/Done earcon chimes**.
4. **Add to Home Assistant:**
   - **Settings → Devices & services → Add integration → ESPHome** → enter `<ECHO_IP>`, port `6053`, **no encryption key**.
   - All **26–28 entities** register automatically (`Assist satellite`, `Media player` with Radio Browser `BROWSE_MEDIA`, `LED Ring` RGB+brightness light, `Night mode`, `LED brightness`, `Microphone gain`, `Firmware` OTA update, etc.).
5. **Configure your Assist voice pipeline & Radio Browser** — follow **[POST_INSTALL.md](../POST_INSTALL.md)** for full Home Assistant `2026.9+` voice pipeline setup (local Whisper/Piper vs free-tier Google Gemini `gemini-3.5-flash-lite` + `Google AI STT`), troubleshooting tips, and hardware FAQ!

---

## Optional: Activating Automated CI & OTA Releases on Your Fork

The workflow at `.github/workflows/ci-release.yml` (template also in [kit/ci-release.yml](ci-release.yml)) runs ASan/UBSan unit tests, 100k-iteration ESPHome API fuzzing, ARMv7 cross-compile checks, and 1-tag ARMv7 OTA releases (`manifest.json` + `echo-satellite-armv7`):

```sh
git tag v0.3.1 && git push origin v0.3.1
```

Your Echo automatically discovers new tags in Home Assistant's `Firmware` `Update` entity and in the Web UI (`:8080`)!
