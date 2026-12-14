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

HDMI_PREVIEW="$PREVIEW"
case "$PREVIEW" in
  -n|--nopreview) HDMI_ON=0; HDMI_PREVIEW="-f" ;;
  *)              HDMI_ON=1 ;;
esac

# Use a FIFO held open on fd 3 so toggling HDMI (-f <-> -n) restarts rpicam-vid
# without sending EOF to ws_h264_server or dropping active browser/MKV viewers,
# while tracking child PIDs so OpenRC status stays 'started' and stop/restart
# cleanly terminates both processes.
FIFO=$(mktemp -u /tmp/pi-cam-web.XXXXXX)
HDMI_STATE="${FIFO}.hdmi"
mkfifo "$FIFO"
exec 3<>"$FIFO"

CAM_PID=""
SRV_PID=""
HDMI_REQ=""

write_hdmi_state() {
  printf '%s\n' "$HDMI_ON" > "${HDMI_STATE}.tmp" && mv -f "${HDMI_STATE}.tmp" "$HDMI_STATE"
}

stop_cam() {
  if [ -n "$CAM_PID" ]; then
    kill "$CAM_PID" 2>/dev/null || true
    i=0
    while kill -0 "$CAM_PID" 2>/dev/null && [ "$i" -lt 30 ]; do
      sleep 0.1 2>/dev/null || sleep 1
      i=$((i + 1))
    done
    if kill -0 "$CAM_PID" 2>/dev/null; then
      kill -9 "$CAM_PID" 2>/dev/null || true
    fi
    wait "$CAM_PID" 2>/dev/null || true
    CAM_PID=""
  fi
}

start_cam() {
  if [ "$HDMI_ON" -eq 1 ]; then
    CUR_PREVIEW="$HDMI_PREVIEW"
  else
    CUR_PREVIEW="-n"
  fi
  echo "rpicam-vid: preset=$PRESET ${WIDTH}x${HEIGHT}@${FPS}fps bitrate=$BITRATE profile=$PROFILE level=$LEVEL intra=$INTRA denoise=$DENOISE preview=$CUR_PREVIEW" >&2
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
    "$CUR_PREVIEW" \
    -o - > "$FIFO" 3>&- &
  CAM_PID=$!
}

switch_hdmi() {
  stop_cam
  start_cam
  write_hdmi_state
  if [ "$HDMI_ON" -eq 1 ]; then
    sleep 1
    if ! kill -0 "$CAM_PID" 2>/dev/null; then
      echo "rpicam-vid: HDMI preview ($HDMI_PREVIEW) failed, falling back to -n" >&2
      wait "$CAM_PID" 2>/dev/null || true
      CAM_PID=""
      HDMI_ON=0
      start_cam
      write_hdmi_state
    fi
  fi
}

cleanup() {
  if [ -n "$SRV_PID" ]; then
    kill "$SRV_PID" 2>/dev/null || true
    wait "$SRV_PID" 2>/dev/null || true
    SRV_PID=""
  fi
  stop_cam
  exec 3>&- 2>/dev/null || true
  rm -f "$FIFO" "$HDMI_STATE" "${HDMI_STATE}.tmp"
}

on_hdmi_on()  { HDMI_REQ="1"; }
on_hdmi_off() { HDMI_REQ="0"; }

trap 'cleanup; exit 0' INT TERM
trap cleanup EXIT
trap on_hdmi_on USR1
trap on_hdmi_off USR2

start_cam
write_hdmi_state

TINYSTREAMER_CTRL_PID="$$" \
TINYSTREAMER_HDMI_STATE="$HDMI_STATE" \
TINYSTREAMER_HDMI_INIT="$HDMI_ON" \
  /usr/local/bin/ws_h264_server "$PORT" "$FPS" "$RECORD_TARGET" < "$FIFO" 3>&- &
SRV_PID=$!

while kill -0 "$SRV_PID" 2>/dev/null; do
  if [ -z "$HDMI_REQ" ]; then
    wait "$SRV_PID" 2>/dev/null || true
  fi
  while [ -n "$HDMI_REQ" ]; do
    WANT="$HDMI_REQ"
    HDMI_REQ=""
    if [ "$WANT" != "$HDMI_ON" ]; then
      HDMI_ON="$WANT"
      switch_hdmi
    else
      write_hdmi_state
    fi
  done
done
