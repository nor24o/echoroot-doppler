# Multi-Room Audio Extras: AirPlay (`shairport-sync`) & Snapcast (`snapclient`)

Both daemons output through **PulseAudio `lab126-sink`**, which routes audio through Amazon's C64x+ DSP playback reference — meaning **on-device wake words and hardware echo cancellation continue to work while AirPlay or Snapcast is playing!**

Both services are **stopped by default** so they consume zero RAM until you start them from the Web UI (`http://<echo>.local:8080`) or via SSH:

```sh
# Start AirPlay (advertises the Echo's node name over Avahi)
/etc/init.d/S70airplay start

# Set Snapcast server host and start Snapcast client
echo 'SNAPCAST_HOST="192.168.1.10"' > /etc/snapclient.conf
/etc/init.d/S75snapclient start
```

## Building with the echoroot Buildroot Toolchain (Linux 2.6.37 / glibc 2.23)

Inside the Docker build container (`docker/build.sh`):

```sh
# Build shairport-sync (AirPlay 1) and/or snapclient (Snapcast)
docker/build.sh make -C extras airplay
docker/build.sh make -C extras snapclient
```

Binaries install to `/usr/bin/shairport-sync` and `/usr/bin/snapclient` on the Echo (or into `rootfs/out/usr/bin/` before running `make -C sdcard`).

> **Note on Linux 2.6.37 / glibc 2.23:**
> - `shairport-sync` (`3.3.9` — classic AirPlay with PulseAudio backend + Avahi + OpenSSL) builds cleanly against glibc 2.23 and GCC 6.5.
> - `snapclient` (`0.26.0` — C++14/17 with PulseAudio backend, built with Boost + Asio/Avahi or standalone static ALSA/Pulse) targets PulseAudio `lab126-sink`.
> - For **Spotify, Plex, YouTube Music, Radio, and multi-room sync without installing extra binaries**, the built-in **Music Assistant `Sendspin`** player in `echo-satellite` is already active out of the box!
