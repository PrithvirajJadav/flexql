/*
 * buffer_pool.c — LRU buffer pool manager
 *
 * Frame table: array of BUFFER_POOL_FRAMES BufFrame entries.
 * Hash table:  open-addressed, maps (file,pid) → frame index.
 * LRU list:    doubly-linked list through lru_prev/lru_next indices.
 *              Head = MRU, Tail = LRU (eviction candidate).
 */
#include "cache/buffer_pool.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

/* Sentinel for empty hash slots */
#define HT_EMPTY (-1)
#define HT_SIZE  (BUFFER_POOL_FRAMES * 2)

static BufPool pool;
static bool    pool_ready = false;

/* ── Hash function ──────────────────────────────────────── */
static unsigned ht_hash(const char *file, PageID pid) {
    unsigned h = 2166136261u;
    for (const char *p = file; *p; p++)
        h = (h ^ (unsigned char)*p) * 16777619u;
    h = (h ^ pid) * 16777619u;
    return h % HT_SIZE;
}

static int ht_find(const char *file, PageID pid) {
    unsigned h = ht_hash(file, pid);
    for (int i = 0; i < HT_SIZE; i++) {
        int idx = pool.htable[(h + i) % HT_SIZE];
        if (idx == HT_EMPTY) return -1;
        if (pool.frames[idx].pid == pid &&
            strcmp(pool.frames[idx].file, file) == 0)
            return idx;
    }
    return -1;
}

static void ht_insert(const char *file, PageID pid, int fidx) {
    unsigned h = ht_hash(file, pid);
    for (int i = 0; i < HT_SIZE; i++) {
        int *slot = &pool.htable[(h + i) % HT_SIZE];
        if (*slot == HT_EMPTY) { *slot = fidx; return; }
    }
    /* Table full — shouldn't happen if HT_SIZE >= 2×FRAMES */
}

static void ht_remove(const char *file, PageID pid) {
    unsigned h = ht_hash(file, pid);
    for (int i = 0; i < HT_SIZE; i++) {
        int *slot = &pool.htable[(h + i) % HT_SIZE];
        if (*slot == HT_EMPTY) return;
        int idx = *slot;
        if (pool.frames[idx].pid == pid &&
            strcmp(pool.frames[idx].file, file) == 0) {
            *slot = HT_EMPTY;
            return;
        }
    }
}

/* ── LRU list helpers ───────────────────────────────────── */
/* Move frame fidx to MRU head */
static void lru_touch(int fidx) {
    if (pool.lru_head == fidx) return;
    BufFrame *f = &pool.frames[fidx];
    /* Detach */
    if (f->lru_prev >= 0) pool.frames[f->lru_prev].lru_next = f->lru_next;
    if (f->lru_next >= 0) pool.frames[f->lru_next].lru_prev = f->lru_prev;
    if (pool.lru_tail == fidx) pool.lru_tail = f->lru_prev;
    /* Prepend */
    f->lru_prev = -1;
    f->lru_next = pool.lru_head;
    if (pool.lru_head >= 0) pool.frames[pool.lru_head].lru_prev = fidx;
    pool.lru_head = fidx;
    if (pool.lru_tail < 0) pool.lru_tail = fidx;
}

/* Evict the LRU unpinned frame; return its index or -1 */
static int lru_evict(void) {
    int fidx = pool.lru_tail;
    while (fidx >= 0) {
        if (pool.frames[fidx].pin_count == 0) break;
        fidx = pool.frames[fidx].lru_prev;
    }
    if (fidx < 0) return -1; /* all frames pinned */

    BufFrame *f = &pool.frames[fidx];
    if (f->dirty && f->pid != (PageID)-1) {
        /* Write back dirty page */
        HeapFile tmp;
        memset(&tmp, 0, sizeof(tmp));
        strncpy(tmp.path, f->file, sizeof(tmp.path)-1);
        tmp.fd      = open(f->file, O_RDWR);
        tmp.n_pages = f->pid + 1;
        if (tmp.fd >= 0) {
            heap_write_page(&tmp, f->pid, &f->page);
            fsync(tmp.fd);
            close(tmp.fd);
        }
        f->dirty = false;
    }
    ht_remove(f->file, f->pid);
    f->pid = (PageID)-1;
    f->file[0] = '\0';
    return fidx;
}

/* ── Public API ─────────────────────────────────────────── */

void bp_init(void) {
    memset(&pool, 0, sizeof(pool));
    for (int i = 0; i < HT_SIZE; i++) pool.htable[i] = HT_EMPTY;
    pool.lru_head = -1;
    pool.lru_tail = -1;
    /* Build initial LRU list (all frames free) */
    for (int i = 0; i < BUFFER_POOL_FRAMES; i++) {
        pool.frames[i].lru_prev = i - 1;
        pool.frames[i].lru_next = i + 1;
        pool.frames[i].pid      = (PageID)-1;
    }
    pool.frames[BUFFER_POOL_FRAMES-1].lru_next = -1;
    pool.lru_head = 0;
    pool.lru_tail = BUFFER_POOL_FRAMES - 1;
    pthread_mutex_init(&pool.lock, NULL);
    pool_ready = true;
}

void bp_shutdown(void) {
    bp_flush_all();
    pthread_mutex_destroy(&pool.lock);
}

Page *bp_fetch(HeapFile *hf, PageID pid) {
    pthread_mutex_lock(&pool.lock);

    int fidx = ht_find(hf->path, pid);
    if (fidx >= 0) {
        pool.frames[fidx].pin_count++;
        lru_touch(fidx);
        pthread_mutex_unlock(&pool.lock);
        return &pool.frames[fidx].page;
    }

    /* Not in cache — find a free or evict */
    fidx = lru_evict();
    if (fidx < 0) {
        pthread_mutex_unlock(&pool.lock);
        return NULL; /* pool exhausted */
    }

    /* Load from disk (release lock during I/O) */
    pthread_mutex_unlock(&pool.lock);
    Page tmp;
    if (heap_read_page(hf, pid, &tmp) != FLEXQL_OK) return NULL;

    pthread_mutex_lock(&pool.lock);
    BufFrame *f = &pool.frames[fidx];
    f->page     = tmp;
    strncpy(f->file, hf->path, sizeof(f->file)-1);
    f->pid       = pid;
    f->pin_count = 1;
    f->dirty     = false;
    ht_insert(hf->path, pid, fidx);
    lru_touch(fidx);
    pthread_mutex_unlock(&pool.lock);
    return &f->page;
}

void bp_unpin(HeapFile *hf, PageID pid, bool dirty) {
    pthread_mutex_lock(&pool.lock);
    int fidx = ht_find(hf->path, pid);
    if (fidx >= 0) {
        if (dirty) pool.frames[fidx].dirty = true;
        if (pool.frames[fidx].pin_count > 0)
            pool.frames[fidx].pin_count--;
    }
    pthread_mutex_unlock(&pool.lock);
}

void bp_flush_file(HeapFile *hf) {
    pthread_mutex_lock(&pool.lock);
    for (int i = 0; i < BUFFER_POOL_FRAMES; i++) {
        BufFrame *f = &pool.frames[i];
        if (f->dirty && strcmp(f->file, hf->path) == 0) {
            heap_write_page(hf, f->pid, &f->page);
            fsync(hf->fd);
            f->dirty = false;
        }
    }
    pthread_mutex_unlock(&pool.lock);
}

void bp_flush_all(void) {
    pthread_mutex_lock(&pool.lock);
    for (int i = 0; i < BUFFER_POOL_FRAMES; i++) {
        BufFrame *f = &pool.frames[i];
        if (f->dirty && f->pid != (PageID)-1 && f->file[0]) {
            int fd = open(f->file, O_RDWR);
            if (fd >= 0) {
                HeapFile tmp;
                memset(&tmp, 0, sizeof(tmp));
                strncpy(tmp.path, f->file, sizeof(tmp.path)-1);
                tmp.fd      = fd;
                tmp.n_pages = f->pid + 1;
                heap_write_page(&tmp, f->pid, &f->page);
                fsync(fd);
                close(fd);
            }
            f->dirty = false;
        }
    }
    pthread_mutex_unlock(&pool.lock);
}
