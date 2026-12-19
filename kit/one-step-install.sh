#!/bin/sh
#
# Interactive one-step installer for Echo 1st Gen (SK705DI / doppler) booted
# from the echoroot-doppler SD card.
#
# Safety invariants:
#   1. Refuses to run unless booted from SD (mmcblk0 = SD, mmcblk1 = internal eMMC).
#   2. Confirms the operator has already backed up /dev/mmcblk1 with verified MD5.
#   3. Copies configuration (Wi-Fi, satellite config, alarms, state) into partition 3
#      before running /home/root/install.sh so settings survive into internal eMMC.
#   4. Flashes the non-blocking MISTO_INT u-boot.bin into internal boot partition
#      (/dev/mmcblk1p3) so the Echo boots standalone without a UART cable attached.
#
set -e

echo "================================================================"
echo "  echoroot-doppler: One-Step Internal eMMC Installer (SK705DI)"
echo "================================================================"
echo

# 1. Verify we are running off the external SD card (mmcblk1 must exist as eMMC)
if [ ! -b /dev/mmcblk1 ] || [ ! -b /dev/mmcblk0p3 ]; then
    echo "ERROR: Expected SD card on /dev/mmcblk0 (3 partitions) and internal eMMC on /dev/mmcblk1."
    echo "Are you already booted from internal flash? Aborting."
    exit 1
fi

echo "Detected:"
echo "  SD Card (booted):  /dev/mmcblk0"
echo "  Internal eMMC:     /dev/mmcblk1"
echo

# 2. Confirm backup
printf "Have you backed up /dev/mmcblk1 to your PC and verified identical MD5 sums? [yes/NO]: "
read ans
if [ "$ans" != "yes" ]; then
    echo
    echo "Please back up internal eMMC from your PC first:"
    echo "  ssh root@<echo-ip> dd if=/dev/mmcblk1 bs=8M | dd of=EchoBackup.dd bs=8M"
    echo "  md5sum EchoBackup.dd"
    echo "  ssh root@<echo-ip> busybox md5sum /dev/mmcblk1"
    exit 1
fi

# 3. Sync live settings from SD p2 -> SD p3 before install.sh clones p3 to eMMC
echo
echo "Step 1/3: Syncing Wi-Fi and echo-satellite settings to clean install partition (/dev/mmcblk0p3)..."
mkdir -p /tmp/p3
mount /dev/mmcblk0p3 /tmp/p3
trap 'umount /tmp/p3 2>/dev/null || true' EXIT

for f in \
    /etc/network/interfaces \
    /etc/wpa_supplicant.conf \
    /etc/echo-satellite.conf \
    /etc/echo-satellite.name \
    /etc/echo-satellite.state \
    /etc/echo-satellite.alarms \
    /etc/shairport-sync.conf \
    /etc/snapclient.conf; do
    if [ -f "$f" ]; then
        mkdir -p "/tmp/p3$(dirname "$f")"
        cp -a "$f" "/tmp/p3$f"
        echo "  synced $f"
    fi
done

if [ -d /etc/echo-satellite-sendspin ]; then
    mkdir -p /tmp/p3/etc/echo-satellite-sendspin
    cp -a /etc/echo-satellite-sendspin/. /tmp/p3/etc/echo-satellite-sendspin/
    echo "  synced /etc/echo-satellite-sendspin/"
fi

sync
umount /tmp/p3
trap - EXIT

# 4. Run stock echoroot install.sh (copies p3 -> internal eMMC main-A)
echo
echo "Step 2/3: Installing root filesystem to internal eMMC (this takes 3-15 minutes)..."
if [ ! -x /home/root/install.sh ]; then
    echo "ERROR: /home/root/install.sh not found!"
    exit 1
fi
sh /home/root/install.sh

# 5. Install non-blocking MISTO_INT bootloader to internal boot partition (/dev/mmcblk1p3)
echo
echo "Step 3/3: Installing standalone bootloader (MISTO_INT) to /dev/mmcblk1p3..."
if [ -f /usr/share/MISTO_INT/u-boot.bin ] && [ -b /dev/mmcblk1p3 ]; then
    mkdir -p /tmp/emmc_boot
    mount /dev/mmcblk1p3 /tmp/emmc_boot
    if [ -f /tmp/emmc_boot/u-boot.bin ] && [ ! -f /tmp/emmc_boot/u-boot.bin.amazon ]; then
        cp -a /tmp/emmc_boot/u-boot.bin /tmp/emmc_boot/u-boot.bin.amazon
    fi
    cp -f /usr/share/MISTO_INT/u-boot.bin /tmp/emmc_boot/u-boot.bin
    sync
    umount /tmp/emmc_boot
    echo "  MISTO_INT u-boot.bin installed (stock saved as u-boot.bin.amazon)."
else
    echo "WARNING: /usr/share/MISTO_INT/u-boot.bin or /dev/mmcblk1p3 not found; see INSTALL.md step 8."
fi

echo
echo "================================================================"
echo "  DONE! Power off the Echo, disconnect SD & UART wires, re-attach"
echo "  the rubber base, and power on. Web UI will be on port 8080."
echo "================================================================"
