#!/bin/sh
# /usr/local/bin/pi-cam-web.sh

# Load optional Alpine/OpenRC config (survives install.sh upgrades)
[ -r /etc/conf.d/pi-cam-web ] && . /etc/conf.d/pi-cam-web

# Preset: balanced | low-latency | 1080p
PRESET="${PRESET:-balanced}"

case "$PRESET" in
  low-latency)
    DEF_WIDTH=1280; DEF_HEIGHT=720;  DEF_FPS=30; DEF_BITRATE=2000000
    DEF_PROFILE=baseline; DEF_LEVEL=4; DEF_INTRA=15; DEF_DENOISE=cdn_off
    ;;
  1080p)
    DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=20; DEF_BITRATE=2500000
    DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=40; DEF_DENOISE=auto
    ;;
  balanced|*)
    DEF_WIDTH=1280; DEF_HEIGHT=720;  DEF_FPS=25; DEF_BITRATE=2000000
    DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=50; DEF_DENOISE=auto
    ;;
esac

WIDTH="${WIDTH:-$DEF_WIDTH}"
HEIGHT="${HEIGHT:-$DEF_HEIGHT}"
FPS="${FPS:-$DEF_FPS}"
BITRATE="${BITRATE:-$DEF_BITRATE}"
PROFILE="${PROFILE:-$DEF_PROFILE}"
LEVEL="${LEVEL:-$DEF_LEVEL}"
INTRA="${INTRA:-$DEF_INTRA}"
DENOISE="${DENOISE:-$DEF_DENOISE}"
PREVIEW="${PREVIEW:--f}"
PORT="${PORT:-8080}"
RECORD_TARGET="${RECORD_TARGET:-/var/lib/tinystreamer/recordings}"

echo "rpicam-vid: preset=$PRESET ${WIDTH}x${HEIGHT}@${FPS}fps bitrate=$BITRATE profile=$PROFILE level=$LEVEL intra=$INTRA denoise=$DENOISE preview=$PREVIEW" >&2

# Use a FIFO and track both child PIDs so OpenRC status stays 'started' and
# stop/restart cleanly terminates both rpicam-vid and ws_h264_server.
FIFO=$(mktemp -u /tmp/pi-cam-web.XXXXXX)
mkfifo "$FIFO"
CAM_PID=""
SRV_PID=""
cleanup() {
  [ -n "$SRV_PID" ] && kill "$SRV_PID" 2>/dev/null || true
  [ -n "$CAM_PID" ] && kill "$CAM_PID" 2>/dev/null || true
  [ -n "$SRV_PID" ] && wait "$SRV_PID" 2>/dev/null || true
  [ -n "$CAM_PID" ] && wait "$CAM_PID" 2>/dev/null || true
  rm -f "$FIFO"
}
trap 'cleanup; exit 0' INT TERM
trap cleanup EXIT

rpicam-vid -t 0 -v 0 \
  --width "$WIDTH" \
  --height "$HEIGHT" \
  --framerate "$FPS" \
  --bitrate "$BITRATE" \
  --codec h264 \
  --profile "$PROFILE" \
  --level "$LEVEL" \
  --inline \
  --intra "$INTRA" \
  --denoise "$DENOISE" \
  --flush \
  "$PREVIEW" \
  -o - > "$FIFO" &
CAM_PID=$!

/usr/local/bin/ws_h264_server "$PORT" "$FPS" "$RECORD_TARGET" < "$FIFO" &
SRV_PID=$!

wait "$SRV_PID"
