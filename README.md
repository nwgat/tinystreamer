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

## Usage with `libcamera-vid` / `rpicam-vid`

`libcamera-vid` is the older name for `rpicam-vid` and uses the exact same flags. You only need to swap the command name in your launcher script so it pipes raw H.264 into `/usr/local/bin/ws_h264_server`.

### 1. Full Launcher Script (`/usr/local/bin/pi-cam-web.sh`)

Install [`pi-cam-web.sh`](pi-cam-web.sh) to `/usr/local/bin/pi-cam-web.sh` to output uncompressed video to HDMI (`-f`) while streaming H.264 to the browser on port `8080`:

```sh
#!/bin/sh
# /usr/local/bin/pi-cam-web.sh

# Adjust for 720p (1280x720, 2500000) or 1080p (1920x1080, 4500000)
WIDTH=1920
HEIGHT=1080
FPS=30
BITRATE=4500000
PORT=8080

# Replace -f with -n if running headless without an HDMI monitor
exec libcamera-vid -t 0 \
  --width "$WIDTH" \
  --height "$HEIGHT" \
  --framerate "$FPS" \
  --bitrate "$BITRATE" \
  --codec h264 \
  --profile baseline \
  --level 4 \
  --inline \
  --intra "$FPS" \
  --flush \
  -f \
  -o - | /usr/local/bin/ws_h264_server "$PORT"
```

Install, make it executable, and test it:

```sh
cp pi-cam-web.sh /usr/local/bin/pi-cam-web.sh
chmod +x /usr/local/bin/pi-cam-web.sh
/usr/local/bin/pi-cam-web.sh
```

**Verification:** You should see `ws_h264_server listening on http://0.0.0.0:8080` in the terminal, live uncompressed video on your HDMI display, and the stream playing when you open `http://<pi-ip>:8080` in a browser.

### 2. Optional: Auto-Start on Boot with OpenRC

To start automatically on Alpine Linux, install [`pi-cam-web.initd`](pi-cam-web.initd) to `/etc/init.d/pi-cam-web`:

```sh
#!/sbin/openrc-run

name="pi-cam-web"
description="libcamera-vid HDMI display and WebSocket H.264 stream"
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