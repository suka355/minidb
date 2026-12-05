#include "../src/minidb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_run = 0;
static int tests_passed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "\nFAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    tests_run++; \
    printf("  [TEST] %-40s ... ", #fn); \
    fflush(stdout); \
    fn(); \
    tests_passed++; \
    printf("PASS\n"); \
} while (0)

static void test_tokenizer_basic_and_errors(void) {
    TokenList tl;
    CHECK(tokenize("SELECT name, age FROM users WHERE id = 1 AND name = 'O''Reilly';", &tl));
    CHECK(tl.count > 10);
    CHECK(tl.items[0].type == TOK_KW_SELECT);
    CHECK(tl.items[1].type == TOK_IDENT);
    CHECK(strcmp(tl.items[1].lexeme, "name") == 0);
    CHECK(tl.items[8].type == TOK_EQ);
    CHECK(tl.items[9].type == TOK_INT_LIT);
    CHECK(tl.items[9].int_val == 1);
    CHECK(tl.items[13].type == TOK_STR_LIT);
    CHECK(strcmp(tl.items[13].lexeme, "O'Reilly") == 0);
    token_list_free(&tl);

    /* Unterminated string error */
    CHECK(!tokenize("INSERT INTO users VALUES (1, 'unclosed);", &tl));
    CHECK(strstr(tl.error, "unterminated string") != NULL);

    /* Unexpected character error */
    CHECK(!tokenize("SELECT @ FROM users;", &tl));
    CHECK(strstr(tl.error, "unexpected character") != NULL);
}

static void test_parser_statements_and_errors(void) {
    StatementList sl;
    CHECK(parse_sql(
        "CREATE TABLE users (id INT, name TEXT, age INT);"
        "INSERT INTO users VALUES (1, 'Sami', -5);"
        "SELECT name FROM users WHERE age > 20 AND id <= 10 ORDER BY age DESC LIMIT 5;",
        &sl));
    CHECK(sl.count == 3);
    CHECK(sl.stmts[0].type == STMT_CREATE_TABLE);
    CHECK(sl.stmts[0].data.create_table.num_cols == 3);
    CHECK(sl.stmts[1].type == STMT_INSERT);
    CHECK(sl.stmts[1].data.insert.values[2].int_val == -5);
    CHECK(sl.stmts[2].type == STMT_SELECT);
    CHECK(sl.stmts[2].data.select.where.count == 2);
    CHECK(sl.stmts[2].data.select.has_order_by);
    CHECK(sl.stmts[2].data.select.order_desc);
    CHECK(sl.stmts[2].data.select.has_limit);
    CHECK(sl.stmts[2].data.select.limit == 5);
    statement_list_free(&sl);

    /* Syntax error test */
    CHECK(!parse_sql("SELECT name FORM users;", &sl));
    CHECK(strstr(sl.error, "FROM") != NULL);
}

static void test_crud_where_and_aggregates(void) {
    const char *dbfile = "test_crud_tmp.mdb";
    remove(dbfile);

    Database *db = db_create(dbfile);
    CHECK(db != NULL);

    ExecResult r = execute_sql(db,
        "CREATE TABLE users (id INT, name TEXT, age INT);"
        "INSERT INTO users VALUES (1, 'Sami', 22);"
        "INSERT INTO users VALUES (2, 'Amina', 28);"
        "INSERT INTO users VALUES (3, 'Lina', 19);"
        "INSERT INTO users VALUES (4, 'Youssef', 31);",
        NULL);
    CHECK(r.ok);

    /* SELECT with WHERE > and AND */
    r = execute_sql(db, "SELECT name FROM users WHERE age > 20 AND id < 4;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_returned == 2);

    /* Index usage on id = 2 */
    r = execute_sql(db, "SELECT name FROM users WHERE id = 2;", NULL);
    CHECK(r.ok);
    CHECK(r.used_index);
    CHECK(r.rows_returned == 1);
    CHECK(r.rows_scanned == 1);

    /* Aggregates */
    r = execute_sql(db, "SELECT COUNT(*), SUM(age), AVG(age) FROM users WHERE age > 20;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_returned == 1);

    /* UPDATE */
    r = execute_sql(db, "UPDATE users SET age = 25, id = 10 WHERE id = 1;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_affected == 1);

    r = execute_sql(db, "SELECT name FROM users WHERE id = 1;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_returned == 0);

    r = execute_sql(db, "SELECT name FROM users WHERE id = 10;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_returned == 1);

    /* DELETE */
    r = execute_sql(db, "DELETE FROM users WHERE age < 20;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_affected == 1);

    Table *t = db_find_table(db, "users");
    CHECK(t != NULL);
    CHECK(t->active_rows == 3);

    /* Type mismatch error */
    r = execute_sql(db, "INSERT INTO users VALUES ('bad', 'X', 10);", NULL);
    CHECK(!r.ok);
    CHECK(strstr(r.message, "Type mismatch") != NULL);

    /* Aggregate on TEXT error */
    r = execute_sql(db, "SELECT SUM(name) FROM users;", NULL);
    CHECK(!r.ok);

    db_destroy(db);
    remove(dbfile);
}

static void test_multipage_persistence_roundtrip(void) {
    const char *dbfile = "test_persist_tmp.mdb";
    remove(dbfile);

    Database *db = db_create(dbfile);
    CHECK(db != NULL);
    db->auto_save = false;

    char err[256] = {0};
    Column cols[3] = {{"id", COL_INT}, {"label", COL_TEXT}, {"score", COL_INT}};
    CHECK(db_create_table(db, "items", cols, 3, err, sizeof(err)) == 0);
    Table *t = db_find_table(db, "items");

    /* Insert 600 rows (~40 bytes each -> >24KB -> spans multiple 4096-byte pages) */
    for (int i = 1; i <= 600; i++) {
        char buf[64];
        snprintf(buf, sizeof(buf), "item_label_number_%04d", i);
        Value vals[3] = {
            {.type = COL_INT, .int_val = i, .text_val = NULL},
            {.type = COL_TEXT, .int_val = 0, .text_val = buf},
            {.type = COL_INT, .int_val = i * 10, .text_val = NULL}
        };
        CHECK(table_insert_row(t, vals, 3, NULL, err, sizeof(err)) == 0);
    }

    CHECK(db_save(db, err, sizeof(err)) == 0);
    CHECK(db->last_page_count >= 5);
    db_destroy(db);

    /* Verify exact page-aligned file size on disk */
    FILE *fp = fopen(dbfile, "rb");
    CHECK(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fclose(fp);
    CHECK(fsize > 0 && (fsize % MINIDB_PAGE_SIZE) == 0);

    /* Reload and verify every row + rebuilt index */
    Database *reloaded = db_create(dbfile);
    CHECK(db_load(reloaded, err, sizeof(err)) == 0);
    Table *rt = db_find_table(reloaded, "items");
    CHECK(rt != NULL);
    CHECK(rt->active_rows == 600);
    CHECK(index_count_entries(rt->id_index) == 600);

    ExecResult r = execute_sql(reloaded, "SELECT label, score FROM items WHERE id = 456;", NULL);
    CHECK(r.ok);
    CHECK(r.used_index);
    CHECK(r.rows_returned == 1);

    db_destroy(reloaded);
    remove(dbfile);
}

static void test_btree_index_stress(void) {
    BPlusIndex *idx = index_create();
    CHECK(idx != NULL);

    /* Insert 5,000 keys in scrambled order including duplicates */
    const int N = 5000;
    for (int i = 0; i < N; i++) {
        int64_t key = ((i * 7919) % 2500); /* 2x duplicates per key */
        index_insert(idx, key, (size_t)i);
    }
    CHECK(index_count_entries(idx) == (size_t)N);

    /* Point lookups */
    RowIdList list;
    rowid_list_init(&list);
    for (int64_t k = 0; k < 2500; k += 17) {
        list.count = 0;
        index_lookup_eq(idx, k, &list);
        CHECK(list.count == 2);
    }

    /* Range lookup [100, 150) => 50 keys * 2 = 100 entries */
    list.count = 0;
    index_lookup_range(idx, true, 100, true, true, 150, false, &list);
    CHECK(list.count == 100);

    /* Delete half the entries */
    for (int i = 0; i < N; i += 2) {
        int64_t key = ((i * 7919) % 2500);
        CHECK(index_delete(idx, key, (size_t)i));
    }
    CHECK(index_count_entries(idx) == (size_t)(N / 2));

    /* Verify remaining entries */
    list.count = 0;
    index_lookup_range(idx, false, 0, true, false, 0, true, &list);
    CHECK(list.count == (size_t)(N / 2));

    rowid_list_free(&list);
    index_destroy(idx);
}

static void test_order_limit_and_ddl(void) {
    const char *dbfile = "test_polish_tmp.mdb";
    remove(dbfile);

    Database *db = db_create(dbfile);
    CHECK(db != NULL);

    ExecResult r = execute_sql(db,
        "CREATE TABLE orders (id INT, customer TEXT, amount INT);"
        "INSERT INTO orders VALUES (10, 'Sami', 50);"
        "INSERT INTO orders VALUES (20, 'Amina', 120);"
        "INSERT INTO orders VALUES (30, 'Lina', 80);",
        NULL);
    CHECK(r.ok);

    /* ORDER BY + LIMIT */
    r = execute_sql(db, "SELECT customer, amount FROM orders ORDER BY amount DESC LIMIT 2;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_returned == 2);

    /* Range query uses B+Tree index */
    r = execute_sql(db, "SELECT id FROM orders WHERE id >= 10 AND id < 25;", NULL);
    CHECK(r.ok);
    CHECK(r.used_index);
    CHECK(r.rows_returned == 2);

    /* EXPLAIN, SHOW TABLES, DESCRIBE, DROP TABLE */
    r = execute_sql(db, "EXPLAIN SELECT * FROM orders WHERE id = 20;", NULL);
    CHECK(r.ok);
    CHECK(r.used_index);

    r = execute_sql(db, "SHOW TABLES;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_returned == 1);

    r = execute_sql(db, "DESCRIBE orders;", NULL);
    CHECK(r.ok);
    CHECK(r.rows_returned == 3);

    r = execute_sql(db, "DROP TABLE orders;", NULL);
    CHECK(r.ok);
    CHECK(db_find_table(db, "orders") == NULL);

    db_destroy(db);
    remove(dbfile);
}

int main(void) {
    printf("Running MiniDB test suite...\n");
    RUN_TEST(test_tokenizer_basic_and_errors);
    RUN_TEST(test_parser_statements_and_errors);
    RUN_TEST(test_crud_where_and_aggregates);
    RUN_TEST(test_multipage_persistence_roundtrip);
    RUN_TEST(test_btree_index_stress);
    RUN_TEST(test_order_limit_and_ddl);
    printf("All %d/%d tests passed!\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
