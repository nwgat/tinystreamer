# tinystreamer

Minimal C WebSocket server that reads raw H.264 from `stdin` and broadcasts it as binary WebSocket frames to browser viewers using [JMuxer](https://github.com/samirkumardas/jmuxer).

## Build

### Self-contained / Offline (`ws_h264_server.c`)

Bundles a gzip-compressed copy of `jmuxer.min.js` directly into the binary so the player works without internet access:

```sh
apk add curl gzip xxd
curl -L https://cdn.jsdelivr.net/npm/jmuxer@2.0.5/dist/jmuxer.min.js | gzip -9 > jmuxer.min.js.gz
xxd -i jmuxer.min.js.gz > jmuxer_js.h
gcc -O3 -mcpu=cortex-a53 -flto -s -Wall -Wextra -o /usr/local/bin/ws_h264_server ws_h264_server.c
```

### CDN version (`ws_h264_server_cdn.c`)

Loads `jmuxer.min.js` from jsDelivr CDN (no `jmuxer_js.h` header needed):

```sh
gcc -O3 -mcpu=cortex-a53 -flto -s -Wall -Wextra -o /usr/local/bin/ws_h264_server ws_h264_server_cdn.c
```