#include "ws.h"
#include "util.h"
#include <ctype.h>

#ifdef _WIN32
#include <ws2tcpip.h>
#define CLOSESOCK closesocket
#define WOULDBLOCK (WSAGetLastError() == WSAEWOULDBLOCK)
#else
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#define CLOSESOCK close
#define INVALID_SOCKET (-1)
#define WOULDBLOCK (errno == EAGAIN || errno == EWOULDBLOCK)
#endif

#define MAX_BACKLOG (64u << 20)

/* ---------------- SHA-1 and base64 for the handshake ---------------- */

typedef struct { uint32_t h[5]; uint64_t len; unsigned char buf[64]; size_t n; } Sha1;

static uint32_t rol(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }

static void sha1_block(Sha1 *s, const unsigned char *p) {
    uint32_t w[80], a, b, c, d, e;
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

static void sha1(const unsigned char *data, size_t len, unsigned char out[20]) {
    Sha1 s = {{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0}, 0, {0}, 0};
    s.len = len;
    while (len >= 64) { sha1_block(&s, data); data += 64; len -= 64; }
    unsigned char tail[128] = {0};
    memcpy(tail, data, len);
    tail[len] = 0x80;
    size_t tl = len + 1 <= 56 ? 64 : 128;
    uint64_t bits = s.len * 8;
    for (int i = 0; i < 8; i++) tail[tl - 1 - i] = (unsigned char)(bits >> (8 * i));
    sha1_block(&s, tail);
    if (tl == 128) sha1_block(&s, tail + 64);
    for (int i = 0; i < 5; i++) { out[4 * i] = s.h[i] >> 24; out[4 * i + 1] = s.h[i] >> 16; out[4 * i + 2] = s.h[i] >> 8; out[4 * i + 3] = s.h[i]; }
}

static void base64(const unsigned char *in, size_t n, char *out) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[(v >> 18) & 63]; out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

/* ---------------- buffers ---------------- */

static void out_append(Client *c, const void *p, size_t n) {
    if (c->closed) return;
    if (c->outlen - c->outoff + n > MAX_BACKLOG) { c->closed = 1; return; } /* too slow: drop */
    if (c->outoff > 0 && c->outoff == c->outlen) c->outoff = c->outlen = 0;
    if (c->outlen + n > c->outcap) {
        if (c->outoff > 0) { memmove(c->out, c->out + c->outoff, c->outlen - c->outoff); c->outlen -= c->outoff; c->outoff = 0; }
        while (c->outlen + n > c->outcap) c->outcap = c->outcap ? c->outcap * 2 : 65536;
        c->out = xrealloc(c->out, c->outcap);
    }
    memcpy(c->out + c->outlen, p, n);
    c->outlen += n;
}

static void flush(Client *c) {
    while (c->outoff < c->outlen && !c->closed) {
        int k = send(c->fd, c->out + c->outoff, (int)(c->outlen - c->outoff), 0);
        if (k > 0) c->outoff += (size_t)k;
        else { if (k < 0 && WOULDBLOCK) break; c->closed = 1; }
    }
}

void ws_send(Client *c, int opcode, const void *data, size_t len) {
    if (!c->is_ws || c->closed) return;
    unsigned char h[10]; size_t hl;
    h[0] = 0x80 | (unsigned char)opcode;
    if (len < 126) { h[1] = (unsigned char)len; hl = 2; }
    else if (len < 65536) { h[1] = 126; h[2] = len >> 8; h[3] = len & 255; hl = 4; }
    else { h[1] = 127; for (int i = 0; i < 8; i++) h[2 + i] = (unsigned char)((uint64_t)len >> (56 - 8 * i)); hl = 10; }
    out_append(c, h, hl);
    out_append(c, data, len);
    flush(c);
}

void ws_broadcast(Server *s, int opcode, const void *data, size_t len) {
    for (int i = 0; i < s->nc; i++) if (s->c[i]->is_ws && !s->c[i]->fresh) ws_send(s->c[i], opcode, data, len);
}

size_t server_backlog(const Server *s) {
    size_t t = 0;
    for (int i = 0; i < s->nc; i++) t += s->c[i]->outlen - s->c[i]->outoff;
    return t;
}

/* ---------------- HTTP ---------------- */

static const char *mime(const char *p) {
    const char *e = strrchr(p, '.');
    if (!e) return "application/octet-stream";
    if (!strcmp(e, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(e, ".js")) return "application/javascript";
    if (!strcmp(e, ".css")) return "text/css";
    if (!strcmp(e, ".json")) return "application/json";
    if (!strcmp(e, ".svg")) return "image/svg+xml";
    if (!strcmp(e, ".png")) return "image/png";
    return "application/octet-stream";
}

static void http_reply(Client *c, int code, const char *status, const char *type, const char *body, size_t n) {
    char h[512];
    int hl = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n", code, status, type, n);
    out_append(c, h, (size_t)hl);
    out_append(c, body, n);
    flush(c);
}

static int strncasecmp_portable(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]);
        if (x != y || !x) return x - y;
    }
    return 0;
}

static void header_value(const char *req, const char *name, char *out, size_t cap) {
    out[0] = 0;
    size_t nl = strlen(name);
    for (const char *p = req; *p; p++) {
        if ((p == req || p[-1] == '\n') && !strncasecmp_portable(p, name, nl) && p[nl] == ':') {
            p += nl + 1;
            while (*p == ' ') p++;
            size_t i = 0;
            while (*p && *p != '\r' && *p != '\n' && i + 1 < cap) out[i++] = *p++;
            out[i] = 0;
            return;
        }
    }
}

static void serve_file(Server *s, Client *c, const char *path) {
    char clean[256];
    if (!strcmp(path, "/")) path = "/index.html";
    /* only plain file names: letters, digits, '-', '_', '.', no ".." */
    size_t n = strlen(path);
    if (n >= sizeof clean || strstr(path, "..")) { http_reply(c, 403, "Forbidden", "text/plain", "forbidden", 9); return; }
    for (size_t i = 1; i < n; i++)
        if (!isalnum((unsigned char)path[i]) && path[i] != '-' && path[i] != '_' && path[i] != '.') {
            http_reply(c, 404, "Not Found", "text/plain", "not found", 9); return;
        }
    snprintf(clean, sizeof clean, "%s", path + 1);
    char full[1024];
    snprintf(full, sizeof full, "%s/%s", s->webroot, clean);
    FILE *f = fopen(full, "rb");
    if (!f) { http_reply(c, 404, "Not Found", "text/plain", "not found", 9); return; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = xmalloc((size_t)sz);
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    http_reply(c, 200, "OK", mime(clean), buf, got);
    free(buf);
}

static void handle_http(Server *s, Client *c) {
    char *end = strstr(c->in, "\r\n\r\n");
    if (!end) return;                     /* wait for full headers */
    *end = 0;
    char method[8] = {0}, path[300] = {0};
    sscanf(c->in, "%7s %299s", method, path);
    char *q = strchr(path, '?');
    if (q) *q = 0;
    char key[128], upgrade[64];
    header_value(c->in, "Sec-WebSocket-Key", key, sizeof key);
    header_value(c->in, "Upgrade", upgrade, sizeof upgrade);
    c->inlen = 0;
    if (!strcmp(path, "/ws") && key[0] && !strncasecmp_portable(upgrade, "websocket", 9)) {
        char cat[200]; unsigned char dig[20]; char acc[64];
        snprintf(cat, sizeof cat, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
        sha1((unsigned char *)cat, strlen(cat), dig);
        base64(dig, 20, acc);
        char resp[256];
        int rl = snprintf(resp, sizeof resp, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", acc);
        out_append(c, resp, (size_t)rl);
        flush(c);
        c->is_ws = 1; c->fresh = 1;
        return;
    }
    if (strcmp(method, "GET")) { http_reply(c, 405, "Method Not Allowed", "text/plain", "", 0); }
    else serve_file(s, c, path);
    /* close once the reply is flushed */
    if (c->outoff >= c->outlen) c->closed = 1; else c->close_after = 1;
}

/* parse as many complete WebSocket frames as the input holds */
static void handle_ws(Server *s, Client *c) {
    for (;;) {
        unsigned char *p = (unsigned char *)c->in;
        if (c->inlen < 2) return;
        int op = p[0] & 15, masked = p[1] >> 7;
        uint64_t len = p[1] & 127; size_t hl = 2;
        if (len == 126) { if (c->inlen < 4) return; len = (uint64_t)p[2] << 8 | p[3]; hl = 4; }
        else if (len == 127) { if (c->inlen < 10) return; len = 0; for (int i = 0; i < 8; i++) len = len << 8 | p[2 + i]; hl = 10; }
        if (len > (1u << 20)) { c->closed = 1; return; }
        size_t need = hl + (masked ? 4 : 0) + (size_t)len;
        if (c->inlen < need) return;
        unsigned char *mask = p + hl, *data = p + hl + (masked ? 4 : 0);
        if (masked) for (uint64_t i = 0; i < len; i++) data[i] ^= mask[i & 3];
        if (op == 1 && s->on_text) {
            char save = (char)data[len]; data[len] = 0;   /* in buffer has slack */
            s->on_text(s->ud, c, (const char *)data, (size_t)len);
            data[len] = (unsigned char)save;
        } else if (op == 8) { c->closed = 1; return; }
        else if (op == 9) ws_send(c, 10, data, (size_t)len);
        memmove(c->in, c->in + need, c->inlen - need);
        c->inlen -= need;
    }
}

int server_start(Server *s, int port, const char *webroot, TextHandler on_text, void *ud) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return -1;
#endif
    memset(s, 0, sizeof(*s));
    snprintf(s->webroot, sizeof s->webroot, "%s", webroot);
    s->on_text = on_text; s->ud = ud;
    s->lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (s->lfd == INVALID_SOCKET) return -1;
    int yes = 1;
    setsockopt(s->lfd, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* local only */
    a.sin_port = htons((unsigned short)port);
    if (bind(s->lfd, (struct sockaddr *)&a, sizeof a) < 0) return -2;
    if (listen(s->lfd, 16) < 0) return -3;
    return 0;
}

static void set_nonblock(sock_t fd) {
#ifdef _WIN32
    u_long one = 1; ioctlsocket(fd, FIONBIO, &one);
#else
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#endif
    int one2 = 1;
    setsockopt(fd, IPPROTO_TCP, 1 /* TCP_NODELAY */, (const char *)&one2, sizeof one2);
}

void server_poll(Server *s, double timeout) {
    fd_set rd, wr;
    FD_ZERO(&rd); FD_ZERO(&wr);
    FD_SET(s->lfd, &rd);
    sock_t maxfd = s->lfd;
    for (int i = 0; i < s->nc; i++) {
        FD_SET(s->c[i]->fd, &rd);
        if (s->c[i]->outoff < s->c[i]->outlen) FD_SET(s->c[i]->fd, &wr);
        if (s->c[i]->fd > maxfd) maxfd = s->c[i]->fd;
    }
    struct timeval tv;
    if (timeout < 0) timeout = 0;
    tv.tv_sec = (long)timeout;
    tv.tv_usec = (long)((timeout - (long)timeout) * 1e6);
    int r = select((int)maxfd + 1, &rd, &wr, NULL, &tv);
    if (r > 0 && FD_ISSET(s->lfd, &rd)) {
        sock_t fd = accept(s->lfd, NULL, NULL);
        if (fd != INVALID_SOCKET) {
            if (s->nc >= MAX_CLIENTS) CLOSESOCK(fd);
            else {
                set_nonblock(fd);
                Client *c = xcalloc(1, sizeof(Client));
                c->fd = fd;
                s->c[s->nc++] = c;
            }
        }
    }
    for (int i = 0; r > 0 && i < s->nc; i++) {
        Client *c = s->c[i];
        if (FD_ISSET(c->fd, &wr)) flush(c);
        if (FD_ISSET(c->fd, &rd)) {
            GROW(c->in, c->incap, (int)c->inlen + 8192 + 1);
            int k = recv(c->fd, c->in + c->inlen, 8192, 0);
            if (k <= 0) { if (!(k < 0 && WOULDBLOCK)) c->closed = 1; continue; }
            c->inlen += (size_t)k;
            c->in[c->inlen] = 0;
            if (c->is_ws) handle_ws(s, c);
            else if (c->inlen > 16384) c->closed = 1;
            else handle_http(s, c);
        }
    }
    for (int i = 0; i < s->nc; i++) {
        Client *c = s->c[i];
        if (c->close_after && c->outoff >= c->outlen) c->closed = 1;
        if (c->closed) {
            CLOSESOCK(c->fd);
            free(c->in); free(c->out); free(c);
            s->c[i] = s->c[--s->nc];
            i--;
        }
    }
}
