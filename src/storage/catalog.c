/*
 * catalog.c — In-memory schema catalog with disk persistence.
 */
#include "storage/catalog.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>

Catalog g_catalog;

void catalog_init(void) {
    memset(&g_catalog, 0, sizeof(g_catalog));
    pthread_rwlock_init(&g_catalog.lock, NULL);
    for (int i = 0; i < MAX_TABLES; i++)
        pthread_mutex_init(&g_catalog.tables[i].row_lock, NULL);
}

void catalog_shutdown(void) {
    pthread_rwlock_wrlock(&g_catalog.lock);
    for (int i = 0; i < g_catalog.ntables; i++) {
        TableEntry *te = &g_catalog.tables[i];
        if (te->heap) { heap_close(te->heap); te->heap = NULL; }
        if (te->idx)  { btree_close(te->idx); te->idx  = NULL; }
    }
    pthread_rwlock_unlock(&g_catalog.lock);
    pthread_rwlock_destroy(&g_catalog.lock);
}

int catalog_save(void) {
    FILE *f = fopen(CATALOG_FILE, "wb");
    if (!f) return FLEXQL_ERROR;
    fwrite(&g_catalog.ntables, sizeof(int), 1, f);
    for (int i = 0; i < g_catalog.ntables; i++)
        fwrite(&g_catalog.tables[i].schema, sizeof(Schema), 1, f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return FLEXQL_OK;
}

int catalog_load(void) {
    FILE *f = fopen(CATALOG_FILE, "rb");
    if (!f) return FLEXQL_OK; /* fresh install */
    int n = 0;
    fread(&n, sizeof(int), 1, f);
    for (int i = 0; i < n; i++) {
        Schema s;
        fread(&s, sizeof(Schema), 1, f);
        TableEntry *te = &g_catalog.tables[g_catalog.ntables++];
        te->schema = s;
        te->heap   = heap_open(s.data_file);
        te->idx    = (s.pk_col >= 0) ? btree_open(s.idx_file) : NULL;
    }
    fclose(f);
    return FLEXQL_OK;
}

int catalog_add_table(const Schema *s) {
    pthread_rwlock_wrlock(&g_catalog.lock);
    if (g_catalog.ntables >= MAX_TABLES) {
        pthread_rwlock_unlock(&g_catalog.lock);
        return FLEXQL_ERROR;
    }
    TableEntry *te = &g_catalog.tables[g_catalog.ntables++];
    te->schema = *s;
    te->heap   = heap_open(s->data_file);
    te->idx    = (s->pk_col >= 0) ? btree_open(s->idx_file) : NULL;
    catalog_save();
    pthread_rwlock_unlock(&g_catalog.lock);
    return FLEXQL_OK;
}

TableEntry *catalog_find(const char *name) {
    for (int i = 0; i < g_catalog.ntables; i++) {
        if (strcasecmp(g_catalog.tables[i].schema.name, name) == 0)
            return &g_catalog.tables[i];
    }
    return NULL;
}
