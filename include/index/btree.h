#pragma once
/*
 * B+ tree index — primary key → (PageID, slot) locator.
 *
 * Stored as a disk file; internal/leaf nodes are 4 KB pages,
 * fetched through the buffer pool for hot-node caching.
 *
 * Key type: variable-length byte string (for both INT and VARCHAR PKs).
 * For INT/DECIMAL keys, the value is stored big-endian so
 * lexicographic byte comparison equals numeric ordering.
 *
 * Leaf nodes form a doubly-linked list for efficient range scans.
 *
 * Node page layout:
 *   [BTreeNodeHeader][keys…][values (for leaves) or child page IDs (internal)]
 *
 * With MAX_BTREE_ORDER=128 and 16-byte keys, a leaf holds ~100 entries,
 * meaning 10 M rows need ~100 000 leaf pages ≈ 400 MB for the index.
 */

#include "common/common.h"
#include <stdint.h>
#include <pthread.h>

#define BTREE_MAGIC  0xB7EEB7EEU
#define KEY_MAX_LEN  256

typedef struct {
    uint32_t magic;
    uint8_t  is_leaf;
    uint32_t nkeys;
    uint32_t parent_pid;   /* INVALID_PAGE for root */
    uint32_t next_pid;     /* sibling (leaf nodes only) */
    uint32_t prev_pid;     /* sibling (leaf nodes only) */
    uint8_t  _pad[5];
} BTreeNodeHeader;   /* 24 bytes */

/* A key entry in the index */
typedef struct {
    uint8_t  data[KEY_MAX_LEN];
    uint16_t len;
} BTreeKey;

/* A value entry (leaf only): physical row location */
typedef struct {
    uint32_t page_id;
    uint16_t slot;
} BTreeVal;

/* ── Index file handle ────────────────────────────────────── */
typedef struct {
    char     path[256];
    int      fd;            /* raw file descriptor for direct I/O */
    uint32_t root_pid;
    uint32_t n_pages;
    pthread_rwlock_t rwlock; /* readers/writers on the index */
} BTreeIndex;

/* Open (or create) a B+ tree index file */
BTreeIndex *btree_open(const char *path);
void        btree_close(BTreeIndex *idx);

/*
 * Insert key → (page_id, slot).
 * Returns FLEXQL_OK or FLEXQL_ERROR (e.g. duplicate key).
 */
int btree_insert(BTreeIndex *idx, const BTreeKey *key, BTreeVal val);

/*
 * Lookup an exact key.
 * Returns FLEXQL_OK and fills *val, or FLEXQL_ERROR if not found.
 */
int btree_lookup(BTreeIndex *idx, const BTreeKey *key, BTreeVal *val);

/*
 * Delete a key.
 * Returns FLEXQL_OK or FLEXQL_ERROR.
 */
int btree_delete(BTreeIndex *idx, const BTreeKey *key);

/*
 * Range scan: visit all keys in [lo, hi] (inclusive).
 * For each matching key, calls cb(key, val, arg).
 * cb returns 0 to continue, 1 to abort.
 */
int btree_range(BTreeIndex *idx,
                const BTreeKey *lo, const BTreeKey *hi,
                int (*cb)(const BTreeKey *, BTreeVal, void *),
                void *arg);

/* Encode an integer value into a big-endian BTreeKey */
void btree_key_from_int(BTreeKey *k, int64_t v);

/* Encode a string value into a BTreeKey */
void btree_key_from_str(BTreeKey *k, const char *s);
