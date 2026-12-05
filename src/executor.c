#include "minidb.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    SCAN_FULL = 0,
    SCAN_INDEX_EQ,
    SCAN_INDEX_RANGE
} ScanPlanType;

typedef struct {
    ScanPlanType type;
    int64_t eq_key;
    bool has_min;
    int64_t min_key;
    bool min_inclusive;
    bool has_max;
    int64_t max_key;
    bool max_inclusive;
} ScanPlan;

static bool validate_where(const Table *t, const WhereClause *w,
                           int *col_idxs, char *err, size_t err_sz) {
    for (size_t i = 0; i < w->count; i++) {
        int cidx = table_find_column(t, w->conds[i].col_name);
        if (cidx < 0) {
            snprintf(err, err_sz, "Unknown column '%s' in WHERE clause.",
                     w->conds[i].col_name);
            return false;
        }
        if (w->conds[i].literal.type != t->columns[cidx].type) {
            snprintf(err, err_sz,
                     "Type mismatch in WHERE for column '%s' (%s vs %s).",
                     t->columns[cidx].name,
                     t->columns[cidx].type == COL_INT ? "INT" : "TEXT",
                     w->conds[i].literal.type == COL_INT ? "INT" : "TEXT");
            return false;
        }
        col_idxs[i] = cidx;
    }
    return true;
}

static bool eval_condition(const Value *val, CmpOp op, const Value *lit) {
    int cmp = 0;
    if (val->type == COL_INT) {
        if (val->int_val < lit->int_val) cmp = -1;
        else if (val->int_val > lit->int_val) cmp = 1;
        else cmp = 0;
    } else {
        const char *a = val->text_val ? val->text_val : "";
        const char *b = lit->text_val ? lit->text_val : "";
        cmp = strcmp(a, b);
    }

    switch (op) {
        case OP_EQ:  return cmp == 0;
        case OP_NEQ: return cmp != 0;
        case OP_LT:  return cmp < 0;
        case OP_GT:  return cmp > 0;
        case OP_LTE: return cmp <= 0;
        case OP_GTE: return cmp >= 0;
    }
    return false;
}

static bool eval_where(const Row *row, const WhereClause *w, const int *col_idxs) {
    for (size_t i = 0; i < w->count; i++) {
        if (!eval_condition(&row->values[col_idxs[i]], w->conds[i].op,
                            &w->conds[i].literal)) {
            return false;
        }
    }
    return true;
}

static ScanPlan build_scan_plan(const Table *t, const WhereClause *w,
                                const int *col_idxs) {
    ScanPlan plan;
    memset(&plan, 0, sizeof(plan));
    plan.type = SCAN_FULL;

    if (t->id_col_idx < 0 || !t->id_index) {
        return plan;
    }

    /* Check for equality on id first */
    for (size_t i = 0; i < w->count; i++) {
        if (col_idxs[i] == t->id_col_idx && w->conds[i].op == OP_EQ) {
            plan.type = SCAN_INDEX_EQ;
            plan.eq_key = w->conds[i].literal.int_val;
            return plan;
        }
    }

    /* Check for range predicates on id */
    for (size_t i = 0; i < w->count; i++) {
        if (col_idxs[i] != t->id_col_idx) continue;
        int64_t k = w->conds[i].literal.int_val;
        CmpOp op = w->conds[i].op;

        if (op == OP_GT || op == OP_GTE) {
            bool inc = (op == OP_GTE);
            if (!plan.has_min || k > plan.min_key ||
                (k == plan.min_key && !inc)) {
                plan.has_min = true;
                plan.min_key = k;
                plan.min_inclusive = inc;
            }
        } else if (op == OP_LT || op == OP_LTE) {
            bool inc = (op == OP_LTE);
            if (!plan.has_max || k < plan.max_key ||
                (k == plan.max_key && !inc)) {
                plan.has_max = true;
                plan.max_key = k;
                plan.max_inclusive = inc;
            }
        }
    }

    if (plan.has_min || plan.has_max) {
        plan.type = SCAN_INDEX_RANGE;
    }
    return plan;
}

static size_t gather_matching_rows(const Table *t, const WhereClause *w,
                                   const int *col_idxs, const ScanPlan *plan,
                                   RowIdList *out_matches, bool *used_index) {
    size_t scanned = 0;
    *used_index = false;

    if (plan->type == SCAN_INDEX_EQ) {
        *used_index = true;
        RowIdList cands;
        rowid_list_init(&cands);
        index_lookup_eq(t->id_index, plan->eq_key, &cands);
        for (size_t i = 0; i < cands.count; i++) {
            size_t r = cands.items[i];
            if (r < t->num_rows && t->rows[r].active) {
                scanned++;
                if (eval_where(&t->rows[r], w, col_idxs)) {
                    rowid_list_push(out_matches, r);
                }
            }
        }
        rowid_list_free(&cands);
        return scanned;
    }

    if (plan->type == SCAN_INDEX_RANGE) {
        *used_index = true;
        RowIdList cands;
        rowid_list_init(&cands);
        index_lookup_range(t->id_index, plan->has_min, plan->min_key,
                           plan->min_inclusive, plan->has_max, plan->max_key,
                           plan->max_inclusive, &cands);
        for (size_t i = 0; i < cands.count; i++) {
            size_t r = cands.items[i];
            if (r < t->num_rows && t->rows[r].active) {
                scanned++;
                if (eval_where(&t->rows[r], w, col_idxs)) {
                    rowid_list_push(out_matches, r);
                }
            }
        }
        rowid_list_free(&cands);
        return scanned;
    }

    for (size_t r = 0; r < t->num_rows; r++) {
        if (!t->rows[r].active) continue;
        scanned++;
        if (eval_where(&t->rows[r], w, col_idxs)) {
            rowid_list_push(out_matches, r);
        }
    }
    return scanned;
}

/* Merge sort for ORDER BY */

static int compare_rows_by_col(const Table *t, size_t r1, size_t r2,
                               int col_idx, bool desc) {
    const Value *a = &t->rows[r1].values[col_idx];
    const Value *b = &t->rows[r2].values[col_idx];
    int cmp = 0;
    if (a->type == COL_INT) {
        if (a->int_val < b->int_val) cmp = -1;
        else if (a->int_val > b->int_val) cmp = 1;
    } else {
        const char *sa = a->text_val ? a->text_val : "";
        const char *sb = b->text_val ? b->text_val : "";
        cmp = strcmp(sa, sb);
    }
    return desc ? -cmp : cmp;
}

static void merge_sort_rec(const Table *t, size_t *arr, size_t *tmp,
                           size_t left, size_t right, int col_idx, bool desc) {
    if (right - left <= 1) return;
    size_t mid = left + (right - left) / 2;
    merge_sort_rec(t, arr, tmp, left, mid, col_idx, desc);
    merge_sort_rec(t, arr, tmp, mid, right, col_idx, desc);

    size_t i = left, j = mid, k = left;
    while (i < mid && j < right) {
        if (compare_rows_by_col(t, arr[i], arr[j], col_idx, desc) <= 0) {
            tmp[k++] = arr[i++];
        } else {
            tmp[k++] = arr[j++];
        }
    }
    while (i < mid) tmp[k++] = arr[i++];
    while (j < right) tmp[k++] = arr[j++];
    memcpy(arr + left, tmp + left, (right - left) * sizeof(size_t));
}

static void sort_row_ids(const Table *t, RowIdList *list, int col_idx, bool desc) {
    if (list->count <= 1) return;
    size_t *tmp = (size_t *)malloc(list->count * sizeof(size_t));
    if (!tmp) return;
    merge_sort_rec(t, list->items, tmp, 0, list->count, col_idx, desc);
    free(tmp);
}

/* ASCII table output */

static void print_border(FILE *out, const size_t *widths, size_t ncols) {
    fputc('+', out);
    for (size_t c = 0; c < ncols; c++) {
        for (size_t w = 0; w < widths[c] + 2; w++) fputc('-', out);
        fputc('+', out);
    }
    fputc('\n', out);
}

static void print_row_cells(FILE *out, char **cells, const size_t *widths,
                            const bool *right_align, size_t ncols) {
    fputc('|', out);
    for (size_t c = 0; c < ncols; c++) {
        const char *txt = cells[c] ? cells[c] : "";
        if (right_align && right_align[c]) {
            fprintf(out, " %*s |", (int)widths[c], txt);
        } else {
            fprintf(out, " %-*s |", (int)widths[c], txt);
        }
    }
    fputc('\n', out);
}

static void print_grid(FILE *out, char **headers, char ***rows, size_t nrows,
                       size_t ncols, const bool *right_align) {
    if (!out || ncols == 0) return;

    size_t *widths = (size_t *)calloc(ncols, sizeof(size_t));
    if (!widths) return;

    for (size_t c = 0; c < ncols; c++) {
        widths[c] = strlen(headers[c]);
    }
    for (size_t r = 0; r < nrows; r++) {
        for (size_t c = 0; c < ncols; c++) {
            size_t len = rows[r][c] ? strlen(rows[r][c]) : 0;
            if (len > widths[c]) widths[c] = len;
        }
    }

    print_border(out, widths, ncols);
    print_row_cells(out, headers, widths, NULL, ncols);
    print_border(out, widths, ncols);
    for (size_t r = 0; r < nrows; r++) {
        print_row_cells(out, rows[r], widths, right_align, ncols);
    }
    print_border(out, widths, ncols);
    free(widths);
}

/* Statement executors */

static ExecResult exec_create_table(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    char err[256] = {0};
    if (db_create_table(db, stmt->data.create_table.table_name,
                        stmt->data.create_table.cols,
                        stmt->data.create_table.num_cols,
                        err, sizeof(err)) != 0) {
        snprintf(res.message, sizeof(res.message), "Error: %s", err);
        return res;
    }
    res.ok = true;
    snprintf(res.message, sizeof(res.message), "Table '%s' created.",
             stmt->data.create_table.table_name);
    if (out) fprintf(out, "%s\n", res.message);
    return res;
}

static ExecResult exec_drop_table(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    char err[256] = {0};
    if (db_drop_table(db, stmt->data.drop_table.table_name, err, sizeof(err)) != 0) {
        snprintf(res.message, sizeof(res.message), "Error: %s", err);
        return res;
    }
    res.ok = true;
    snprintf(res.message, sizeof(res.message), "Table '%s' dropped.",
             stmt->data.drop_table.table_name);
    if (out) fprintf(out, "%s\n", res.message);
    return res;
}

static ExecResult exec_insert(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    Table *t = db_find_table(db, stmt->data.insert.table_name);
    if (!t) {
        snprintf(res.message, sizeof(res.message), "Error: Table '%s' does not exist.",
                 stmt->data.insert.table_name);
        return res;
    }

    char err[256] = {0};
    if (table_insert_row(t, stmt->data.insert.values, stmt->data.insert.num_values,
                         NULL, err, sizeof(err)) != 0) {
        snprintf(res.message, sizeof(res.message), "Error: %s", err);
        return res;
    }

    db->dirty = true;
    res.ok = true;
    res.rows_affected = 1;
    snprintf(res.message, sizeof(res.message), "Inserted 1 row into '%s'.", t->name);
    if (out) fprintf(out, "%s\n", res.message);
    return res;
}

static void print_explain(const Table *t, const ScanPlan *plan, FILE *out) {
    if (!out) return;
    IndexStats st = index_get_stats(t->id_index);
    fprintf(out, "Query Plan for table '%s' (%zu active rows):\n",
            t->name, t->active_rows);
    if (plan->type == SCAN_INDEX_EQ) {
        fprintf(out, "  -> B+Tree Index Point Lookup on 'id' (key = %" PRId64 ")\n",
                plan->eq_key);
        fprintf(out, "     Index: height=%zu, entries=%zu, leaves=%zu\n",
                st.height, st.num_entries, st.num_leaves);
    } else if (plan->type == SCAN_INDEX_RANGE) {
        fprintf(out, "  -> B+Tree Index Range Scan on 'id'\n");
        fprintf(out, "     Index: height=%zu, entries=%zu, leaves=%zu\n",
                st.height, st.num_entries, st.num_leaves);
    } else {
        fprintf(out, "  -> Full Table Scan\n");
    }
}

static ExecResult exec_select(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    const char *tname = stmt->data.select.table_name;
    Table *t = db_find_table(db, tname);
    if (!t) {
        snprintf(res.message, sizeof(res.message), "Error: Table '%s' does not exist.", tname);
        return res;
    }

    int where_cols[MINIDB_MAX_CONDS];
    char err[256] = {0};
    if (!validate_where(t, &stmt->data.select.where, where_cols, err, sizeof(err))) {
        snprintf(res.message, sizeof(res.message), "Error: %s", err);
        return res;
    }

    bool is_agg = !stmt->data.select.select_all &&
                  stmt->data.select.num_items > 0 &&
                  stmt->data.select.items[0].agg != AGG_NONE;

    size_t out_ncols = 0;
    int proj_cols[MINIDB_MAX_SELECT];
    char agg_headers[MINIDB_MAX_SELECT][96];

    if (stmt->data.select.select_all) {
        out_ncols = t->num_cols;
        for (size_t c = 0; c < t->num_cols; c++) proj_cols[c] = (int)c;
    } else if (is_agg) {
        out_ncols = stmt->data.select.num_items;
        for (size_t i = 0; i < out_ncols; i++) {
            const SelectItem *it = &stmt->data.select.items[i];
            if (it->agg == AGG_COUNT && it->is_star) {
                proj_cols[i] = -1;
                snprintf(agg_headers[i], sizeof(agg_headers[i]), "COUNT(*)");
            } else {
                int cidx = table_find_column(t, it->col_name);
                if (cidx < 0) {
                    snprintf(res.message, sizeof(res.message),
                             "Error: Unknown column '%s' in SELECT list.", it->col_name);
                    return res;
                }
                if ((it->agg == AGG_SUM || it->agg == AGG_AVG) &&
                    t->columns[cidx].type != COL_INT) {
                    snprintf(res.message, sizeof(res.message),
                             "Error: %s() requires an INT column, got TEXT ('%s').",
                             it->agg == AGG_SUM ? "SUM" : "AVG", t->columns[cidx].name);
                    return res;
                }
                proj_cols[i] = cidx;
                const char *fn = it->agg == AGG_COUNT ? "COUNT" :
                                 (it->agg == AGG_SUM ? "SUM" : "AVG");
                snprintf(agg_headers[i], sizeof(agg_headers[i]), "%s(%s)",
                         fn, t->columns[cidx].name);
            }
        }
    } else {
        out_ncols = stmt->data.select.num_items;
        for (size_t i = 0; i < out_ncols; i++) {
            int cidx = table_find_column(t, stmt->data.select.items[i].col_name);
            if (cidx < 0) {
                snprintf(res.message, sizeof(res.message),
                         "Error: Unknown column '%s' in SELECT list.",
                         stmt->data.select.items[i].col_name);
                return res;
            }
            proj_cols[i] = cidx;
        }
    }

    int order_col_idx = -1;
    if (stmt->data.select.has_order_by) {
        order_col_idx = table_find_column(t, stmt->data.select.order_col);
        if (order_col_idx < 0) {
            snprintf(res.message, sizeof(res.message),
                     "Error: Unknown column '%s' in ORDER BY.",
                     stmt->data.select.order_col);
            return res;
        }
    }

    ScanPlan plan = build_scan_plan(t, &stmt->data.select.where, where_cols);
    if (stmt->explain) {
        print_explain(t, &plan, out);
        res.ok = true;
        res.used_index = (plan.type != SCAN_FULL);
        snprintf(res.message, sizeof(res.message), "EXPLAIN complete.");
        return res;
    }

    RowIdList matches;
    rowid_list_init(&matches);
    bool used_idx = false;
    res.rows_scanned = gather_matching_rows(t, &stmt->data.select.where,
                                            where_cols, &plan, &matches, &used_idx);
    res.used_index = used_idx;

    if (is_agg) {
        char *headers[MINIDB_MAX_SELECT];
        bool right_align[MINIDB_MAX_SELECT];
        char val_bufs[MINIDB_MAX_SELECT][64];
        char *row_ptrs[MINIDB_MAX_SELECT];

        for (size_t i = 0; i < out_ncols; i++) {
            headers[i] = agg_headers[i];
            right_align[i] = true;
            const SelectItem *it = &stmt->data.select.items[i];

            if (it->agg == AGG_COUNT) {
                snprintf(val_bufs[i], sizeof(val_bufs[i]), "%zu", matches.count);
            } else if (matches.count == 0) {
                snprintf(val_bufs[i], sizeof(val_bufs[i]), "NULL");
            } else {
                int cidx = proj_cols[i];
                double sum_d = 0.0;
                int64_t sum_i = 0;
                for (size_t m = 0; m < matches.count; m++) {
                    int64_t v = t->rows[matches.items[m]].values[cidx].int_val;
                    sum_i += v;
                    sum_d += (double)v;
                }
                if (it->agg == AGG_SUM) {
                    snprintf(val_bufs[i], sizeof(val_bufs[i]), "%" PRId64, sum_i);
                } else {
                    snprintf(val_bufs[i], sizeof(val_bufs[i]), "%.2f",
                             sum_d / (double)matches.count);
                }
            }
            row_ptrs[i] = val_bufs[i];
        }

        char **grid_rows[1] = {row_ptrs};
        if (out) {
            print_grid(out, headers, grid_rows, 1, out_ncols, right_align);
            fprintf(out, "(1 row)\n");
        }
        res.rows_returned = 1;
        res.ok = true;
        snprintf(res.message, sizeof(res.message), "Returned 1 aggregate row.");
        rowid_list_free(&matches);
        return res;
    }

    if (stmt->data.select.has_order_by && order_col_idx >= 0) {
        sort_row_ids(t, &matches, order_col_idx, stmt->data.select.order_desc);
    }

    size_t display_count = matches.count;
    if (stmt->data.select.has_limit && stmt->data.select.limit < display_count) {
        display_count = stmt->data.select.limit;
    }

    if (out) {
        char *headers[MINIDB_MAX_SELECT];
        bool right_align[MINIDB_MAX_SELECT];
        for (size_t c = 0; c < out_ncols; c++) {
            int cidx = proj_cols[c];
            headers[c] = t->columns[cidx].name;
            right_align[c] = (t->columns[cidx].type == COL_INT);
        }

        char ***grid_rows = NULL;
        if (display_count > 0) {
            grid_rows = (char ***)calloc(display_count, sizeof(char **));
            for (size_t r = 0; r < display_count; r++) {
                grid_rows[r] = (char **)calloc(out_ncols, sizeof(char *));
                const Row *row = &t->rows[matches.items[r]];
                for (size_t c = 0; c < out_ncols; c++) {
                    const Value *v = &row->values[proj_cols[c]];
                    if (v->type == COL_INT) {
                        char buf[32];
                        snprintf(buf, sizeof(buf), "%" PRId64, v->int_val);
                        grid_rows[r][c] = minidb_strdup(buf);
                    } else {
                        grid_rows[r][c] = minidb_strdup(v->text_val ? v->text_val : "");
                    }
                }
            }
        }

        print_grid(out, headers, grid_rows, display_count, out_ncols, right_align);
        fprintf(out, "(%zu %s)\n", display_count, display_count == 1 ? "row" : "rows");

        if (grid_rows) {
            for (size_t r = 0; r < display_count; r++) {
                for (size_t c = 0; c < out_ncols; c++) free(grid_rows[r][c]);
                free(grid_rows[r]);
            }
            free(grid_rows);
        }
    }

    res.rows_returned = display_count;
    res.ok = true;
    snprintf(res.message, sizeof(res.message), "Returned %zu row(s).", display_count);
    rowid_list_free(&matches);
    return res;
}

static ExecResult exec_update(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    Table *t = db_find_table(db, stmt->data.update.table_name);
    if (!t) {
        snprintf(res.message, sizeof(res.message), "Error: Table '%s' does not exist.",
                 stmt->data.update.table_name);
        return res;
    }

    int assign_cols[MINIDB_MAX_UPDATES];
    for (size_t i = 0; i < stmt->data.update.num_assigns; i++) {
        const Assignment *a = &stmt->data.update.assigns[i];
        int cidx = table_find_column(t, a->col_name);
        if (cidx < 0) {
            snprintf(res.message, sizeof(res.message),
                     "Error: Unknown column '%s' in SET.", a->col_name);
            return res;
        }
        if (a->literal.type != t->columns[cidx].type) {
            snprintf(res.message, sizeof(res.message),
                     "Error: Type mismatch updating column '%s'.", t->columns[cidx].name);
            return res;
        }
        if (a->literal.type == COL_TEXT && a->literal.text_val &&
            strlen(a->literal.text_val) > MINIDB_MAX_TEXT) {
            snprintf(res.message, sizeof(res.message),
                     "Error: Text value for '%s' exceeds maximum length (%d).",
                     t->columns[cidx].name, MINIDB_MAX_TEXT);
            return res;
        }
        assign_cols[i] = cidx;
    }

    int where_cols[MINIDB_MAX_CONDS];
    char err[256] = {0};
    if (!validate_where(t, &stmt->data.update.where, where_cols, err, sizeof(err))) {
        snprintf(res.message, sizeof(res.message), "Error: %s", err);
        return res;
    }

    ScanPlan plan = build_scan_plan(t, &stmt->data.update.where, where_cols);
    RowIdList matches;
    rowid_list_init(&matches);
    bool used_idx = false;
    res.rows_scanned = gather_matching_rows(t, &stmt->data.update.where,
                                            where_cols, &plan, &matches, &used_idx);
    res.used_index = used_idx;

    for (size_t m = 0; m < matches.count; m++) {
        size_t ridx = matches.items[m];
        Row *row = &t->rows[ridx];
        int64_t old_id = (t->id_col_idx >= 0) ? row->values[t->id_col_idx].int_val : 0;
        bool id_changed = false;

        for (size_t a = 0; a < stmt->data.update.num_assigns; a++) {
            int cidx = assign_cols[a];
            if (cidx == t->id_col_idx &&
                row->values[cidx].int_val != stmt->data.update.assigns[a].literal.int_val) {
                id_changed = true;
            }
            value_free(&row->values[cidx]);
            row->values[cidx] = value_copy(&stmt->data.update.assigns[a].literal);
        }

        if (id_changed && t->id_index) {
            index_delete(t->id_index, old_id, ridx);
            index_insert(t->id_index, row->values[t->id_col_idx].int_val, ridx);
        }
    }

    if (matches.count > 0) db->dirty = true;
    res.rows_affected = matches.count;
    res.ok = true;
    snprintf(res.message, sizeof(res.message), "Updated %zu row(s).", matches.count);
    if (out) fprintf(out, "%s\n", res.message);
    rowid_list_free(&matches);
    return res;
}

static ExecResult exec_delete(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    Table *t = db_find_table(db, stmt->data.del.table_name);
    if (!t) {
        snprintf(res.message, sizeof(res.message), "Error: Table '%s' does not exist.",
                 stmt->data.del.table_name);
        return res;
    }

    int where_cols[MINIDB_MAX_CONDS];
    char err[256] = {0};
    if (!validate_where(t, &stmt->data.del.where, where_cols, err, sizeof(err))) {
        snprintf(res.message, sizeof(res.message), "Error: %s", err);
        return res;
    }

    ScanPlan plan = build_scan_plan(t, &stmt->data.del.where, where_cols);
    RowIdList matches;
    rowid_list_init(&matches);
    bool used_idx = false;
    res.rows_scanned = gather_matching_rows(t, &stmt->data.del.where,
                                            where_cols, &plan, &matches, &used_idx);
    res.used_index = used_idx;

    for (size_t m = 0; m < matches.count; m++) {
        size_t ridx = matches.items[m];
        Row *row = &t->rows[ridx];
        if (!row->active) continue;
        if (t->id_col_idx >= 0 && t->id_index) {
            index_delete(t->id_index, row->values[t->id_col_idx].int_val, ridx);
        }
        if (row->values) {
            for (size_t c = 0; c < t->num_cols; c++) {
                value_free(&row->values[c]);
            }
            free(row->values);
            row->values = NULL;
        }
        row->active = false;
        t->active_rows--;
    }

    if (t->num_rows > 64 && t->active_rows * 2 < t->num_rows) {
        table_compact(t);
    }

    if (matches.count > 0) db->dirty = true;
    res.rows_affected = matches.count;
    res.ok = true;
    snprintf(res.message, sizeof(res.message), "Deleted %zu row(s).", matches.count);
    if (out) fprintf(out, "%s\n", res.message);
    rowid_list_free(&matches);
    return res;
}

static ExecResult exec_show_tables(Database *db, FILE *out) {
    ExecResult res = {0};
    res.ok = true;
    res.rows_returned = db->num_tables;

    if (out) {
        if (db->num_tables == 0) {
            fprintf(out, "(no tables)\n");
        } else {
            char *headers[3] = {"table", "rows", "index"};
            bool right_align[3] = {false, true, false};
            char ***rows = (char ***)calloc(db->num_tables, sizeof(char **));
            for (size_t i = 0; i < db->num_tables; i++) {
                rows[i] = (char **)calloc(3, sizeof(char *));
                char rbuf[32];
                snprintf(rbuf, sizeof(rbuf), "%zu", db->tables[i].active_rows);
                rows[i][0] = minidb_strdup(db->tables[i].name);
                rows[i][1] = minidb_strdup(rbuf);
                rows[i][2] = minidb_strdup(db->tables[i].id_index ? "B+Tree(id)" : "none");
            }
            print_grid(out, headers, rows, db->num_tables, 3, right_align);
            for (size_t i = 0; i < db->num_tables; i++) {
                for (size_t c = 0; c < 3; c++) free(rows[i][c]);
                free(rows[i]);
            }
            free(rows);
        }
    }
    snprintf(res.message, sizeof(res.message), "%zu table(s).", db->num_tables);
    return res;
}

static ExecResult exec_describe(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    Table *t = db_find_table(db, stmt->data.describe.table_name);
    if (!t) {
        snprintf(res.message, sizeof(res.message), "Error: Table '%s' does not exist.",
                 stmt->data.describe.table_name);
        return res;
    }

    if (out) {
        char *headers[3] = {"column", "type", "index"};
        bool right_align[3] = {false, false, false};
        char ***rows = (char ***)calloc(t->num_cols, sizeof(char **));
        for (size_t c = 0; c < t->num_cols; c++) {
            rows[c] = (char **)calloc(3, sizeof(char *));
            rows[c][0] = minidb_strdup(t->columns[c].name);
            rows[c][1] = minidb_strdup(t->columns[c].type == COL_INT ? "INT" : "TEXT");
            rows[c][2] = minidb_strdup(((int)c == t->id_col_idx) ? "B+Tree" : "");
        }
        print_grid(out, headers, rows, t->num_cols, 3, right_align);
        for (size_t c = 0; c < t->num_cols; c++) {
            for (size_t k = 0; k < 3; k++) free(rows[c][k]);
            free(rows[c]);
        }
        free(rows);
    }

    res.ok = true;
    res.rows_returned = t->num_cols;
    snprintf(res.message, sizeof(res.message), "Described '%s'.", t->name);
    return res;
}

ExecResult execute_statement(Database *db, const Statement *stmt, FILE *out) {
    ExecResult res = {0};
    if (!db || !stmt) {
        snprintf(res.message, sizeof(res.message), "Error: NULL database or statement.");
        return res;
    }

    switch (stmt->type) {
        case STMT_CREATE_TABLE: return exec_create_table(db, stmt, out);
        case STMT_DROP_TABLE:   return exec_drop_table(db, stmt, out);
        case STMT_INSERT:       return exec_insert(db, stmt, out);
        case STMT_SELECT:       return exec_select(db, stmt, out);
        case STMT_UPDATE:       return exec_update(db, stmt, out);
        case STMT_DELETE:       return exec_delete(db, stmt, out);
        case STMT_SHOW_TABLES:  return exec_show_tables(db, out);
        case STMT_DESCRIBE:     return exec_describe(db, stmt, out);
        default:
            snprintf(res.message, sizeof(res.message), "Error: Unknown statement type.");
            return res;
    }
}

ExecResult execute_sql(Database *db, const char *sql, FILE *out) {
    ExecResult res = {0};
    StatementList list;
    if (!parse_sql(sql, &list)) {
        snprintf(res.message, sizeof(res.message), "%s", list.error);
        if (out) fprintf(out, "%s\n", res.message);
        return res;
    }

    res.ok = true;
    for (size_t i = 0; i < list.count; i++) {
        res = execute_statement(db, &list.stmts[i], out);
        if (!res.ok) {
            if (out) fprintf(out, "%s\n", res.message);
            break;
        }
    }

    if (res.ok && db->auto_save && db->dirty && db->db_path) {
        char err[256] = {0};
        if (db_save(db, err, sizeof(err)) != 0) {
            res.ok = false;
            snprintf(res.message, sizeof(res.message), "Save error: %s", err);
            if (out) fprintf(out, "%s\n", res.message);
        }
    }

    statement_list_free(&list);
    return res;
}
