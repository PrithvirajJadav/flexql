#pragma once
/*
 * Buffer pool — in-memory page cache with LRU eviction.
 *
 * Inspired by CMU 15-445 buffer pool manager design.
 *
 * The pool holds BUFFER_POOL_FRAMES page frames.  Each frame has:
 *   • a Page (4 KB of raw bytes)
 *   • a frame descriptor: page_id, file path, dirty flag, pin count
 *
 * Pin/unpin protocol:
 *   1. Call bp_fetch() — pins the page, returning a writable pointer.
 *   2. Do your work on the page.
 *   3. If modified, call bp_mark_dirty().
 *   4. Call bp_unpin() — allows the frame to be evicted.
 *
 * Thread safety: a single global mutex guards the frame table.
 * For the benchmark scale (10 M rows) this is sufficient because
 * actual I/O is released before holding the lock (two-phase latch).
 */

#include "common/common.h"
#include "storage/storage.h"
#include <pthread.h>

typedef struct BufFrame {
    Page        page;
    char        file[256];
    PageID      pid;
    int         pin_count;
    bool        dirty;
    /* LRU doubly-linked list pointers (indices into frame array) */
    int         lru_prev;
    int         lru_next;
} BufFrame;

typedef struct {
    BufFrame    frames[BUFFER_POOL_FRAMES];
    /* hash: (file,pid) → frame index; open-addressing */
    int         htable[BUFFER_POOL_FRAMES * 2];
    int         lru_head;   /* most recently used */
    int         lru_tail;   /* least recently used (eviction candidate) */
    pthread_mutex_t lock;
} BufPool;

/* Global singleton — call bp_init() once at server startup */
void    bp_init(void);
void    bp_shutdown(void);

/*
 * Fetch a page into the pool (reads from disk if not cached).
 * Increments pin count.  Returns pointer to the frame's Page.
 * Returns NULL on I/O error.
 */
Page   *bp_fetch(HeapFile *hf, PageID pid);

/*
 * Unpin a frame.  If dirty=true, marks it dirty (will be written
 * to disk on eviction or explicit flush).
 */
void    bp_unpin(HeapFile *hf, PageID pid, bool dirty);

/* Force-write all dirty pages for a given file to disk */
void    bp_flush_file(HeapFile *hf);

/* Force-write all dirty pages to disk (checkpoint) */
void    bp_flush_all(void);
