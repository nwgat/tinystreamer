# tinystreamer

Minimal C WebSocket server that reads raw H.264 from `stdin` and broadcasts it as binary WebSocket frames to browser viewers using [JMuxer](https://github.com/samirkumardas/jmuxer).

## Quick Install (Alpine Linux)

Run [`install.sh`](install.sh) as root to install build dependencies, generate `jmuxer_js.h`, compile `/usr/local/bin/ws_h264_server`, install `/usr/local/bin/pi-cam-web.sh` and `/etc/init.d/pi-cam-web`, and enable/start the OpenRC service:

```sh
sh install.sh        # Self-contained offline build (default)
sh install.sh --cdn  # CDN build (loads JMuxer from jsDelivr)
```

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
# Directory for web UI .mkv recordings (default: ./recordings), or a .mkv file to auto-record on start
RECORD_TARGET="/var/lib/tinystreamer/recordings"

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
  -o - | /usr/local/bin/ws_h264_server "$PORT" "$FPS" "$RECORD_TARGET"
```

Install, make it executable, and test it:

```sh
cp pi-cam-web.sh /usr/local/bin/pi-cam-web.sh
chmod +x /usr/local/bin/pi-cam-web.sh
/usr/local/bin/pi-cam-web.sh
```

**Verification:** You should see `ws_h264_server listening on http://0.0.0.0:8080` in the terminal, live uncompressed video on your HDMI display, and the stream playing when you open `http://<pi-ip>:8080` in a browser.

### Matroska (`.mkv`) Streaming & Server-Side Recording

`ws_h264_server` includes a minimal zero-dependency Matroska H.264 muxer (`mkv_mux.h`):

- **Web UI Controls (`/`)**:
  - **Quality & Latency dropdown** (`Z` toggles Smooth ↔ ⚡ LL for the current resolution/profile) — combines Smooth / Low Latency playback tuning and live `rpicam-vid` presets into one control with **Smooth · High**, **Smooth · Base**, **⚡ LL · High**, and **⚡ LL · Base** options for **720p**, **1080p25**, and **1080p30**. Selecting any **⚡ LL** preset switches both the Pi encoder (`--denoise cdn_off`, short GOP `--intra 15`) and the browser/server stream (`flushingTime: 0`, `1.08×` catchup, `/ws?ll=1`, `TCP_NOTSENT_LOWAT=16KB`, `IPTOS_LOWDELAY`, adaptive `64 KB` / `128 KB` / `256 KB` drop threshold); selecting any **Smooth** preset uses `flushingTime: 400ms`, 0.8 s pre-buffer, and 2 s GOP. (When running `ws_h264_server` standalone without `pi-cam-web.sh`, the dropdown falls back to client-side `Smooth` / `⚡ Low Latency`.)
  - **Bitrate dropdown** (`Auto`, `1 Mbps` – `10 Mbps`, available when launched via `pi-cam-web.sh`) — switches `rpicam-vid --bitrate` live without disconnecting viewers; `Auto` tracks each preset's default bitrate, while picking an explicit bitrate locks it across preset switches until set back to `Auto`.
  - **Sensor Mode dropdown** (`Sensor: Auto`, `Sensor: 10-bit 1332×990`, available when launched via `pi-cam-web.sh`) — passes `--mode 1332:990:10:P` to `rpicam-vid` for the Pi HQ Camera (`imx477`), cutting raw CSI-2 → SDRAM bandwidth by ~64% to avoid Unicam FIFO stalls (`UNICAM_DL`) on Pi Zero 2 W.
  - **HDMI dropdown** (`HDMI: Off`, `HDMI: 720p`, `HDMI: 1080p`, `D` shortcut to toggle on/off) — controls uncompressed fullscreen HDMI output (`rpicam-vid -f` vs `-n`) on the Pi Zero 2 W and stays synchronized with the active capture preset (automatically falls back to `-n` if no HDMI display is attached).
  - **📷 Snap** (`S` shortcut) — saves a full-resolution PNG screenshot (`snap_YYYYMMDD_HHMMSS.png`).
  - **● Record / ■ Stop** (`R` shortcut) — records `.mkv` files on the Pi (`rec_YYYYMMDD_HHMMSS.mkv`).
  - **Recordings** (`M` shortcut) — lists saved `.mkv` files with sizes, non-blocking `sendfile` download links, and delete buttons.
  - **Hide** (`H` shortcut, or open `/?clean=1`) — hides all Web UI buttons, menus, and the cursor for an unobstructed view; press `H`, `Esc`, or double-click/double-tap to restore controls.
- **Keyboard shortcuts**: `Z` (Smooth / Low Latency toggle), `D` (Pi HDMI Lossless on/off), `S` (Screenshot), `R` (Record/Stop), `M` (Recordings menu), `H` (Hide/Show all controls), `F` (Fullscreen), `Space` (Play/Pause), `L` (Jump to live), `Esc` (Show controls / Close menu).
- **Encode settings (`/etc/conf.d/pi-cam-web`)**: Edit `/etc/conf.d/pi-cam-web` (installed from [`pi-cam-web.conf`](pi-cam-web.conf) and preserved across `install.sh` upgrades) to choose a boot `PRESET` (`balanced`, `720p-base`, `720p-ll-high`, `low-latency`, `1080p`, `1080p-base`, `1080p-ll-high`, `1080p-ll-base`, `1080p30`, `1080p30-base`, `1080p30-ll-high`, `1080p30-ll-base`) or override `WIDTH`, `HEIGHT`, `FPS`, `BITRATE`, `PROFILE`, `LEVEL`, `INTRA`, `DENOISE`, `SENSOR_MODE`, `PREVIEW`, `PORT`, or `RECORD_TARGET`, then run `rc-service pi-cam-web restart`.
- **Live HTTP stream (`/stream.mkv`)**: Open directly in VLC, `mpv`, `ffplay`, or OBS, or save remotely with `curl`:
  ```sh
  mpv http://<pi-ip>:8080/stream.mkv
  ffplay -fflags nobuffer http://<pi-ip>:8080/stream.mkv
  curl -o recording.mkv http://<pi-ip>:8080/stream.mkv
  ```
- **Recording directory or auto-record file**: Pass a directory (default `./recordings`) or a `.mkv` file path as the 3rd argument:
  ```sh
  ... | /usr/local/bin/ws_h264_server 8080 25 /var/lib/tinystreamer/recordings
  ... | /usr/local/bin/ws_h264_server 8080 25 /path/to/auto_recording.mkv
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