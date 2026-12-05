#ifndef MINIDB_H
#define MINIDB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MINIDB_VERSION "1.0.0"
#define MINIDB_MAX_NAME 64
#define MINIDB_MAX_COLS 32
#define MINIDB_MAX_CONDS 16
#define MINIDB_MAX_SELECT 32
#define MINIDB_MAX_UPDATES 32
#define MINIDB_MAX_TEXT 2048

#define MINIDB_PAGE_SIZE 4096
#define MINIDB_MAGIC "MINIDB01"
#define MINIDB_FORMAT_VERSION 1

typedef enum {
    COL_INT = 1,
    COL_TEXT = 2
} ColumnType;

typedef struct {
    char name[MINIDB_MAX_NAME];
    ColumnType type;
} Column;

typedef struct {
    ColumnType type;
    int64_t int_val;
    char *text_val;
} Value;

typedef struct {
    Value *values;
    bool active;
} Row;

typedef struct BPlusIndex BPlusIndex;

typedef struct {
    char name[MINIDB_MAX_NAME];
    Column *columns;
    size_t num_cols;
    Row *rows;
    size_t num_rows;
    size_t capacity;
    size_t active_rows;
    int id_col_idx;
    BPlusIndex *id_index;
} Table;

typedef struct {
    Table *tables;
    size_t num_tables;
    size_t capacity;
    char *db_path;
    bool dirty;
    bool auto_save;
    uint32_t last_page_count;
} Database;

/* Tokenizer */

typedef enum {
    TOK_EOF = 0,
    TOK_ERROR,
    TOK_IDENT,
    TOK_INT_LIT,
    TOK_STR_LIT,
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_COMMA,
    TOK_SEMI,
    TOK_STAR,
    TOK_EQ,
    TOK_NEQ,
    TOK_LT,
    TOK_GT,
    TOK_LTE,
    TOK_GTE,
    TOK_KW_CREATE,
    TOK_KW_TABLE,
    TOK_KW_DROP,
    TOK_KW_INSERT,
    TOK_KW_INTO,
    TOK_KW_VALUES,
    TOK_KW_SELECT,
    TOK_KW_FROM,
    TOK_KW_WHERE,
    TOK_KW_AND,
    TOK_KW_UPDATE,
    TOK_KW_SET,
    TOK_KW_DELETE,
    TOK_KW_INT,
    TOK_KW_TEXT,
    TOK_KW_COUNT,
    TOK_KW_SUM,
    TOK_KW_AVG,
    TOK_KW_SHOW,
    TOK_KW_TABLES,
    TOK_KW_DESCRIBE,
    TOK_KW_EXPLAIN,
    TOK_KW_ORDER,
    TOK_KW_BY,
    TOK_KW_ASC,
    TOK_KW_DESC,
    TOK_KW_LIMIT
} MiniTokenType;

typedef struct {
    MiniTokenType type;
    char *lexeme;
    int64_t int_val;
    size_t pos;
} Token;

typedef struct {
    Token *items;
    size_t count;
    size_t capacity;
    char error[256];
} TokenList;

/* AST / Parser */

typedef enum {
    STMT_NONE = 0,
    STMT_CREATE_TABLE,
    STMT_DROP_TABLE,
    STMT_INSERT,
    STMT_SELECT,
    STMT_UPDATE,
    STMT_DELETE,
    STMT_SHOW_TABLES,
    STMT_DESCRIBE
} StmtType;

typedef enum {
    OP_EQ = 0,
    OP_NEQ,
    OP_LT,
    OP_GT,
    OP_LTE,
    OP_GTE
} CmpOp;

typedef struct {
    char col_name[MINIDB_MAX_NAME];
    CmpOp op;
    Value literal;
} Condition;

typedef struct {
    Condition conds[MINIDB_MAX_CONDS];
    size_t count;
} WhereClause;

typedef enum {
    AGG_NONE = 0,
    AGG_COUNT,
    AGG_SUM,
    AGG_AVG
} AggType;

typedef struct {
    AggType agg;
    bool is_star;
    char col_name[MINIDB_MAX_NAME];
} SelectItem;

typedef struct {
    char col_name[MINIDB_MAX_NAME];
    Value literal;
} Assignment;

typedef struct {
    StmtType type;
    bool explain;
    union {
        struct {
            char table_name[MINIDB_MAX_NAME];
            Column cols[MINIDB_MAX_COLS];
            size_t num_cols;
        } create_table;

        struct {
            char table_name[MINIDB_MAX_NAME];
        } drop_table;

        struct {
            char table_name[MINIDB_MAX_NAME];
            Value values[MINIDB_MAX_COLS];
            size_t num_values;
        } insert;

        struct {
            char table_name[MINIDB_MAX_NAME];
            bool select_all;
            SelectItem items[MINIDB_MAX_SELECT];
            size_t num_items;
            WhereClause where;
            bool has_order_by;
            char order_col[MINIDB_MAX_NAME];
            bool order_desc;
            bool has_limit;
            size_t limit;
        } select;

        struct {
            char table_name[MINIDB_MAX_NAME];
            Assignment assigns[MINIDB_MAX_UPDATES];
            size_t num_assigns;
            WhereClause where;
        } update;

        struct {
            char table_name[MINIDB_MAX_NAME];
            WhereClause where;
        } del;

        struct {
            char table_name[MINIDB_MAX_NAME];
        } describe;
    } data;
} Statement;

typedef struct {
    Statement *stmts;
    size_t count;
    size_t capacity;
    char error[256];
} StatementList;

/* Memory & Storage API */

char *minidb_strdup(const char *s);
int minidb_strcasecmp(const char *a, const char *b);
void value_free(Value *v);
Value value_copy(const Value *src);

Database *db_create(const char *db_path);
void db_destroy(Database *db);
Table *db_find_table(Database *db, const char *name);
int db_create_table(Database *db, const char *name, const Column *cols,
                    size_t num_cols, char *err, size_t err_sz);
int db_drop_table(Database *db, const char *name, char *err, size_t err_sz);
int table_find_column(const Table *t, const char *col_name);
int table_insert_row(Table *t, const Value *values, size_t num_values,
                     size_t *out_row_idx, char *err, size_t err_sz);
int table_rebuild_index(Table *t);
void table_compact(Table *t);

int db_save(Database *db, char *err, size_t err_sz);
int db_load(Database *db, char *err, size_t err_sz);

/* Tokenizer & Parser API */

bool tokenize(const char *sql, TokenList *out);
void token_list_free(TokenList *list);
const char *token_type_name(MiniTokenType type);

bool parse_sql(const char *sql, StatementList *out);
void statement_free(Statement *stmt);
void statement_list_free(StatementList *list);

/* B+Tree Index API */

typedef struct {
    size_t num_entries;
    size_t num_nodes;
    size_t num_leaves;
    size_t height;
} IndexStats;

#define ROWID_INLINE_CAP 32

typedef struct {
    size_t inline_buf[ROWID_INLINE_CAP];
    size_t *items;
    size_t count;
    size_t capacity;
} RowIdList;

void rowid_list_init(RowIdList *list);
void rowid_list_free(RowIdList *list);
bool rowid_list_push(RowIdList *list, size_t row_idx);

BPlusIndex *index_create(void);
void index_destroy(BPlusIndex *idx);
void index_insert(BPlusIndex *idx, int64_t key, size_t row_idx);
bool index_delete(BPlusIndex *idx, int64_t key, size_t row_idx);
void index_lookup_eq(const BPlusIndex *idx, int64_t key, RowIdList *out);
void index_lookup_range(const BPlusIndex *idx, bool has_min, int64_t min_key,
                        bool min_inclusive, bool has_max, int64_t max_key,
                        bool max_inclusive, RowIdList *out);
size_t index_count_entries(const BPlusIndex *idx);
IndexStats index_get_stats(const BPlusIndex *idx);

/* Executor & REPL API */

typedef struct {
    bool ok;
    bool used_index;
    size_t rows_scanned;
    size_t rows_affected;
    size_t rows_returned;
    char message[256];
} ExecResult;

ExecResult execute_statement(Database *db, const Statement *stmt, FILE *out);
ExecResult execute_sql(Database *db, const char *sql, FILE *out);

double minidb_now_us(void);
int run_benchmark(size_t num_rows, size_t num_queries, FILE *out);
int run_repl(Database *db, FILE *in, FILE *out, bool interactive);

#endif /* MINIDB_H */
