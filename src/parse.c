#include "parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

/* lexer/yacc functions (parser.y provides set_parsing_options and yyparse) */
extern int yyparse(void);
extern void yylex_destroy(void);
extern void set_parsing_options(char *buf, size_t siz, Request *request);

/* parser state visible to callers */
static int last_parsed_consumed = 0;
static int last_parse_error = 0;

int get_last_parsed_consumed(void) {
    return last_parsed_consumed;
}
int get_last_parse_error(void) {
    return last_parse_error;
}

/* free helper */
void free_request(Request *req) {
    if (!req) return;
    if (req->headers) {
        for (size_t i = 0; i < req->header_count; ++i) {
            free(req->headers[i].header_name);
            free(req->headers[i].header_value);
        }
        free(req->headers);
    }
    if (req->body) free(req->body);
    free(req);
}

/* find header value case-insensitive */
const char *get_header_value(const Request *req, const char *name) {
    if (!req || !name || !req->headers) return NULL;
    for (size_t i = 0; i < req->header_count; ++i) {
        if (req->headers[i].header_name && strcasecmp(req->headers[i].header_name, name) == 0) {
            return req->headers[i].header_value;
        }
    }
    return NULL;
}

/* parse Content-Length safely, return -1 on error */
static long parse_content_length(const char *s) {
    if (!s) return -1;
    errno = 0;
    char *endptr = NULL;
    long v = strtol(s, &endptr, 10);
    if (errno != 0 || endptr == s || *endptr != '\0' || v < 0) return -1;
    return v;
}

/* main parse implementation */
Request *parse(const char *buffer, const int size, int socketFd) {
    (void)socketFd;
    last_parsed_consumed = 0;
    last_parse_error = 0;

    if (!buffer || size <= 0) return NULL;

    /* find header end \r\n\r\n */
    int header_end = -1;
    for (int i = 0; i + 3 < size; ++i) {
        if (buffer[i] == '\r' && buffer[i+1] == '\n' && buffer[i+2] == '\r' && buffer[i+3] == '\n') {
            header_end = i + 4;
            break;
        }
    }

    if (header_end == -1) {
        /* header incomplete */
        if (size > MAX_HEADER_BUF) {
            last_parsed_consumed = MAX_HEADER_BUF;
            last_parse_error = 400;
            return NULL;
        }
        last_parsed_consumed = 0;
        last_parse_error = 0;
        return NULL;
    }

    if (header_end > MAX_HEADER_BUF) {
        last_parsed_consumed = header_end;
        last_parse_error = 400;
        return NULL;
    }

    /* copy header portion into parse buffer for lexer/yacc */
    char *hbuf = malloc((size_t)header_end + 1);
    if (!hbuf) {
        last_parsed_consumed = header_end;
        last_parse_error = 400;
        return NULL;
    }
    memcpy(hbuf, buffer, (size_t)header_end);
    hbuf[header_end] = '\0';

    /* allocate Request for parser to fill */
    Request *req = malloc(sizeof(Request));
    if (!req) {
        free(hbuf);
        last_parsed_consumed = header_end;
        last_parse_error = 400;
        return NULL;
    }
    /* initialize fields parser won't set */
    req->headers = NULL;
    req->header_count = 0;
    req->body = NULL;
    req->body_len = 0;
    req->keep_alive = 1;
    req->http_method[0] = '\0';
    req->http_uri[0] = '\0';
    req->http_version[0] = '\0';

    /* hand header buffer to parser */
    set_parsing_options(hbuf, (size_t)header_end, req);
    int pr = yyparse();
    yylex_destroy();
    free(hbuf);

    if (pr != 0) {
        /* grammar parse failed -> return 400 and consume header */
        last_parsed_consumed = header_end;
        last_parse_error = 400;
        /* free any partially allocated headers */
        if (req->headers) {
            for (size_t i = 0; i < req->header_count; ++i) {
                free(req->headers[i].header_name);
                free(req->headers[i].header_value);
            }
            free(req->headers);
        }
        free(req);
        return NULL;
    }

    /* sanity checks */
    if (req->http_method[0] == '\0' || req->http_uri[0] == '\0' || req->http_version[0] == '\0') {
        last_parsed_consumed = header_end;
        last_parse_error = 400;
        free_request(req);
        return NULL;
    }

    /* check HTTP version */
    if (!(strcmp(req->http_version, "HTTP/1.1") == 0 || strcmp(req->http_version, "HTTP/1.0") == 0)) {
        last_parsed_consumed = header_end;
        last_parse_error = 505;
        free_request(req);
        return NULL;
    }

    /* Host required for HTTP/1.1 */
    if (strcmp(req->http_version, "HTTP/1.1") == 0) {
        const char *host = get_header_value(req, "Host");
        if (!host) {
            last_parsed_consumed = header_end;
            last_parse_error = 400;
            free_request(req);
            return NULL;
        }
    }

    /* check Content-Length */
    long content_length = 0;
    const char *cl = get_header_value(req, "Content-Length");
    if (cl) {
        content_length = parse_content_length(cl);
        if (content_length < 0) {
            last_parsed_consumed = header_end;
            last_parse_error = 400;
            free_request(req);
            return NULL;
        }
    } else {
        content_length = 0;
    }

    /* check if buffer contains entire body */
    if ((long)size < (header_end + content_length)) {
        /* need more bytes */
        last_parsed_consumed = 0;
        last_parse_error = 0;
        free_request(req);
        return NULL;
    }

    /* copy body if present */
    if (content_length > 0) {
        req->body = malloc((size_t)content_length + 1);
        if (!req->body) {
            last_parsed_consumed = header_end + (int)content_length;
            last_parse_error = 400;
            free_request(req);
            return NULL;
        }
        memcpy(req->body, buffer + header_end, (size_t)content_length);
        req->body[content_length] = '\0';
        req->body_len = (size_t)content_length;
    } else {
        req->body = NULL;
        req->body_len = 0;
    }

    /* connection header handling */
    const char *conn = get_header_value(req, "Connection");
    if (conn) {
        if (strcasecmp(conn, "close") == 0) req->keep_alive = 0;
        else if (strcasecmp(conn, "keep-alive") == 0) req->keep_alive = 1;
        else req->keep_alive = (strcmp(req->http_version, "HTTP/1.1") == 0) ? 1 : 0;
    } else {
        req->keep_alive = (strcmp(req->http_version, "HTTP/1.1") == 0) ? 1 : 0;
    }

    last_parsed_consumed = header_end + (int)content_length;
    last_parse_error = 0;
    return req;
}
