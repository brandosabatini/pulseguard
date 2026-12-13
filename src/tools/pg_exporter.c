/*
 * pg_exporter: tiny HTTP/1.0 server that bridges PulseGuard to Prometheus
 * and to the browser dashboard. On QNX it simply reads the resource-manager
 * files under /dev/pulseguard; on POSIX it reads the directory the daemon
 * writes. Single-threaded, no allocation per request, plain POSIX sockets
 * (link with -lsocket on QNX).
 *
 *   GET /metrics     Prometheus text exposition
 *   GET /status      text table
 *   GET /incidents   JSON lines
 *   GET /trace       JSON for the dashboard
 *   GET /            dashboard (static files from --web DIR)
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef __QNXNTO__
#define DEFAULT_SRC "/dev/pulseguard"
#else
#define DEFAULT_SRC "/tmp/pulseguard"
#endif

static char g_body[1024 * 1024];

static size_t slurp(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return (size_t)-1;
    size_t n = 0;
    for (;;) {
        ssize_t r = read(fd, buf + n, cap - n);
        if (r <= 0) break;
        n += (size_t)r;
        if (n == cap) break;
    }
    close(fd);
    return n;
}

static void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, 0);
        if (w <= 0) { if (errno == EINTR) continue; return; }
        p += w; n -= (size_t)w;
    }
}

static void respond(int fd, int code, const char *ctype, const char *body, size_t n)
{
    char hdr[256];
    int h = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Access-Control-Allow-Origin: *\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     code, code == 200 ? "OK" : "Not Found", ctype, n);
    send_all(fd, hdr, (size_t)h);
    send_all(fd, body, n);
}

static const char *mime(const char *p)
{
    const char *e = strrchr(p, '.');
    if (!e) return "application/octet-stream";
    if (!strcmp(e, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(e, ".js")) return "text/javascript";
    if (!strcmp(e, ".css")) return "text/css";
    if (!strcmp(e, ".json")) return "application/json";
    if (!strcmp(e, ".svg")) return "image/svg+xml";
    if (!strcmp(e, ".png")) return "image/png";
    return "text/plain";
}

int main(int argc, char **argv)
{
    const char *src = DEFAULT_SRC, *web = NULL;
    int port = 9464;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--src")) src = argv[i + 1];
        else if (!strcmp(argv[i], "--web")) web = argv[i + 1];
        else if (!strcmp(argv[i], "--port")) port = atoi(argv[i + 1]);
        else { fprintf(stderr, "usage: %s [--src %s] [--web DIR] [--port 9464]\n", argv[0], DEFAULT_SRC); return 2; }
    }
    signal(SIGPIPE, SIG_IGN);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) { perror("bind"); return 1; }
    if (listen(s, 16) != 0) { perror("listen"); return 1; }
    printf("pg_exporter: http://0.0.0.0:%d/metrics  (source %s%s%s)\n", port, src, web ? ", web " : "", web ? web : "");
    fflush(stdout);

    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) { if (errno == EINTR) continue; perror("accept"); continue; }
        struct timeval tv = { 2, 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char req[2048];
        ssize_t r = recv(c, req, sizeof(req) - 1, 0);
        if (r <= 0) { close(c); continue; }
        req[r] = '\0';
        char method[8] = "", path[512] = "";
        if (sscanf(req, "%7s %511s", method, path) != 2 || strcmp(method, "GET") != 0) {
            respond(c, 404, "text/plain", "bad request\n", 12);
            close(c);
            continue;
        }
        char *q = strchr(path, '?');
        if (q) *q = '\0';

        static const struct { const char *route, *file, *ctype; } views[] = {
            { "/metrics", "metrics", "text/plain; version=0.0.4" },
            { "/status", "status", "text/plain; charset=utf-8" },
            { "/incidents", "incidents", "application/x-ndjson" },
            { "/trace", "trace", "application/json" },
        };
        int done = 0;
        for (size_t v = 0; v < sizeof(views) / sizeof(views[0]); v++) {
            if (strcmp(path, views[v].route) != 0) continue;
            char fp[600];
            snprintf(fp, sizeof(fp), "%s/%s", src, views[v].file);
            size_t n = slurp(fp, g_body, sizeof(g_body));
            if (n == (size_t)-1) respond(c, 404, "text/plain", "pulseguardd not running\n", 24);
            else respond(c, 200, views[v].ctype, g_body, n);
            done = 1;
            break;
        }
        if (!done && web && !strstr(path, "..")) {
            char fp[700];
            snprintf(fp, sizeof(fp), "%s%s", web, strcmp(path, "/") == 0 ? "/index.html" : path);
            size_t n = slurp(fp, g_body, sizeof(g_body));
            if (n != (size_t)-1) { respond(c, 200, mime(fp), g_body, n); done = 1; }
        }
        if (!done) respond(c, 404, "text/plain", "not found\n", 10);
        close(c);
    }
}
