#include "minidb.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#define ISATTY(fd) _isatty(fd)
#define FILENO(f)  _fileno(f)
#else
#include <unistd.h>
#define ISATTY(fd) isatty(fd)
#define FILENO(f)  fileno(f)
#endif

static char *read_dynamic_line(FILE *in, bool *eof) {
    size_t cap = 256;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;

    int ch;
    while ((ch = fgetc(in)) != EOF) {
        if (len + 2 > cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        buf[len++] = (char)ch;
        if (ch == '\n') break;
    }

    if (len == 0 && ch == EOF) {
        free(buf);
        *eof = true;
        return NULL;
    }
    *eof = (ch == EOF);
    buf[len] = '\0';
    return buf;
}

static const char *skip_ws(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    return s;
}

static void rtrim_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
}

static bool has_terminating_semicolon(const char *sql) {
    bool in_str = false;
    bool in_line_comment = false;
    bool in_block_comment = false;
    size_t len = strlen(sql);
    bool seen_semi = false;

    for (size_t i = 0; i < len; i++) {
        char c = sql[i];
        if (in_line_comment) {
            if (c == '\n') in_line_comment = false;
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && i + 1 < len && sql[i + 1] == '/') {
                in_block_comment = false;
                i++;
            }
            continue;
        }
        if (in_str) {
            if (c == '\'') {
                if (i + 1 < len && sql[i + 1] == '\'') {
                    i++;
                } else {
                    in_str = false;
                }
            }
            continue;
        }
        if (c == '\'') {
            in_str = true;
            seen_semi = false;
        } else if (c == '-' && i + 1 < len && sql[i + 1] == '-') {
            in_line_comment = true;
            i++;
        } else if (c == '/' && i + 1 < len && sql[i + 1] == '*') {
            in_block_comment = true;
            i++;
        } else if (c == ';') {
            seen_semi = true;
        } else if (!isspace((unsigned char)c)) {
            seen_semi = false;
        }
    }
    return seen_semi;
}

static void print_help(FILE *out) {
    fprintf(out,
        "MiniDB %s - Commands & SQL Reference\n"
        "Meta-commands:\n"
        "  .help               Show this help message\n"
        "  .tables             List all tables and row counts\n"
        "  .schema [table]     Show CREATE TABLE definition(s)\n"
        "  .stats              Show storage, page, and B+Tree index statistics\n"
        "  .save               Flush database changes to disk immediately\n"
        "  .autosave [on|off]  Toggle auto-save after each statement\n"
        "  .timer [on|off]     Toggle query execution timer\n"
        "  .bench [N]          Run full-scan vs B+Tree benchmark (default 100000 rows)\n"
        "  .exit / .quit       Save database and exit\n"
        "\n"
        "Supported SQL (end statements with ';'):\n"
        "  CREATE TABLE t (id INT, name TEXT, age INT);\n"
        "  DROP TABLE t;\n"
        "  INSERT INTO t VALUES (1, 'Sami', 22);\n"
        "  SELECT col1, col2 FROM t [WHERE cond AND ...] [ORDER BY col [ASC|DESC]] [LIMIT n];\n"
        "  SELECT COUNT(*), SUM(age), AVG(age) FROM t [WHERE ...];\n"
        "  UPDATE t SET col = val [, ...] [WHERE ...];\n"
        "  DELETE FROM t [WHERE ...];\n"
        "  SHOW TABLES;  |  DESCRIBE t;  |  EXPLAIN SELECT ...;\n",
        MINIDB_VERSION);
}

static void print_schema(const Database *db, const char *target, FILE *out) {
    bool found = false;
    for (size_t i = 0; i < db->num_tables; i++) {
        const Table *t = &db->tables[i];
        if (target && target[0] != '\0' && minidb_strcasecmp(t->name, target) != 0) {
            continue;
        }
        found = true;
        fprintf(out, "CREATE TABLE %s (", t->name);
        for (size_t c = 0; c < t->num_cols; c++) {
            fprintf(out, "%s %s%s", t->columns[c].name,
                    t->columns[c].type == COL_INT ? "INT" : "TEXT",
                    (c + 1 < t->num_cols) ? ", " : "");
        }
        fprintf(out, ");");
        if (t->id_index) {
            fprintf(out, "  -- B+Tree index on id");
        }
        fputc('\n', out);
    }
    if (!found) {
        if (target && target[0] != '\0') {
            fprintf(out, "Error: Table '%s' does not exist.\n", target);
        } else {
            fprintf(out, "(no tables)\n");
        }
    }
}

static void print_stats(const Database *db, FILE *out) {
    size_t total_rows = 0;
    size_t total_slots = 0;
    for (size_t i = 0; i < db->num_tables; i++) {
        total_rows += db->tables[i].active_rows;
        total_slots += db->tables[i].num_rows;
    }

    fprintf(out, "Database file : %s\n", db->db_path ? db->db_path : "(in-memory)");
    fprintf(out, "Page size     : %d bytes\n", MINIDB_PAGE_SIZE);
    fprintf(out, "Disk pages    : %u (%.2f KB)\n",
            db->last_page_count,
            (double)db->last_page_count * MINIDB_PAGE_SIZE / 1024.0);
    fprintf(out, "Auto-save     : %s (dirty=%s)\n",
            db->auto_save ? "on" : "off", db->dirty ? "yes" : "no");
    fprintf(out, "Tables        : %zu\n", db->num_tables);
    fprintf(out, "Active rows   : %zu (allocated slots: %zu)\n", total_rows, total_slots);

    for (size_t i = 0; i < db->num_tables; i++) {
        const Table *t = &db->tables[i];
        if (t->id_index) {
            IndexStats ist = index_get_stats(t->id_index);
            fprintf(out, "  [%s.id] B+Tree: entries=%zu, height=%zu, nodes=%zu, leaves=%zu\n",
                    t->name, ist.num_entries, ist.height, ist.num_nodes, ist.num_leaves);
        }
    }
}

/* Returns: 0 = handled, 1 = exit requested */
static int handle_meta_command(Database *db, const char *line, FILE *out, bool *show_timer) {
    char cmd[64] = {0};
    char arg[128] = {0};
    sscanf(line, "%63s %127s", cmd, arg);

    if (minidb_strcasecmp(cmd, ".exit") == 0 || minidb_strcasecmp(cmd, ".quit") == 0) {
        return 1;
    }
    if (minidb_strcasecmp(cmd, ".help") == 0) {
        print_help(out);
        return 0;
    }
    if (minidb_strcasecmp(cmd, ".tables") == 0) {
        execute_sql(db, "SHOW TABLES;", out);
        return 0;
    }
    if (minidb_strcasecmp(cmd, ".schema") == 0) {
        print_schema(db, arg, out);
        return 0;
    }
    if (minidb_strcasecmp(cmd, ".stats") == 0) {
        print_stats(db, out);
        return 0;
    }
    if (minidb_strcasecmp(cmd, ".save") == 0) {
        char err[256] = {0};
        if (db_save(db, err, sizeof(err)) != 0) {
            fprintf(out, "Save error: %s\n", err);
        } else {
            fprintf(out, "Saved to '%s' (%u pages).\n",
                    db->db_path, db->last_page_count);
        }
        return 0;
    }
    if (minidb_strcasecmp(cmd, ".autosave") == 0) {
        if (minidb_strcasecmp(arg, "on") == 0) db->auto_save = true;
        else if (minidb_strcasecmp(arg, "off") == 0) db->auto_save = false;
        fprintf(out, "Auto-save is %s.\n", db->auto_save ? "on" : "off");
        return 0;
    }
    if (minidb_strcasecmp(cmd, ".timer") == 0) {
        if (minidb_strcasecmp(arg, "on") == 0) *show_timer = true;
        else if (minidb_strcasecmp(arg, "off") == 0) *show_timer = false;
        fprintf(out, "Timer is %s.\n", *show_timer ? "on" : "off");
        return 0;
    }
    if (minidb_strcasecmp(cmd, ".bench") == 0) {
        size_t rows = arg[0] ? (size_t)strtoull(arg, NULL, 10) : 100000;
        run_benchmark(rows, 1000, out);
        return 0;
    }

    fprintf(out, "Unknown meta-command '%s'. Type .help for a list of commands.\n", cmd);
    return 0;
}

int run_repl(Database *db, FILE *in, FILE *out, bool interactive) {
    if (interactive) {
        fprintf(out, "MiniDB v%s (file: %s, page size: %d bytes)\n",
                MINIDB_VERSION, db->db_path ? db->db_path : ":memory:", MINIDB_PAGE_SIZE);
        fprintf(out, "Type .help for commands, .exit to quit.\n");
    }

    char *sql_buf = NULL;
    size_t sql_len = 0;
    size_t sql_cap = 0;
    bool show_timer = false;

    for (;;) {
        if (interactive) {
            fprintf(out, "%s", sql_len == 0 ? "minidb> " : "   ...> ");
            fflush(out);
        }

        bool eof = false;
        char *line = read_dynamic_line(in, &eof);
        if (!line) {
            if (sql_len > 0 && *skip_ws(sql_buf) != '\0') {
                double t0 = minidb_now_us();
                execute_sql(db, sql_buf, out);
                if (show_timer) {
                    fprintf(out, "Time: %.3f ms\n", (minidb_now_us() - t0) / 1000.0);
                }
            }
            break;
        }

        const char *trimmed = skip_ws(line);
        if (sql_len == 0 && *trimmed == '.') {
            rtrim_ws(line);
            int act = handle_meta_command(db, skip_ws(line), out, &show_timer);
            free(line);
            if (act == 1) break;
            continue;
        }

        if (sql_len == 0 && *trimmed == '\0') {
            free(line);
            if (eof) break;
            continue;
        }

        size_t llen = strlen(line);
        if (sql_len + llen + 1 > sql_cap) {
            size_t new_cap = (sql_cap == 0) ? 512 : sql_cap * 2;
            while (new_cap < sql_len + llen + 1) new_cap *= 2;
            char *nb = (char *)realloc(sql_buf, new_cap);
            if (!nb) {
                free(line);
                free(sql_buf);
                fprintf(out, "Error: out of memory reading input.\n");
                return 1;
            }
            sql_buf = nb;
            sql_cap = new_cap;
        }
        memcpy(sql_buf + sql_len, line, llen + 1);
        sql_len += llen;
        free(line);

        if (has_terminating_semicolon(sql_buf) || eof) {
            if (*skip_ws(sql_buf) != '\0') {
                double t0 = minidb_now_us();
                execute_sql(db, sql_buf, out);
                if (show_timer) {
                    fprintf(out, "Time: %.3f ms\n", (minidb_now_us() - t0) / 1000.0);
                }
            }
            sql_len = 0;
            if (sql_buf) sql_buf[0] = '\0';
            if (eof) break;
        }
    }

    free(sql_buf);

    if (db->dirty && db->db_path) {
        char err[256] = {0};
        if (db_save(db, err, sizeof(err)) != 0) {
            fprintf(out, "Warning: failed saving on exit: %s\n", err);
            return 1;
        }
    }
    return 0;
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options] [database_file]\n"
           "Options:\n"
           "  --db <file>       Database file path (default: minidb.mdb)\n"
           "  -e <sql>          Execute SQL string and exit\n"
           "  -f <script.sql>   Execute SQL file and exit\n"
           "  --bench [rows]    Run 100,000-row full-scan vs B+Tree benchmark\n"
           "  -h, --help        Show this help message\n",
           prog);
}

int main(int argc, char **argv) {
    const char *db_path = "minidb.mdb";
    const char *exec_str = NULL;
    const char *script_path = NULL;
    bool bench_mode = false;
    size_t bench_rows = 100000;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--db") == 0 && i + 1 < argc) {
            db_path = argv[++i];
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            exec_str = argv[++i];
        } else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            script_path = argv[++i];
        } else if (strcmp(argv[i], "--bench") == 0) {
            bench_mode = true;
            if (i + 1 < argc && isdigit((unsigned char)argv[i + 1][0])) {
                bench_rows = (size_t)strtoull(argv[++i], NULL, 10);
            }
        } else if (argv[i][0] != '-') {
            db_path = argv[i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (bench_mode) {
        return run_benchmark(bench_rows, 1000, stdout);
    }

    Database *db = db_create(db_path);
    if (!db) {
        fprintf(stderr, "Failed to initialize database.\n");
        return 1;
    }

    char err[256] = {0};
    if (db_load(db, err, sizeof(err)) != 0) {
        fprintf(stderr, "Failed loading '%s': %s\n", db_path, err);
        db_destroy(db);
        return 1;
    }

    int rc = 0;
    if (exec_str) {
        ExecResult res = execute_sql(db, exec_str, stdout);
        rc = res.ok ? 0 : 1;
    } else if (script_path) {
        FILE *sf = fopen(script_path, "rb");
        if (!sf) {
            fprintf(stderr, "Cannot open script '%s'.\n", script_path);
            db_destroy(db);
            return 1;
        }
        rc = run_repl(db, sf, stdout, false);
        fclose(sf);
    } else {
        bool interactive = ISATTY(FILENO(stdin)) != 0;
        rc = run_repl(db, stdin, stdout, interactive);
    }

    db_destroy(db);
    return rc;
}
