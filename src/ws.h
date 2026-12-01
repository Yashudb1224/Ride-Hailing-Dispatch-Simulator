/* Minimal single-threaded HTTP + WebSocket server (RFC 6455) on plain
 * sockets: serves the web/ folder and streams simulation frames. */
#ifndef WS_H
#define WS_H

#include <stddef.h>

#ifdef _WIN32
#include <winsock2.h>
typedef SOCKET sock_t;
#else
typedef int sock_t;
#endif

#define MAX_CLIENTS 32

typedef struct {
    sock_t fd;
    int is_ws, closed, fresh, close_after;   /* fresh: needs a full snapshot */
    char *in; size_t inlen, incap;
    char *out; size_t outlen, outoff, outcap;
} Client;

typedef struct Server Server;
typedef void (*TextHandler)(void *ud, Client *c, const char *msg, size_t len);

struct Server {
    sock_t lfd;
    Client *c[MAX_CLIENTS];
    int nc;
    char webroot[512];
    TextHandler on_text;
    void *ud;
};

int server_start(Server *s, int port, const char *webroot, TextHandler on_text, void *ud);
/* Waits up to timeout seconds for network activity and handles it. */
void server_poll(Server *s, double timeout);
void ws_send(Client *c, int opcode, const void *data, size_t len);  /* 1 text, 2 binary */
void ws_broadcast(Server *s, int opcode, const void *data, size_t len);
size_t server_backlog(const Server *s);   /* bytes waiting to be sent */

#endif
