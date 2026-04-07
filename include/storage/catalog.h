#pragma once
/*
 * Schema catalog — in-memory registry of all table schemas.
 * Persisted to data/catalog.bin on every DDL operation.
 *
 * Thread safety: protected by a single rw-lock.
 * Schema lookups are read-locked; DDL is write-locked.
 */

#include "common/common.h"
#include "storage/storage.h"
#include "index/btree.h"
#include <pthread.h>

/* Live table entry (in-memory) */
typedef struct {
    Schema      schema;
    HeapFile   *heap;
    BTreeIndex *idx;         /* NULL if no PK */
    pthread_mutex_t row_lock; /* per-table DML lock */
} TableEntry;

typedef struct {
    TableEntry  tables[MAX_TABLES];
    int         ntables;
    pthread_rwlock_t lock;
} Catalog;

/* Global catalog singleton */
extern Catalog g_catalog;

void catalog_init(void);
void catalog_shutdown(void);

/* Load catalog from disk (call once at startup) */
int catalog_load(void);

/* Persist catalog to disk */
int catalog_save(void);

/* Add a new table to the catalog */
int catalog_add_table(const Schema *s);

/* Find a table entry by name; returns NULL if not found.
   Caller must hold at least a read lock. */
TableEntry *catalog_find(const char *name);
