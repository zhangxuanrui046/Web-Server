#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <ctype.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/wait.h>
#include <signal.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "parse.h"

#define SERVER_PORT 9999
#define LISTEN_BACKLOG 128
#define MAX_CLIENTS FD_SETSIZE
#define RECV_BUF_SIZE (64*1024)
#define SEND_BUF_INITIAL (64*1024)
#define KEEPALIVE_TIMEOUT 5 /* seconds idle before closing keep-alive */
#define CGI_TIMEOUT 10      /* CGI执行超时时间（秒） */

#define WEB_ROOT "./static_site" /* change if needed */
#define CGI_ROOT "./cgi-bin"     /* CGI脚本目录 */
#define DEFAULT_INDEX "index.html"

#define ACCESS_LOG_FILE "access.log"
#define ERROR_LOG_FILE  "error.log"

/* ---- Conn struct ---- */
typedef struct {
    int fd;
    int active;
    time_t last_active;
    char *recv_buf;
    int recv_len;
    int recv_cap;
    char *send_buf;
    int send_len;
    int send_off;
    int keep_alive;
    struct sockaddr_in addr;

    /* CGI相关字段 */
    pid_t cgi_pid;           /* CGI子进程PID */
    int cgi_stdin[2];        /* 父进程->CGI 的管道 */
    int cgi_stdout[2];       /* CGI->父进程 的管道 */
    int cgi_active;          /* 是否正在执行CGI */
    time_t cgi_start_time;   /* CGI开始时间 */
    int cgi_header_sent; 
} Conn;

static Conn conns[MAX_CLIENTS];
static FILE *access_log = NULL;
static FILE *error_log = NULL;

/* ---- Logging ---- */
static void log_error(const char *fmt, ...) {
    if (!error_log) return;
    va_list ap;
    va_start(ap, fmt);
    time_t now = time(NULL);
    char tbuf[64];
    strftime(tbuf, sizeof(tbuf), "%a %b %d %H:%M:%S %Y", localtime(&now));
    fprintf(error_log, "[%s] ", tbuf);
    vfprintf(error_log, fmt, ap);
    fprintf(error_log, "\n");
    fflush(error_log);
    va_end(ap);
}
static void log_access(const char *client_ip, const char *req_line, int code, size_t bytes) {
    if (!access_log) return;
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char tbuf[64];
    strftime(tbuf, sizeof(tbuf), "%d/%b/%Y:%H:%M:%S +0000", &tmv);
    fprintf(access_log, "%s - - [%s] \"%s\" %d %zu\n", client_ip, tbuf, req_line, code, bytes);
    fflush(access_log);
}

/* ---- helpers ---- */
static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void sigchld_handler(int sig) {
    (void)sig;
    /* Reap all exited children */
    int status;
    while (waitpid(-1, &status, WNOHANG) > 0) { }
}

/* ---- Conn management ---- */
static void conn_init_all(void) {
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        conns[i].fd = -1;
        conns[i].active = 0;
        conns[i].recv_buf = NULL;
        conns[i].recv_len = 0;
        conns[i].recv_cap = 0;
        conns[i].send_buf = NULL;
        conns[i].send_len = 0;
        conns[i].send_off = 0;
        conns[i].keep_alive = 1;
        conns[i].addr.sin_family = AF_INET;

        conns[i].cgi_pid = -1;
        conns[i].cgi_stdin[0] = -1;
        conns[i].cgi_stdin[1] = -1;
        conns[i].cgi_stdout[0] = -1;
        conns[i].cgi_stdout[1] = -1;
        conns[i].cgi_active = 0;
        conns[i].cgi_start_time = 0;
    }
}

static int conn_add(int fd, struct sockaddr_in *addr) {
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (!conns[i].active) {
            conns[i].fd = fd;
            conns[i].active = 1;
            conns[i].last_active = time(NULL);
            conns[i].recv_cap = RECV_BUF_SIZE;
            conns[i].recv_buf = malloc(conns[i].recv_cap);
            if (!conns[i].recv_buf) { conns[i].active = 0; return -1; }
            conns[i].recv_len = 0;
            conns[i].send_buf = NULL;
            conns[i].send_len = 0;
            conns[i].send_off = 0;
            conns[i].keep_alive = 1;
            if (addr) conns[i].addr = *addr;
            conns[i].cgi_pid = -1;
            conns[i].cgi_stdin[0] = conns[i].cgi_stdin[1] = -1;
            conns[i].cgi_stdout[0] = conns[i].cgi_stdout[1] = -1;
            conns[i].cgi_active = 0;
            conns[i].cgi_start_time = 0;
            return i;
        }
    }
    return -1;
}

/* try to reap child non-blocking and cleanup pipes */
static void conn_close_cgi_resources(Conn *c) {
    if (!c) return;
    if (c->cgi_pid > 0) {
        kill(c->cgi_pid, SIGTERM);
        waitpid(c->cgi_pid, NULL, WNOHANG);
        c->cgi_pid = -1;
    }
    if (c->cgi_stdin[0] != -1) { close(c->cgi_stdin[0]); c->cgi_stdin[0] = -1; }
    if (c->cgi_stdin[1] != -1) { close(c->cgi_stdin[1]); c->cgi_stdin[1] = -1; }
    if (c->cgi_stdout[0] != -1) { close(c->cgi_stdout[0]); c->cgi_stdout[0] = -1; }
    if (c->cgi_stdout[1] != -1) { close(c->cgi_stdout[1]); c->cgi_stdout[1] = -1; }
    c->cgi_active = 0;
    c->cgi_start_time = 0;
}

static void conn_close_idx(int idx) {
    if (idx < 0 || idx >= MAX_CLIENTS) return;
    if (!conns[idx].active) return;

    /* close CGI resources gently */
    conn_close_cgi_resources(&conns[idx]);

    close(conns[idx].fd);
    conns[idx].fd = -1;
    conns[idx].active = 0;
    conns[idx].recv_len = 0;
    if (conns[idx].recv_buf) { free(conns[idx].recv_buf); conns[idx].recv_buf = NULL; }
    if (conns[idx].send_buf) { free(conns[idx].send_buf); conns[idx].send_buf = NULL; }
    conns[idx].send_len = 0;
    conns[idx].send_off = 0;
}

/* send buffer helpers */
static int conn_enqueue_send(Conn *c, const char *data, int len) {
    if (!c) return -1;
    if (len <= 0) return 0;
    if (!c->send_buf) {
        int cap = SEND_BUF_INITIAL;
        while (cap < len) cap *= 2;
        c->send_buf = malloc(cap);
        if (!c->send_buf) return -1;
        c->send_len = 0;
        c->send_off = 0;
    }
    int used = c->send_len - c->send_off;
    if (c->send_off > 0) {
        memmove(c->send_buf, c->send_buf + c->send_off, used);
        c->send_off = 0;
        c->send_len = used;
    }
    int curcap = c->send_len + SEND_BUF_INITIAL;
    int need = used + len;
    if (need > curcap) {
        int newcap = curcap;
        while (newcap < need) newcap *= 2;
        char *nb = realloc(c->send_buf, newcap);
        if (!nb) return -1;
        c->send_buf = nb;
    }
    memcpy(c->send_buf + c->send_len, data, len);
    c->send_len += len;
    return 0;
}

static int conn_flush_send(Conn *c) {
    if (!c || !c->send_buf) return 0;
    while (c->send_off < c->send_len) {
        ssize_t n = send(c->fd, c->send_buf + c->send_off, c->send_len - c->send_off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -1;
        }
        c->send_off += (int)n;
    }
    free(c->send_buf);
    c->send_buf = NULL;
    c->send_len = 0;
    c->send_off = 0;
    return 0;
}

/* build HTTP response header + body buffer */
static char *build_response_buf(int status, const char *reason, const char *content_type,
                                const char *body, size_t body_len, int keep_alive, size_t *out_len) {
    char datebuf[128];
    time_t now = time(NULL);
    struct tm gmt;
    gmtime_r(&now, &gmt);
    strftime(datebuf, sizeof(datebuf), "%a, %d %b %Y %H:%M:%S GMT", &gmt);

    const char *conn = keep_alive ? "keep-alive" : "close";
    char header[1024];
    int hn = snprintf(header, sizeof(header),
                      "HTTP/1.1 %d %s\r\n"
                      "Date: %s\r\n"
                      "Server: Liso/1.0\r\n"
                      "Content-Length: %zu\r\n"
                      "Content-Type: %s\r\n"
                      "Connection: %s\r\n"
                      "\r\n",
                      status, reason, datebuf, body_len, content_type ? content_type : "text/plain", conn);
    if (hn < 0) return NULL;
    *out_len = (size_t)hn + body_len;
    char *buf = malloc(*out_len);
    if (!buf) return NULL;
    memcpy(buf, header, hn);
    if (body_len > 0 && body) memcpy(buf + hn, body, body_len);
    return buf;
}

/* ---- safe build_fs_path (static files) ---- */
static int build_fs_path(const char *uri, char *out_path, size_t out_len) {
    if (!uri || !out_path) return -1;
    /* do not treat CGI as static */
    if (strstr(uri, "/cgi-bin/") != NULL) return -1;

    const char *q = strchr(uri, '?');
    size_t ulen = q ? (size_t)(q - uri) : strlen(uri);
    if (ulen == 0 || ulen >= 4096) return -1;
    char tmp[4096];
    memcpy(tmp, uri, ulen);
    tmp[ulen] = '\0';
    /* reject .. segments */
    if (strstr(tmp, "..")) return -1;
    char final[10240];
    if (tmp[ulen - 1] == '/') {
        snprintf(final, sizeof(final), "%s%s", WEB_ROOT, tmp);
        if (final[strlen(final)-1] != '/') strncat(final, "/", sizeof(final)-strlen(final)-1);
        strncat(final, DEFAULT_INDEX, sizeof(final)-strlen(final)-1);
    } else {
        snprintf(final, sizeof(final), "%s%s", WEB_ROOT, tmp);
    }
    strncpy(out_path, final, out_len-1);
    out_path[out_len-1] = '\0';
    return 0;
}

/* ---- mime and echo ---- */
static const char *guess_mime(const char *path) {
    const char *p = strrchr(path, '.');
    if (!p) return "application/octet-stream";
    ++p;
    if (strcasecmp(p, "html") == 0 || strcasecmp(p, "htm") == 0) return "text/html";
    if (strcasecmp(p, "css") == 0) return "text/css";
    if (strcasecmp(p, "js") == 0) return "application/javascript";
    if (strcasecmp(p, "png") == 0) return "image/png";
    if (strcasecmp(p, "jpg") == 0 || strcasecmp(p, "jpeg") == 0) return "image/jpeg";
    if (strcasecmp(p, "gif") == 0) return "image/gif";
    if (strcasecmp(p, "txt") == 0) return "text/plain";
    return "application/octet-stream";
}

static char *build_echo_body(const Request *req, size_t *out_len) {
    size_t cap = 4096 + (req->body_len ? req->body_len : 0);
    char *b = malloc(cap);
    if (!b) return NULL;
    size_t off = 0;
    off += snprintf(b + off, cap - off, "Method: %s\r\nURI: %s\r\nVersion: %s\r\n",
                    req->http_method, req->http_uri, req->http_version);
    for (size_t i = 0; i < req->header_count; ++i) {
        off += snprintf(b + off, cap - off, "%s: %s\r\n",
                        req->headers[i].header_name ? req->headers[i].header_name : "(null)",
                        req->headers[i].header_value ? req->headers[i].header_value : "(null)");
        if (off + 512 > cap) {
            cap *= 2;
            char *nb = realloc(b, cap);
            if (!nb) { free(b); return NULL; }
            b = nb;
        }
    }
    off += snprintf(b + off, cap - off, "\r\n");
    if (req->body_len > 0 && req->body) {
        if (off + req->body_len + 1 > cap) {
            cap = off + req->body_len + 1;
            char *nb = realloc(b, cap);
            if (!nb) { free(b); return NULL; }
            b = nb;
        }
        memcpy(b + off, req->body, req->body_len);
        off += req->body_len;
        b[off] = '\0';
    }
    *out_len = off;
    return b;
}

/* reply error helper */
static void reply_error_to_conn(Conn *c, int code, const char *reason, const char *client_ip) {
    size_t outlen;
    char *buf = build_response_buf(code, reason, "text/plain", reason ? reason : "", reason ? strlen(reason) : 0, 0, &outlen);
    if (buf) {
        conn_enqueue_send(c, buf, (int)outlen);
        free(buf);
        conn_enqueue_send(c, "\r\n", 2);
    }
    log_error("client %s responded with %d %s", client_ip ? client_ip : "-", code, reason ? reason : "");
}

/* ---- URL-decode helper (for script name) ---- */
static void url_decode_inplace(char *s) {
    char *dst = s;
    for (char *p = s; *p; ++p) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            *dst++ = (char)strtol(hex, NULL, 16);
            p += 2;
        } else if (*p == '+') {
            *dst++ = ' ';
        } else {
            *dst++ = *p;
        }
    }
    *dst = '\0';
}

/* ---- build CGI env (only called in child before exec) ----
   Uses get_header_value from parse.h to fetch headers.
*/
static char **build_cgi_env(Conn *c, Request *req, const char *script_name_only, const char *path_info) {
    /* We'll build the required 21 env vars + NULL */
    int env_count = 21;
    char **env = calloc(env_count + 1, sizeof(char*));
    if (!env) return NULL;
    int i = 0;
    char buf[4096];
    char client_ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &c->addr.sin_addr, client_ip, sizeof(client_ip));

    /* 1 CONTENT_LENGTH */
    snprintf(buf, sizeof(buf), "CONTENT_LENGTH=%zu", req->body_len);
    env[i++] = strdup(buf);
    /* 2 CONTENT_TYPE */
    const char *ct = get_header_value(req, "Content-Type");
    snprintf(buf, sizeof(buf), "CONTENT_TYPE=%s", ct ? ct : "");
    env[i++] = strdup(buf);
    /* 3 GATEWAY_INTERFACE */
    env[i++] = strdup("GATEWAY_INTERFACE=CGI/1.1");
    /* 4 PATH_INFO */
    snprintf(buf, sizeof(buf), "PATH_INFO=%s", path_info ? path_info : "");
    env[i++] = strdup(buf);
    /* 5 QUERY_STRING */
    const char *q = strchr(req->http_uri, '?');
    snprintf(buf, sizeof(buf), "QUERY_STRING=%s", q ? (q + 1) : "");
    env[i++] = strdup(buf);
    /* 6 REMOTE_ADDR */
    snprintf(buf, sizeof(buf), "REMOTE_ADDR=%s", client_ip);
    env[i++] = strdup(buf);
    /* 7 REQUEST_METHOD */
    snprintf(buf, sizeof(buf), "REQUEST_METHOD=%s", req->http_method);
    env[i++] = strdup(buf);
    /* 8 REQUEST_URI */
    snprintf(buf, sizeof(buf), "REQUEST_URI=%s", req->http_uri);
    env[i++] = strdup(buf);
    /* 9 SCRIPT_NAME */
    snprintf(buf, sizeof(buf), "SCRIPT_NAME=/cgi-bin/%s", script_name_only ? script_name_only : "");
    env[i++] = strdup(buf);
    /* 10 SERVER_PORT */
    snprintf(buf, sizeof(buf), "SERVER_PORT=%d", SERVER_PORT);
    env[i++] = strdup(buf);
    /* 11 SERVER_PROTOCOL */
    env[i++] = strdup("SERVER_PROTOCOL=HTTP/1.1");
    /* 12 SERVER_SOFTWARE */
    env[i++] = strdup("SERVER_SOFTWARE=Liso/1.0");

    /* 13-21 HTTP_* */
    const char *header_names[] = {
        "Accept", "Referer", "Accept-Encoding", "Accept-Language",
        "Accept-Charset", "Host", "Cookie", "User-Agent", "Connection"
    };
    const char *env_names[] = {
        "HTTP_ACCEPT", "HTTP_REFERER", "HTTP_ACCEPT_ENCODING",
        "HTTP_ACCEPT_LANGUAGE", "HTTP_ACCEPT_CHARSET", "HTTP_HOST",
        "HTTP_COOKIE", "HTTP_USER_AGENT", "HTTP_CONNECTION"
    };
    for (int k = 0; k < 9; ++k) {
        const char *hv = get_header_value(req, header_names[k]);
        snprintf(buf, sizeof(buf), "%s=%s", env_names[k], hv ? hv : "");
        env[i++] = strdup(buf);
    }
    env[env_count] = NULL;
    return env;
}

/* New: forward CGI output robustly and finish handling when EOF */
static void forward_cgi_output_and_maybe_finish(Conn *c, int conn_idx) {
    if (!c) return;
    char buf[8192];
    ssize_t rn;

    for (;;) {
        rn = read(c->cgi_stdout[0], buf, sizeof(buf));

        if (rn > 0) {

            /* >>> 修复关键：第一次输出自动补 HTTP 响应头 <<< */
            if (!c->cgi_header_sent) {
                conn_enqueue_send(c, "HTTP/1.1 200 OK\r\n", 17);
                c->cgi_header_sent = 1;
            }

            /* enqueue CGI output to client's send buffer */
            if (conn_enqueue_send(c, buf, (int)rn) < 0) {
                conn_close_idx(conn_idx);
                return;
            }

            c->last_active = time(NULL);
            continue;
        }

        if (rn == 0) {
            int status = 0;
            pid_t w = waitpid(c->cgi_pid, &status, WNOHANG);
            if (w > 0) {
                if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
                    conn_enqueue_send(c, "\r\n", 2);
                } else {
                    reply_error_to_conn(c, 500, "Internal Server Error", "CGI_EXIT_ERROR");
                }
            }

            conn_close_cgi_resources(c);

            if (!c->keep_alive) {
                conn_flush_send(c);
                conn_close_idx(conn_idx);
            }
            return;
        }

        if (rn < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (errno == EINTR) continue;

            reply_error_to_conn(c, 500, "Internal Server Error", "CGI_READ_ERROR");
            conn_close_cgi_resources(c);
            if (!c->keep_alive) conn_close_idx(conn_idx);
            return;
        }
    }
}



/* ---- handle CGI request: create pipes, fork, exec; parent returns and main loop will read CGI stdout ---- */
static void handle_cgi_request(Conn *c, Request *req) {
    char client_ip[INET_ADDRSTRLEN] = "unknown";
    inet_ntop(AF_INET, &c->addr.sin_addr, client_ip, sizeof(client_ip));
    char reqline[8192];
    snprintf(reqline, sizeof(reqline), "%s %s %s", req->http_method, req->http_uri, req->http_version);

    const char *uri = req->http_uri;
    const char *cgi_start = strstr(uri, "/cgi-bin/");
    if (!cgi_start) {
        reply_error_to_conn(c, 400, "Bad Request", client_ip);
        log_access(client_ip, reqline, 400, 0);
        return;
    }

    /* extract script name only (between /cgi-bin/ and next / or ? or end) */
    const char *script_body = cgi_start + strlen("/cgi-bin/");
    const char *end1 = strchr(script_body, '/');
    const char *end2 = strchr(script_body, '?');
    const char *end = NULL;
    if (end1 && end2) end = (end1 < end2) ? end1 : end2;
    else if (end1) end = end1;
    else if (end2) end = end2;
    else end = script_body + strlen(script_body);
    size_t script_name_len = (size_t)(end - script_body);
    if (script_name_len == 0 || script_name_len >= 1023) {
        reply_error_to_conn(c, 400, "Bad Request", client_ip);
        log_access(client_ip, reqline, 400, 0);
        return;
    }

    char script_name_only[1024];
    memcpy(script_name_only, script_body, script_name_len);
    script_name_only[script_name_len] = '\0';
    /* decode and reject dangerous sequences */
    url_decode_inplace(script_name_only);
    if (strstr(script_name_only, "..")) {
        reply_error_to_conn(c, 400, "Bad Request", client_ip);
        log_access(client_ip, reqline, 400, 0);
        return;
    }

    /* path_info is portion after script name up to ? */
    char path_info[4096] = "";
    if (*end == '/') {
        const char *pi_start = end;
        const char *q = strchr(pi_start, '?');
        size_t pi_len = q ? (size_t)(q - pi_start) : strlen(pi_start);
        if (pi_len >= sizeof(path_info)) pi_len = sizeof(path_info)-1;
        memcpy(path_info, pi_start, pi_len);
        path_info[pi_len] = '\0';
        url_decode_inplace(path_info);
    }

    /* construct filesystem script path */
    char script_path[4096];
    snprintf(script_path, sizeof(script_path), "%s/%s", CGI_ROOT, script_name_only);

    struct stat st;
    if (stat(script_path, &st) != 0 || !S_ISREG(st.st_mode) || !(st.st_mode & S_IXUSR)) {
        reply_error_to_conn(c, 404, "Not Found", client_ip);
        log_access(client_ip, reqline, 404, 0);
        return;
    }

    /* create pipes */
    if (pipe(c->cgi_stdin) < 0 || pipe(c->cgi_stdout) < 0) {
        reply_error_to_conn(c, 500, "Internal Server Error", client_ip);
        log_access(client_ip, reqline, 500, 0);
        if (c->cgi_stdin[0] != -1) { close(c->cgi_stdin[0]); c->cgi_stdin[0] = -1; }
        if (c->cgi_stdin[1] != -1) { close(c->cgi_stdin[1]); c->cgi_stdin[1] = -1; }
        if (c->cgi_stdout[0] != -1) { close(c->cgi_stdout[0]); c->cgi_stdout[0] = -1; }
        if (c->cgi_stdout[1] != -1) { close(c->cgi_stdout[1]); c->cgi_stdout[1] = -1; }
        return;
    }

    /* set read end non-blocking in parent */
    int flags = fcntl(c->cgi_stdout[0], F_GETFL, 0);
    if (flags != -1) fcntl(c->cgi_stdout[0], F_SETFL, flags | O_NONBLOCK);

    pid_t pid = fork();
    if (pid < 0) {
        reply_error_to_conn(c, 500, "Internal Server Error", client_ip);
        log_access(client_ip, reqline, 500, 0);
        close(c->cgi_stdin[0]); close(c->cgi_stdin[1]); close(c->cgi_stdout[0]); close(c->cgi_stdout[1]);
        c->cgi_stdin[0] = c->cgi_stdin[1] = c->cgi_stdout[0] = c->cgi_stdout[1] = -1;
        return;
    }

    if (pid == 0) {
        /* child */
        /* dup pipes */
        close(c->cgi_stdin[1]); /* child reads stdin from cgi_stdin[0] */
        close(c->cgi_stdout[0]); /* child writes stdout to cgi_stdout[1] */
        dup2(c->cgi_stdin[0], STDIN_FILENO);
        dup2(c->cgi_stdout[1], STDOUT_FILENO);
        dup2(c->cgi_stdout[1], STDERR_FILENO);
        close(c->cgi_stdin[0]);
        close(c->cgi_stdout[1]);

        /* build env */
        char **env = build_cgi_env(c, req, script_name_only, path_info);

        /* argv */
        char *argv[2];
        argv[0] = script_path;
        argv[1] = NULL;

        /* exec */
        if (env) execve(script_path, argv, env);
        else execve(script_path, argv, NULL);

        /* exec failed */
        _exit(127);
    }

    /* parent */
    c->cgi_pid = pid;
    close(c->cgi_stdin[0]); /* parent writes to cgi_stdin[1] */
    close(c->cgi_stdout[1]); /* parent reads from cgi_stdout[0] */

    /* write POST body robustly */
    if (strcasecmp(req->http_method, "POST") == 0 && req->body_len > 0 && req->body) {
        size_t off = 0;
        while (off < req->body_len) {
            ssize_t w = write(c->cgi_stdin[1], req->body + off, req->body_len - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) { usleep(1000); continue; }
                log_error("write to CGI stdin failed: %s", strerror(errno));
                break;
            }
            off += (size_t)w;
        }
    }
    /* close parent's write end to signal EOF to CGI */
    close(c->cgi_stdin[1]);
    c->cgi_stdin[1] = -1;

    /* flag active and set start time */
    c->cgi_active = 1;
    c->cgi_start_time = time(NULL);

    /* log access now (size unknown - report 0) */
    log_access(client_ip, reqline, 200, 0);
    return;
}

/* ---- handle request (static + post echo + cgi dispatch) ---- */
static void handle_request_on_conn(Conn *c, Request *req) {
    char client_ip[INET_ADDRSTRLEN] = "unknown";
    inet_ntop(AF_INET, &c->addr.sin_addr, client_ip, sizeof(client_ip));
    char reqline[8192];
    snprintf(reqline, sizeof(reqline), "%s %s %s", req->http_method, req->http_uri, req->http_version);

    /* 检查是否为CGI请求 */
    if (strstr(req->http_uri, "/cgi-bin/") != NULL) {
        handle_cgi_request(c, req);
        return;
    }

    if (strcasecmp(req->http_method, "GET") == 0 || strcasecmp(req->http_method, "HEAD") == 0) {
        char fs_path[10240];
        if (build_fs_path(req->http_uri, fs_path, sizeof(fs_path)) != 0) {
            reply_error_to_conn(c, 400, "Bad Request", client_ip);
            log_access(client_ip, reqline, 400, 0);
            return;
        }
        struct stat st;
        if (stat(fs_path, &st) != 0) {
            reply_error_to_conn(c, 404, "Not Found", client_ip);
            log_access(client_ip, reqline, 404, 0);
            return;
        }
        if (!S_ISREG(st.st_mode)) {
            reply_error_to_conn(c, 404, "Not Found", client_ip);
            log_access(client_ip, reqline, 404, 0);
            return;
        }
        size_t fsize = (size_t)st.st_size;
        const char *mime = guess_mime(fs_path);
        char *filebuf = NULL;
        if (strcasecmp(req->http_method, "GET") == 0) {
            FILE *f = fopen(fs_path, "rb");
            if (!f) { reply_error_to_conn(c, 404, "Not Found", client_ip); log_access(client_ip, reqline, 404, 0); return; }
            filebuf = malloc(fsize ? fsize : 1);
            if (!filebuf) { fclose(f); reply_error_to_conn(c, 500, "Internal Server Error", client_ip); log_access(client_ip, reqline, 500, 0); return; }
            size_t r = fread(filebuf, 1, fsize, f);
            fclose(f);
            if (r != fsize) { free(filebuf); reply_error_to_conn(c, 500, "Internal Server Error", client_ip); log_access(client_ip, reqline, 500, 0); return; }
        }
        size_t outlen;
        char *resp = build_response_buf(200, "OK", mime, (strcasecmp(req->http_method,"HEAD")==0) ? "" : filebuf, (strcasecmp(req->http_method,"HEAD")==0) ? 0 : fsize, req->keep_alive, &outlen);
        if (resp) {
            conn_enqueue_send(c, resp, (int)outlen);
            free(resp);
            conn_enqueue_send(c, "\r\n", 2);
        }
        if (filebuf) free(filebuf);
        log_access(client_ip, reqline, 200, fsize);
        return;
    } else if (strcasecmp(req->http_method, "POST") == 0) {
        size_t bodylen;
        char *body = build_echo_body(req, &bodylen);
        size_t outlen;
        char *resp = build_response_buf(200, "OK", "text/plain; charset=utf-8", body ? body : "", body ? bodylen : 0, req->keep_alive, &outlen);
        if (resp) {
            conn_enqueue_send(c, resp, (int)outlen);
            free(resp);
            conn_enqueue_send(c, "\r\n", 2);
        }
        if (body) free(body);
        log_access(client_ip, reqline, 200, outlen);
        return;
    } else {
        reply_error_to_conn(c, 501, "Not Implemented", client_ip);
        log_access(client_ip, reqline, 501, 0);
        return;
    }
}

/* ---- main loop ---- */
int main(void) {
    int listenfd;
    struct sockaddr_in addr;
    fd_set readfds, writefds;
    int maxfd;

    /* install SIGCHLD handler to reap children */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);

    access_log = fopen(ACCESS_LOG_FILE, "a");
    error_log = fopen(ERROR_LOG_FILE, "a");
    if (!access_log || !error_log) {
        fprintf(stderr, "Failed to open log files\n");
        return 1;
    }

    listenfd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenfd < 0) { perror("socket"); return 1; }
    int opt = 1;
    setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(listenfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); close(listenfd); return 1; }
    if (listen(listenfd, LISTEN_BACKLOG) < 0) { perror("listen"); close(listenfd); return 1; }

    set_nonblocking(listenfd);
    conn_init_all();

    fprintf(stdout, "HTTP Server listening on 0.0.0.0:%d\n", SERVER_PORT);

    while (1) {
        FD_ZERO(&readfds);
        FD_ZERO(&writefds);
        FD_SET(listenfd, &readfds);
        maxfd = listenfd;

        time_t now = time(NULL);

        /* 设置文件描述符集 */
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (!conns[i].active) continue;
            int fd = conns[i].fd;
            FD_SET(fd, &readfds);
            if (conns[i].send_buf && conns[i].send_off < conns[i].send_len) FD_SET(fd, &writefds);
            if (fd > maxfd) maxfd = fd;

            /* CGI 管道可读 */
            if (conns[i].cgi_active && conns[i].cgi_stdout[0] != -1) {
                FD_SET(conns[i].cgi_stdout[0], &readfds);
                if (conns[i].cgi_stdout[0] > maxfd) maxfd = conns[i].cgi_stdout[0];
            }

            /* Keep-alive 超时 */
            if (conns[i].keep_alive && (now - conns[i].last_active) > KEEPALIVE_TIMEOUT) {
                conn_close_idx(i);
                continue;
            }

            /* CGI 超时 */
            if (conns[i].cgi_active && (now - conns[i].cgi_start_time) > CGI_TIMEOUT) {
                log_error("CGI timeout for client fd %d, killing pid %d", conns[i].fd, (int)conns[i].cgi_pid);
                reply_error_to_conn(&conns[i], 500, "Internal Server Error", "CGI_TIMEOUT");
                conn_close_cgi_resources(&conns[i]);
            }
        }

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        int ready = select(maxfd + 1, &readfds, &writefds, NULL, &tv);
        if (ready < 0) { if (errno == EINTR) continue; perror("select"); break; }

        /* 新连接 */
        if (FD_ISSET(listenfd, &readfds)) {
            struct sockaddr_in cli;
            socklen_t cli_len = sizeof(cli);
            int cfd = accept(listenfd, (struct sockaddr *)&cli, &cli_len);
            if (cfd >= 0) {
                set_nonblocking(cfd);
                int idx = conn_add(cfd, &cli);
                if (idx < 0) close(cfd);
                else {
                    char cip[INET_ADDRSTRLEN];
                    inet_ntop(AF_INET, &cli.sin_addr, cip, sizeof(cip));
                    fprintf(stdout, "Accepted %s:%d (idx=%d)\n", cip, ntohs(cli.sin_port), idx);
                }
            }
        }

        /* 处理现有连接 */
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (!conns[i].active) continue;
            int fd = conns[i].fd;
            Conn *c = &conns[i];

            /* 可写 => flush send */
            if (FD_ISSET(fd, &writefds)) {
                if (conn_flush_send(c) < 0) { conn_close_idx(i); continue; }
            }

            /* 可读 => 接收请求 */
            if (FD_ISSET(fd, &readfds)) {
                ssize_t n = recv(fd, c->recv_buf + c->recv_len, c->recv_cap - c->recv_len, 0);
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) { }
                    else { conn_close_idx(i); }
                    continue;
                } else if (n == 0) {
                    conn_close_idx(i);
                    continue;
                } else {
                    c->recv_len += (int)n;
                    c->last_active = time(NULL);
                }

                while (c->recv_len > 0) {
                    Request *req = parse(c->recv_buf, c->recv_len, c->fd);
                    int consumed = get_last_parsed_consumed();
                    int perr = get_last_parse_error();
                    if (req == NULL && consumed == 0 && perr == 0) {
                        break;
                    }
                    if (req == NULL && consumed > 0) {
                        char client_ip[INET_ADDRSTRLEN] = "unknown";
                        inet_ntop(AF_INET, &c->addr.sin_addr, client_ip, sizeof(client_ip));
                        int code = perr ? perr : 400;
                        const char *reason = (code == 505) ? "HTTP Version Not Supported" : "Bad Request";
                        reply_error_to_conn(c, code, reason, client_ip);
                        log_access(client_ip, "INVALID_REQUEST", code, 0);
                        if (consumed < c->recv_len) memmove(c->recv_buf, c->recv_buf + consumed, c->recv_len - consumed);
                        c->recv_len -= consumed;
                        if (!c->keep_alive) { conn_close_idx(i); break; }
                        continue;
                    }
                    if (req != NULL) {
                        c->keep_alive = req->keep_alive;
                        handle_request_on_conn(c, req);
                        c->last_active = time(NULL);
                        int cons = consumed;
                        if (cons < c->recv_len) memmove(c->recv_buf, c->recv_buf + cons, c->recv_len - cons);
                        c->recv_len -= cons;
                        free_request(req);
                        if (!c->keep_alive) {
                            if (conn_flush_send(c) < 0) { conn_close_idx(i); }
                            else { conn_close_idx(i); }
                            break;
                        }
                        continue;
                    }
                }
            }

            /* 处理CGI输出（非阻塞读取） */
            if (c->cgi_active && c->cgi_stdout[0] != -1 && FD_ISSET(c->cgi_stdout[0], &readfds)) {
                forward_cgi_output_and_maybe_finish(c, i);
            }
        }
    }

    /* cleanup */
    for (int i = 0; i < MAX_CLIENTS; ++i) if (conns[i].active) conn_close_idx(i);
    close(listenfd);
    fclose(access_log);
    fclose(error_log);
    return 0;
}
