all: sdcard/images/sdcard.img
.PHONY: clean

clean:
	$(MAKE) -C rootfs clean
	rm -rf u-boot/MISTO_INT
	rm -rf u-boot/MISTO_SD
	$(MAKE) -C satellite clean
	$(MAKE) -C sdcard clean

rootfs/out/.stamp_done: rootfs/buildroot/Makefile
	$(MAKE) -C rootfs

u-boot/MISTO_INT/include/config.mk: u-boot/Makefile
	make -C u-boot O=MISTO_INT misto_int_defconfig

u-boot/MISTO_INT/u-boot.bin: u-boot/MISTO_INT/include/config.mk
	$(MAKE) -C u-boot O=MISTO_INT

u-boot/MISTO_SD/include/config.mk: u-boot/Makefile
	make -C u-boot O=MISTO_SD misto_sd_defconfig

u-boot/MISTO_SD/u-boot.bin: u-boot/MISTO_SD/include/config.mk
	$(MAKE) -C u-boot O=MISTO_SD

voice/porcupine_demo_shm: voice/porcupine_demo_shm.c voice/Makefile rootfs/out/.stamp_done
	$(MAKE) -C voice porcupine_demo_shm

voice/porcupine_send_shm: voice/porcupine_send_shm.c voice/Makefile rootfs/out/.stamp_done
	$(MAKE) -C voice porcupine_send_shm

# The voice satellite (satellite/README.md). It links against libraries in
# rootfs/out, so the root filesystem has to exist first; a re-merged root
# filesystem alone does not cause a rebuild.
satellite/echo-satellite: $(wildcard satellite/*.c) satellite/sat.h satellite/Makefile | rootfs/out/.stamp_done
	$(MAKE) -C satellite

rootfs/out/.stamp_post: u-boot/MISTO_INT/u-boot.bin voice/porcupine_demo_shm voice/porcupine_send_shm satellite/echo-satellite rootfs/out/.stamp_done
	@echo "Doing some post-modifications in rootfs"
	@mkdir -p rootfs/out/usr/share/MISTO_INT
	@cp -f u-boot/MISTO_INT/u-boot.bin rootfs/out/usr/share/MISTO_INT/
	@mkdir -p rootfs/out/usr/share/porcupine
	@cp -f voice/porcupine/lib/beaglebone/libpv_porcupine.so rootfs/out/usr/lib/
	@echo "Patching the libpv_porcupine.so for non-hardfloat loading"
	@echo -n 2 | awk '{ printf "%c", $$1 };' | dd of=rootfs/out/usr/lib/libpv_porcupine.so bs=1 seek=37 count=1 conv=notrunc
	@echo "Installing porcupine files"
	cp -f voice/porcupine/lib/common/porcupine_params* rootfs/out/usr/share/porcupine/
	cp -rf voice/porcupine/resources/keyword_files* rootfs/out/usr/share/porcupine/
	cp -f voice/porcupine_demo_shm rootfs/out/usr/bin/
	cp -f voice/porcupine_send_shm rootfs/out/usr/bin/
	@echo "Installing the voice satellite, conversion kit helper, and extras configs"
	install -m 0755 satellite/echo-satellite rootfs/out/usr/bin/
	install -m 0755 satellite/S60satellite rootfs/out/etc/init.d/
	install -m 0644 satellite/echo-satellite.conf rootfs/out/etc/
	install -m 0755 kit/one-step-install.sh rootfs/out/home/root/
	install -m 0755 extras/S70airplay rootfs/out/etc/init.d/
	install -m 0755 extras/S75snapclient rootfs/out/etc/init.d/
	install -m 0644 extras/shairport-sync.conf rootfs/out/etc/
	install -m 0644 extras/snapclient.conf rootfs/out/etc/
	touch rootfs/out/.stamp_post

sdcard/images/sdcard.img: u-boot/MISTO_SD/u-boot.bin rootfs/out/.stamp_post
	@rm -f rootfs/out/.stamp_done rootfs/out/.stamp_post
	@rm -f sdcard/images/rootfs.ext3
	make -C sdcard
