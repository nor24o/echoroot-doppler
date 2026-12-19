# Amazon Echo 1st Gen (`SK705DI` / `doppler`) — Complete Conversion Kit Guide

Turn a 2015–2016 **Amazon Echo (1st Generation)** (`SK705DI`, FCC ID `ZWJ-0823`, codename `doppler`) into a fully local, self-upgradable **Home Assistant Voice Satellite + Multi-Room Audio Speaker** with zero Amazon cloud dependency.

## What You Get After Conversion
- **Home Assistant Voice Satellite** (ESPHome API on port `6053`, auto-discovered over mDNS)
- **Offline On-Device Wake Word** (`Alexa`, `Computer`, `Echo`, or `Amazon`) + **7-mic C64x+ DSP** beamforming & hardware echo cancellation
- **Built-in Web UI (`http://<echo>.local:8080`)** — manage Wi-Fi, wake word, Home Assistant IP allowlist, volume, mute, local alarms, LED ring studio, room audio monitor, AirPlay/Snapcast, logs, and OTA updates in any browser without SSH
- **OTA Self-Updates** — native Home Assistant `Update` entity + Web UI 1-click upgrade with SHA-256 verification, ELF architecture check, and automatic 3-strike trial rollback in `S60satellite`
- **Music Assistant (`Sendspin`)**, **Bluetooth A2DP speaker**, plus optional **AirPlay (`shairport-sync`)** and **Snapcast (`snapclient`)**
- **Local Alarms** (recurring or one-shot, work even offline) + **~200 Original LED Ring Animations** + **Opt-in Room Audio Monitor** (hard-gated off when hardware mute is pressed)
- **Permanent eMMC Install** — once verified from SD, install to internal 4 GB eMMC, remove all temporary SD/UART wires, and stick the rubber base back on

---

## Step 1: Verify Your Hardware
1. Check the bottom label: must say **`MODEL NO: SK705DI`** and **`FCC ID: ZWJ-0823`** (no 3.5 mm jack next to the power plug).
2. Gently peel back the rubber foot around the outer edge. You **must** see the exposed **18-pad (`4×5`) debug grid** (2015–2016 hardware revision; 2017 units removed SD boot pads).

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
> - Before attaching anything, plug in the Echo's 15V adapter and check with a multimeter:
>   - Row 4 Col 1–2 vs `GND` (Row 4 Col 5) ≈ **`+15V`** (confirms orientation)
>   - Row 1 Col 1 (`UART TX`) vs `GND` idle voltage (confirms logic level)

---

## Step 2: Bill of Materials & Wiring (Recommended: 1-Bit SD Mode)

### Parts Needed
- **MicroSD card** (4 GB – 32 GB) + **microSD-to-SD card adapter** (solder to the adapter so you can pop the microSD in and out freely!)
- **3.3V USB-to-TTL UART adapter** (e.g. CP2102 / FT232RL / CH340G set to **3.3V** — its 3.3V output can also power the SD card!)
- Thin **30 AWG** wire + flux (or 3D-print [pogo-jig.scad](pogo-jig.scad) with standard `P75-E2` 1.02 mm spring pogo pins for solderless contact!)

### Minimal 7-Wire Hookup (UART + 1-Bit SD Mode)
1-bit SD mode (`MISTO_SD1BIT` + `uImage-1bit`) avoids signal-integrity failures on hand-soldered wires and only needs **5 SD connections + 2 UART connections**:

| Echo Debug Pad | Connects To |
|---|---|
| **Row 1, Col 1 (`UART TX`)** | USB-UART **`RX`** |
| **Row 3, Col 1 (`UART RX`)** | USB-UART **`TX`** |
| **Row 4, Col 5 (`GND`)** *(or any GND pad)* | USB-UART **`GND`** + SD Adapter **Pin 3 (`VSS`)** & **Pin 6 (`VSS2`)** |
| **Row 1, Col 5 (`SDMMC 3V in`)** | USB-UART **`3.3V OUT`** + SD Adapter **Pin 4 (`VDD`)** |
| **Row 2, Col 5 (`SDMMC CLK`)** | SD Adapter **Pin 5 (`CLK`)** |
| **Row 4, Col 3 (`SDMMC CMD`)** | SD Adapter **Pin 2 (`CMD`)** |
| **Row 4, Col 4 (`SDMMC D0`)** | SD Adapter **Pin 7 (`DAT0`)** |

*(For faster 4-bit SD mode with short <8 cm wires or pogo pins, also wire `D1` → Pin 8, `D2` → Pin 9, `D3` → Pin 1.)*

---

## Step 3: Build & Flash `sdcard.img`

On any Linux/macOS/WSL2 machine with Docker:

```sh
git clone --recursive https://github.com/nor24o/echoroot-doppler.git
cd echoroot-doppler

# Build the full 3-partition SD card image (sdcard/images/sdcard.img)
docker/build.sh make

# Optional (recommended for hand-soldered wires): build 1-bit SD bootloader & kernel
git -C u-boot apply ../mmc/u-boot-sd-1bit.patch
docker/build.sh sh -c 'make -C u-boot O=MISTO_SD1BIT misto_sd1bit_defconfig && make -C u-boot O=MISTO_SD1BIT -j$(nproc)'
python3 mmc/slow-sd-kernel.py rootfs/out/boot/uImage sdcard/images
```

Flash `sdcard/images/sdcard.img` to your microSD card (BalenaEtcher, Raspberry Pi Imager, or `dd`), and if using 1-bit mode copy `u-boot/MISTO_SD1BIT/u-boot.bin` to partition 1 (`u-boot.bin`) and `sdcard/images/uImage-1bit` to partition 2 (`/boot/uImage`).

---

## Step 4: First Boot, Mandatory eMMC Backup & One-Step Permanent Install

1. Open serial terminal at **`115200 8N1`**, insert the microSD card, power on the Echo (`15V`).
   - Confirm X-Loader boots from **`mmc-0`** (the SD card) and login as `root` (password `echo`).
2. Configure Wi-Fi (either in `/etc/wpa_supplicant.conf` + `/etc/network/interfaces`, or once on LAN via **`http://<echo-ip>:8080`**).
3. **Mandatory eMMC Backup** (from your PC — keeps a verified copy of stock Amazon firmware):
   ```sh
   ssh root@<echo-ip> dd if=/dev/mmcblk1 bs=8M | dd of=EchoBackup.dd bs=8M
   md5sum EchoBackup.dd
   ssh root@<echo-ip> busybox md5sum /dev/mmcblk1
   ```
   **Both MD5 checksums must match before proceeding!**
4. Run the interactive installer on the Echo (copied onto the image at `/home/root/one-step-install.sh`):
   ```sh
   sh /home/root/one-step-install.sh
   ```
   This verifies you are booted from SD (`mmcblk0`), checks that your backup is done, installs the system to internal eMMC (`mmcblk1p6`), flashes the non-blocking internal bootloader (`MISTO_INT` to `mmcblk1p3`), and configures `echo-satellite` + Web UI + OTA updates.
5. Power off, disconnect the SD & UART wires, re-stick the rubber base, and power on!
6. Open **`http://<echo-ip>:8080`** to finish configuring Wi-Fi, Home Assistant IP (`allow`), wake word, alarms, LEDs, AirPlay/Snapcast, and OTA updates — and add the device in Home Assistant (**Settings → Devices & services → Add integration → ESPHome**, port `6053`).

---

## Step 5: Enabling Automated GitHub Actions CI & OTA Releases

A ready-to-use GitHub Actions workflow is included at [kit/ci-release.yml](ci-release.yml). To activate automated ASan/UBSan unit tests, ARMv7 cross-compile checks, and 1-tag OTA releases (`manifest.json` + `echo-satellite-armv7`):

```sh
gh auth refresh -s workflow
mkdir -p .github/workflows
cp kit/ci-release.yml .github/workflows/ci-release.yml
git add .github/workflows/ci-release.yml
git commit -m "ci: enable GitHub Actions unit tests and OTA releases"
git push
# Publish an OTA release that your Echo immediately detects in Home Assistant & Web UI:
git tag v0.2.0 && git push origin v0.2.0
```

