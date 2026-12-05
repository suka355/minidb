#include "minidb.h"

#include <stdlib.h>
#include <string.h>

#define BPTREE_MAX_KEYS 63

typedef struct BPlusNode {
    bool is_leaf;
    int num_keys;
    int64_t keys[BPTREE_MAX_KEYS + 1];
    size_t row_idxs[BPTREE_MAX_KEYS + 1];
    struct BPlusNode *children[BPTREE_MAX_KEYS + 2];
    struct BPlusNode *next;
} BPlusNode;

struct BPlusIndex {
    BPlusNode *root;
    BPlusNode *first_leaf;
    size_t num_entries;
    size_t num_nodes;
    size_t num_leaves;
    size_t height;
};

void rowid_list_init(RowIdList *list) {
    list->items = list->inline_buf;
    list->count = 0;
    list->capacity = ROWID_INLINE_CAP;
}

void rowid_list_free(RowIdList *list) {
    if (!list) return;
    if (list->items && list->items != list->inline_buf) {
        free(list->items);
    }
    list->items = list->inline_buf;
    list->count = 0;
    list->capacity = ROWID_INLINE_CAP;
}

bool rowid_list_push(RowIdList *list, size_t row_idx) {
    if (list->count == list->capacity) {
        size_t new_cap = list->capacity * 2;
        size_t *new_arr = (size_t *)malloc(new_cap * sizeof(size_t));
        if (!new_arr) return false;
        memcpy(new_arr, list->items, list->count * sizeof(size_t));
        if (list->items != list->inline_buf) {
            free(list->items);
        }
        list->items = new_arr;
        list->capacity = new_cap;
    }
    list->items[list->count++] = row_idx;
    return true;
}

static int cmp_pair(int64_t k1, size_t r1, int64_t k2, size_t r2) {
    if (k1 < k2) return -1;
    if (k1 > k2) return 1;
    if (r1 < r2) return -1;
    if (r1 > r2) return 1;
    return 0;
}

static BPlusNode *node_create(bool is_leaf) {
    BPlusNode *n = (BPlusNode *)calloc(1, sizeof(BPlusNode));
    if (n) n->is_leaf = is_leaf;
    return n;
}

static void node_free_recursive(BPlusNode *n) {
    if (!n) return;
    if (!n->is_leaf) {
        for (int i = 0; i <= n->num_keys; i++) {
            node_free_recursive(n->children[i]);
        }
    }
    free(n);
}

BPlusIndex *index_create(void) {
    BPlusIndex *idx = (BPlusIndex *)calloc(1, sizeof(BPlusIndex));
    if (!idx) return NULL;
    BPlusNode *root = node_create(true);
    if (!root) {
        free(idx);
        return NULL;
    }
    idx->root = root;
    idx->first_leaf = root;
    idx->num_nodes = 1;
    idx->num_leaves = 1;
    idx->height = 1;
    return idx;
}

void index_destroy(BPlusIndex *idx) {
    if (!idx) return;
    node_free_recursive(idx->root);
    free(idx);
}

static int leaf_lower_bound(const BPlusNode *leaf, int64_t key, size_t row_idx) {
    int lo = 0;
    int hi = leaf->num_keys;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (cmp_pair(leaf->keys[mid], leaf->row_idxs[mid], key, row_idx) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static int internal_child_index(const BPlusNode *node, int64_t key, size_t row_idx) {
    int lo = 0;
    int hi = node->num_keys;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (cmp_pair(node->keys[mid], node->row_idxs[mid], key, row_idx) <= 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static BPlusNode *descend_to_leaf(const BPlusIndex *idx, int64_t key, size_t row_idx) {
    BPlusNode *cur = idx->root;
    while (cur && !cur->is_leaf) {
        int child = internal_child_index(cur, key, row_idx);
        cur = cur->children[child];
    }
    return cur;
}

typedef struct {
    bool did_split;
    int64_t up_key;
    size_t up_row_idx;
    BPlusNode *right_child;
    bool inserted_new;
} InsertResult;

static InsertResult insert_recursive(BPlusIndex *idx, BPlusNode *node,
                                     int64_t key, size_t row_idx) {
    InsertResult res = {false, 0, 0, NULL, false};

    if (node->is_leaf) {
        int pos = leaf_lower_bound(node, key, row_idx);
        if (pos < node->num_keys &&
            node->keys[pos] == key &&
            node->row_idxs[pos] == row_idx) {
            return res; /* Duplicate entry */
        }

        for (int i = node->num_keys; i > pos; i--) {
            node->keys[i] = node->keys[i - 1];
            node->row_idxs[i] = node->row_idxs[i - 1];
        }
        node->keys[pos] = key;
        node->row_idxs[pos] = row_idx;
        node->num_keys++;
        res.inserted_new = true;

        if (node->num_keys > BPTREE_MAX_KEYS) {
            int mid = node->num_keys / 2;
            BPlusNode *right = node_create(true);
            if (!right) return res;

            int rcount = node->num_keys - mid;
            for (int i = 0; i < rcount; i++) {
                right->keys[i] = node->keys[mid + i];
                right->row_idxs[i] = node->row_idxs[mid + i];
            }
            right->num_keys = rcount;
            node->num_keys = mid;

            right->next = node->next;
            node->next = right;

            idx->num_nodes++;
            idx->num_leaves++;

            res.did_split = true;
            res.up_key = right->keys[0];
            res.up_row_idx = right->row_idxs[0];
            res.right_child = right;
        }
        return res;
    }

    int cidx = internal_child_index(node, key, row_idx);
    InsertResult child_res = insert_recursive(idx, node->children[cidx], key, row_idx);
    res.inserted_new = child_res.inserted_new;

    if (!child_res.did_split) {
        return res;
    }

    for (int i = node->num_keys; i > cidx; i--) {
        node->keys[i] = node->keys[i - 1];
        node->row_idxs[i] = node->row_idxs[i - 1];
        node->children[i + 1] = node->children[i];
    }
    node->keys[cidx] = child_res.up_key;
    node->row_idxs[cidx] = child_res.up_row_idx;
    node->children[cidx + 1] = child_res.right_child;
    node->num_keys++;

    if (node->num_keys > BPTREE_MAX_KEYS) {
        int mid = node->num_keys / 2;
        BPlusNode *right = node_create(false);
        if (!right) return res;

        res.did_split = true;
        res.up_key = node->keys[mid];
        res.up_row_idx = node->row_idxs[mid];
        res.right_child = right;

        int rkeys = node->num_keys - mid - 1;
        for (int i = 0; i < rkeys; i++) {
            right->keys[i] = node->keys[mid + 1 + i];
            right->row_idxs[i] = node->row_idxs[mid + 1 + i];
        }
        for (int i = 0; i <= rkeys; i++) {
            right->children[i] = node->children[mid + 1 + i];
        }
        right->num_keys = rkeys;
        node->num_keys = mid;

        idx->num_nodes++;
    }

    return res;
}

void index_insert(BPlusIndex *idx, int64_t key, size_t row_idx) {
    if (!idx || !idx->root) return;
    InsertResult res = insert_recursive(idx, idx->root, key, row_idx);
    if (res.inserted_new) {
        idx->num_entries++;
    }
    if (res.did_split) {
        BPlusNode *new_root = node_create(false);
        if (!new_root) return;
        new_root->num_keys = 1;
        new_root->keys[0] = res.up_key;
        new_root->row_idxs[0] = res.up_row_idx;
        new_root->children[0] = idx->root;
        new_root->children[1] = res.right_child;
        idx->root = new_root;
        idx->num_nodes++;
        idx->height++;
    }
}

bool index_delete(BPlusIndex *idx, int64_t key, size_t row_idx) {
    if (!idx || !idx->root || idx->num_entries == 0) return false;
    BPlusNode *leaf = descend_to_leaf(idx, key, row_idx);
    if (!leaf) return false;

    int pos = leaf_lower_bound(leaf, key, row_idx);
    if (pos >= leaf->num_keys ||
        leaf->keys[pos] != key ||
        leaf->row_idxs[pos] != row_idx) {
        return false;
    }

    for (int i = pos; i + 1 < leaf->num_keys; i++) {
        leaf->keys[i] = leaf->keys[i + 1];
        leaf->row_idxs[i] = leaf->row_idxs[i + 1];
    }
    leaf->num_keys--;
    idx->num_entries--;
    return true;
}

void index_lookup_eq(const BPlusIndex *idx, int64_t key, RowIdList *out) {
    if (!idx || !idx->root || idx->num_entries == 0 || !out) return;
    const BPlusNode *leaf = descend_to_leaf(idx, key, 0);
    if (!leaf) return;

    int pos = leaf_lower_bound(leaf, key, 0);
    while (leaf) {
        while (pos < leaf->num_keys) {
            int64_t k = leaf->keys[pos];
            if (k > key) return;
            if (k == key) {
                rowid_list_push(out, leaf->row_idxs[pos]);
            }
            pos++;
        }
        leaf = leaf->next;
        pos = 0;
    }
}

void index_lookup_range(const BPlusIndex *idx, bool has_min, int64_t min_key,
                        bool min_inclusive, bool has_max, int64_t max_key,
                        bool max_inclusive, RowIdList *out) {
    if (!idx || !idx->root || idx->num_entries == 0 || !out) return;

    const BPlusNode *leaf;
    int pos = 0;

    if (has_min) {
        if (!min_inclusive && min_key == INT64_MAX) return;
        int64_t start_key = min_inclusive ? min_key : (min_key + 1);
        leaf = descend_to_leaf(idx, start_key, 0);
        if (!leaf) return;
        pos = leaf_lower_bound(leaf, start_key, 0);
    } else {
        leaf = idx->first_leaf;
        pos = 0;
    }

    while (leaf) {
        while (pos < leaf->num_keys) {
            int64_t k = leaf->keys[pos];
            if (has_max) {
                if (max_inclusive ? (k > max_key) : (k >= max_key)) {
                    return;
                }
            }
            rowid_list_push(out, leaf->row_idxs[pos]);
            pos++;
        }
        leaf = leaf->next;
        pos = 0;
    }
}

size_t index_count_entries(const BPlusIndex *idx) {
    return idx ? idx->num_entries : 0;
}

IndexStats index_get_stats(const BPlusIndex *idx) {
    IndexStats s = {0, 0, 0, 0};
    if (!idx) return s;
    s.num_entries = idx->num_entries;
    s.num_nodes = idx->num_nodes;
    s.num_leaves = idx->num_leaves;
    s.height = idx->height;
    return s;
}
