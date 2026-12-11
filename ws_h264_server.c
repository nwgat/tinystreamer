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
#include <unistd.h>

#include "jmuxer_js.h"

#define MAX_CLIENTS 16
#define READ_BUF_SIZE 65535
#define HTTP_BUF_SIZE 2048
#define PIPE_BUF_BYTES 262144
#define SOCK_SNDBUF_BYTES 262144
#define CLIENT_TX_BUF_SIZE (2 * 1024 * 1024)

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
static const char INDEX_HTML[] =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<title>Pi Zero 2 W Stream</title>"
    "<style>body{margin:0;background:#000;display:flex;justify-content:center;"
    "align-items:center;height:100vh}video{max-width:100%;max-height:100%}</style>"
    "<script src='/jmuxer.min.js'></script>"
    "</head><body><video id='player' autoplay muted playsinline></video>"
    "<script>"
    "function findSC(a,from){"
    "  for(let i=from;i<=a.length-4;i++){"
    "    if(a[i]===0&&a[i+1]===0&&a[i+2]===0&&a[i+3]===1)return i;"
    "  }return -1;"
    "}"
    "function start(){"
    "  const jmuxer=new JMuxer({node:'player',mode:'video',flushingTime:50,fps:30,debug:false});"
    "  const proto=location.protocol==='https:'?'wss://':'ws://';"
    "  const ws=new WebSocket(proto+location.host+'/ws');"
    "  ws.binaryType='arraybuffer';"
    "  let buf=new Uint8Array(0),gotKey=false;"
    "  ws.onmessage=(e)=>{"
    "    const chunk=new Uint8Array(e.data);"
    "    const nextBuf=new Uint8Array(buf.length+chunk.length);"
    "    nextBuf.set(buf);nextBuf.set(chunk,buf.length);buf=nextBuf;"
    "    const first=findSC(buf,0);"
    "    if(first<0){if(buf.length>3)buf=buf.slice(buf.length-3);return;}"
    "    if(first>0)buf=buf.subarray(first);"
    "    let pos=0,last=0,sps=-1,cut=-1;"
    "    while(true){"
    "      const nxt=findSC(buf,pos+4);"
    "      if(nxt<0)break;"
    "      const t=buf[pos+4]&0x1f;"
    "      if(!gotKey){"
    "        if(t===7&&sps<0)sps=pos;"
    "        else if(t===5){gotKey=true;const st=sps>=0?sps:pos;jmuxer.feed({video:buf.slice(st,nxt)});buf=buf.subarray(nxt);pos=0;last=0;sps=-1;cut=-1;continue;}"
    "      }else if(t===1||t===5){cut=nxt;}"
    "      pos=nxt;last=nxt;"
    "    }"
    "    if(gotKey&&cut>0){jmuxer.feed({video:buf.slice(0,cut)});buf=buf.subarray(cut);}"
    "    else if(!gotKey){buf=buf.subarray(sps>=0?sps:last);}"
    "    if(buf.length>2097152){buf=new Uint8Array(0);gotKey=false;}"
    "  };"
    "  ws.onclose=()=>{jmuxer.destroy();setTimeout(start,200);};"
    "}"
    "start();"
    "</script></body></html>";

enum ClientState { STATE_UNUSED = 0, STATE_HTTP, STATE_WS };

struct Client {
    int fd;
    enum ClientState state;
    char req[HTTP_BUF_SIZE];
    size_t req_len;
    uint8_t *tx_buf;
    size_t tx_head;
    size_t tx_len;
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
            fprintf(stderr, "WebSocket viewer write error\n");
            close_client(c);
            break;
        }
    }
}

static void queue_client_tx(struct Client *c, const uint8_t *data, size_t len) {
    if (c->tx_len == 0) {
        ssize_t sent = send(c->fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent == (ssize_t)len) return;
        if (sent < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                fprintf(stderr, "WebSocket viewer write error\n");
                close_client(c);
                return;
            }
            sent = 0;
        }
        data += (size_t)sent;
        len -= (size_t)sent;
    }

    if (len > CLIENT_TX_BUF_SIZE || c->tx_len + len > CLIENT_TX_BUF_SIZE) {
        fprintf(stderr, "WebSocket viewer too slow, disconnecting\n");
        struct linger lg = {1, 0};
        setsockopt(c->fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        close_client(c);
        return;
    }
    if (c->tx_head > 0 && c->tx_head + c->tx_len + len > CLIENT_TX_BUF_SIZE) {
        memmove(c->tx_buf, c->tx_buf + c->tx_head, c->tx_len);
        c->tx_head = 0;
    }
    memcpy(c->tx_buf + c->tx_head + c->tx_len, data, len);
    c->tx_len += len;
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

        char resp[256];
        int rlen = snprintf(resp, sizeof(resp),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n\r\n", accept_b64);
        send(c->fd, resp, (size_t)rlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        c->state = STATE_WS;
        fprintf(stderr, "WebSocket viewer connected\n");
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
            "Connection: close\r\n\r\n", sizeof(INDEX_HTML) - 1);
        send(c->fd, hdr, (size_t)hlen, MSG_NOSIGNAL | MSG_DONTWAIT);
        send(c->fd, INDEX_HTML, sizeof(INDEX_HTML) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
        close_client(c);
    }
}

int main(int argc, char *argv[]) {
    int port = (argc > 1) ? atoi(argv[1]) : 8080;
    signal(SIGPIPE, SIG_IGN);

    fcntl(STDIN_FILENO, F_SETPIPE_SZ, PIPE_BUF_BYTES);
    set_nonblocking(STDIN_FILENO);

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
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
        return 1;
    }

    struct Client clients[MAX_CLIENTS];
    memset(clients, 0, sizeof(clients));
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].state = STATE_UNUSED;
    }

    static uint8_t frame_buf[4 + READ_BUF_SIZE] __attribute__((aligned(64)));
    fprintf(stderr, "ws_h264_server listening on http://0.0.0.0:%d\n", port);

    while (1) {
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

        /* Handle HTTP handshakes, WebSocket disconnects, and queued writes */
        for (int p = 2; p < nfds; p++) {
            int idx = client_map[p - 2];
            if (pfds[p].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (clients[idx].state == STATE_HTTP) {
                    handle_http(&clients[idx]);
                } else if (clients[idx].state == STATE_WS) {
                    uint8_t sink[256];
                    ssize_t r = recv(clients[idx].fd, sink, sizeof(sink), 0);
                    if (r <= 0 && !(r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
                        fprintf(stderr, "WebSocket viewer disconnected\n");
                        close_client(&clients[idx]);
                    }
                }
            }
            if (clients[idx].state == STATE_WS && (pfds[p].revents & POLLOUT)) {
                flush_client_tx(&clients[idx]);
            }
        }

        /* Read raw H.264 from stdin and broadcast as WebSocket binary frames */
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(STDIN_FILENO, frame_buf + 4, READ_BUF_SIZE);
            if (n == 0) break;
            if (n < 0) continue;

            uint8_t *send_ptr;
            size_t send_len;
            if (n <= 125) {
                frame_buf[2] = 0x82;
                frame_buf[3] = (uint8_t)n;
                send_ptr = frame_buf + 2;
                send_len = (size_t)n + 2;
            } else {
                frame_buf[0] = 0x82;
                frame_buf[1] = 126;
                frame_buf[2] = (uint8_t)((n >> 8) & 0xFF);
                frame_buf[3] = (uint8_t)(n & 0xFF);
                send_ptr = frame_buf;
                send_len = (size_t)n + 4;
            }

            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i].state != STATE_WS) continue;
                queue_client_tx(&clients[i], send_ptr, send_len);
            }
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) close_client(&clients[i]);
    close(listen_fd);
    return 0;
}
