/*
 * tinyhttpd - a small multithreaded HTTP/1.1 server written from scratch in C.
 *
 * Design:
 *   - main thread accepts connections and pushes client fds onto a bounded queue
 *   - a fixed pool of worker threads pops fds and serves requests (keep-alive aware)
 *   - static files are served from a document root with MIME detection and
 *     path-traversal protection; a few JSON API routes show dynamic responses
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAX_REQ 8192
#define QUEUE_CAP 256
#define KEEPALIVE_SECS 5
#define MAX_KEEPALIVE_REQS 100

/* ------------------------------------------------------------ config/state */
static int g_port = 8080;
static int g_threads = 4;
static char g_root[PATH_MAX] = "./public";
static volatile sig_atomic_t g_running = 1;
static atomic_long g_requests = 0;
static time_t g_started;

/* ---------------------------------------------------------- bounded queue */
typedef struct {
    int fds[QUEUE_CAP];
    int head, tail, count;
    pthread_mutex_t mu;
    pthread_cond_t not_empty, not_full;
} queue_t;

static queue_t q = {.mu = PTHREAD_MUTEX_INITIALIZER,
                    .not_empty = PTHREAD_COND_INITIALIZER,
                    .not_full = PTHREAD_COND_INITIALIZER};

static void queue_push(int fd) {
    pthread_mutex_lock(&q.mu);
    while (q.count == QUEUE_CAP && g_running) pthread_cond_wait(&q.not_full, &q.mu);
    q.fds[q.tail] = fd;
    q.tail = (q.tail + 1) % QUEUE_CAP;
    q.count++;
    pthread_cond_signal(&q.not_empty);
    pthread_mutex_unlock(&q.mu);
}

static int queue_pop(void) {
    pthread_mutex_lock(&q.mu);
    while (q.count == 0 && g_running) pthread_cond_wait(&q.not_empty, &q.mu);
    if (q.count == 0) { pthread_mutex_unlock(&q.mu); return -1; }
    int fd = q.fds[q.head];
    q.head = (q.head + 1) % QUEUE_CAP;
    q.count--;
    pthread_cond_signal(&q.not_full);
    pthread_mutex_unlock(&q.mu);
    return fd;
}

/* ------------------------------------------------------------- utilities */
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;

static void log_access(const char *ip, const char *method, const char *path, int status, long bytes) {
    char ts[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    pthread_mutex_lock(&log_mu);
    printf("%s  %-15s %-6s %-30s %d %ld\n", ts, ip, method, path, status, bytes);
    fflush(stdout);
    pthread_mutex_unlock(&log_mu);
}

static int write_all(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static const char *status_text(int code) {
    switch (code) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        default: return "Unknown";
    }
}

static const char *mime_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    static const char *map[][2] = {
        {".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"},
        {".css", "text/css"}, {".js", "application/javascript"}, {".json", "application/json"},
        {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"},
        {".gif", "image/gif"}, {".svg", "image/svg+xml"}, {".ico", "image/x-icon"},
        {".txt", "text/plain; charset=utf-8"}, {".pdf", "application/pdf"}, {".wasm", "application/wasm"},
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (strcasecmp(dot, map[i][0]) == 0) return map[i][1];
    return "application/octet-stream";
}

static void send_headers(int fd, int code, const char *type, long len, int keep_alive) {
    char date[64], hdr[512];
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\nServer: tinyhttpd/1.0\r\nDate: %s\r\n"
                     "Content-Type: %s\r\nContent-Length: %ld\r\nConnection: %s\r\n\r\n",
                     code, status_text(code), date, type, len, keep_alive ? "keep-alive" : "close");
    write_all(fd, hdr, (size_t)n);
}

static long send_text(int fd, int code, const char *type, int keep_alive, const char *fmt, ...) {
    char body[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof body) n = sizeof body - 1;
    send_headers(fd, code, type, n, keep_alive);
    write_all(fd, body, (size_t)n);
    return n;
}

static long send_error(int fd, int code, int keep_alive) {
    return send_text(fd, code, "text/html; charset=utf-8", keep_alive,
                     "<!doctype html><title>%d %s</title><h1>%d %s</h1><p>tinyhttpd</p>",
                     code, status_text(code), code, status_text(code));
}

/* decode %XX escapes in place; returns -1 on malformed input */
static int url_decode(char *s) {
    char *o = s;
    for (; *s; s++, o++) {
        if (*s == '%') {
            int hi, lo;
            if (!s[1] || !s[2] || sscanf(s + 1, "%1x%1x", &hi, &lo) != 2) return -1;
            *o = (char)(hi * 16 + lo);
            s += 2;
            if (*o == '\0') return -1;
        } else if (*s == '+') {
            *o = ' ';
        } else {
            *o = *s;
        }
    }
    *o = '\0';
    return 0;
}

/* ----------------------------------------------------------------- routes */
static long serve_static(int fd, const char *path, int keep_alive, int head_only, int *status) {
    char rel[PATH_MAX], full[PATH_MAX], real[PATH_MAX];
    snprintf(rel, sizeof rel, "%s", path);
    if (rel[strlen(rel) - 1] == '/') strncat(rel, "index.html", sizeof rel - strlen(rel) - 1);
    if ((size_t)snprintf(full, sizeof full, "%s%s", g_root, rel) >= sizeof full) { *status = 400; return send_error(fd, 400, keep_alive); }

    /* block path traversal: the resolved path must stay inside the document root */
    if (!realpath(full, real)) { *status = 404; return send_error(fd, 404, keep_alive); }
    size_t rootlen = strlen(g_root);
    if (strncmp(real, g_root, rootlen) != 0 || (real[rootlen] != '/' && real[rootlen] != '\0')) {
        *status = 403;
        return send_error(fd, 403, keep_alive);
    }
    struct stat st;
    if (stat(real, &st) < 0) { *status = 404; return send_error(fd, 404, keep_alive); }
    if (S_ISDIR(st.st_mode)) {
        strncat(real, "/index.html", sizeof real - strlen(real) - 1);
        if (stat(real, &st) < 0) { *status = 404; return send_error(fd, 404, keep_alive); }
    }
    int file = open(real, O_RDONLY);
    if (file < 0) { *status = 403; return send_error(fd, 403, keep_alive); }
    send_headers(fd, 200, mime_type(real), st.st_size, keep_alive);
    *status = 200;
    if (!head_only) {
        off_t off = 0;
        while (off < st.st_size) {
            ssize_t n = sendfile(fd, file, &off, (size_t)(st.st_size - off));
            if (n <= 0) { if (errno == EINTR || errno == EAGAIN) continue; break; }
        }
    }
    close(file);
    return st.st_size;
}

static long route(int fd, const char *method, char *path, const char *body, int keep_alive, int *status) {
    char *query = strchr(path, '?');
    if (query) *query++ = '\0';
    if (url_decode(path) < 0) { *status = 400; return send_error(fd, 400, keep_alive); }
    int head_only = strcmp(method, "HEAD") == 0;

    if (strcmp(path, "/api/health") == 0) {
        *status = 200;
        return send_text(fd, 200, "application/json", keep_alive,
                         "{\"status\":\"ok\",\"uptime_s\":%ld,\"requests\":%ld,\"threads\":%d}",
                         (long)(time(NULL) - g_started), atomic_load(&g_requests), g_threads);
    }
    if (strcmp(path, "/api/time") == 0) {
        char ts[64];
        time_t now = time(NULL);
        struct tm tm;
        gmtime_r(&now, &tm);
        strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);
        *status = 200;
        return send_text(fd, 200, "application/json", keep_alive, "{\"utc\":\"%s\",\"epoch\":%ld}", ts, (long)now);
    }
    if (strcmp(path, "/api/echo") == 0) {
        if (strcmp(method, "POST") != 0) { *status = 405; return send_error(fd, 405, keep_alive); }
        *status = 200;
        return send_text(fd, 200, "text/plain; charset=utf-8", keep_alive, "%s", body ? body : "");
    }
    if (strcmp(method, "GET") != 0 && !head_only) { *status = 405; return send_error(fd, 405, keep_alive); }
    return serve_static(fd, path, keep_alive, head_only, status);
}

/* ------------------------------------------------------------- connection */
static void handle_client(int fd) {
    struct sockaddr_in addr;
    socklen_t alen = sizeof addr;
    char ip[INET_ADDRSTRLEN] = "?";
    if (getpeername(fd, (struct sockaddr *)&addr, &alen) == 0) inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof ip);

    struct timeval tv = {.tv_sec = KEEPALIVE_SECS};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    char buf[MAX_REQ + 1];
    size_t used = 0;
    for (int served = 0; served < MAX_KEEPALIVE_REQS && g_running; served++) {
        /* read until the end of the headers */
        char *end;
        while (!(end = memmem(buf, used, "\r\n\r\n", 4))) {
            if (used == MAX_REQ) { send_error(fd, 413, 0); goto done; }
            ssize_t n = recv(fd, buf + used, MAX_REQ - used, 0);
            if (n <= 0) goto done;
            used += (size_t)n;
        }
        size_t header_len = (size_t)(end - buf) + 4;
        buf[header_len - 2] = '\0';

        char method[8], path[2048], version[16];
        if (sscanf(buf, "%7s %2047s %15s", method, path, version) != 3 || path[0] != '/') {
            send_error(fd, 400, 0);
            log_access(ip, "?", "?", 400, 0);
            goto done;
        }
        int keep_alive = strcmp(version, "HTTP/1.1") == 0;
        long content_len = 0;
        for (char *line = strstr(buf, "\r\n"); line && line[2]; line = strstr(line + 2, "\r\n")) {
            char *h = line + 2;
            if (strncasecmp(h, "Connection:", 11) == 0) {
                if (strcasestr(h, "close")) keep_alive = 0;
                if (strcasestr(h, "keep-alive")) keep_alive = 1;
            } else if (strncasecmp(h, "Content-Length:", 15) == 0) {
                content_len = strtol(h + 15, NULL, 10);
            }
        }
        if (content_len < 0 || header_len + (size_t)content_len > MAX_REQ) { send_error(fd, 413, 0); goto done; }

        /* read the body, if any */
        while (used < header_len + (size_t)content_len) {
            ssize_t n = recv(fd, buf + used, MAX_REQ - used, 0);
            if (n <= 0) goto done;
            used += (size_t)n;
        }
        char saved = buf[header_len + content_len];
        buf[header_len + content_len] = '\0';
        const char *body = content_len ? buf + header_len : NULL;

        char logpath[2048];
        snprintf(logpath, sizeof logpath, "%s", path);
        int status = 500;
        long bytes = route(fd, method, path, body, keep_alive, &status);
        atomic_fetch_add(&g_requests, 1);
        log_access(ip, method, logpath, status, bytes);

        /* keep any pipelined bytes for the next request */
        buf[header_len + content_len] = saved;
        size_t consumed = header_len + (size_t)content_len;
        memmove(buf, buf + consumed, used - consumed);
        used -= consumed;
        if (!keep_alive) break;
    }
done:
    close(fd);
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        int fd = queue_pop();
        if (fd < 0) break;
        handle_client(fd);
    }
    return NULL;
}

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void usage(const char *prog) {
    fprintf(stderr, "usage: %s [-p port] [-t threads] [-r docroot]\n", prog);
    exit(1);
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "p:t:r:h")) != -1) {
        if (opt == 'p') g_port = atoi(optarg);
        else if (opt == 't') g_threads = atoi(optarg);
        else if (opt == 'r') snprintf(g_root, sizeof g_root, "%s", optarg);
        else usage(argv[0]);
    }
    if (g_port <= 0 || g_port > 65535 || g_threads <= 0 || g_threads > 256) usage(argv[0]);
    char real_root[PATH_MAX];
    if (!realpath(g_root, real_root)) { perror("document root"); return 1; }
    snprintf(g_root, sizeof g_root, "%s", real_root);

    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port), .sin_addr.s_addr = INADDR_ANY};
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(srv, 128) < 0) { perror("listen"); return 1; }

    g_started = time(NULL);
    pthread_t *pool = calloc((size_t)g_threads, sizeof *pool);
    for (int i = 0; i < g_threads; i++) pthread_create(&pool[i], NULL, worker, NULL);
    printf("tinyhttpd listening on http://localhost:%d  (root %s, %d threads)\n", g_port, g_root, g_threads);
    fflush(stdout);

    while (g_running) {
        int client = accept(srv, NULL, NULL);
        if (client < 0) { if (errno == EINTR) continue; perror("accept"); continue; }
        queue_push(client);
    }

    printf("\nshutting down: served %ld requests\n", atomic_load(&g_requests));
    close(srv);
    pthread_mutex_lock(&q.mu);
    pthread_cond_broadcast(&q.not_empty);
    pthread_cond_broadcast(&q.not_full);
    pthread_mutex_unlock(&q.mu);
    for (int i = 0; i < g_threads; i++) pthread_join(pool[i], NULL);
    free(pool);
    return 0;
}
