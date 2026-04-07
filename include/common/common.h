#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ── Error codes ─────────────────────────────────────────── */
#define FLEXQL_OK     0
#define FLEXQL_ERROR  1

/* ── Page / storage constants ────────────────────────────── */
#define PAGE_SIZE          4096          /* 4 KB pages, like SQLite/InnoDB */
#define MAX_COLS           64
#define MAX_NAME_LEN       128
#define MAX_VARCHAR_LEN    4096
#define MAX_TABLES         256
#define BUFFER_POOL_FRAMES 1024          /* 4 MB buffer pool */
#define MAX_BTREE_ORDER    128           /* B+ tree branching factor */
#define WAL_MAGIC          0xFE01AB00U
#define CATALOG_FILE       "data/catalog.bin"

/* ── Column type tags ────────────────────────────────────── */
typedef enum {
    COL_INT     = 1,
    COL_DECIMAL = 2,
    COL_VARCHAR = 3
} ColType;

/* ── A single column definition ──────────────────────────── */
typedef struct {
    char    name[MAX_NAME_LEN];
    ColType type;
    int     size;           /* varchar max length; 0 = native */
    bool    not_null;
    bool    primary_key;
} ColDef;

/* ── Table schema ────────────────────────────────────────── */
typedef struct {
    char   name[MAX_NAME_LEN];
    int    ncols;
    ColDef cols[MAX_COLS];
    int    pk_col;          /* index of primary key column; -1 = none */
    char   data_file[256];  /* path to heap file */
    char   idx_file[256];   /* path to B+ tree index file */
} Schema;

/* ── Page ID ─────────────────────────────────────────────── */
typedef uint32_t PageID;
#define INVALID_PAGE ((PageID)0xFFFFFFFFU)

/* ── Raw page (4 KB) ─────────────────────────────────────── */
typedef struct {
    uint8_t data[PAGE_SIZE];
} Page;
