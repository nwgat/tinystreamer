# tinystreamer

Minimal C WebSocket server that reads raw H.264 from `stdin` and broadcasts it as binary WebSocket frames to browser viewers using [JMuxer](https://github.com/samirkumardas/jmuxer).

## Build

### Self-contained / Offline (`ws_h264_server.c`)

Bundles a gzip-compressed copy of `jmuxer.min.js` directly into the binary so the player works without internet access:

```sh
apk add build-base curl gzip xxd
curl -L https://cdn.jsdelivr.net/npm/jmuxer@2.0.5/dist/jmuxer.min.js | gzip -9 > jmuxer.min.js.gz
xxd -i jmuxer.min.js.gz > jmuxer_js.h
gcc -O3 -mcpu=cortex-a53 -flto -s -Wall -Wextra -o /usr/local/bin/ws_h264_server ws_h264_server.c
```

### CDN version (`ws_h264_server_cdn.c`)

Loads `jmuxer.min.js` from jsDelivr CDN (no `jmuxer_js.h` header needed):

```sh
apk add build-base
gcc -O3 -mcpu=cortex-a53 -flto -s -Wall -Wextra -o /usr/local/bin/ws_h264_server ws_h264_server_cdn.c
```

## Usage with `rpicam-vid`

Pipe raw H.264 output from `rpicam-vid` into `/usr/local/bin/ws_h264_server` (on older setups using `libcamera-vid`, the flags are identical).

### 1. Full Launcher Script (`/usr/local/bin/pi-cam-web.sh`)

Install [`pi-cam-web.sh`](pi-cam-web.sh) to `/usr/local/bin/pi-cam-web.sh` to output uncompressed video to HDMI (`-f`) while streaming H.264 to the browser on port `8080`:

```sh
#!/bin/sh
# /usr/local/bin/pi-cam-web.sh

# Smooth Wi-Fi default: 720p25 @ 2 Mbps (or 1080p20 @ 2.5 Mbps: 1920x1080, FPS=20, BITRATE=2500000)
WIDTH=1280
HEIGHT=720
FPS=25
BITRATE=2000000
PORT=8080
# Optional: set a path (e.g. /tmp/stream.mkv) to record locally while streaming
RECORD_FILE=""

# Replace -f with -n if running headless without an HDMI monitor
exec rpicam-vid -t 0 \
  --width "$WIDTH" \
  --height "$HEIGHT" \
  --framerate "$FPS" \
  --bitrate "$BITRATE" \
  --codec h264 \
  --profile high \
  --level 4 \
  --inline \
  --intra "$((FPS * 2))" \
  --flush \
  -f \
  -o - | /usr/local/bin/ws_h264_server "$PORT" "$FPS" "$RECORD_FILE"
```

Install, make it executable, and test it:

```sh
cp pi-cam-web.sh /usr/local/bin/pi-cam-web.sh
chmod +x /usr/local/bin/pi-cam-web.sh
/usr/local/bin/pi-cam-web.sh
```

**Verification:** You should see `ws_h264_server listening on http://0.0.0.0:8080` in the terminal, live uncompressed video on your HDMI display, and the stream playing when you open `http://<pi-ip>:8080` in a browser.

### Matroska (`.mkv`) Streaming & Local Recording

`ws_h264_server` includes a minimal zero-dependency Matroska H.264 muxer (`mkv_mux.h`):

- **Live HTTP stream (`/stream.mkv`)**: Open directly in VLC, `mpv`, `ffplay`, or OBS, or save remotely with `curl`:
  ```sh
  mpv http://<pi-ip>:8080/stream.mkv
  ffplay -fflags nobuffer http://<pi-ip>:8080/stream.mkv
  curl -o recording.mkv http://<pi-ip>:8080/stream.mkv
  ```
- **Local recording on the Pi**: Pass an output file as the 3rd argument (or set `RECORD_FILE` in `pi-cam-web.sh`):
  ```sh
  ... | /usr/local/bin/ws_h264_server 8080 30 /path/to/recording.mkv
  ```

### 2. Optional: Auto-Start on Boot with OpenRC

To start automatically on Alpine Linux, install [`pi-cam-web.initd`](pi-cam-web.initd) to `/etc/init.d/pi-cam-web`:

```sh
#!/sbin/openrc-run

name="pi-cam-web"
description="rpicam-vid HDMI display and WebSocket H.264 stream"
command="/usr/local/bin/pi-cam-web.sh"
command_background=true
pidfile="/run/${RC_SVCNAME}.pid"
output_log="/var/log/pi-cam-web.log"
error_log="/var/log/pi-cam-web.err"

depend() {
    need net udev
}
```

Install, enable, and start the service:

```sh
cp pi-cam-web.initd /etc/init.d/pi-cam-web
chmod +x /etc/init.d/pi-cam-web
rc-update add pi-cam-web default
rc-service pi-cam-web start
```