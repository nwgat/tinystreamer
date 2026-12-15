#!/bin/sh
# /usr/local/bin/pi-cam-web.sh

# Load optional Alpine/OpenRC config (survives install.sh upgrades)
[ -r /etc/conf.d/pi-cam-web ] && . /etc/conf.d/pi-cam-web

# Presets (Smooth/LL x High/Base for 720p, 1080p25, 1080p30):
#   720p:    balanced (Smooth High), 720p-base (Smooth Base), 720p-ll-high (LL High), low-latency (LL Base)
#   1080p25: 1080p (Smooth High), 1080p-base (Smooth Base), 1080p-ll-high (LL High), 1080p-ll-base (LL Base)
#   1080p30: 1080p30 (Smooth High), 1080p30-base (Smooth Base), 1080p30-ll-high (LL High), 1080p30-ll-base (LL Base)
PRESET="${PRESET:-balanced}"

set_preset_vars() {
  case "$1" in
    720p-base)
      DEF_WIDTH=1280; DEF_HEIGHT=720;  DEF_FPS=25; DEF_BITRATE=2200000
      DEF_PROFILE=baseline; DEF_LEVEL=4; DEF_INTRA=50; DEF_DENOISE=auto
      ;;
    720p-ll-high)
      DEF_WIDTH=1280; DEF_HEIGHT=720;  DEF_FPS=30; DEF_BITRATE=2000000
      DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=15; DEF_DENOISE=cdn_off
      ;;
    low-latency)
      DEF_WIDTH=1280; DEF_HEIGHT=720;  DEF_FPS=30; DEF_BITRATE=2200000
      DEF_PROFILE=baseline; DEF_LEVEL=4; DEF_INTRA=15; DEF_DENOISE=cdn_off
      ;;
    1080p)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=25; DEF_BITRATE=2500000
      DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=50; DEF_DENOISE=auto
      ;;
    1080p-base)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=25; DEF_BITRATE=3000000
      DEF_PROFILE=baseline; DEF_LEVEL=4; DEF_INTRA=50; DEF_DENOISE=auto
      ;;
    1080p-ll-high)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=25; DEF_BITRATE=2800000
      DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=15; DEF_DENOISE=cdn_off
      ;;
    1080p-ll-base)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=25; DEF_BITRATE=3200000
      DEF_PROFILE=baseline; DEF_LEVEL=4; DEF_INTRA=15; DEF_DENOISE=cdn_off
      ;;
    1080p30)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=30; DEF_BITRATE=3500000
      DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=60; DEF_DENOISE=auto
      ;;
    1080p30-base)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=30; DEF_BITRATE=4000000
      DEF_PROFILE=baseline; DEF_LEVEL=4; DEF_INTRA=60; DEF_DENOISE=auto
      ;;
    1080p30-ll-high)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=30; DEF_BITRATE=3500000
      DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=15; DEF_DENOISE=cdn_off
      ;;
    1080p30-ll-base)
      DEF_WIDTH=1920; DEF_HEIGHT=1080; DEF_FPS=30; DEF_BITRATE=4000000
      DEF_PROFILE=baseline; DEF_LEVEL=4; DEF_INTRA=15; DEF_DENOISE=cdn_off
      ;;
    balanced|*)
      PRESET="balanced"
      DEF_WIDTH=1280; DEF_HEIGHT=720;  DEF_FPS=25; DEF_BITRATE=2000000
      DEF_PROFILE=high; DEF_LEVEL=4; DEF_INTRA=50; DEF_DENOISE=auto
      ;;
  esac
}

set_preset_vars "$PRESET"

USER_BITRATE="${BITRATE:-}"
BITRATE_OVERRIDE=0
case "$USER_BITRATE" in
  ''|*[!0-9]*) ;;
  *) [ "$USER_BITRATE" -gt 0 ] && BITRATE_OVERRIDE="$USER_BITRATE" ;;
esac

WIDTH="${WIDTH:-$DEF_WIDTH}"
HEIGHT="${HEIGHT:-$DEF_HEIGHT}"
FPS="${FPS:-$DEF_FPS}"
BITRATE="${BITRATE:-$DEF_BITRATE}"
PROFILE="${PROFILE:-$DEF_PROFILE}"
LEVEL="${LEVEL:-$DEF_LEVEL}"
INTRA="${INTRA:-$DEF_INTRA}"
DENOISE="${DENOISE:-$DEF_DENOISE}"
SENSOR_MODE="${SENSOR_MODE:-auto}"
is_valid_sensor_mode() {
  case "$1" in
    auto) return 0 ;;
    ''|*[!0-9:PU]*) return 1 ;;
    *:*) return 0 ;;
    *) return 1 ;;
  esac
}
if ! is_valid_sensor_mode "$SENSOR_MODE"; then
  SENSOR_MODE="auto"
fi
PREVIEW="${PREVIEW:--f}"
PORT="${PORT:-8080}"
RECORD_TARGET="${RECORD_TARGET:-/var/lib/tinystreamer/recordings}"

HDMI_PREVIEW="$PREVIEW"
case "$PREVIEW" in
  -n|--nopreview) HDMI_ON=0; HDMI_PREVIEW="-f" ;;
  *)              HDMI_ON=1 ;;
esac

# Use a FIFO held open on fd 3 so toggling HDMI (-f <-> -n), switching presets,
# or changing bitrate restarts rpicam-vid without sending EOF to ws_h264_server,
# while tracking child PIDs so OpenRC status stays 'started'.
FIFO=$(mktemp -u /tmp/pi-cam-web.XXXXXX)
CTRL_CMD="${FIFO}.cmd"
CTRL_STATE="${FIFO}.state"
mkfifo "$FIFO"
exec 3<>"$FIFO"

CAM_PID=""
SRV_PID=""
CTRL_PENDING=0
FORCE_HDMI_OFF=0

write_ctrl_state() {
  printf '%s %s %s %s %s %s\n' "$HDMI_ON" "$PRESET" "$FPS" "$BITRATE" "$BITRATE_OVERRIDE" "$SENSOR_MODE" > "${CTRL_STATE}.tmp" && \
    mv -f "${CTRL_STATE}.tmp" "$CTRL_STATE"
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
  echo "rpicam-vid: preset=$PRESET ${WIDTH}x${HEIGHT}@${FPS}fps bitrate=$BITRATE mode=$SENSOR_MODE profile=$PROFILE level=$LEVEL intra=$INTRA denoise=$DENOISE preview=$CUR_PREVIEW" >&2
  if [ "$SENSOR_MODE" != "auto" ] && [ -n "$SENSOR_MODE" ]; then
    rpicam-vid -t 0 -v 0 \
      --mode "$SENSOR_MODE" \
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
  else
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
  fi
  CAM_PID=$!
}

flush_server_pipe() {
  if [ -n "$SRV_PID" ]; then
    kill -USR1 "$SRV_PID" 2>/dev/null || true
    sleep 0.05 2>/dev/null || true
  fi
}

apply_control() {
  WANT_HDMI="$1"
  WANT_PRESET="$2"
  WANT_BITRATE="$3"
  WANT_MODE="$4"
  CHANGED=0

  case "$WANT_HDMI" in
    0|1)
      if [ "$WANT_HDMI" != "$HDMI_ON" ]; then
        HDMI_ON="$WANT_HDMI"
        CHANGED=1
      fi
      ;;
  esac

  case "$WANT_PRESET" in
    balanced|720p-base|720p-ll-high|low-latency|1080p|1080p-base|1080p-ll-high|1080p-ll-base|1080p30|1080p30-base|1080p30-ll-high|1080p30-ll-base)
      if [ "$WANT_PRESET" != "$PRESET" ]; then
        PRESET="$WANT_PRESET"
        set_preset_vars "$PRESET"
        WIDTH="$DEF_WIDTH"; HEIGHT="$DEF_HEIGHT"; FPS="$DEF_FPS"
        PROFILE="$DEF_PROFILE"; LEVEL="$DEF_LEVEL"; INTRA="$DEF_INTRA"; DENOISE="$DEF_DENOISE"
        CHANGED=1
      fi
      ;;
  esac

  case "$WANT_BITRATE" in
    ''|*[!0-9]*) ;;
    0)
      if [ "$BITRATE_OVERRIDE" -ne 0 ]; then
        BITRATE_OVERRIDE=0
      fi
      ;;
    *)
      if [ "$WANT_BITRATE" -ge 250000 ] && [ "$WANT_BITRATE" -le 25000000 ]; then
        BITRATE_OVERRIDE="$WANT_BITRATE"
      fi
      ;;
  esac

  if [ -n "$WANT_MODE" ] && is_valid_sensor_mode "$WANT_MODE"; then
    if [ "$WANT_MODE" != "$SENSOR_MODE" ]; then
      SENSOR_MODE="$WANT_MODE"
      CHANGED=1
    fi
  fi

  set_preset_vars "$PRESET"
  if [ "$BITRATE_OVERRIDE" -gt 0 ]; then
    NEW_BITRATE="$BITRATE_OVERRIDE"
  else
    NEW_BITRATE="$DEF_BITRATE"
  fi
  if [ "$NEW_BITRATE" != "$BITRATE" ]; then
    BITRATE="$NEW_BITRATE"
    CHANGED=1
  fi

  if [ "$CHANGED" -eq 0 ]; then
    write_ctrl_state
    flush_server_pipe
    return
  fi

  stop_cam
  flush_server_pipe
  start_cam
  write_ctrl_state
  if [ "$HDMI_ON" -eq 1 ]; then
    sleep 1
    if ! kill -0 "$CAM_PID" 2>/dev/null; then
      echo "rpicam-vid: HDMI preview ($HDMI_PREVIEW) failed, falling back to -n" >&2
      wait "$CAM_PID" 2>/dev/null || true
      CAM_PID=""
      HDMI_ON=0
      flush_server_pipe
      start_cam
      write_ctrl_state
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
  rm -f "$FIFO" "$CTRL_CMD" "${CTRL_CMD}.tmp" "$CTRL_STATE" "${CTRL_STATE}.tmp"
}

on_ctrl()     { CTRL_PENDING=1; }
on_hdmi_off() { FORCE_HDMI_OFF=1; CTRL_PENDING=1; }

trap 'cleanup; exit 0' INT TERM
trap cleanup EXIT
trap on_ctrl USR1
trap on_hdmi_off USR2

start_cam
write_ctrl_state

TINYSTREAMER_CTRL_PID="$$" \
TINYSTREAMER_CTRL_CMD="$CTRL_CMD" \
TINYSTREAMER_CTRL_STATE="$CTRL_STATE" \
TINYSTREAMER_HDMI_INIT="$HDMI_ON" \
TINYSTREAMER_PRESET_INIT="$PRESET" \
TINYSTREAMER_BITRATE_INIT="$BITRATE" \
TINYSTREAMER_BITRATE_OVERRIDE="$BITRATE_OVERRIDE" \
TINYSTREAMER_MODE_INIT="$SENSOR_MODE" \
  /usr/local/bin/ws_h264_server "$PORT" "$FPS" "$RECORD_TARGET" < "$FIFO" 3>&- &
SRV_PID=$!

while kill -0 "$SRV_PID" 2>/dev/null; do
  if [ "$CTRL_PENDING" -eq 0 ]; then
    wait "$SRV_PID" 2>/dev/null || true
  fi
  while [ "$CTRL_PENDING" -ne 0 ]; do
    CTRL_PENDING=0
    if [ "$FORCE_HDMI_OFF" -ne 0 ]; then
      FORCE_HDMI_OFF=0
      apply_control 0 "$PRESET" "$BITRATE_OVERRIDE" "$SENSOR_MODE"
    elif [ -r "$CTRL_CMD" ]; then
      WANT_HDMI=""
      WANT_PRESET=""
      WANT_BITRATE=""
      WANT_MODE=""
      read -r WANT_HDMI WANT_PRESET WANT_BITRATE WANT_MODE < "$CTRL_CMD" || true
      apply_control "$WANT_HDMI" "$WANT_PRESET" "$WANT_BITRATE" "$WANT_MODE"
    fi
  done
done
