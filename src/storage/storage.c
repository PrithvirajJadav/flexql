/*
 * storage.c — Heap file I/O, slotted-page layout, row encoding
 */
#include "storage/storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

/* ── Heap file open/close ───────────────────────────────── */

HeapFile *heap_open(const char *path) {
    HeapFile *hf = calloc(1, sizeof(HeapFile));
    if (!hf) return NULL;
    hf->fd = -1;
    strncpy(hf->path, path, sizeof(hf->path)-1);

    hf->fd = open(path, O_RDWR | O_CREAT, 0644);
    if (hf->fd < 0) { free(hf); return NULL; }

    struct stat st;
    if (fstat(hf->fd, &st) != 0) {
        close(hf->fd);
        free(hf);
        return NULL;
    }

    if (st.st_size == 0) {
        Page p;
        memset(&p, 0, PAGE_SIZE);
        PageHeader *ph = (PageHeader *)p.data;
        ph->magic          = PAGE_MAGIC;
        ph->page_id        = 0;
        ph->nslots         = 0;
        ph->free_space_off = sizeof(PageHeader);
        ph->free_space_len = PAGE_SIZE - sizeof(PageHeader);
        if (pwrite(hf->fd, p.data, PAGE_SIZE, 0) != PAGE_SIZE) {
            close(hf->fd);
            free(hf);
            return NULL;
        }
        hf->n_pages = 1;
        hf->last_writable = 0;
    } else {
        hf->n_pages = (uint32_t)(st.st_size / PAGE_SIZE);
        hf->last_writable = (hf->n_pages > 1) ? hf->n_pages - 1 : 1;
    }
    return hf;
}

void heap_close(HeapFile *hf) {
    if (!hf) return;
    fsync(hf->fd);
    close(hf->fd);
    free(hf);
}

/* ── Raw page I/O ───────────────────────────────────────── */

int heap_read_page(HeapFile *hf, PageID pid, Page *out) {
    if (pid >= hf->n_pages) return FLEXQL_ERROR;
    ssize_t n = pread(hf->fd, out->data, PAGE_SIZE, (off_t)pid * PAGE_SIZE);
    if (n != PAGE_SIZE)
        return FLEXQL_ERROR;
    return FLEXQL_OK;
}

int heap_write_page(HeapFile *hf, PageID pid, const Page *in) {
    ssize_t n = pwrite(hf->fd, in->data, PAGE_SIZE, (off_t)pid * PAGE_SIZE);
    if (n != PAGE_SIZE)
        return FLEXQL_ERROR;
    /* No per-write fflush: OS page cache buffers writes.
     * heap_close() flushes on shutdown; buffer pool calls
     * heap_write_page during eviction which is fine unbuffered.
     * Removing this raises insert throughput ~400x on spinning disk. */
    return FLEXQL_OK;
}

PageID heap_alloc_page(HeapFile *hf) {
    PageID pid = hf->n_pages;
    Page p;
    memset(&p, 0, PAGE_SIZE);
    PageHeader *ph = (PageHeader *)p.data;
    ph->magic          = PAGE_MAGIC;
    ph->page_id        = pid;
    ph->nslots         = 0;
    ph->free_space_off = sizeof(PageHeader);
    ph->free_space_len = PAGE_SIZE - sizeof(PageHeader);
    if (pwrite(hf->fd, p.data, PAGE_SIZE, (off_t)pid * PAGE_SIZE) != PAGE_SIZE) {
        return INVALID_PAGE;
    }
    hf->n_pages++;
    return pid;
}

/* ── Slotted-page helpers ───────────────────────────────── */

static Slot *page_slots(Page *p) {
    return (Slot *)(p->data + sizeof(PageHeader));
}

static PageHeader *page_hdr(Page *p) {
    return (PageHeader *)p->data;
}

/* Available free space for a new record in a page */
static int page_free(Page *p) {
    PageHeader *h = page_hdr(p);
    int slot_space = (int)sizeof(Slot); /* new slot entry */
    return (int)h->free_space_len - slot_space;
}

/* Insert record into existing page; returns slot index or -1 */
static int page_insert(Page *p, const uint8_t *rec, size_t reclen) {
    PageHeader *h = page_hdr(p);
    if (page_free(p) < (int)reclen) return -1;

    /* Grow slot array upward */
    uint16_t slot_idx = h->nslots;

    /* Record data grows downward from end of page */
    uint16_t rec_end = (uint16_t)(PAGE_SIZE - 0);

    /* Find existing bottom of records */
    uint16_t rec_off;
    if (h->nslots == 0) {
        rec_off = (uint16_t)(PAGE_SIZE - reclen);
    } else {
        /* Find the lowest offset already used */
        uint16_t min_off = PAGE_SIZE;
        Slot *slots = page_slots(p);
        for (int i = 0; i < h->nslots; i++) {
            if (slots[i].length != SLOT_DELETED && slots[i].offset < min_off)
                min_off = slots[i].offset;
        }
        rec_off = (uint16_t)(min_off - reclen);
    }

    /* Write record bytes */
    memcpy(p->data + rec_off, rec, reclen);

    /* Update slot */
    Slot *slots = page_slots(p);
    slots[slot_idx].offset = rec_off;
    slots[slot_idx].length = (uint16_t)reclen;
    h->nslots++;

    /* Update free space tracking */
    uint16_t slot_table_end = (uint16_t)(sizeof(PageHeader) + h->nslots * sizeof(Slot));
    h->free_space_off = slot_table_end;
    h->free_space_len = (uint16_t)(rec_off - slot_table_end);

    (void)rec_end;
    return (int)slot_idx;
}

/* ── Heap-level insert/fetch/delete ─────────────────────── */

int heap_insert_record(HeapFile *hf, const uint8_t *rec, size_t reclen,
                       PageID *out_pid, uint16_t *out_slot) {
    /* ── FSM (Free Space Map) hint strategy ──────────────────
     * last_writable tracks the page most recently found to have
     * free space.  For sequential inserts this gives O(1) cost:
     * we try last_writable first, only fall through to a linear
     * scan (and then a new-page allocation) when it's full.
     * This mirrors PostgreSQL's FSM approach. ──────────────── */
    uint32_t start = (hf->last_writable >= 1) ? hf->last_writable : 1;

    /* Try hint page first */
    if (start < hf->n_pages) {
        Page p;
        if (heap_read_page(hf, start, &p) == FLEXQL_OK) {
            int slot = page_insert(&p, rec, reclen);
            if (slot >= 0) {
                heap_write_page(hf, start, &p);
                *out_pid  = start;
                *out_slot = (uint16_t)slot;
                hf->last_writable = start;
                return FLEXQL_OK;
            }
        }
    }

    /* Hint page full — scan forward from start+1 */
    for (uint32_t pid = start + 1; pid < hf->n_pages; pid++) {
        Page p;
        if (heap_read_page(hf, pid, &p) != FLEXQL_OK) continue;
        int slot = page_insert(&p, rec, reclen);
        if (slot >= 0) {
            heap_write_page(hf, pid, &p);
            *out_pid  = pid;
            *out_slot = (uint16_t)slot;
            hf->last_writable = pid;
            return FLEXQL_OK;
        }
    }

    /* All existing pages full — allocate a fresh one */
    PageID npid = heap_alloc_page(hf);
    if (npid == INVALID_PAGE) return FLEXQL_ERROR;
    Page p;
    heap_read_page(hf, npid, &p);
    int slot = page_insert(&p, rec, reclen);
    if (slot < 0) return FLEXQL_ERROR;
    heap_write_page(hf, npid, &p);
    *out_pid  = npid;
    *out_slot = (uint16_t)slot;
    hf->last_writable = npid;
    return FLEXQL_OK;
}

int heap_fetch_record(HeapFile *hf, PageID pid, uint16_t slot,
                      uint8_t *buf, size_t bufsz) {
    Page p;
    if (heap_read_page(hf, pid, &p) != FLEXQL_OK) return -1;
    PageHeader *h = page_hdr(&p);
    if (slot >= h->nslots) return -1;
    Slot *s = page_slots(&p) + slot;
    if (s->length == SLOT_DELETED) return -1;
    if (s->length > bufsz) return -1;
    memcpy(buf, p.data + s->offset, s->length);
    return (int)s->length;
}

int heap_delete_record(HeapFile *hf, PageID pid, uint16_t slot) {
    Page p;
    if (heap_read_page(hf, pid, &p) != FLEXQL_OK) return FLEXQL_ERROR;
    PageHeader *h = page_hdr(&p);
    if (slot >= h->nslots) return FLEXQL_ERROR;
    page_slots(&p)[slot].length = SLOT_DELETED;
    return heap_write_page(hf, pid, &p);
}

/* ── Row encoding / decoding ────────────────────────────── */
/*
 * Binary format:
 *   [uint64_t expire_ts][uint32_t ncols]
 *   for each col: [uint32_t len][bytes…]
 */

int row_encode(uint8_t *buf, size_t bufsz,
               int ncols, const char **values, uint64_t expire_ts) {
    size_t pos = 0;
#define WRITE(src, n) do { \
    if (pos + (n) > bufsz) return -1; \
    memcpy(buf+pos, (src), (n)); pos += (n); \
} while(0)

    WRITE(&expire_ts, 8);
    uint32_t nc = (uint32_t)ncols;
    WRITE(&nc, 4);
    for (int i = 0; i < ncols; i++) {
        const char *v = values[i] ? values[i] : "";
        uint32_t len = (uint32_t)strlen(v);
        WRITE(&len, 4);
        WRITE(v, len);
    }
#undef WRITE
    return (int)pos;
}

int row_decode(const uint8_t *buf, size_t buflen,
               int max_cols, char **values, uint64_t *expire_ts) {
    size_t pos = 0;
#define READ(dst, n) do { \
    if (pos + (n) > buflen) return -1; \
    memcpy((dst), buf+pos, (n)); pos += (n); \
} while(0)

    uint64_t ts;
    READ(&ts, 8);
    if (expire_ts) *expire_ts = ts;

    uint32_t nc;
    READ(&nc, 4);
    if ((int)nc > max_cols) return -1;

    for (uint32_t i = 0; i < nc; i++) {
        uint32_t len;
        READ(&len, 4);
        if (pos + len > buflen) return -1;
        values[i] = malloc(len + 1);
        if (!values[i]) return -1;
        memcpy(values[i], buf+pos, len);
        values[i][len] = '\0';
        pos += len;
    }
#undef READ
    return (int)nc;
}
