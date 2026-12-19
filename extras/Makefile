# Cross-compile recipes for optional AirPlay (shairport-sync) and Snapcast (snapclient)
# targeting the echoroot Buildroot GCC 6.5 / glibc 2.23 ARMv7 soft-float toolchain.
#
# Run inside the echoroot Docker container after `make -C rootfs` has completed:
#   docker/build.sh make -C extras airplay
#   docker/build.sh make -C extras snapclient

TOP      := ..
HOST     := $(TOP)/rootfs/br2echo/host/usr
SYSROOT  := $(HOST)/arm-buildroot-linux-gnueabi/sysroot
IMG      := $(TOP)/rootfs/out
CROSS    := $(HOST)/bin/arm-buildroot-linux-gnueabi-
BUILD    := $(CURDIR)/build

SHAIRPORT_VER := 3.3.9
SNAPCAST_VER  := 0.26.0

.PHONY: all airplay snapclient install-configs clean

all: install-configs

install-configs:
	install -d $(IMG)/etc/init.d $(IMG)/etc
	install -m 0755 S70airplay $(IMG)/etc/init.d/S70airplay
	install -m 0755 S75snapclient $(IMG)/etc/init.d/S75snapclient
	install -m 0644 shairport-sync.conf $(IMG)/etc/shairport-sync.conf
	install -m 0644 snapclient.conf $(IMG)/etc/snapclient.conf

airplay: $(BUILD)/shairport-sync-$(SHAIRPORT_VER)/shairport-sync
	install -m 0755 $< $(IMG)/usr/bin/shairport-sync
	$(MAKE) install-configs

$(BUILD)/shairport-sync-$(SHAIRPORT_VER).tar.gz:
	mkdir -p $(BUILD)
	curl -sSLo $@ https://github.com/mikebrady/shairport-sync/archive/refs/tags/$(SHAIRPORT_VER).tar.gz

$(BUILD)/shairport-sync-$(SHAIRPORT_VER)/shairport-sync: $(BUILD)/shairport-sync-$(SHAIRPORT_VER).tar.gz
	tar -C $(BUILD) -xzf $<
	cd $(BUILD)/shairport-sync-$(SHAIRPORT_VER) && \
		autoreconf -fi && \
		CC="$(CROSS)gcc" CXX="$(CROSS)g++" \
		PKG_CONFIG_SYSROOT_DIR="$(SYSROOT)" \
		PKG_CONFIG_PATH="$(SYSROOT)/usr/lib/pkgconfig" \
		CFLAGS="-O2 -I$(SYSROOT)/usr/include" \
		LDFLAGS="-L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(IMG)/usr/lib -Wl,-rpath-link,$(IMG)/lib" \
		./configure --host=arm-buildroot-linux-gnueabi --prefix=/usr \
			--with-pa --with-avahi --with-ssl=openssl --without-alsa && \
		$(MAKE) -j4

snapclient: $(BUILD)/snapcast-$(SNAPCAST_VER)/client/snapclient
	install -m 0755 $< $(IMG)/usr/bin/snapclient
	$(MAKE) install-configs

$(BUILD)/snapcast-$(SNAPCAST_VER).tar.gz:
	mkdir -p $(BUILD)
	curl -sSLo $@ https://github.com/badaix/snapcast/archive/refs/tags/v$(SNAPCAST_VER).tar.gz

$(BUILD)/snapcast-$(SNAPCAST_VER)/client/snapclient: $(BUILD)/snapcast-$(SNAPCAST_VER).tar.gz
	tar -C $(BUILD) -xzf $<
	cd $(BUILD)/snapcast-$(SNAPCAST_VER)/client && \
		$(MAKE) CXX="$(CROSS)g++" \
			CXXFLAGS="-O2 -std=c++14 -DHAS_PULSE -DHAS_FLAC -DHAS_OPUS -I$(SYSROOT)/usr/include -I../common" \
			LDFLAGS="-L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(IMG)/usr/lib -Wl,-rpath-link,$(IMG)/usr/local/lib" \
			TARGET=LINUX -j4

clean:
	rm -rf $(BUILD)
