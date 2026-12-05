#include "minidb.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
double minidb_now_us(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart * 1000000.0 / (double)freq.QuadPart;
}
#else
#include <time.h>
double minidb_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000000.0 + (double)ts.tv_nsec / 1000.0;
}
#endif

static uint64_t xorshift64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

int run_benchmark(size_t num_rows, size_t num_queries, FILE *out) {
    if (num_rows == 0) num_rows = 100000;
    if (num_queries == 0) num_queries = 1000;
    if (!out) out = stdout;

    const char *bench_file = "minidb_bench_tmp.mdb";
    Database *db = db_create(bench_file);
    if (!db) {
        fprintf(out, "Benchmark error: out of memory.\n");
        return 1;
    }
    db->auto_save = false;

    Column cols[3] = {
        {"id", COL_INT},
        {"name", COL_TEXT},
        {"age", COL_INT}
    };
    char err[256] = {0};
    if (db_create_table(db, "bench_users", cols, 3, err, sizeof(err)) != 0) {
        fprintf(out, "Benchmark error: %s\n", err);
        db_destroy(db);
        return 1;
    }

    Table *t = db_find_table(db, "bench_users");
    fprintf(out, "=== MiniDB Benchmark (%zu rows, %zu point queries) ===\n",
            num_rows, num_queries);

    /* 1. Bulk Insert + B+Tree Index Build */
    double t0 = minidb_now_us();
    Value vals[3];
    char name_buf[32];
    for (size_t i = 1; i <= num_rows; i++) {
        snprintf(name_buf, sizeof(name_buf), "user_%zu", i);
        vals[0].type = COL_INT;
        vals[0].int_val = (int64_t)i;
        vals[0].text_val = NULL;

        vals[1].type = COL_TEXT;
        vals[1].int_val = 0;
        vals[1].text_val = name_buf;

        vals[2].type = COL_INT;
        vals[2].int_val = (int64_t)(18 + (i % 50));
        vals[2].text_val = NULL;

        if (table_insert_row(t, vals, 3, NULL, err, sizeof(err)) != 0) {
            fprintf(out, "Insert failed at row %zu: %s\n", i, err);
            db_destroy(db);
            return 1;
        }
    }
    double insert_ms = (minidb_now_us() - t0) / 1000.0;

    /* Prepare deterministic pseudo-random lookup keys */
    int64_t *keys = (int64_t *)malloc(num_queries * sizeof(int64_t));
    size_t *scan_hits = (size_t *)calloc(num_queries, sizeof(size_t));
    size_t *idx_hits = (size_t *)calloc(num_queries, sizeof(size_t));
    if (!keys || !scan_hits || !idx_hits) {
        free(keys);
        free(scan_hits);
        free(idx_hits);
        db_destroy(db);
        return 1;
    }

    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    for (size_t q = 0; q < num_queries; q++) {
        keys[q] = (int64_t)((xorshift64(&rng) % num_rows) + 1);
    }

    /* 2. Full Table Scan point lookups */
    t0 = minidb_now_us();
    volatile int64_t sink = 0;
    for (size_t q = 0; q < num_queries; q++) {
        int64_t target = keys[q];
        size_t found = 0;
        for (size_t r = 0; r < t->num_rows; r++) {
            if (t->rows[r].active && t->rows[r].values[0].int_val == target) {
                sink += t->rows[r].values[2].int_val;
                found++;
            }
        }
        scan_hits[q] = found;
    }
    double scan_us = minidb_now_us() - t0;

    /* 3. B+Tree Indexed point lookups */
    RowIdList res;
    rowid_list_init(&res);
    t0 = minidb_now_us();
    for (size_t q = 0; q < num_queries; q++) {
        res.count = 0;
        index_lookup_eq(t->id_index, keys[q], &res);
        for (size_t i = 0; i < res.count; i++) {
            size_t r = res.items[i];
            if (t->rows[r].active) {
                sink += t->rows[r].values[2].int_val;
            }
        }
        idx_hits[q] = res.count;
    }
    double idx_us = minidb_now_us() - t0;
    rowid_list_free(&res);
    (void)sink;

    /* Verify exact equivalence */
    for (size_t q = 0; q < num_queries; q++) {
        if (scan_hits[q] != idx_hits[q] || idx_hits[q] != 1) {
            fprintf(out, "Verification mismatch at query %zu (scan=%zu, idx=%zu)\n",
                    q, scan_hits[q], idx_hits[q]);
            free(keys);
            free(scan_hits);
            free(idx_hits);
            db_destroy(db);
            return 1;
        }
    }

    /* 4. Range scan benchmark (100 windows of 50 IDs) */
    size_t range_queries = 100;
    t0 = minidb_now_us();
    size_t scan_range_total = 0;
    for (size_t q = 0; q < range_queries; q++) {
        int64_t lo = keys[q % num_queries];
        int64_t hi = lo + 50;
        for (size_t r = 0; r < t->num_rows; r++) {
            if (t->rows[r].active) {
                int64_t id = t->rows[r].values[0].int_val;
                if (id >= lo && id < hi) scan_range_total++;
            }
        }
    }
    double range_scan_us = minidb_now_us() - t0;

    rowid_list_init(&res);
    t0 = minidb_now_us();
    size_t idx_range_total = 0;
    for (size_t q = 0; q < range_queries; q++) {
        int64_t lo = keys[q % num_queries];
        int64_t hi = lo + 50;
        res.count = 0;
        index_lookup_range(t->id_index, true, lo, true, true, hi, false, &res);
        idx_range_total += res.count;
    }
    double range_idx_us = minidb_now_us() - t0;
    rowid_list_free(&res);

    /* 5. Page persistence round-trip */
    t0 = minidb_now_us();
    if (db_save(db, err, sizeof(err)) != 0) {
        fprintf(out, "Save failed: %s\n", err);
    }
    double save_ms = (minidb_now_us() - t0) / 1000.0;
    uint32_t pages = db->last_page_count;

    db_destroy(db);

    t0 = minidb_now_us();
    Database *reloaded = db_create(bench_file);
    if (db_load(reloaded, err, sizeof(err)) != 0) {
        fprintf(out, "Reload failed: %s\n", err);
    }
    double load_ms = (minidb_now_us() - t0) / 1000.0;
    Table *rt = db_find_table(reloaded, "bench_users");
    IndexStats ist = index_get_stats(rt ? rt->id_index : NULL);

    fprintf(out, "Insert + B+Tree build : %.2f ms (%.0f rows/sec)\n",
            insert_ms, (double)num_rows / (insert_ms / 1000.0));
    fprintf(out, "B+Tree stats          : entries=%zu, height=%zu, nodes=%zu, leaves=%zu\n",
            ist.num_entries, ist.height, ist.num_nodes, ist.num_leaves);
    fprintf(out, "Point Lookup (%zu queries):\n", num_queries);
    fprintf(out, "  Full Table Scan     : %.2f ms total (%.2f us/query)\n",
            scan_us / 1000.0, scan_us / (double)num_queries);
    fprintf(out, "  B+Tree Index Scan   : %.2f ms total (%.2f us/query)\n",
            idx_us / 1000.0, idx_us / (double)num_queries);
    if (idx_us > 0.0) {
        fprintf(out, "  Speedup             : %.1fx faster\n", scan_us / idx_us);
    }
    fprintf(out, "Range Scan (%zu queries, 50-row window, matched=%zu/%zu):\n",
            range_queries, scan_range_total, idx_range_total);
    fprintf(out, "  Full Table Scan     : %.2f ms total (%.2f us/query)\n",
            range_scan_us / 1000.0, range_scan_us / (double)range_queries);
    fprintf(out, "  B+Tree Range Scan   : %.2f ms total (%.2f us/query)\n",
            range_idx_us / 1000.0, range_idx_us / (double)range_queries);
    if (range_idx_us > 0.0) {
        fprintf(out, "  Speedup             : %.1fx faster\n", range_scan_us / range_idx_us);
    }
    fprintf(out, "Disk Persistence (4KB pages, %u pages = %.2f MB):\n",
            pages, (double)pages * MINIDB_PAGE_SIZE / (1024.0 * 1024.0));
    fprintf(out, "  Save to disk        : %.2f ms\n", save_ms);
    fprintf(out, "  Load + rebuild idx  : %.2f ms\n", load_ms);

    db_destroy(reloaded);
    remove(bench_file);
    free(keys);
    free(scan_hits);
    free(idx_hits);
    return 0;
}
