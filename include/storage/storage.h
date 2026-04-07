#pragma once
/*
 * Storage engine — disk-oriented, page-based heap files.
 *
 * Layout of a single 4 KB page (slotted page format):
 *
 *  ┌──────────────────────────────────────────────────────────┐
 *  │  PageHeader (24 bytes)                                   │
 *  │  SlotArray  [nslots × 4 bytes] ──────────── grows →      │
 *  │  ...free space...                                        │
 *  │  ← grows ── record data (variable length)               │
 *  └──────────────────────────────────────────────────────────┘
 *
 * Each slot holds: (offset:16, length:16) within the page.
 * A deleted slot has length == 0xFFFF (tombstone).
 *
 * Row format on disk (inside record data):
 *   [8-byte expire_ts][4-byte ncols][col0_len:4][col0_data...][col1…]
 *   expire_ts == 0  → never expires
 */

#include "common/common.h"

/* ── Page header ─────────────────────────────────────────── */
#pragma pack(push,1)
typedef struct {
    uint32_t magic;          /* 0xDA7ADA7A */
    uint32_t page_id;
    uint16_t nslots;         /* total slot entries (inc. deleted) */
    uint16_t free_space_off; /* byte offset of start of free space */
    uint16_t free_space_len; /* bytes of free space remaining */
    uint8_t  _pad[10];
} PageHeader;
#pragma pack(pop)

#define PAGE_MAGIC   0xDA7ADA7AU
#define SLOT_DELETED 0xFFFF

typedef struct {
    uint16_t offset;
    uint16_t length;
} Slot;

/* ── Heap file handle ────────────────────────────────────── */
typedef struct {
    int      fd;
    char     path[256];
    uint32_t n_pages;        /* total pages (including page 0 = file header) */
    uint32_t last_writable;  /* FSM hint: page most likely to have free space  */
} HeapFile;

/* ── API ──────────────────────────────────────────────────── */
HeapFile *heap_open(const char *path);
void      heap_close(HeapFile *hf);

/* Read / write a single page by ID (0-based).
   Caller must supply a PAGE_SIZE buffer. */
int  heap_read_page (HeapFile *hf, PageID pid, Page *out);
int  heap_write_page(HeapFile *hf, PageID pid, const Page *in);

/* Allocate a new blank page; returns its ID */
PageID heap_alloc_page(HeapFile *hf);

/* Insert a raw record; returns (page_id, slot_idx) or (-1,-1) on error */
int heap_insert_record(HeapFile *hf, const uint8_t *rec, size_t reclen,
                       PageID *out_pid, uint16_t *out_slot);

/* Fetch a record by (page, slot); buf must be ≥ reclen bytes.
   Returns actual length or -1. */
int heap_fetch_record(HeapFile *hf, PageID pid, uint16_t slot,
                      uint8_t *buf, size_t bufsz);

/* Mark a slot as deleted (tombstone). */
int heap_delete_record(HeapFile *hf, PageID pid, uint16_t slot);

/* ── Row encoding/decoding ───────────────────────────────── */
/*
 * Encode a row of (ncols) string values + an expiry timestamp
 * into the binary record format.  Returns bytes written, or -1.
 */
int row_encode(uint8_t *buf, size_t bufsz,
               int ncols, const char **values,
               uint64_t expire_ts);

/*
 * Decode a binary record into (ncols) freshly-malloc'd strings.
 * Caller frees values[i] for each i.
 * Returns ncols decoded, or -1.
 */
int row_decode(const uint8_t *buf, size_t buflen,
               int max_cols, char **values, uint64_t *expire_ts);
