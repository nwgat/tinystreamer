#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$SCRIPT_DIR"

USE_CDN=0
for arg in "$@"; do
    case "$arg" in
        --cdn) USE_CDN=1 ;;
        -h|--help)
            echo "Usage: $0 [--cdn]"
            echo "  --cdn  Build ws_h264_server_cdn.c (loads JMuxer from CDN instead of embedding)"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root (e.g. doas sh $0 or sudo sh $0)" >&2
    exit 1
fi

# 1. Install build dependencies on Alpine Linux
if command -v apk >/dev/null 2>&1; then
    if [ "$USE_CDN" -eq 1 ]; then
        apk add --no-cache build-base
    else
        apk add --no-cache build-base curl gzip xxd
    fi
fi

# 2. Generate embedded jmuxer_js.h if building offline version
if [ "$USE_CDN" -eq 0 ]; then
    SRC="ws_h264_server.c"
    if [ ! -s jmuxer_js.h ]; then
        echo "Fetching jmuxer.min.js and generating jmuxer_js.h..."
        curl -fsSL https://cdn.jsdelivr.net/npm/jmuxer@2.0.5/dist/jmuxer.min.js | gzip -9 > jmuxer.min.js.gz
        xxd -i jmuxer.min.js.gz > jmuxer_js.h
    fi
else
    SRC="ws_h264_server_cdn.c"
fi

# 3. Stop running service and clean up any orphaned processes before replacing binary
if command -v rc-service >/dev/null 2>&1 && [ -x /etc/init.d/pi-cam-web ]; then
    rc-service pi-cam-web stop 2>/dev/null || true
    rc-service pi-cam-web zap 2>/dev/null || true
fi
killall ws_h264_server rpicam-vid 2>/dev/null || true
sleep 1

# 4. Compile ws_h264_server
mkdir -p /usr/local/bin /var/lib/tinystreamer/recordings
ARCH=$(uname -m)
CPU_FLAGS=""
case "$ARCH" in
    aarch64|arm64|armv7*|armv8*) CPU_FLAGS="-mcpu=cortex-a53" ;;
esac

echo "Compiling $SRC -> /usr/local/bin/ws_h264_server..."
# shellcheck disable=SC2086
gcc -O3 $CPU_FLAGS -flto -s -Wall -Wextra -o /usr/local/bin/ws_h264_server "$SRC"

# 5. Install launcher script and OpenRC service
echo "Installing /usr/local/bin/pi-cam-web.sh..."
cp "$SCRIPT_DIR/pi-cam-web.sh" /usr/local/bin/pi-cam-web.sh
chmod 755 /usr/local/bin/pi-cam-web.sh

echo "Installing /etc/init.d/pi-cam-web..."
cp "$SCRIPT_DIR/pi-cam-web.initd" /etc/init.d/pi-cam-web
chmod 755 /etc/init.d/pi-cam-web

mkdir -p /etc/conf.d
if [ ! -f /etc/conf.d/pi-cam-web ]; then
    echo "Installing default /etc/conf.d/pi-cam-web..."
    cp "$SCRIPT_DIR/pi-cam-web.conf" /etc/conf.d/pi-cam-web
    chmod 644 /etc/conf.d/pi-cam-web
else
    echo "Keeping existing /etc/conf.d/pi-cam-web."
fi

# 6. Enable and start OpenRC service
if command -v rc-update >/dev/null 2>&1 && command -v rc-service >/dev/null 2>&1; then
    rc-update add pi-cam-web default
    rc-service pi-cam-web start
    echo "Done! pi-cam-web service enabled and started."
else
    echo "Done! Installed binaries and scripts (OpenRC not found, skipping service start)."
fi
