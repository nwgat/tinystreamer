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
