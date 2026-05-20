#ifndef PARSE_H
#define PARSE_H

#include <stddef.h>

/* limits consistent with your parser.y union size */
#define PARSER_STR_MAX 8192
#define MAX_HEADER_BUF 8192

/* Header structure expected by parser.y */
typedef struct {
    char *header_name;
    char *header_value;
} Header;

/* Request structure — parser.y writes http_method/http_uri/http_version and headers.
   We also add body/body_len/keep_alive fields so parse.c and server can use them. */
typedef struct {
    char http_method[PARSER_STR_MAX];
    char http_uri[PARSER_STR_MAX];
    char http_version[PARSER_STR_MAX];

    Header *headers;
    size_t header_count;

    /* added fields (parser.y won't touch them; parse.c will set them) */
    char *body;        /* malloc'ed body if present */
    size_t body_len;
    int keep_alive;    /* 1 keep-alive, 0 close */
} Request;

/* parser/lexer integration (provided by parser.y + lexer) */
int yyparse(void);
void yylex_destroy(void);
/* set_parsing_options signature must match parser.y */
void set_parsing_options(char *buf, size_t siz, Request *request);

/* parse: incremental parser that returns Request* when a full request (headers + body)
   is available. Otherwise returns NULL. After calling parse(), use get_last_parsed_consumed()
   and get_last_parse_error() to understand what to do:
    - consumed == 0 && error == 0 => need more bytes
    - consumed > 0 && error != 0 => consume these bytes and reply with error
    - consumed > 0 && error == 0 && req != NULL => valid request; consume consumed bytes
*/
Request *parse(const char *buffer, const int size, int socketFd);
int get_last_parsed_consumed(void);
int get_last_parse_error(void);

/* helpers */
void free_request(Request *req);
const char *get_header_value(const Request *req, const char *name);

#endif /* PARSE_H */
