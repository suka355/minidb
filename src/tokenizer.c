#include "minidb.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *kw;
    MiniTokenType type;
} KeywordEntry;

static const KeywordEntry KEYWORDS[] = {
    {"CREATE",   TOK_KW_CREATE},
    {"TABLE",    TOK_KW_TABLE},
    {"DROP",     TOK_KW_DROP},
    {"INSERT",   TOK_KW_INSERT},
    {"INTO",     TOK_KW_INTO},
    {"VALUES",   TOK_KW_VALUES},
    {"SELECT",   TOK_KW_SELECT},
    {"FROM",     TOK_KW_FROM},
    {"WHERE",    TOK_KW_WHERE},
    {"AND",      TOK_KW_AND},
    {"UPDATE",   TOK_KW_UPDATE},
    {"SET",      TOK_KW_SET},
    {"DELETE",   TOK_KW_DELETE},
    {"INT",      TOK_KW_INT},
    {"INTEGER",  TOK_KW_INT},
    {"TEXT",     TOK_KW_TEXT},
    {"VARCHAR",  TOK_KW_TEXT},
    {"COUNT",    TOK_KW_COUNT},
    {"SUM",      TOK_KW_SUM},
    {"AVG",      TOK_KW_AVG},
    {"SHOW",     TOK_KW_SHOW},
    {"TABLES",   TOK_KW_TABLES},
    {"DESCRIBE", TOK_KW_DESCRIBE},
    {"DESC",     TOK_KW_DESC},
    {"EXPLAIN",  TOK_KW_EXPLAIN},
    {"ORDER",    TOK_KW_ORDER},
    {"BY",       TOK_KW_BY},
    {"ASC",      TOK_KW_ASC},
    {"LIMIT",    TOK_KW_LIMIT},
    {NULL,       TOK_EOF}
};

static MiniTokenType lookup_keyword(const char *s) {
    for (size_t i = 0; KEYWORDS[i].kw != NULL; i++) {
        if (minidb_strcasecmp(s, KEYWORDS[i].kw) == 0) {
            return KEYWORDS[i].type;
        }
    }
    return TOK_IDENT;
}

static bool add_token(TokenList *list, MiniTokenType type, const char *lexeme,
                      int64_t int_val, size_t pos) {
    if (list->count == list->capacity) {
        size_t new_cap = list->capacity == 0 ? 32 : list->capacity * 2;
        Token *new_items = (Token *)realloc(list->items, new_cap * sizeof(Token));
        if (!new_items) {
            snprintf(list->error, sizeof(list->error), "Out of memory tokenizing SQL.");
            return false;
        }
        list->items = new_items;
        list->capacity = new_cap;
    }

    Token *tok = &list->items[list->count];
    tok->type = type;
    tok->lexeme = minidb_strdup(lexeme ? lexeme : "");
    if (!tok->lexeme) {
        snprintf(list->error, sizeof(list->error), "Out of memory copying token.");
        return false;
    }
    tok->int_val = int_val;
    tok->pos = pos;
    list->count++;
    return true;
}

void token_list_free(TokenList *list) {
    if (!list) return;
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].lexeme);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

const char *token_type_name(MiniTokenType type) {
    switch (type) {
        case TOK_EOF:         return "end of input";
        case TOK_ERROR:       return "error";
        case TOK_IDENT:       return "identifier";
        case TOK_INT_LIT:     return "integer literal";
        case TOK_STR_LIT:     return "string literal";
        case TOK_LPAREN:      return "'('";
        case TOK_RPAREN:      return "')'";
        case TOK_COMMA:       return "','";
        case TOK_SEMI:        return "';'";
        case TOK_STAR:        return "'*'";
        case TOK_EQ:          return "'='";
        case TOK_NEQ:         return "'!='";
        case TOK_LT:          return "'<'";
        case TOK_GT:          return "'>'";
        case TOK_LTE:         return "'<='";
        case TOK_GTE:         return "'>='";
        case TOK_KW_CREATE:   return "'CREATE'";
        case TOK_KW_TABLE:    return "'TABLE'";
        case TOK_KW_DROP:     return "'DROP'";
        case TOK_KW_INSERT:   return "'INSERT'";
        case TOK_KW_INTO:     return "'INTO'";
        case TOK_KW_VALUES:   return "'VALUES'";
        case TOK_KW_SELECT:   return "'SELECT'";
        case TOK_KW_FROM:     return "'FROM'";
        case TOK_KW_WHERE:    return "'WHERE'";
        case TOK_KW_AND:      return "'AND'";
        case TOK_KW_UPDATE:   return "'UPDATE'";
        case TOK_KW_SET:      return "'SET'";
        case TOK_KW_DELETE:   return "'DELETE'";
        case TOK_KW_INT:      return "'INT'";
        case TOK_KW_TEXT:     return "'TEXT'";
        case TOK_KW_COUNT:    return "'COUNT'";
        case TOK_KW_SUM:      return "'SUM'";
        case TOK_KW_AVG:      return "'AVG'";
        case TOK_KW_SHOW:     return "'SHOW'";
        case TOK_KW_TABLES:   return "'TABLES'";
        case TOK_KW_DESCRIBE: return "'DESCRIBE'";
        case TOK_KW_EXPLAIN:  return "'EXPLAIN'";
        case TOK_KW_ORDER:    return "'ORDER'";
        case TOK_KW_BY:       return "'BY'";
        case TOK_KW_ASC:      return "'ASC'";
        case TOK_KW_DESC:     return "'DESC'";
        case TOK_KW_LIMIT:    return "'LIMIT'";
    }
    return "unknown";
}

bool tokenize(const char *sql, TokenList *out) {
    memset(out, 0, sizeof(*out));
    if (!sql) {
        snprintf(out->error, sizeof(out->error), "NULL SQL input.");
        return false;
    }

    size_t i = 0;
    size_t len = strlen(sql);

    while (i < len) {
        char ch = sql[i];

        if (isspace((unsigned char)ch)) {
            i++;
            continue;
        }

        /* Line comment -- ... */
        if (ch == '-' && i + 1 < len && sql[i + 1] == '-') {
            i += 2;
            while (i < len && sql[i] != '\n') i++;
            continue;
        }

        /* Block comment */
        if (ch == '/' && i + 1 < len && sql[i + 1] == '*') {
            size_t start = i;
            i += 2;
            bool closed = false;
            while (i + 1 < len) {
                if (sql[i] == '*' && sql[i + 1] == '/') {
                    i += 2;
                    closed = true;
                    break;
                }
                i++;
            }
            if (!closed) {
                snprintf(out->error, sizeof(out->error),
                         "Syntax error: unterminated block comment at col %zu.", start + 1);
                token_list_free(out);
                return false;
            }
            continue;
        }

        size_t start = i;

        /* Single-character punctuation */
        if (ch == '(') { if (!add_token(out, TOK_LPAREN, "(", 0, start)) goto fail; i++; continue; }
        if (ch == ')') { if (!add_token(out, TOK_RPAREN, ")", 0, start)) goto fail; i++; continue; }
        if (ch == ',') { if (!add_token(out, TOK_COMMA, ",", 0, start)) goto fail; i++; continue; }
        if (ch == ';') { if (!add_token(out, TOK_SEMI, ";", 0, start)) goto fail; i++; continue; }
        if (ch == '*') { if (!add_token(out, TOK_STAR, "*", 0, start)) goto fail; i++; continue; }
        if (ch == '=') { if (!add_token(out, TOK_EQ, "=", 0, start)) goto fail; i++; continue; }

        /* Comparison operators */
        if (ch == '<') {
            if (i + 1 < len && sql[i + 1] == '=') {
                if (!add_token(out, TOK_LTE, "<=", 0, start)) goto fail;
                i += 2;
            } else if (i + 1 < len && sql[i + 1] == '>') {
                if (!add_token(out, TOK_NEQ, "<>", 0, start)) goto fail;
                i += 2;
            } else {
                if (!add_token(out, TOK_LT, "<", 0, start)) goto fail;
                i++;
            }
            continue;
        }
        if (ch == '>') {
            if (i + 1 < len && sql[i + 1] == '=') {
                if (!add_token(out, TOK_GTE, ">=", 0, start)) goto fail;
                i += 2;
            } else {
                if (!add_token(out, TOK_GT, ">", 0, start)) goto fail;
                i++;
            }
            continue;
        }
        if (ch == '!' && i + 1 < len && sql[i + 1] == '=') {
            if (!add_token(out, TOK_NEQ, "!=", 0, start)) goto fail;
            i += 2;
            continue;
        }

        /* String literal '...' */
        if (ch == '\'') {
            i++;
            size_t cap = 64;
            size_t slen = 0;
            char *buf = (char *)malloc(cap);
            if (!buf) {
                snprintf(out->error, sizeof(out->error), "Out of memory.");
                goto fail;
            }
            bool closed = false;
            while (i < len) {
                if (sql[i] == '\'') {
                    if (i + 1 < len && sql[i + 1] == '\'') {
                        /* SQL escaped quote '' */
                        if (slen + 2 > cap) {
                            cap *= 2;
                            char *nb = (char *)realloc(buf, cap);
                            if (!nb) { free(buf); snprintf(out->error, sizeof(out->error), "Out of memory."); goto fail; }
                            buf = nb;
                        }
                        buf[slen++] = '\'';
                        i += 2;
                        continue;
                    }
                    i++;
                    closed = true;
                    break;
                }
                if (slen + 2 > cap) {
                    cap *= 2;
                    char *nb = (char *)realloc(buf, cap);
                    if (!nb) { free(buf); snprintf(out->error, sizeof(out->error), "Out of memory."); goto fail; }
                    buf = nb;
                }
                buf[slen++] = sql[i++];
            }
            if (!closed) {
                free(buf);
                snprintf(out->error, sizeof(out->error),
                         "Syntax error: unterminated string literal at col %zu.", start + 1);
                goto fail;
            }
            buf[slen] = '\0';
            bool ok = add_token(out, TOK_STR_LIT, buf, 0, start);
            free(buf);
            if (!ok) goto fail;
            continue;
        }

        /* Integer literal (including optional leading -) */
        if (isdigit((unsigned char)ch) ||
            (ch == '-' && i + 1 < len && isdigit((unsigned char)sql[i + 1]))) {
            if (ch == '-') i++;
            while (i < len && isdigit((unsigned char)sql[i])) i++;
            if (i < len && (isalpha((unsigned char)sql[i]) || sql[i] == '_')) {
                snprintf(out->error, sizeof(out->error),
                         "Syntax error: invalid numeric token at col %zu.", start + 1);
                goto fail;
            }
            size_t tlen = i - start;
            char *num_str = (char *)malloc(tlen + 1);
            if (!num_str) {
                snprintf(out->error, sizeof(out->error), "Out of memory.");
                goto fail;
            }
            memcpy(num_str, sql + start, tlen);
            num_str[tlen] = '\0';

            errno = 0;
            char *endp = NULL;
            long long val = strtoll(num_str, &endp, 10);
            if (errno == ERANGE || endp == num_str || *endp != '\0') {
                snprintf(out->error, sizeof(out->error),
                         "Syntax error: integer literal '%s' out of 64-bit range at col %zu.",
                         num_str, start + 1);
                free(num_str);
                goto fail;
            }
            bool ok = add_token(out, TOK_INT_LIT, num_str, (int64_t)val, start);
            free(num_str);
            if (!ok) goto fail;
            continue;
        }

        /* Identifier or Keyword */
        if (isalpha((unsigned char)ch) || ch == '_') {
            while (i < len && (isalnum((unsigned char)sql[i]) || sql[i] == '_')) i++;
            size_t tlen = i - start;
            char *ident = (char *)malloc(tlen + 1);
            if (!ident) {
                snprintf(out->error, sizeof(out->error), "Out of memory.");
                goto fail;
            }
            memcpy(ident, sql + start, tlen);
            ident[tlen] = '\0';
            MiniTokenType kw = lookup_keyword(ident);
            bool ok = add_token(out, kw, ident, 0, start);
            free(ident);
            if (!ok) goto fail;
            continue;
        }

        snprintf(out->error, sizeof(out->error),
                 "Syntax error: unexpected character '%c' at col %zu.", ch, start + 1);
        goto fail;
    }

    if (!add_token(out, TOK_EOF, "", 0, len)) goto fail;
    return true;

fail:
    token_list_free(out);
    return false;
}
