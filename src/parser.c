#include "minidb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const TokenList *tokens;
    size_t pos;
    char error[256];
} Parser;

static const Token *peek(const Parser *p) {
    if (p->pos >= p->tokens->count) {
        return &p->tokens->items[p->tokens->count - 1];
    }
    return &p->tokens->items[p->pos];
}

static const Token *advance(Parser *p) {
    const Token *t = peek(p);
    if (p->pos + 1 < p->tokens->count) {
        p->pos++;
    }
    return t;
}

static bool match(Parser *p, MiniTokenType type) {
    if (peek(p)->type == type) {
        advance(p);
        return true;
    }
    return false;
}

static void set_error(Parser *p, const Token *tok, const char *msg) {
    if (p->error[0] != '\0') return;
    if (tok->type == TOK_EOF) {
        snprintf(p->error, sizeof(p->error),
                 "Syntax error at end of input (col %zu): %s",
                 tok->pos + 1, msg);
    } else {
        snprintf(p->error, sizeof(p->error),
                 "Syntax error near '%s' (col %zu): %s",
                 tok->lexeme, tok->pos + 1, msg);
    }
}

static bool expect(Parser *p, MiniTokenType type, const char *what) {
    const Token *t = peek(p);
    if (t->type == type) {
        advance(p);
        return true;
    }
    char msg[160];
    snprintf(msg, sizeof(msg), "expected %s", what);
    set_error(p, t, msg);
    return false;
}

static bool parse_ident(Parser *p, char *out, size_t out_sz, const char *what) {
    const Token *t = peek(p);
    if (t->type != TOK_IDENT) {
        char msg[160];
        snprintf(msg, sizeof(msg), "expected %s", what);
        set_error(p, t, msg);
        return false;
    }
    if (strlen(t->lexeme) >= out_sz) {
        set_error(p, t, "identifier exceeds maximum length (63 chars)");
        return false;
    }
    snprintf(out, out_sz, "%s", t->lexeme);
    advance(p);
    return true;
}

static bool parse_literal(Parser *p, Value *out) {
    const Token *t = peek(p);
    if (t->type == TOK_INT_LIT) {
        out->type = COL_INT;
        out->int_val = t->int_val;
        out->text_val = NULL;
        advance(p);
        return true;
    }
    if (t->type == TOK_STR_LIT) {
        out->type = COL_TEXT;
        out->int_val = 0;
        out->text_val = minidb_strdup(t->lexeme);
        if (!out->text_val) {
            set_error(p, t, "out of memory");
            return false;
        }
        advance(p);
        return true;
    }
    set_error(p, t, "expected integer or string literal");
    return false;
}

static bool parse_cmp_op(Parser *p, CmpOp *out) {
    const Token *t = peek(p);
    switch (t->type) {
        case TOK_EQ:  *out = OP_EQ;  advance(p); return true;
        case TOK_NEQ: *out = OP_NEQ; advance(p); return true;
        case TOK_LT:  *out = OP_LT;  advance(p); return true;
        case TOK_GT:  *out = OP_GT;  advance(p); return true;
        case TOK_LTE: *out = OP_LTE; advance(p); return true;
        case TOK_GTE: *out = OP_GTE; advance(p); return true;
        default:
            set_error(p, t, "expected comparison operator (=, !=, <, >, <=, >=)");
            return false;
    }
}

static bool parse_where(Parser *p, WhereClause *where) {
    memset(where, 0, sizeof(*where));
    if (!match(p, TOK_KW_WHERE)) {
        return true;
    }

    do {
        if (where->count >= MINIDB_MAX_CONDS) {
            set_error(p, peek(p), "too many WHERE conditions");
            return false;
        }
        Condition *c = &where->conds[where->count];
        if (!parse_ident(p, c->col_name, sizeof(c->col_name), "column name")) {
            return false;
        }
        if (!parse_cmp_op(p, &c->op)) {
            return false;
        }
        if (!parse_literal(p, &c->literal)) {
            return false;
        }
        where->count++;
    } while (match(p, TOK_KW_AND));

    return true;
}

static bool parse_create_table(Parser *p, Statement *stmt) {
    stmt->type = STMT_CREATE_TABLE;
    if (!expect(p, TOK_KW_TABLE, "'TABLE'")) return false;
    if (!parse_ident(p, stmt->data.create_table.table_name,
                     MINIDB_MAX_NAME, "table name")) {
        return false;
    }
    if (!expect(p, TOK_LPAREN, "'('")) return false;

    size_t ncols = 0;
    do {
        if (ncols >= MINIDB_MAX_COLS) {
            set_error(p, peek(p), "too many columns (max 32)");
            return false;
        }
        Column *col = &stmt->data.create_table.cols[ncols];
        if (!parse_ident(p, col->name, sizeof(col->name), "column name")) {
            return false;
        }
        const Token *tt = peek(p);
        if (tt->type == TOK_KW_INT) {
            col->type = COL_INT;
            advance(p);
        } else if (tt->type == TOK_KW_TEXT) {
            col->type = COL_TEXT;
            advance(p);
        } else {
            set_error(p, tt, "expected column type (INT or TEXT)");
            return false;
        }
        ncols++;
    } while (match(p, TOK_COMMA));

    if (!expect(p, TOK_RPAREN, "')'")) return false;
    stmt->data.create_table.num_cols = ncols;
    return true;
}

static bool parse_drop_table(Parser *p, Statement *stmt) {
    stmt->type = STMT_DROP_TABLE;
    if (!expect(p, TOK_KW_TABLE, "'TABLE'")) return false;
    return parse_ident(p, stmt->data.drop_table.table_name,
                       MINIDB_MAX_NAME, "table name");
}

static bool parse_insert(Parser *p, Statement *stmt) {
    stmt->type = STMT_INSERT;
    if (!expect(p, TOK_KW_INTO, "'INTO'")) return false;
    if (!parse_ident(p, stmt->data.insert.table_name,
                     MINIDB_MAX_NAME, "table name")) {
        return false;
    }
    if (!expect(p, TOK_KW_VALUES, "'VALUES'")) return false;
    if (!expect(p, TOK_LPAREN, "'('")) return false;

    size_t nvals = 0;
    do {
        if (nvals >= MINIDB_MAX_COLS) {
            set_error(p, peek(p), "too many values in INSERT");
            return false;
        }
        if (!parse_literal(p, &stmt->data.insert.values[nvals])) {
            return false;
        }
        nvals++;
    } while (match(p, TOK_COMMA));

    if (!expect(p, TOK_RPAREN, "')'")) return false;
    stmt->data.insert.num_values = nvals;
    return true;
}

static bool parse_select(Parser *p, Statement *stmt) {
    stmt->type = STMT_SELECT;
    bool has_agg = false;
    bool has_col = false;

    if (match(p, TOK_STAR)) {
        stmt->data.select.select_all = true;
    } else {
        do {
            if (stmt->data.select.num_items >= MINIDB_MAX_SELECT) {
                set_error(p, peek(p), "too many SELECT expressions");
                return false;
            }
            SelectItem *item = &stmt->data.select.items[stmt->data.select.num_items];
            memset(item, 0, sizeof(*item));

            const Token *t = peek(p);
            if (t->type == TOK_KW_COUNT || t->type == TOK_KW_SUM || t->type == TOK_KW_AVG) {
                has_agg = true;
                if (t->type == TOK_KW_COUNT) item->agg = AGG_COUNT;
                else if (t->type == TOK_KW_SUM) item->agg = AGG_SUM;
                else item->agg = AGG_AVG;
                advance(p);

                if (!expect(p, TOK_LPAREN, "'('")) return false;
                if (item->agg == AGG_COUNT && match(p, TOK_STAR)) {
                    item->is_star = true;
                } else {
                    if (!parse_ident(p, item->col_name, sizeof(item->col_name),
                                     "column name")) {
                        return false;
                    }
                }
                if (!expect(p, TOK_RPAREN, "')'")) return false;
            } else {
                has_col = true;
                item->agg = AGG_NONE;
                if (!parse_ident(p, item->col_name, sizeof(item->col_name),
                                 "column name or aggregate")) {
                    return false;
                }
            }
            stmt->data.select.num_items++;
        } while (match(p, TOK_COMMA));

        if (has_agg && has_col) {
            set_error(p, peek(p),
                      "cannot mix aggregate functions with plain columns without GROUP BY");
            return false;
        }
    }

    if (!expect(p, TOK_KW_FROM, "'FROM'")) return false;
    if (!parse_ident(p, stmt->data.select.table_name,
                     MINIDB_MAX_NAME, "table name")) {
        return false;
    }
    if (!parse_where(p, &stmt->data.select.where)) return false;

    if (match(p, TOK_KW_ORDER)) {
        if (!expect(p, TOK_KW_BY, "'BY'")) return false;
        stmt->data.select.has_order_by = true;
        if (!parse_ident(p, stmt->data.select.order_col,
                         MINIDB_MAX_NAME, "ORDER BY column name")) {
            return false;
        }
        if (match(p, TOK_KW_DESC)) {
            stmt->data.select.order_desc = true;
        } else {
            match(p, TOK_KW_ASC);
            stmt->data.select.order_desc = false;
        }
    }

    if (match(p, TOK_KW_LIMIT)) {
        const Token *lt = peek(p);
        if (lt->type != TOK_INT_LIT || lt->int_val < 0) {
            set_error(p, lt, "expected non-negative integer after LIMIT");
            return false;
        }
        stmt->data.select.has_limit = true;
        stmt->data.select.limit = (size_t)lt->int_val;
        advance(p);
    }

    return true;
}

static bool parse_update(Parser *p, Statement *stmt) {
    stmt->type = STMT_UPDATE;
    if (!parse_ident(p, stmt->data.update.table_name,
                     MINIDB_MAX_NAME, "table name")) {
        return false;
    }
    if (!expect(p, TOK_KW_SET, "'SET'")) return false;

    size_t n = 0;
    do {
        if (n >= MINIDB_MAX_UPDATES) {
            set_error(p, peek(p), "too many SET assignments");
            return false;
        }
        Assignment *a = &stmt->data.update.assigns[n];
        if (!parse_ident(p, a->col_name, sizeof(a->col_name), "column name")) {
            return false;
        }
        if (!expect(p, TOK_EQ, "'='")) return false;
        if (!parse_literal(p, &a->literal)) return false;
        n++;
    } while (match(p, TOK_COMMA));

    stmt->data.update.num_assigns = n;
    return parse_where(p, &stmt->data.update.where);
}

static bool parse_delete(Parser *p, Statement *stmt) {
    stmt->type = STMT_DELETE;
    if (!expect(p, TOK_KW_FROM, "'FROM'")) return false;
    if (!parse_ident(p, stmt->data.del.table_name,
                     MINIDB_MAX_NAME, "table name")) {
        return false;
    }
    return parse_where(p, &stmt->data.del.where);
}

static bool parse_single_statement(Parser *p, Statement *stmt) {
    memset(stmt, 0, sizeof(*stmt));

    if (match(p, TOK_KW_EXPLAIN)) {
        stmt->explain = true;
        if (!match(p, TOK_KW_SELECT)) {
            set_error(p, peek(p), "EXPLAIN currently supports SELECT statements");
            return false;
        }
        return parse_select(p, stmt);
    }

    const Token *t = peek(p);
    if (match(p, TOK_KW_CREATE)) return parse_create_table(p, stmt);
    if (match(p, TOK_KW_DROP))   return parse_drop_table(p, stmt);
    if (match(p, TOK_KW_INSERT)) return parse_insert(p, stmt);
    if (match(p, TOK_KW_SELECT)) return parse_select(p, stmt);
    if (match(p, TOK_KW_UPDATE)) return parse_update(p, stmt);
    if (match(p, TOK_KW_DELETE)) return parse_delete(p, stmt);

    if (match(p, TOK_KW_SHOW)) {
        if (!expect(p, TOK_KW_TABLES, "'TABLES'")) return false;
        stmt->type = STMT_SHOW_TABLES;
        return true;
    }

    if (match(p, TOK_KW_DESCRIBE) || match(p, TOK_KW_DESC)) {
        stmt->type = STMT_DESCRIBE;
        return parse_ident(p, stmt->data.describe.table_name,
                           MINIDB_MAX_NAME, "table name");
    }

    set_error(p, t,
              "expected SQL command (CREATE, INSERT, SELECT, UPDATE, DELETE, DROP, SHOW, DESCRIBE, EXPLAIN)");
    return false;
}

void statement_free(Statement *stmt) {
    if (!stmt) return;
    switch (stmt->type) {
        case STMT_INSERT:
            for (size_t i = 0; i < stmt->data.insert.num_values; i++) {
                value_free(&stmt->data.insert.values[i]);
            }
            break;
        case STMT_SELECT:
            for (size_t i = 0; i < stmt->data.select.where.count; i++) {
                value_free(&stmt->data.select.where.conds[i].literal);
            }
            break;
        case STMT_UPDATE:
            for (size_t i = 0; i < stmt->data.update.num_assigns; i++) {
                value_free(&stmt->data.update.assigns[i].literal);
            }
            for (size_t i = 0; i < stmt->data.update.where.count; i++) {
                value_free(&stmt->data.update.where.conds[i].literal);
            }
            break;
        case STMT_DELETE:
            for (size_t i = 0; i < stmt->data.del.where.count; i++) {
                value_free(&stmt->data.del.where.conds[i].literal);
            }
            break;
        default:
            break;
    }
    stmt->type = STMT_NONE;
}

void statement_list_free(StatementList *list) {
    if (!list) return;
    for (size_t i = 0; i < list->count; i++) {
        statement_free(&list->stmts[i]);
    }
    free(list->stmts);
    list->stmts = NULL;
    list->count = 0;
    list->capacity = 0;
}

bool parse_sql(const char *sql, StatementList *out) {
    memset(out, 0, sizeof(*out));
    TokenList tokens;
    if (!tokenize(sql, &tokens)) {
        snprintf(out->error, sizeof(out->error), "%s", tokens.error);
        return false;
    }

    Parser p;
    memset(&p, 0, sizeof(p));
    p.tokens = &tokens;
    p.pos = 0;

    while (peek(&p)->type != TOK_EOF) {
        /* Skip extra semicolons */
        if (match(&p, TOK_SEMI)) continue;

        Statement stmt;
        if (!parse_single_statement(&p, &stmt)) {
            statement_free(&stmt);
            snprintf(out->error, sizeof(out->error), "%s", p.error);
            token_list_free(&tokens);
            statement_list_free(out);
            return false;
        }

        if (peek(&p)->type != TOK_EOF && !match(&p, TOK_SEMI)) {
            set_error(&p, peek(&p), "expected ';' or end of statement");
            statement_free(&stmt);
            snprintf(out->error, sizeof(out->error), "%s", p.error);
            token_list_free(&tokens);
            statement_list_free(out);
            return false;
        }

        if (out->count == out->capacity) {
            size_t new_cap = out->capacity == 0 ? 4 : out->capacity * 2;
            Statement *ns = (Statement *)realloc(out->stmts, new_cap * sizeof(Statement));
            if (!ns) {
                statement_free(&stmt);
                snprintf(out->error, sizeof(out->error), "Out of memory.");
                token_list_free(&tokens);
                statement_list_free(out);
                return false;
            }
            out->stmts = ns;
            out->capacity = new_cap;
        }
        out->stmts[out->count++] = stmt;
    }

    token_list_free(&tokens);
    return true;
}
