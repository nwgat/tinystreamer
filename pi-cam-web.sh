#!/bin/sh
# /usr/local/bin/pi-cam-web.sh

# Adjust for 720p (1280x720, 2500000) or 1080p (1920x1080, 4500000)
WIDTH=1920
HEIGHT=1080
FPS=30
BITRATE=4500000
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
  --profile baseline \
  --level 4 \
  --inline \
  --intra "$FPS" \
  --flush \
  -f \
  -o - | /usr/local/bin/ws_h264_server "$PORT" "$FPS" "$RECORD_FILE"
