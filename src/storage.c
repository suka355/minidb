#include "minidb.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_TYPE_HEADER  0
#define PAGE_TYPE_CATALOG 1
#define PAGE_TYPE_DATA    2

typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t page_size;
    uint32_t num_pages;
    uint32_t num_tables;
    uint32_t catalog_start_page;
    uint32_t catalog_page_count;
} DbHeaderPage;

typedef struct {
    uint32_t page_type;
    uint32_t table_idx;
    uint32_t item_count; /* bytes_used for catalog, row_count for data */
    uint32_t next_page;
} PageHeader;

#define PAGE_HEADER_BYTES 16U
#define PAGE_PAYLOAD_MAX  (MINIDB_PAGE_SIZE - PAGE_HEADER_BYTES)

char *minidb_strdup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s);
    char *copy = (char *)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, s, len + 1);
    return copy;
}

int minidb_strcasecmp(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

void value_free(Value *v) {
    if (!v) return;
    if (v->type == COL_TEXT && v->text_val) {
        free(v->text_val);
        v->text_val = NULL;
    }
}

Value value_copy(const Value *src) {
    Value dst;
    dst.type = src->type;
    dst.int_val = src->int_val;
    dst.text_val = NULL;
    if (src->type == COL_TEXT) {
        dst.text_val = minidb_strdup(src->text_val ? src->text_val : "");
    }
    return dst;
}

static void table_free_contents(Table *t) {
    if (!t) return;
    if (t->rows) {
        for (size_t i = 0; i < t->num_rows; i++) {
            if (t->rows[i].values) {
                for (size_t c = 0; c < t->num_cols; c++) {
                    value_free(&t->rows[i].values[c]);
                }
                free(t->rows[i].values);
            }
        }
        free(t->rows);
        t->rows = NULL;
    }
    if (t->columns) {
        free(t->columns);
        t->columns = NULL;
    }
    if (t->id_index) {
        index_destroy(t->id_index);
        t->id_index = NULL;
    }
    t->num_cols = 0;
    t->num_rows = 0;
    t->capacity = 0;
    t->active_rows = 0;
    t->id_col_idx = -1;
}

Database *db_create(const char *db_path) {
    Database *db = (Database *)calloc(1, sizeof(Database));
    if (!db) return NULL;
    db->db_path = db_path ? minidb_strdup(db_path) : NULL;
    db->auto_save = true;
    db->last_page_count = 1;
    return db;
}

void db_destroy(Database *db) {
    if (!db) return;
    for (size_t i = 0; i < db->num_tables; i++) {
        table_free_contents(&db->tables[i]);
    }
    free(db->tables);
    free(db->db_path);
    free(db);
}

Table *db_find_table(Database *db, const char *name) {
    if (!db || !name) return NULL;
    for (size_t i = 0; i < db->num_tables; i++) {
        if (minidb_strcasecmp(db->tables[i].name, name) == 0) {
            return &db->tables[i];
        }
    }
    return NULL;
}

int table_find_column(const Table *t, const char *col_name) {
    if (!t || !col_name) return -1;
    for (size_t i = 0; i < t->num_cols; i++) {
        if (minidb_strcasecmp(t->columns[i].name, col_name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

int db_create_table(Database *db, const char *name, const Column *cols,
                    size_t num_cols, char *err, size_t err_sz) {
    if (!db || !name || !cols || num_cols == 0 || num_cols > MINIDB_MAX_COLS) {
        snprintf(err, err_sz, "Invalid table definition.");
        return -1;
    }
    if (strlen(name) == 0 || strlen(name) >= MINIDB_MAX_NAME) {
        snprintf(err, err_sz, "Table name length must be between 1 and %d.",
                 MINIDB_MAX_NAME - 1);
        return -1;
    }
    if (db_find_table(db, name) != NULL) {
        snprintf(err, err_sz, "Table '%s' already exists.", name);
        return -1;
    }

    for (size_t i = 0; i < num_cols; i++) {
        if (strlen(cols[i].name) == 0 || strlen(cols[i].name) >= MINIDB_MAX_NAME) {
            snprintf(err, err_sz, "Invalid column name length.");
            return -1;
        }
        for (size_t j = i + 1; j < num_cols; j++) {
            if (minidb_strcasecmp(cols[i].name, cols[j].name) == 0) {
                snprintf(err, err_sz, "Duplicate column name '%s'.", cols[i].name);
                return -1;
            }
        }
    }

    if (db->num_tables == db->capacity) {
        size_t new_cap = db->capacity == 0 ? 4 : db->capacity * 2;
        Table *new_arr = (Table *)realloc(db->tables, new_cap * sizeof(Table));
        if (!new_arr) {
            snprintf(err, err_sz, "Out of memory allocating table array.");
            return -1;
        }
        db->tables = new_arr;
        db->capacity = new_cap;
    }

    Table *t = &db->tables[db->num_tables];
    memset(t, 0, sizeof(Table));
    snprintf(t->name, sizeof(t->name), "%s", name);
    t->columns = (Column *)malloc(num_cols * sizeof(Column));
    if (!t->columns) {
        snprintf(err, err_sz, "Out of memory allocating columns.");
        return -1;
    }
    memcpy(t->columns, cols, num_cols * sizeof(Column));
    t->num_cols = num_cols;
    t->id_col_idx = -1;

    for (size_t i = 0; i < num_cols; i++) {
        if (minidb_strcasecmp(t->columns[i].name, "id") == 0 &&
            t->columns[i].type == COL_INT) {
            t->id_col_idx = (int)i;
            t->id_index = index_create();
            if (!t->id_index) {
                table_free_contents(t);
                snprintf(err, err_sz, "Out of memory creating id index.");
                return -1;
            }
            break;
        }
    }

    db->num_tables++;
    db->dirty = true;
    return 0;
}

int db_drop_table(Database *db, const char *name, char *err, size_t err_sz) {
    if (!db || !name) {
        snprintf(err, err_sz, "Invalid arguments.");
        return -1;
    }
    for (size_t i = 0; i < db->num_tables; i++) {
        if (minidb_strcasecmp(db->tables[i].name, name) == 0) {
            table_free_contents(&db->tables[i]);
            if (i + 1 < db->num_tables) {
                memmove(&db->tables[i], &db->tables[i + 1],
                        (db->num_tables - i - 1) * sizeof(Table));
            }
            db->num_tables--;
            db->dirty = true;
            return 0;
        }
    }
    snprintf(err, err_sz, "Table '%s' does not exist.", name);
    return -1;
}

static size_t serialized_row_size(const Table *t, const Value *values) {
    size_t sz = 0;
    for (size_t c = 0; c < t->num_cols; c++) {
        if (t->columns[c].type == COL_INT) {
            sz += 8;
        } else {
            const char *s = values[c].text_val ? values[c].text_val : "";
            sz += 2 + strlen(s);
        }
    }
    return sz;
}

int table_insert_row(Table *t, const Value *values, size_t num_values,
                     size_t *out_row_idx, char *err, size_t err_sz) {
    if (!t || !values) {
        snprintf(err, err_sz, "Invalid insert arguments.");
        return -1;
    }
    if (num_values != t->num_cols) {
        snprintf(err, err_sz,
                 "Column count mismatch: table '%s' expects %zu value(s), got %zu.",
                 t->name, t->num_cols, num_values);
        return -1;
    }

    for (size_t c = 0; c < t->num_cols; c++) {
        if (values[c].type != t->columns[c].type) {
            snprintf(err, err_sz,
                     "Type mismatch for column '%s': expected %s, got %s.",
                     t->columns[c].name,
                     t->columns[c].type == COL_INT ? "INT" : "TEXT",
                     values[c].type == COL_INT ? "INT" : "TEXT");
            return -1;
        }
        if (values[c].type == COL_TEXT && values[c].text_val &&
            strlen(values[c].text_val) > MINIDB_MAX_TEXT) {
            snprintf(err, err_sz,
                     "Text value for column '%s' exceeds maximum length (%d).",
                     t->columns[c].name, MINIDB_MAX_TEXT);
            return -1;
        }
    }

    if (serialized_row_size(t, values) > PAGE_PAYLOAD_MAX) {
        snprintf(err, err_sz,
                 "Row exceeds maximum page payload size (%u bytes).",
                 PAGE_PAYLOAD_MAX);
        return -1;
    }

    if (t->num_rows == t->capacity) {
        size_t new_cap = t->capacity == 0 ? 16 : t->capacity * 2;
        Row *new_rows = (Row *)realloc(t->rows, new_cap * sizeof(Row));
        if (!new_rows) {
            snprintf(err, err_sz, "Out of memory growing table '%s'.", t->name);
            return -1;
        }
        t->rows = new_rows;
        t->capacity = new_cap;
    }

    Value *row_vals = (Value *)calloc(t->num_cols, sizeof(Value));
    if (!row_vals) {
        snprintf(err, err_sz, "Out of memory allocating row.");
        return -1;
    }
    for (size_t c = 0; c < t->num_cols; c++) {
        row_vals[c] = value_copy(&values[c]);
        if (values[c].type == COL_TEXT && !row_vals[c].text_val) {
            for (size_t k = 0; k < c; k++) value_free(&row_vals[k]);
            free(row_vals);
            snprintf(err, err_sz, "Out of memory copying text value.");
            return -1;
        }
    }

    size_t row_idx = t->num_rows;
    t->rows[row_idx].values = row_vals;
    t->rows[row_idx].active = true;
    t->num_rows++;
    t->active_rows++;

    if (t->id_col_idx >= 0 && t->id_index) {
        index_insert(t->id_index, row_vals[t->id_col_idx].int_val, row_idx);
    }

    if (out_row_idx) *out_row_idx = row_idx;
    return 0;
}

int table_rebuild_index(Table *t) {
    if (!t || t->id_col_idx < 0) return 0;
    if (t->id_index) {
        index_destroy(t->id_index);
    }
    t->id_index = index_create();
    if (!t->id_index) return -1;
    for (size_t i = 0; i < t->num_rows; i++) {
        if (t->rows[i].active) {
            index_insert(t->id_index, t->rows[i].values[t->id_col_idx].int_val, i);
        }
    }
    return 0;
}

void table_compact(Table *t) {
    if (!t || t->active_rows == t->num_rows) return;
    size_t write_idx = 0;
    for (size_t i = 0; i < t->num_rows; i++) {
        if (t->rows[i].active) {
            if (write_idx != i) {
                t->rows[write_idx] = t->rows[i];
            }
            write_idx++;
        } else if (t->rows[i].values) {
            for (size_t c = 0; c < t->num_cols; c++) {
                value_free(&t->rows[i].values[c]);
            }
            free(t->rows[i].values);
            t->rows[i].values = NULL;
        }
    }
    t->num_rows = write_idx;
    t->active_rows = write_idx;
    table_rebuild_index(t);
}

/* 4KB page binary persistence */

static void write_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void write_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void write_i64(uint8_t *p, int64_t v) {
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((u >> (8 * i)) & 0xFF);
    }
}

static uint16_t read_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int64_t read_i64(const uint8_t *p) {
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) {
        u |= ((uint64_t)p[i]) << (8 * i);
    }
    return (int64_t)u;
}

static void write_page_header(uint8_t *page, uint32_t type, uint32_t table_idx,
                              uint32_t item_count, uint32_t next_page) {
    write_u32(page + 0, type);
    write_u32(page + 4, table_idx);
    write_u32(page + 8, item_count);
    write_u32(page + 12, next_page);
}

static void read_page_header(const uint8_t *page, PageHeader *hdr) {
    hdr->page_type = read_u32(page + 0);
    hdr->table_idx = read_u32(page + 4);
    hdr->item_count = read_u32(page + 8);
    hdr->next_page = read_u32(page + 12);
}

static size_t catalog_entry_size(const Table *t) {
    /* name(64) + num_cols(4) + active_rows(4) + first_page(4) + num_pages(4) + cols*(64+1) */
    return MINIDB_MAX_NAME + 16 + t->num_cols * (MINIDB_MAX_NAME + 1);
}

static uint32_t count_catalog_pages(const Database *db) {
    if (db->num_tables == 0) return 0;
    uint32_t pages = 1;
    size_t used = 0;
    for (size_t i = 0; i < db->num_tables; i++) {
        size_t esz = catalog_entry_size(&db->tables[i]);
        if (used + esz > PAGE_PAYLOAD_MAX) {
            pages++;
            used = 0;
        }
        used += esz;
    }
    return pages;
}

int db_save(Database *db, char *err, size_t err_sz) {
    if (!db || !db->db_path) {
        snprintf(err, err_sz, "No database file path configured.");
        return -1;
    }

    size_t path_len = strlen(db->db_path);
    char *tmp_path = (char *)malloc(path_len + 5);
    if (!tmp_path) {
        snprintf(err, err_sz, "Out of memory.");
        return -1;
    }
    snprintf(tmp_path, path_len + 5, "%s.tmp", db->db_path);

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        snprintf(err, err_sz, "Cannot open '%s' for writing: %s",
                 tmp_path, strerror(errno));
        free(tmp_path);
        return -1;
    }

    uint32_t catalog_pages = count_catalog_pages(db);
    uint32_t data_start_page = 1 + catalog_pages;

    uint32_t *first_pages = NULL;
    uint32_t *page_counts = NULL;
    if (db->num_tables > 0) {
        first_pages = (uint32_t *)calloc(db->num_tables, sizeof(uint32_t));
        page_counts = (uint32_t *)calloc(db->num_tables, sizeof(uint32_t));
        if (!first_pages || !page_counts) {
            free(first_pages);
            free(page_counts);
            fclose(fp);
            remove(tmp_path);
            free(tmp_path);
            snprintf(err, err_sz, "Out of memory.");
            return -1;
        }
    }

    /* Write placeholder pages 0 .. data_start_page - 1 */
    uint8_t page[MINIDB_PAGE_SIZE];
    memset(page, 0, sizeof(page));
    for (uint32_t p = 0; p < data_start_page; p++) {
        if (fwrite(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
            free(first_pages);
            free(page_counts);
            fclose(fp);
            remove(tmp_path);
            free(tmp_path);
            snprintf(err, err_sz, "Failed writing header placeholder pages.");
            return -1;
        }
    }

    uint32_t current_page = data_start_page;

    /* Write data pages table by table */
    for (size_t t_idx = 0; t_idx < db->num_tables; t_idx++) {
        const Table *t = &db->tables[t_idx];
        if (t->active_rows == 0) {
            first_pages[t_idx] = 0;
            page_counts[t_idx] = 0;
            continue;
        }

        first_pages[t_idx] = current_page;
        uint32_t tbl_pages = 0;

        memset(page, 0, sizeof(page));
        size_t offset = PAGE_HEADER_BYTES;
        uint32_t page_row_count = 0;

        for (size_t r = 0; r < t->num_rows; r++) {
            if (!t->rows[r].active) continue;
            size_t rsz = serialized_row_size(t, t->rows[r].values);
            if (offset + rsz > MINIDB_PAGE_SIZE) {
                write_page_header(page, PAGE_TYPE_DATA, (uint32_t)t_idx,
                                  page_row_count, current_page + 1);
                if (fwrite(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
                    free(first_pages);
                    free(page_counts);
                    fclose(fp);
                    remove(tmp_path);
                    free(tmp_path);
                    snprintf(err, err_sz, "Failed writing data page.");
                    return -1;
                }
                current_page++;
                tbl_pages++;
                memset(page, 0, sizeof(page));
                offset = PAGE_HEADER_BYTES;
                page_row_count = 0;
            }

            for (size_t c = 0; c < t->num_cols; c++) {
                const Value *v = &t->rows[r].values[c];
                if (v->type == COL_INT) {
                    write_i64(page + offset, v->int_val);
                    offset += 8;
                } else {
                    const char *s = v->text_val ? v->text_val : "";
                    uint16_t slen = (uint16_t)strlen(s);
                    write_u16(page + offset, slen);
                    offset += 2;
                    if (slen > 0) {
                        memcpy(page + offset, s, slen);
                        offset += slen;
                    }
                }
            }
            page_row_count++;
        }

        /* Flush last page for this table */
        write_page_header(page, PAGE_TYPE_DATA, (uint32_t)t_idx,
                          page_row_count, 0);
        if (fwrite(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
            free(first_pages);
            free(page_counts);
            fclose(fp);
            remove(tmp_path);
            free(tmp_path);
            snprintf(err, err_sz, "Failed writing final data page.");
            return -1;
        }
        current_page++;
        tbl_pages++;
        page_counts[t_idx] = tbl_pages;
    }

    /* Seek back and write Page 0 (Database Header) */
    if (fseek(fp, 0, SEEK_SET) != 0) {
        free(first_pages);
        free(page_counts);
        fclose(fp);
        remove(tmp_path);
        free(tmp_path);
        snprintf(err, err_sz, "Failed seeking to header page.");
        return -1;
    }

    memset(page, 0, sizeof(page));
    memcpy(page, MINIDB_MAGIC, 8);
    write_u32(page + 8, MINIDB_FORMAT_VERSION);
    write_u32(page + 12, MINIDB_PAGE_SIZE);
    write_u32(page + 16, current_page);
    write_u32(page + 20, (uint32_t)db->num_tables);
    write_u32(page + 24, catalog_pages > 0 ? 1U : 0U);
    write_u32(page + 28, catalog_pages);

    if (fwrite(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
        free(first_pages);
        free(page_counts);
        fclose(fp);
        remove(tmp_path);
        free(tmp_path);
        snprintf(err, err_sz, "Failed writing header page.");
        return -1;
    }

    /* Write Catalog Pages */
    if (catalog_pages > 0) {
        memset(page, 0, sizeof(page));
        size_t offset = PAGE_HEADER_BYTES;
        uint32_t cat_page_idx = 1;

        for (size_t t_idx = 0; t_idx < db->num_tables; t_idx++) {
            const Table *t = &db->tables[t_idx];
            size_t esz = catalog_entry_size(t);
            if (offset + esz > MINIDB_PAGE_SIZE) {
                write_page_header(page, PAGE_TYPE_CATALOG, 0,
                                  (uint32_t)(offset - PAGE_HEADER_BYTES),
                                  cat_page_idx + 1);
                if (fwrite(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
                    free(first_pages);
                    free(page_counts);
                    fclose(fp);
                    remove(tmp_path);
                    free(tmp_path);
                    snprintf(err, err_sz, "Failed writing catalog page.");
                    return -1;
                }
                cat_page_idx++;
                memset(page, 0, sizeof(page));
                offset = PAGE_HEADER_BYTES;
            }

            memcpy(page + offset, t->name, MINIDB_MAX_NAME);
            offset += MINIDB_MAX_NAME;
            write_u32(page + offset, (uint32_t)t->num_cols);
            offset += 4;
            write_u32(page + offset, (uint32_t)t->active_rows);
            offset += 4;
            write_u32(page + offset, first_pages[t_idx]);
            offset += 4;
            write_u32(page + offset, page_counts[t_idx]);
            offset += 4;

            for (size_t c = 0; c < t->num_cols; c++) {
                memcpy(page + offset, t->columns[c].name, MINIDB_MAX_NAME);
                offset += MINIDB_MAX_NAME;
                page[offset++] = (uint8_t)t->columns[c].type;
            }
        }

        write_page_header(page, PAGE_TYPE_CATALOG, 0,
                          (uint32_t)(offset - PAGE_HEADER_BYTES), 0);
        if (fwrite(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
            free(first_pages);
            free(page_counts);
            fclose(fp);
            remove(tmp_path);
            free(tmp_path);
            snprintf(err, err_sz, "Failed writing final catalog page.");
            return -1;
        }
    }

    free(first_pages);
    free(page_counts);
    fflush(fp);
    if (fclose(fp) != 0) {
        remove(tmp_path);
        free(tmp_path);
        snprintf(err, err_sz, "Failed closing temporary database file.");
        return -1;
    }

    remove(db->db_path);
    if (rename(tmp_path, db->db_path) != 0) {
        snprintf(err, err_sz, "Failed replacing '%s': %s",
                 db->db_path, strerror(errno));
        free(tmp_path);
        return -1;
    }

    free(tmp_path);
    db->dirty = false;
    db->last_page_count = current_page;
    return 0;
}

int db_load(Database *db, char *err, size_t err_sz) {
    if (!db || !db->db_path) {
        snprintf(err, err_sz, "No database file path configured.");
        return -1;
    }

    FILE *fp = fopen(db->db_path, "rb");
    if (!fp) {
        if (errno == ENOENT) {
            db->last_page_count = 1;
            return 0; /* New database file */
        }
        snprintf(err, err_sz, "Cannot open '%s': %s", db->db_path, strerror(errno));
        return -1;
    }

    uint8_t page[MINIDB_PAGE_SIZE];
    if (fread(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
        fclose(fp);
        snprintf(err, err_sz, "Corrupt database header in '%s'.", db->db_path);
        return -1;
    }

    if (memcmp(page, MINIDB_MAGIC, 8) != 0) {
        fclose(fp);
        snprintf(err, err_sz, "Invalid database file magic in '%s'.", db->db_path);
        return -1;
    }

    uint32_t version = read_u32(page + 8);
    uint32_t page_size = read_u32(page + 12);
    uint32_t num_pages = read_u32(page + 16);
    uint32_t num_tables = read_u32(page + 20);
    uint32_t catalog_start = read_u32(page + 24);
    uint32_t catalog_count = read_u32(page + 28);

    if (version != MINIDB_FORMAT_VERSION || page_size != MINIDB_PAGE_SIZE) {
        fclose(fp);
        snprintf(err, err_sz, "Unsupported database format version %u / page size %u.",
                 version, page_size);
        return -1;
    }

    db->last_page_count = num_pages;
    if (num_tables == 0) {
        fclose(fp);
        db->dirty = false;
        return 0;
    }

    typedef struct {
        uint32_t first_page;
        uint32_t page_count;
        uint32_t expected_rows;
    } TableDiskLoc;

    TableDiskLoc *locs = (TableDiskLoc *)calloc(num_tables, sizeof(TableDiskLoc));
    if (!locs) {
        fclose(fp);
        snprintf(err, err_sz, "Out of memory.");
        return -1;
    }

    uint32_t cat_page = catalog_start;
    size_t loaded_tables = 0;

    for (uint32_t cp = 0; cp < catalog_count && loaded_tables < num_tables; cp++) {
        if (fseek(fp, (long)cat_page * MINIDB_PAGE_SIZE, SEEK_SET) != 0 ||
            fread(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
            free(locs);
            fclose(fp);
            snprintf(err, err_sz, "Failed reading catalog page %u.", cat_page);
            return -1;
        }

        PageHeader hdr;
        read_page_header(page, &hdr);
        if (hdr.page_type != PAGE_TYPE_CATALOG || hdr.item_count > PAGE_PAYLOAD_MAX) {
            free(locs);
            fclose(fp);
            snprintf(err, err_sz, "Corrupt catalog page %u.", cat_page);
            return -1;
        }

        size_t offset = PAGE_HEADER_BYTES;
        size_t limit = PAGE_HEADER_BYTES + hdr.item_count;

        while (offset < limit && loaded_tables < num_tables) {
            if (offset + MINIDB_MAX_NAME + 16 > limit) break;
            char tname[MINIDB_MAX_NAME];
            memcpy(tname, page + offset, MINIDB_MAX_NAME);
            tname[MINIDB_MAX_NAME - 1] = '\0';
            offset += MINIDB_MAX_NAME;

            uint32_t num_cols = read_u32(page + offset);
            offset += 4;
            uint32_t expected_rows = read_u32(page + offset);
            offset += 4;
            uint32_t first_page = read_u32(page + offset);
            offset += 4;
            uint32_t page_count = read_u32(page + offset);
            offset += 4;

            if (num_cols == 0 || num_cols > MINIDB_MAX_COLS ||
                offset + num_cols * (MINIDB_MAX_NAME + 1) > limit) {
                free(locs);
                fclose(fp);
                snprintf(err, err_sz, "Corrupt table catalog entry for '%s'.", tname);
                return -1;
            }

            Column cols[MINIDB_MAX_COLS];
            memset(cols, 0, sizeof(cols));
            for (uint32_t c = 0; c < num_cols; c++) {
                memcpy(cols[c].name, page + offset, MINIDB_MAX_NAME);
                cols[c].name[MINIDB_MAX_NAME - 1] = '\0';
                offset += MINIDB_MAX_NAME;
                cols[c].type = (ColumnType)page[offset++];
            }

            if (db_create_table(db, tname, cols, num_cols, err, err_sz) != 0) {
                free(locs);
                fclose(fp);
                return -1;
            }

            locs[loaded_tables].first_page = first_page;
            locs[loaded_tables].page_count = page_count;
            locs[loaded_tables].expected_rows = expected_rows;
            loaded_tables++;
        }
        cat_page = hdr.next_page;
    }

    /* Load data pages for each table */
    for (size_t t_idx = 0; t_idx < loaded_tables; t_idx++) {
        Table *t = &db->tables[t_idx];
        uint32_t cur_page = locs[t_idx].first_page;
        uint32_t pcount = locs[t_idx].page_count;

        for (uint32_t p = 0; p < pcount && cur_page != 0; p++) {
            if (fseek(fp, (long)cur_page * MINIDB_PAGE_SIZE, SEEK_SET) != 0 ||
                fread(page, MINIDB_PAGE_SIZE, 1, fp) != 1) {
                free(locs);
                fclose(fp);
                snprintf(err, err_sz, "Failed reading data page %u.", cur_page);
                return -1;
            }

            PageHeader hdr;
            read_page_header(page, &hdr);
            if (hdr.page_type != PAGE_TYPE_DATA) {
                free(locs);
                fclose(fp);
                snprintf(err, err_sz, "Corrupt data page %u.", cur_page);
                return -1;
            }

            size_t offset = PAGE_HEADER_BYTES;
            for (uint32_t r = 0; r < hdr.item_count; r++) {
                Value row_vals[MINIDB_MAX_COLS];
                memset(row_vals, 0, sizeof(row_vals));

                for (size_t c = 0; c < t->num_cols; c++) {
                    row_vals[c].type = t->columns[c].type;
                    if (t->columns[c].type == COL_INT) {
                        if (offset + 8 > MINIDB_PAGE_SIZE) {
                            for (size_t k = 0; k < c; k++) value_free(&row_vals[k]);
                            free(locs);
                            fclose(fp);
                            snprintf(err, err_sz, "Truncated INT in page %u.", cur_page);
                            return -1;
                        }
                        row_vals[c].int_val = read_i64(page + offset);
                        offset += 8;
                    } else {
                        if (offset + 2 > MINIDB_PAGE_SIZE) {
                            for (size_t k = 0; k < c; k++) value_free(&row_vals[k]);
                            free(locs);
                            fclose(fp);
                            snprintf(err, err_sz, "Truncated TEXT len in page %u.", cur_page);
                            return -1;
                        }
                        uint16_t slen = read_u16(page + offset);
                        offset += 2;
                        if (offset + slen > MINIDB_PAGE_SIZE) {
                            for (size_t k = 0; k < c; k++) value_free(&row_vals[k]);
                            free(locs);
                            fclose(fp);
                            snprintf(err, err_sz, "Truncated TEXT payload in page %u.", cur_page);
                            return -1;
                        }
                        row_vals[c].text_val = (char *)malloc((size_t)slen + 1);
                        if (!row_vals[c].text_val) {
                            for (size_t k = 0; k < c; k++) value_free(&row_vals[k]);
                            free(locs);
                            fclose(fp);
                            snprintf(err, err_sz, "Out of memory loading text.");
                            return -1;
                        }
                        if (slen > 0) memcpy(row_vals[c].text_val, page + offset, slen);
                        row_vals[c].text_val[slen] = '\0';
                        offset += slen;
                    }
                }

                int rc = table_insert_row(t, row_vals, t->num_cols, NULL, err, err_sz);
                for (size_t c = 0; c < t->num_cols; c++) value_free(&row_vals[c]);
                if (rc != 0) {
                    free(locs);
                    fclose(fp);
                    return -1;
                }
            }
            cur_page = hdr.next_page;
        }
    }

    free(locs);
    fclose(fp);
    db->dirty = false;
    return 0;
}
