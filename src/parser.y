/* parser.y */
/**
 * @file parser.y
 * @brief Grammar for HTTP
 */

%{
#include "parse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Define YACCDEBUG to enable debug messages for this lex file */
#define YACCDEBUG
#define YYERROR_VERBOSE
#ifdef YACCDEBUG
#define YPRINTF(...) printf(__VA_ARGS__)
#else
#define YPRINTF(...)
#endif

/* yyparse() calls yyerror() on error */
void yyerror (const char *s);

/* yyparse() calls yylex() to get tokens */
extern int yylex(void);

/*
** Global variables required for parsing from buffer
** instead of stdin:
*/

/* Pointer to the buffer that contains input */
char *parsing_buf;

/* Current position in the buffer */
int parsing_offset;

/* Buffer size */
size_t parsing_buf_siz;

/* Current parsing_request Header Struct */
Request *parsing_request;

/* 兜底：若项目未定义 SUCCESS */
#ifndef SUCCESS
#define SUCCESS 0
#endif

%}

/* Various types values that we can get from lex */
%union {
    char str[8192];
    int i;
}

%start request

/*
 * Tokens that yacc expects from lex, essentially these are the tokens
 * declared in declaration section of lex file.
 */
%token t_crlf
%token t_backslash
%token t_slash
%token t_digit
%token t_dot
%token t_token_char
%token t_lws
%token t_colon
%token t_separators
%token t_sp
%token t_ws
%token t_ctl

/* Type of value returned for these tokens */
%type<str> t_crlf
%type<i>   t_backslash
%type<i>   t_slash
%type<i>   t_digit
%type<i>   t_dot
%type<i>   t_token_char
%type<str> t_lws
%type<i>   t_colon
%type<i>   t_separators
%type<i>   t_sp
%type<str> t_ws
%type<i>   t_ctl

/*
 * Intermediate rules types
 */
%type<i>   allowed_char_for_token
%type<i>   allowed_char_for_text
%type<str> ows
%type<str> token
%type<str> text

%%

/*
 * Rule 1: Allowed characters in a token
 * token = 1*<any CHAR except CTLs or separators>
 */
allowed_char_for_token
    : t_token_char
    | t_digit { $$ = '0' + $1; }  /* 把数字转成对应字符 */
    | t_dot
    ;

/*
 * Rule 2: A token is a sequence of allowed token chars.
 */
token
    : allowed_char_for_token {
        YPRINTF("token: rule 1\n");
        snprintf($$, sizeof($$), "%c", $1);
      }
    | token allowed_char_for_token {
        YPRINTF("token: rule 2\n");
        size_t len = strlen($1);
        memcpy($$, $1, len);
        $$[len] = (char)$2;
        $$[len + 1] = '\0';
      }
    ;

/*
 * Rule 3: Allowed characters in text (includes separators, colon, slash)
 * TEXT = <any OCTET except CTLs, but including LWS>
 */
allowed_char_for_text
    : allowed_char_for_token
    | t_separators { $$ = $1; }
    | t_colon      { $$ = $1; }
    | t_slash      { $$ = $1; }
    ;

/*
 * Rule 4: text is a sequence of allowed chars, may include optional whitespace
 */
text
    : allowed_char_for_text {
        YPRINTF("text: rule 1\n");
        snprintf($$, sizeof($$), "%c", $1);
      }
    | text ows allowed_char_for_text {
        YPRINTF("text: rule 2\n");
        size_t l1 = strlen($1);
        size_t l2 = strlen($2);
        memcpy($$, $1, l1);
        memcpy($$ + l1, $2, l2);
        $$[l1 + l2] = (char)$3;
        $$[l1 + l2 + 1] = '\0';
      }
    ;

/*
 * Rule 5: Optional white spaces
 */
ows
    : /* empty */ {
        YPRINTF("OWS: empty\n");
        $$[0] = '\0';
      }
    | t_sp {
        YPRINTF("OWS: t_sp\n");
        snprintf($$, sizeof($$), "%c", $1);
      }
    | t_ws {
        YPRINTF("OWS: t_ws\n");
        snprintf($$, sizeof($$), "%s", $1);
      }
    ;

/* Request-Line = Method SP Request-URI SP HTTP-Version CRLF */
request_line
    : token t_sp text t_sp text t_crlf {
        YPRINTF("request_line:\n%s\n%s\n%s\n", $1, $3, $5);
        strcpy(parsing_request->http_method,  $1);
        strcpy(parsing_request->http_uri,     $3);
        strcpy(parsing_request->http_version, $5);
      }
    ;

/* Single header: field-name OWS ":" OWS field-value OWS CRLF */
header
    : token ows t_colon ows text ows t_crlf {
        YPRINTF("header:\n%s: %s\n", $1, $5);
        size_t new_count = parsing_request->header_count + 1;

        /* 扩容 headers 数组，按元素类型推导大小，避免类型名不一致问题 */
        void *p = realloc(parsing_request->headers,
                          sizeof(parsing_request->headers[0]) * new_count);
        if (!p) {
            yyerror("realloc failed for headers");
            YYABORT;
        }
        parsing_request->headers = (Header *)p;

        /* 为新条目的 name/value 动态分配内存 */
        Header *h = &parsing_request->headers[parsing_request->header_count];
        size_t name_len  = strlen($1);
        size_t value_len = strlen($5);

        h->header_name = (char *)malloc(name_len + 1);
        if (!h->header_name) {
            yyerror("malloc failed for header_name");
            YYABORT;
        }
        h->header_value = (char *)malloc(value_len + 1);
        if (!h->header_value) {
            free(h->header_name);
            yyerror("malloc failed for header_value");
            YYABORT;
        }

        memcpy(h->header_name,  $1, name_len + 1);
        memcpy(h->header_value, $5, value_len + 1);

        parsing_request->header_count++;
      }
    ;

/* Zero or more headers */
headers
    : /* empty */
    | headers header
    ;

/*
 * Full request: Request-Line headers CRLF
 * 即使没有 header，也必须有一个空行结束头部
 */
request
    : request_line headers t_crlf {
        YPRINTF("parsing_request: Success\n");
        return SUCCESS;
      }
    ;

%%

/* C helper code */

void set_parsing_options(char *buf, size_t siz, Request *request)
{
    parsing_buf = buf;
    parsing_offset = 0;
    parsing_buf_siz = siz;
    parsing_request = request;
}

void yyerror (const char *s)
{
    fprintf(stderr, "parse error: %s\n", s);
}
