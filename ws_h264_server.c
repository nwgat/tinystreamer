#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "jmuxer_js.h"
#include "mkv_mux.h"

#define MAX_CLIENTS 16
#define HTTP_BUF_SIZE 2048
#define PIPE_BUF_BYTES 1048576
#define SOCK_SNDBUF_BYTES 1048576
#define NAL_BUF_SIZE (2 * 1024 * 1024)
#define MAX_PARAM_SIZE 1024
#define CLIENT_TX_BUF_SIZE (8 * 1024 * 1024)
#define CLIENT_DROP_THRESH (4 * 1024 * 1024)

static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* --- Minimal SHA-1 (RFC 3174) for WebSocket Handshake --- */
static inline uint32_t rol32(uint32_t v, int bits) {
    return (v << bits) | (v >> (32 - bits));
}

static void sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE,
             h3 = 0x10325476, h4 = 0xC3D2E1F0;
    size_t padded_len = ((len + 8) / 64 + 1) * 64;
    uint8_t *msg = calloc(padded_len, 1);
    if (!msg) return;
    memcpy(msg, data, len);
    msg[len] = 0x80;
    uint64_t bit_len = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) {
        msg[padded_len - 1 - i] = (uint8_t)(bit_len >> (i * 8));
    }

    for (size_t offset = 0; offset < padded_len; offset += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = ((uint32_t)msg[offset + i * 4] << 24) |
                   ((uint32_t)msg[offset + i * 4 + 1] << 16) |
                   ((uint32_t)msg[offset + i * 4 + 2] << 8) |
                   ((uint32_t)msg[offset + i * 4 + 3]);
        }
        for (int i = 16; i < 80; i++) {
            w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6; }
            uint32_t temp = rol32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol32(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    free(msg);

    uint32_t h[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
}

/* --- Minimal Base64 --- */
static void base64_encode(const uint8_t *in, size_t len, char *out) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, j = 0;
    while (i < len) {
        size_t rem = len - i;
        uint32_t a = in[i++];
        uint32_t b = (rem > 1) ? in[i++] : 0;
        uint32_t c = (rem > 2) ? in[i++] : 0;
        uint32_t t = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(t >> 18) & 63];
        out[j++] = tbl[(t >> 12) & 63];
        out[j++] = (rem > 1) ? tbl[(t >> 6) & 63] : '=';
        out[j++] = (rem > 2) ? tbl[t & 63]        : '=';
    }
    out[j] = '\0';
}

/* --- Embedded HTML Player (Loads /jmuxer.min.js locally) --- */
static const char INDEX_HTML_FMT[] =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<title>Pi Zero 2 W Stream</title>"
    "<style>body{margin:0;background:#000;display:flex;justify-content:center;"
    "align-items:center;height:100vh}video{max-width:100%%;max-height:100%%}</style>"
    "<script src='/jmuxer.min.js'></script>"
    "</head><body><video id='player' muted playsinline></video>"
    "<script>"
    "const v=document.getElementById('player');"
    "let started=false;"
    "setInterval(()=>{if(!v.buffered.length)return;const end=v.buffered.end(v.buffered.length-1);"
    "const lag=end-v.currentTime;"
    "if(!started){if(lag>=0.8){started=true;v.play().catch(()=>{});}return;}"
    "if(lag>4.0)v.currentTime=end-1.2;"
    "if(v.paused&&lag>=0.5)v.play().catch(()=>{});},250);"
    "function start(){"
    "  started=false;"
    "  const jmuxer=new JMuxer({node:'player',mode:'video',flushingTime:400,fps:%d,debug:false});"
    "  const proto=location.protocol==='https:'?'wss://':'ws://';"
    "  const ws=new WebSocket(proto+location.host+'/ws');"
    "  ws.binaryType='arraybuffer';"
    "  ws.onmessage=(e)=>{jmuxer.feed({video:new Uint8Array(e.data)});};"
    "  ws.onclose=()=>{jmuxer.destroy();started=false;setTimeout(start,200);};"
    "}"
    "start();"
    "</script></body></html>";
static char index_html[2048];
static size_t index_html_len = 0;

enum ClientState { STATE_UNUSED = 0, STATE_HTTP, STATE_WS, STATE_MKV };

struct Client {
    int fd;
    enum ClientState state;
    char req[HTTP_BUF_SIZE];
    size_t req_len;
    uint8_t *tx_buf;
    size_t tx_head;
    size_t tx_len;
    int wait_keyframe;
    int mkv_header_sent;
    uint64_t mkv_t0_ms;
    uint64_t mkv_cluster_ms;
};

struct MkvRecorder {
    FILE *fp;
    int header_sent;
    uint64_t t0_ms;
    uint64_t cluster_ms;
};

static inline int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return (flags < 0) ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void close_client(struct Client *c) {
    if (c->fd >= 0) close(c->fd);
    free(c->tx_buf);
    c->tx_buf = NULL;
    c->tx_head = 0;
    c->tx_len = 0;
    c->wait_keyframe = 0;
    c->mkv_header_sent = 0;
    c->mkv_t0_ms = 0;
    c->mkv_cluster_ms = 0;
    c->fd = -1;
    c->state = STATE_UNUSED;
    c->req_len = 0;
}

static void flush_client_tx(struct Client *c) {
    while (c->tx_len > 0) {
        ssize_t n = send(c->fd, c->tx_buf + c->tx_head, c->tx_len,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            c->tx_head += (size_t)n;
            c->tx_len -= (size_t)n;
            if (c->tx_len == 0) c->tx_head = 0;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            fprintf(stderr, "%s viewer write error\n",
                    c->state == STATE_MKV ? "MKV" : "WebSocket");
            close_client(c);
            break;
        }
    }
}

static void queue_client_tx(struct Client *c, const uint8_t *data, size_t len) {
    if (c->state == STATE_UNUSED || len == 0) return;
    if (c->tx_len == 0) {
        ssize_t sent = send(c->fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent == (ssize_t)len) return;
        if (sent < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                fprintf(stderr, "%s viewer write error\n",
                        c->state == STATE_MKV ? "MKV" : "WebSocket");
                close_client(c);
                return;
            }
            sent = 0;
        }
        data += (size_t)sent;
        len -= (size_t)sent;
    }

    if (c->tx_head > 0 && c->tx_head + c->tx_len + len > CLIENT_TX_BUF_SIZE) {
        memmove(c->tx_buf, c->tx_buf + c->tx_head, c->tx_len);
        c->tx_head = 0;
    }
    memcpy(c->tx_buf + c->tx_head + c->tx_len, data, len);
    c->tx_len += len;
}

static void broadcast_ws_frame(struct Client *clients, uint8_t *ws_buf,
                               size_t payload_len, int is_keyframe) {
    uint8_t *send_ptr;
    size_t send_len;

    if (payload_len <= 125) {
        ws_buf[8] = 0x82;
        ws_buf[9] = (uint8_t)payload_len;
        send_ptr = ws_buf + 8;
        send_len = payload_len + 2;
    } else if (payload_len <= 65535) {
        ws_buf[6] = 0x82;
        ws_buf[7] = 126;
        ws_buf[8] = (uint8_t)((payload_len >> 8) & 0xFF);
        ws_buf[9] = (uint8_t)(payload_len & 0xFF);
        send_ptr = ws_buf + 6;
        send_len = payload_len + 4;
    } else {
        ws_buf[0] = 0x82;
        ws_buf[1] = 127;
        uint64_t plen = (uint64_t)payload_len;
        for (int i = 0; i < 8; i++) {
            ws_buf[2 + i] = (uint8_t)((plen >> ((7 - i) * 8)) & 0xFF);
        }
        send_ptr = ws_buf;
        send_len = payload_len + 10;
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct Client *c = &clients[i];
        if (c->state != STATE_WS) continue;

        if (is_keyframe) {
            if (c->tx_len + send_len <= CLIENT_TX_BUF_SIZE) {
                c->wait_keyframe = 0;
                queue_client_tx(c, send_ptr, send_len);
            } else {
                c->wait_keyframe = 1;
            }
        } else {
            if (c->wait_keyframe) continue;
            if (c->tx_len + send_len > CLIENT_DROP_THRESH) {
                c->wait_keyframe = 1;
                continue;
            }
            queue_client_tx(c, send_ptr, send_len);
        }
    }
}

static void broadcast_mkv_frame(struct Client *clients, struct MkvRecorder *rec,
                                const uint8_t *sps, size_t sps_len,
                                const uint8_t *pps, size_t pps_len,
                                const uint8_t *nal, size_t nal_len,
                                int is_keyframe, uint64_t ts_ms, int fps) {
    if (nal_len <= 4 || sps_len <= 4 || pps_len <= 4) return;
    const uint8_t *raw_nal = nal + 4;
    uint32_t raw_len = (uint32_t)(nal_len - 4);

    static uint8_t mkv_hdr[2560];
    size_t mkv_hdr_len = 0;

    /* 1. Optional local .mkv file recording */
    if (rec && rec->fp) {
        if (!rec->header_sent) {
            if (is_keyframe) {
                mkv_hdr_len = mkv_build_header(mkv_hdr, sps, sps_len, pps, pps_len, fps);
                if (mkv_hdr_len > 0) {
                    fwrite(mkv_hdr, 1, mkv_hdr_len, rec->fp);
                    rec->header_sent = 1;
                    rec->t0_ms = ts_ms;
                    rec->cluster_ms = 0;
                }
            }
        }
        if (rec->header_sent) {
            uint64_t rel_ts = ts_ms - rec->t0_ms;
            int64_t delta = (int64_t)(rel_ts - rec->cluster_ms);
            if (is_keyframe || delta > 30000 || delta < 0) {
                uint8_t cl[32];
                rec->cluster_ms = rel_ts;
                size_t cl_len = mkv_build_cluster(cl, rec->cluster_ms);
                fwrite(cl, 1, cl_len, rec->fp);
                delta = 0;
            }
            uint8_t sb[16];
            size_t sb_len = mkv_build_simpleblock_hdr(sb, raw_len, (int16_t)delta, is_keyframe);
            fwrite(sb, 1, sb_len, rec->fp);
            fwrite(raw_nal, 1, raw_len, rec->fp);
        }
    }

    /* 2. Live HTTP /stream.mkv clients */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct Client *c = &clients[i];
        if (c->state != STATE_MKV) continue;

        if (is_keyframe) {
            size_t hdr_need = 0;
            if (!c->mkv_header_sent) {
                if (mkv_hdr_len == 0) {
                    mkv_hdr_len = mkv_build_header(mkv_hdr, sps, sps_len, pps, pps_len, fps);
                }
                if (mkv_hdr_len == 0) continue;
                hdr_need = mkv_hdr_len;
            }
            uint64_t cluster_ts = c->mkv_header_sent ? (ts_ms - c->mkv_t0_ms) : 0;
            uint8_t cl[32], sb[16];
            size_t cl_len = mkv_build_cluster(cl, cluster_ts);
            size_t sb_len = mkv_build_simpleblock_hdr(sb, raw_len, 0, 1);
            size_t total = hdr_need + cl_len + sb_len + raw_len;

            if (c->tx_len + total <= CLIENT_TX_BUF_SIZE) {
                if (!c->mkv_header_sent) {
                    c->mkv_t0_ms = ts_ms;
                    c->mkv_header_sent = 1;
                    queue_client_tx(c, mkv_hdr, mkv_hdr_len);
                }
                c->mkv_cluster_ms = cluster_ts;
                c->wait_keyframe = 0;
                queue_client_tx(c, cl, cl_len);
                queue_client_tx(c, sb, sb_len);
                queue_client_tx(c, raw_nal, raw_len);
            } else {
                c->wait_keyframe = 1;
            }
        } else {
            if (c->wait_keyframe || !c->mkv_header_sent) continue;
            uint64_t rel_ts = ts_ms - c->mkv_t0_ms;
            int64_t delta = (int64_t)(rel_ts - c->mkv_cluster_ms);
            uint8_t cl[32], sb[16];
            size_t cl_len = 0;
            if (delta > 30000 || delta < 0) {
                cl_len = mkv_build_cluster(cl, rel_ts);
                delta = 0;
            }
            size_t sb_len = mkv_build_simpleblock_hdr(sb, raw_len, (int16_t)delta, 0);
            size_t total = cl_len + sb_len + raw_len;

            if (c->tx_len + total > CLIENT_DROP_THRESH) {
                c->wait_keyframe = 1;
                continue;
            }
            if (cl_len > 0) {
                c->mkv_cluster_ms = rel_ts;
                queue_client_tx(c, cl, cl_len);
            }
            queue_client_tx(c, sb, sb_len);
            queue_client_tx(c, raw_nal, raw_len);
        }
    }
}

static ssize_t find_start_code(const uint8_t *buf, size_t len, size_t from) {
    while (from + 4 <= len) {
        const uint8_t *p = memchr(buf + from, 0, len - from - 3);
        if (!p) return -1;
        size_t idx = (size_t)(p - buf);
        if (buf[idx + 1] == 0 && buf[idx + 2] == 0 && buf[idx + 3] == 1) {
            return (ssize_t)idx;
        }
        from = idx + 1;
    }
    return -1;
}

static void process_nal(struct Client *clients, struct MkvRecorder *rec,
                        const uint8_t *nal, size_t nal_len, int fps) {
    static uint8_t sps[MAX_PARAM_SIZE];
    static uint8_t pps[MAX_PARAM_SIZE];
    static size_t sps_len = 0;
    static size_t pps_len = 0;
    static uint8_t ws_buf[10 + NAL_BUF_SIZE + 2 * MAX_PARAM_SIZE] __attribute__((aligned(64)));

    if (nal_len < 5) return;
    uint8_t nal_type = nal[4] & 0x1F;

    if (nal_type == 7) {
        if (nal_len <= MAX_PARAM_SIZE) {
            memcpy(sps, nal, nal_len);
            sps_len = nal_len;
        }
    } else if (nal_type == 8) {
        if (nal_len <= MAX_PARAM_SIZE) {
            memcpy(pps, nal, nal_len);
            pps_len = nal_len;
        }
    } else if (nal_type == 5) {
        if (sps_len == 0 || pps_len == 0) return;
        size_t total = sps_len + pps_len + nal_len;
        if (total > NAL_BUF_SIZE) return;
        uint64_t ts_ms = now_ms();
        uint8_t *dst = ws_buf + 10;
        memcpy(dst, sps, sps_len);
        memcpy(dst + sps_len, pps, pps_len);
        memcpy(dst + sps_len + pps_len, nal, nal_len);
        broadcast_ws_frame(clients, ws_buf, total, 1);
        broadcast_mkv_frame(clients, rec, sps, sps_len, pps, pps_len,
                            nal, nal_len, 1, ts_ms, fps);
    } else if (nal_type == 1) {
        if (nal_len > NAL_BUF_SIZE) return;
        uint64_t ts_ms = now_ms();
        memcpy(ws_buf + 10, nal, nal_len);
        broadcast_ws_frame(clients, ws_buf, nal_len, 0);
        broadcast_mkv_frame(clients, rec, sps, sps_len, pps, pps_len,
                            nal, nal_len, 0, ts_ms, fps);
    }
}

static void handle_http(struct Client *c) {
    ssize_t n = recv(c->fd, c->req + c->req_len, sizeof(c->req) - 1 - c->req_len, 0);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        close_client(c);
        return;
    }
    c->req_len += (size_t)n;
    c->req[c->req_len] = '\0';

    if (!strstr(c->req, "\r\n\r\n")) {
        if (c->req_len >= sizeof(c->req) - 1) close_client(c);
        return;
    }

    if (strncmp(c->req, "GET /ws", 7) == 0) {
        char *key_hdr = strcasestr(c->req, "Sec-WebSocket-Key:");
        if (!key_hdr) { close_client(c); return; }
        key_hdr += 18;
        while (*key_hdr == ' ') key_hdr++;
        char *key_end = strstr(key_hdr, "\r\n");
        if (!key_end || (key_end - key_hdr) > 64) { close_client(c); return; }

        char combined[128];
        size_t klen = (size_t)(key_end - key_hdr);
        memcpy(combined, key_hdr, klen);
        memcpy(combined + klen, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 37);

        uint8_t digest[20];
        char accept_b64[32];
        sha1((uint8_t *)combined, klen + 36, digest);
        base64_encode(digest, 20, accept_b64);

        c->tx_buf = malloc(CLIENT_TX_BUF_SIZE);
        if (!c->tx_buf) { close_client(c); return; }
        c->tx_head = 0;
        c->tx_len = 0;
        c->wait_keyframe = 1;

        char resp[256];
        int rlen = snprintf(resp, sizeof(resp),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n\r\n", accept_b64);
        send(c->fd, resp, (size_t)rlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        c->state = STATE_WS;
        fprintf(stderr, "WebSocket viewer connected\n");
    } else if (strncmp(c->req, "GET /stream.mkv", 15) == 0) {
        c->tx_buf = malloc(CLIENT_TX_BUF_SIZE);
        if (!c->tx_buf) { close_client(c); return; }
        c->tx_head = 0;
        c->tx_len = 0;
        c->wait_keyframe = 1;
        c->mkv_header_sent = 0;
        c->mkv_t0_ms = 0;
        c->mkv_cluster_ms = 0;

        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: video/x-matroska\r\n"
            "Cache-Control: no-cache, no-store\r\n"
            "Connection: close\r\n\r\n");
        c->state = STATE_MKV;
        queue_client_tx(c, (const uint8_t *)hdr, (size_t)hlen);
        fprintf(stderr, "MKV viewer connected\n");
    } else if (strncmp(c->req, "GET /jmuxer.min.js", 18) == 0) {
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/javascript\r\n"
            "Content-Encoding: gzip\r\n"
            "Cache-Control: public, max-age=86400\r\n"
            "Content-Length: %u\r\n"
            "Connection: close\r\n\r\n", jmuxer_min_js_gz_len);
        send(c->fd, hdr, (size_t)hlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        send(c->fd, jmuxer_min_js_gz, jmuxer_min_js_gz_len, MSG_NOSIGNAL | MSG_DONTWAIT);
        close_client(c);
    } else {
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html\r\n"
            "Content-Length: %zu\r\n"
            "Connection: close\r\n\r\n", index_html_len);
        send(c->fd, hdr, (size_t)hlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        send(c->fd, index_html, index_html_len, MSG_NOSIGNAL | MSG_DONTWAIT);
        close_client(c);
    }
}

int main(int argc, char *argv[]) {
    int port = (argc > 1) ? atoi(argv[1]) : 8080;
    int fps = (argc > 2 && atoi(argv[2]) > 0) ? atoi(argv[2]) : 30;
    const char *record_path = (argc > 3 && argv[3][0] != '\0') ? argv[3] : NULL;

    int nhtml = snprintf(index_html, sizeof(index_html), INDEX_HTML_FMT, fps);
    if (nhtml < 0 || (size_t)nhtml >= sizeof(index_html)) return 1;
    index_html_len = (size_t)nhtml;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    struct MkvRecorder rec = {0};
    if (record_path) {
        rec.fp = fopen(record_path, "wb");
        if (!rec.fp) {
            perror("fopen record.mkv");
            return 1;
        }
        setvbuf(rec.fp, NULL, _IOFBF, 65536);
    }

    fcntl(STDIN_FILENO, F_SETPIPE_SZ, PIPE_BUF_BYTES);
    set_nonblocking(STDIN_FILENO);

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        if (rec.fp) fclose(rec.fp);
        return 1;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblocking(listen_fd);

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(listen_fd, 8) < 0) {
        perror("bind/listen");
        close(listen_fd);
        if (rec.fp) fclose(rec.fp);
        return 1;
    }

    struct Client clients[MAX_CLIENTS];
    memset(clients, 0, sizeof(clients));
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].state = STATE_UNUSED;
    }

    static uint8_t nal_buf[NAL_BUF_SIZE] __attribute__((aligned(64)));
    size_t nal_buf_len = 0;
    fprintf(stderr,
        "ws_h264_server listening on http://0.0.0.0:%d\n"
        "  settings:  fps=%d max_clients=%d jmuxer=embedded record=%s\n"
        "  endpoints: / (player), /ws (WebSocket H.264), /stream.mkv (Matroska H.264)\n"
        "  buffers:   pipe=%dKB sndbuf=%dKB nal=%dKB tx=%dKB drop_thresh=%dKB\n",
        port, fps, MAX_CLIENTS, record_path ? record_path : "off",
        PIPE_BUF_BYTES / 1024, SOCK_SNDBUF_BYTES / 1024,
        NAL_BUF_SIZE / 1024, CLIENT_TX_BUF_SIZE / 1024,
        CLIENT_DROP_THRESH / 1024);

    while (g_running) {
        struct pollfd pfds[2 + MAX_CLIENTS];
        int nfds = 0;
        pfds[nfds++] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
        pfds[nfds++] = (struct pollfd){.fd = listen_fd, .events = POLLIN};

        int client_map[MAX_CLIENTS];
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].state != STATE_UNUSED) {
                short ev = POLLIN;
                if (clients[i].tx_len > 0) ev |= POLLOUT;
                client_map[nfds - 2] = i;
                pfds[nfds++] = (struct pollfd){.fd = clients[i].fd, .events = ev};
            }
        }

        if (poll(pfds, (nfds_t)nfds, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* Accept new connections */
        if (pfds[1].revents & POLLIN) {
            while (1) {
                int cfd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK);
                if (cfd < 0) break;

                int nodelay = 1;
                int sndbuf = SOCK_SNDBUF_BYTES;
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
#ifdef TCP_CONGESTION
                setsockopt(cfd, IPPROTO_TCP, TCP_CONGESTION, "bbr", 3);
#endif

                int placed = 0;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (clients[i].state == STATE_UNUSED) {
                        clients[i].fd = cfd;
                        clients[i].state = STATE_HTTP;
                        clients[i].req_len = 0;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) close(cfd);
            }
        }

        /* Handle HTTP handshakes, disconnects, and queued writes */
        for (int p = 2; p < nfds; p++) {
            int idx = client_map[p - 2];
            if (pfds[p].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (clients[idx].state == STATE_HTTP) {
                    handle_http(&clients[idx]);
                } else if (clients[idx].state == STATE_WS || clients[idx].state == STATE_MKV) {
                    uint8_t sink[256];
                    ssize_t r = recv(clients[idx].fd, sink, sizeof(sink), 0);
                    if (r <= 0 && !(r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                        fprintf(stderr, "%s viewer disconnected\n",
                                clients[idx].state == STATE_MKV ? "MKV" : "WebSocket");
                        close_client(&clients[idx]);
                    }
                }
            }
            if ((clients[idx].state == STATE_WS || clients[idx].state == STATE_MKV) &&
                (pfds[p].revents & POLLOUT)) {
                flush_client_tx(&clients[idx]);
            }
        }

        /* Read raw H.264 from stdin, frame Annex-B NALs, and broadcast */
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            if (nal_buf_len >= NAL_BUF_SIZE) nal_buf_len = 0;
            ssize_t n = read(STDIN_FILENO, nal_buf + nal_buf_len,
                             NAL_BUF_SIZE - nal_buf_len);
            if (n == 0) break;
            if (n < 0) continue;
            nal_buf_len += (size_t)n;

            ssize_t s = find_start_code(nal_buf, nal_buf_len, 0);
            if (s < 0) {
                if (nal_buf_len > 3) {
                    memmove(nal_buf, nal_buf + nal_buf_len - 3, 3);
                    nal_buf_len = 3;
                }
            } else {
                ssize_t next;
                while ((next = find_start_code(nal_buf, nal_buf_len, (size_t)s + 4)) >= 0) {
                    process_nal(clients, &rec, nal_buf + s, (size_t)(next - s), fps);
                    s = next;
                }
                size_t rem = nal_buf_len - (size_t)s;
                if (s > 0 && rem > 0) memmove(nal_buf, nal_buf + s, rem);
                nal_buf_len = rem;
            }
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) close_client(&clients[i]);
    close(listen_fd);
    if (rec.fp) {
        fflush(rec.fp);
        fclose(rec.fp);
    }
    return 0;
}
