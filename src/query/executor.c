/*
 * executor.c — FlexQL query execution engine
 *
 * For SELECT with a PK WHERE clause, uses the B+ tree index for O(log n) lookup.
 * For full-table SELECT, scans all heap pages sequentially.
 * INNER JOIN is implemented as a nested-loop cross join filtered by join condition
 * (as specified: the actual implementation is a cross join).
 *
 * Expiry: rows with expire_ts != 0 and expire_ts <= current time are skipped.
 */
#include "query/executor.h"
#include "storage/catalog.h"
#include "cache/buffer_pool.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <ctype.h>

/* Forward declaration — defined at bottom of this file */
static void split_table_col_s(const char *s, char *col_out);

/* ── Helpers ────────────────────────────────────────────── */

static uint64_t now_ts(void) {
    return (uint64_t)time(NULL);
}

static bool row_expired(uint64_t ts) {
    return (ts != 0 && ts <= now_ts());
}

/* Compare a string value against a WHERE clause value */
static bool where_match(const char *val, const char *op, const char *target,
                         ColType type) {
    int cmp;
    if (type == COL_INT || type == COL_DECIMAL) {
        double a = atof(val), b = atof(target);
        if (a < b) cmp = -1;
        else if (a > b) cmp = 1;
        else cmp = 0;
    } else {
        cmp = strcmp(val, target);
    }
    if (strcmp(op,"=")  == 0) return cmp == 0;
    if (strcmp(op,"!=") == 0) return cmp != 0;
    if (strcmp(op,"<")  == 0) return cmp <  0;
    if (strcmp(op,">")  == 0) return cmp >  0;
    if (strcmp(op,"<=") == 0) return cmp <= 0;
    if (strcmp(op,">=") == 0) return cmp >= 0;
    return false;
}

/* Find column index by name (case-insensitive) */
static int find_col(const Schema *s, const char *name) {
    for (int i = 0; i < s->ncols; i++)
        if (strcasecmp(s->cols[i].name, name) == 0) return i;
    return -1;
}

static int resolve_join_col(const ParsedStmt *st, const Schema *sa, const Schema *sb,
                            const char *sel, bool *from_b) {
    const char *dot = strchr(sel, '.');
    if (dot) {
        size_t table_len = (size_t)(dot - sel);
        const char *col = dot + 1;
        if (strncasecmp(sel, st->tbl_name, table_len) == 0 && st->tbl_name[table_len] == '\0') {
            *from_b = false;
            return find_col(sa, col);
        }
        if (strncasecmp(sel, st->join.table_b, table_len) == 0 && st->join.table_b[table_len] == '\0') {
            *from_b = true;
            return find_col(sb, col);
        }
        return -1;
    }

    int ci = find_col(sa, sel);
    if (ci >= 0) {
        *from_b = false;
        return ci;
    }
    ci = find_col(sb, sel);
    if (ci >= 0) {
        *from_b = true;
        return ci;
    }
    return -1;
}

/* Read a row from heap into values[] (malloc'd strings).
   Returns ncols or -1 on error/expiry. */
static int read_row(HeapFile *hf, PageID pid, uint16_t slot,
                    char **values, int max_cols) {
    static uint8_t rbuf[PAGE_SIZE * 4];
    int rlen = heap_fetch_record(hf, pid, slot, rbuf, sizeof(rbuf));
    if (rlen < 0) return -1;
    uint64_t ts;
    int nc = row_decode(rbuf, (size_t)rlen, max_cols, values, &ts);
    if (nc < 0) return -1;
    if (row_expired(ts)) {
        for (int i = 0; i < nc; i++) { free(values[i]); values[i] = NULL; }
        return -1;
    }
    return nc;
}

/* Free a values array */
static void free_values(char **values, int n) {
    for (int i = 0; i < n; i++) { free(values[i]); values[i] = NULL; }
}

/* Build column-name array for callback */
static void build_colnames(const Schema *s, int nsel, const char sel_cols[][MAX_NAME_LEN],
                            int sel_mode, char **cnames) {
    if (sel_mode == SELECT_STAR) {
        for (int i = 0; i < s->ncols; i++) cnames[i] = (char*)s->cols[i].name;
    } else {
        for (int i = 0; i < nsel; i++) cnames[i] = (char*)sel_cols[i];
    }
}

/* ── CREATE TABLE ───────────────────────────────────────── */

static int exec_create(const ParsedStmt *st, char *errbuf, size_t esz) {
    pthread_rwlock_rdlock(&g_catalog.lock);
    TableEntry *exists = catalog_find(st->tbl_name);
    pthread_rwlock_unlock(&g_catalog.lock);
    if (exists) {
        snprintf(errbuf, esz, "Table '%s' already exists", st->tbl_name);
        return FLEXQL_ERROR;
    }

    Schema s;
    memset(&s, 0, sizeof(s));
    strncpy(s.name, st->tbl_name, MAX_NAME_LEN-1);
    s.ncols  = st->ncols;
    s.pk_col = -1;
    for (int i = 0; i < st->ncols; i++) {
        s.cols[i] = st->cols[i];
        if (st->cols[i].primary_key) s.pk_col = i;
    }

    /* Use pk_col from stmt */
    if (st->pk_col > 0) s.pk_col = st->pk_col;

    snprintf(s.data_file, sizeof(s.data_file), "data/tables/%s.dat", st->tbl_name);
    snprintf(s.idx_file,  sizeof(s.idx_file),  "data/indexes/%s.idx", st->tbl_name);

    /* Ensure directories exist */
    system("mkdir -p data/tables data/indexes data/wal");

    return catalog_add_table(&s);
}

/* ── INSERT ─────────────────────────────────────────────── */

static const char *skip_insert_ws(const char *p) {
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}

static bool starts_with_keyword(const char *p, const char *kw) {
    size_t n = strlen(kw);
    return strncasecmp(p, kw, n) == 0 &&
           (p[n] == '\0' || isspace((unsigned char)p[n]) || p[n] == ';' || p[n] == ',');
}

static int parse_insert_value(const char **pp, char *out, size_t out_sz,
                              char *errbuf, size_t esz) {
    const char *p = skip_insert_ws(*pp);
    size_t len = 0;

    if (*p == '\'' || *p == '"') {
        char quote = *p++;
        while (*p && *p != quote) {
            if (len + 1 >= out_sz) {
                snprintf(errbuf, esz, "INSERT value too large");
                return FLEXQL_ERROR;
            }
            out[len++] = *p++;
        }
        if (*p != quote) {
            snprintf(errbuf, esz, "Unterminated quoted value in INSERT");
            return FLEXQL_ERROR;
        }
        p++;
    } else {
        const char *start = p;
        while (*p && *p != ',' && *p != ')') p++;
        const char *end = p;
        while (end > start && isspace((unsigned char)end[-1])) end--;
        len = (size_t)(end - start);
        if (len == 0) {
            snprintf(errbuf, esz, "Empty INSERT value");
            return FLEXQL_ERROR;
        }
        if (len >= out_sz) {
            snprintf(errbuf, esz, "INSERT value too large");
            return FLEXQL_ERROR;
        }
        memcpy(out, start, len);
    }

    out[len] = '\0';
    *pp = p;
    return FLEXQL_OK;
}

static int insert_one_row_locked(TableEntry *te, const char **vals, int nvals,
                                 uint64_t expire_ts, char *errbuf, size_t esz) {
    Schema *s = &te->schema;
    if (nvals != s->ncols) {
        snprintf(errbuf, esz, "Column count mismatch: expected %d, got %d",
                 s->ncols, nvals);
        return FLEXQL_ERROR;
    }

    uint8_t rec[PAGE_SIZE];
    int rlen = row_encode(rec, sizeof(rec), nvals, vals, expire_ts);
    if (rlen < 0) {
        snprintf(errbuf, esz, "Row too large");
        return FLEXQL_ERROR;
    }

    PageID pid;
    uint16_t slot;
    int rc = heap_insert_record(te->heap, rec, (size_t)rlen, &pid, &slot);
    if (rc != FLEXQL_OK) {
        snprintf(errbuf, esz, "Insert failed");
        return FLEXQL_ERROR;
    }

    if (te->idx && s->pk_col >= 0 && s->pk_col < nvals) {
        BTreeKey k;
        ColType t = s->cols[s->pk_col].type;
        if (t == COL_INT || t == COL_DECIMAL)
            btree_key_from_int(&k, (int64_t)atoll(vals[s->pk_col]));
        else
            btree_key_from_str(&k, vals[s->pk_col]);
        BTreeVal bv = { .page_id = pid, .slot = slot };
        btree_insert(te->idx, &k, bv);
    }

    return FLEXQL_OK;
}

static int exec_insert(const ParsedStmt *st, char *errbuf, size_t esz) {
    pthread_rwlock_rdlock(&g_catalog.lock);
    TableEntry *te = catalog_find(st->tbl_name);
    pthread_rwlock_unlock(&g_catalog.lock);
    if (!te) {
        snprintf(errbuf, esz, "Table '%s' not found", st->tbl_name);
        return FLEXQL_ERROR;
    }

    const char *p = st->insert_values_sql[0] ? st->insert_values_sql : NULL;
    if (!p) {
        snprintf(errbuf, esz, "Missing INSERT values");
        return FLEXQL_ERROR;
    }

    pthread_mutex_lock(&te->row_lock);

    int inserted_rows = 0;
    while (1) {
        p = skip_insert_ws(p);
        if (*p == '\0') break;
        if (*p != '(') {
            snprintf(errbuf, esz, "Expected '(' in INSERT VALUES list");
            pthread_mutex_unlock(&te->row_lock);
            return FLEXQL_ERROR;
        }
        p++;

        char row_vals[MAX_COLS][MAX_VARCHAR_LEN];
        const char *val_ptrs[MAX_COLS];
        int row_nvals = 0;

        while (1) {
            if (row_nvals >= MAX_COLS) {
                snprintf(errbuf, esz, "Too many values in INSERT row");
                pthread_mutex_unlock(&te->row_lock);
                return FLEXQL_ERROR;
            }
            if (parse_insert_value(&p, row_vals[row_nvals], sizeof(row_vals[row_nvals]), errbuf, esz) != FLEXQL_OK) {
                pthread_mutex_unlock(&te->row_lock);
                return FLEXQL_ERROR;
            }
            val_ptrs[row_nvals] = row_vals[row_nvals];
            row_nvals++;

            p = skip_insert_ws(p);
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == ')') {
                p++;
                break;
            }
            snprintf(errbuf, esz, "Expected ',' or ')' in INSERT row");
            pthread_mutex_unlock(&te->row_lock);
            return FLEXQL_ERROR;
        }

        uint64_t expire_ts = 0;
        p = skip_insert_ws(p);
        if (starts_with_keyword(p, "EXPIRES")) {
            p = skip_insert_ws(p + 7);
            char *endptr = NULL;
            expire_ts = strtoull(p, &endptr, 10);
            if (endptr == p) {
                snprintf(errbuf, esz, "Expected timestamp after EXPIRES");
                pthread_mutex_unlock(&te->row_lock);
                return FLEXQL_ERROR;
            }
            p = endptr;
        } else if (inserted_rows == 0 && st->expire_ts != 0) {
            expire_ts = st->expire_ts;
        }

        if (insert_one_row_locked(te, val_ptrs, row_nvals, expire_ts, errbuf, esz) != FLEXQL_OK) {
            pthread_mutex_unlock(&te->row_lock);
            return FLEXQL_ERROR;
        }
        inserted_rows++;

        p = skip_insert_ws(p);
        if (*p == ';') {
            p = skip_insert_ws(p + 1);
            if (*p != '\0') {
                snprintf(errbuf, esz, "Unexpected trailing tokens after INSERT");
                pthread_mutex_unlock(&te->row_lock);
                return FLEXQL_ERROR;
            }
            break;
        }
        if (*p == '\0') break;
        if (*p != ',') {
            snprintf(errbuf, esz, "Expected ',' between INSERT rows");
            pthread_mutex_unlock(&te->row_lock);
            return FLEXQL_ERROR;
        }
        p++;
    }

    pthread_mutex_unlock(&te->row_lock);
    if (inserted_rows == 0) {
        snprintf(errbuf, esz, "INSERT statement contained no rows");
        return FLEXQL_ERROR;
    }
    return FLEXQL_OK;
}

/* ── Full table scan ─────────────────────────────────────── */

typedef struct {
    RowCallback cb;
    void       *arg;
    const Schema *schema;
    const ParsedStmt *stmt;
    int         aborted;
} ScanCtx;

static int scan_table(TableEntry *te, const ParsedStmt *st,
                      RowCallback cb, void *arg, char *errbuf, size_t esz) {
    (void)errbuf; (void)esz;
    Schema *s  = &te->schema;
    HeapFile *hf = te->heap;

    /* Column-name arrays (pointers into schema) */
    char *cnames[MAX_COLS];
    build_colnames(s, st->nsel_cols, (const char(*)[MAX_NAME_LEN])st->sel_cols,
                   st->sel_mode, cnames);
    int out_ncols = (st->sel_mode == SELECT_STAR) ? s->ncols : st->nsel_cols;

    /* WHERE column index */
    int where_ci = -1;
    if (st->has_where)
        where_ci = find_col(s, st->where.col);

    /* Scan all pages — use buffer pool for hot-page caching */
    for (uint32_t pid = 1; pid < hf->n_pages; pid++) {
        Page *pgp = bp_fetch(hf, pid);
        if (!pgp) continue;                        /* fallback: cold read */
        Page pg = *pgp;                            /* copy out before unpin */
        bp_unpin(hf, pid, false);
        PageHeader *ph = (PageHeader *)pg.data;
        Slot *slots = (Slot *)(pg.data + sizeof(PageHeader));

        for (int si = 0; si < (int)ph->nslots; si++) {
            if (slots[si].length == SLOT_DELETED) continue;

            char *values[MAX_COLS] = {NULL};
            int nc = read_row(hf, pid, (uint16_t)si, values, MAX_COLS);
            if (nc < 0) continue;

            /* WHERE filter */
            if (st->has_where && where_ci >= 0 && where_ci < nc) {
                ColType ct = (where_ci < s->ncols) ? s->cols[where_ci].type : COL_VARCHAR;
                if (!where_match(values[where_ci], st->where.op, st->where.val, ct)) {
                    free_values(values, nc);
                    continue;
                }
            }

            /* Build output row */
            char *out_vals[MAX_COLS];
            char *out_cnames[MAX_COLS];
            if (st->sel_mode == SELECT_STAR) {
                for (int i = 0; i < nc; i++) { out_vals[i] = values[i]; out_cnames[i] = cnames[i]; }
            } else {
                for (int i = 0; i < st->nsel_cols; i++) {
                    int ci = find_col(s, st->sel_cols[i]);
                    out_vals[i]   = (ci >= 0 && ci < nc) ? values[ci] : (char*)"NULL";
                    out_cnames[i] = cnames[i];
                }
            }

            if (cb) {
                int r = cb(arg, out_ncols, out_vals, out_cnames);
                if (r) { free_values(values, nc); return FLEXQL_OK; }
            }
            free_values(values, nc);
        }
    }
    return FLEXQL_OK;
}

/* ── Index lookup (WHERE on PK column) ─────────────────── */

static int index_lookup(TableEntry *te, const ParsedStmt *st,
                         RowCallback cb, void *arg) {
    Schema *s = &te->schema;
    BTreeKey k;
    ColType t = s->cols[s->pk_col].type;
    if (t == COL_INT || t == COL_DECIMAL)
        btree_key_from_int(&k, (int64_t)atoll(st->where.val));
    else
        btree_key_from_str(&k, st->where.val);

    BTreeVal bv;
    if (btree_lookup(te->idx, &k, &bv) != FLEXQL_OK) return FLEXQL_OK;

    char *values[MAX_COLS] = {NULL};
    int nc = read_row(te->heap, bv.page_id, bv.slot, values, MAX_COLS);
    if (nc < 0) return FLEXQL_OK;

    char *cnames[MAX_COLS];
    build_colnames(s, st->nsel_cols, (const char(*)[MAX_NAME_LEN])st->sel_cols,
                   st->sel_mode, cnames);
    int out_ncols = (st->sel_mode == SELECT_STAR) ? s->ncols : st->nsel_cols;

    char *out_vals[MAX_COLS];
    if (st->sel_mode == SELECT_STAR) {
        for (int i = 0; i < nc; i++) out_vals[i] = values[i];
    } else {
        for (int i = 0; i < st->nsel_cols; i++) {
            int ci = find_col(s, st->sel_cols[i]);
            out_vals[i] = (ci >= 0 && ci < nc) ? values[ci] : (char*)"NULL";
        }
    }
    if (cb) cb(arg, out_ncols, out_vals, cnames);
    free_values(values, nc);
    return FLEXQL_OK;
}

static int exec_catalog_select(const ParsedStmt *st, RowCallback cb, void *arg,
                               char *errbuf, size_t esz) {
    static char catalog_col[] = "table_name";
    char *colnames[] = { catalog_col };

    if (st->sel_mode == SELECT_COLS) {
        for (int i = 0; i < st->nsel_cols; i++) {
            if (strcasecmp(st->sel_cols[i], catalog_col) != 0) {
                snprintf(errbuf, esz, "Unknown column '%s'", st->sel_cols[i]);
                return FLEXQL_ERROR;
            }
        }
    }
    if (st->has_where) {
        if (strcasecmp(st->where.col, catalog_col) != 0) {
            snprintf(errbuf, esz, "Unknown column '%s'", st->where.col);
            return FLEXQL_ERROR;
        }
    }

    pthread_rwlock_rdlock(&g_catalog.lock);
    for (int i = 0; i < g_catalog.ntables; i++) {
        char *values[] = { g_catalog.tables[i].schema.name };
        if (st->has_where &&
            !where_match(values[0], st->where.op, st->where.val, COL_VARCHAR)) {
            continue;
        }
        if (cb) {
            int r = cb(arg, 1, values, colnames);
            if (r) {
                pthread_rwlock_unlock(&g_catalog.lock);
                return FLEXQL_OK;
            }
        }
    }
    pthread_rwlock_unlock(&g_catalog.lock);
    return FLEXQL_OK;
}

/* ── INNER JOIN (cross-join with filter) ────────────────── */

static int exec_join(const ParsedStmt *st, RowCallback cb, void *arg,
                     char *errbuf, size_t esz) {
    pthread_rwlock_rdlock(&g_catalog.lock);
    TableEntry *ta = catalog_find(st->tbl_name);
    TableEntry *tb = catalog_find(st->join.table_b);
    pthread_rwlock_unlock(&g_catalog.lock);

    if (!ta) { snprintf(errbuf, esz, "Table '%s' not found", st->tbl_name); return FLEXQL_ERROR; }
    if (!tb) { snprintf(errbuf, esz, "Table '%s' not found", st->join.table_b); return FLEXQL_ERROR; }

    Schema *sa = &ta->schema, *sb = &tb->schema;

    /* Column indices for join condition */
    char col_a_name[MAX_NAME_LEN], col_b_name[MAX_NAME_LEN];
    split_table_col_s(st->join.col_a, col_a_name);
    split_table_col_s(st->join.col_b, col_b_name);
    int cia = find_col(sa, col_a_name);
    int cib = find_col(sb, col_b_name);

    /* Combined column names */
    int total_cols = sa->ncols + sb->ncols;
    char *cnames[MAX_COLS * 2];
    for (int i = 0; i < sa->ncols; i++) cnames[i]             = sa->cols[i].name;
    for (int i = 0; i < sb->ncols; i++) cnames[sa->ncols + i] = sb->cols[i].name;

    int proj_cols = (st->sel_mode == SELECT_STAR) ? total_cols : st->nsel_cols;
    int proj_idx[MAX_COLS];
    bool proj_from_b[MAX_COLS];
    const char *proj_names[MAX_COLS];
    if (st->sel_mode == SELECT_COLS) {
        for (int i = 0; i < st->nsel_cols; i++) {
            proj_idx[i] = resolve_join_col(st, sa, sb, st->sel_cols[i], &proj_from_b[i]);
            if (proj_idx[i] < 0) {
                snprintf(errbuf, esz, "Unknown column '%s'", st->sel_cols[i]);
                return FLEXQL_ERROR;
            }
            proj_names[i] = st->sel_cols[i];
        }
    }

    /* WHERE setup */
    int where_ci = -1;
    if (st->has_where) {
        /* Try table A first, then B */
        where_ci = find_col(sa, st->where.col);
        if (where_ci < 0) {
            int ci_b = find_col(sb, st->where.col);
            if (ci_b >= 0) where_ci = sa->ncols + ci_b;
        }
    }

    /* Nested-loop cross join */
    for (uint32_t pa = 1; pa < ta->heap->n_pages; pa++) {
        Page pga; if (heap_read_page(ta->heap, pa, &pga) != FLEXQL_OK) continue;
        PageHeader *pha = (PageHeader *)pga.data;
        Slot *sa_slots  = (Slot *)(pga.data + sizeof(PageHeader));

        for (int sia = 0; sia < (int)pha->nslots; sia++) {
            if (sa_slots[sia].length == SLOT_DELETED) continue;
            char *va[MAX_COLS] = {NULL};
            int nca = read_row(ta->heap, pa, (uint16_t)sia, va, MAX_COLS);
            if (nca < 0) continue;

            for (uint32_t pb = 1; pb < tb->heap->n_pages; pb++) {
                Page pgb; if (heap_read_page(tb->heap, pb, &pgb) != FLEXQL_OK) continue;
                PageHeader *phb = (PageHeader *)pgb.data;
                Slot *sb_slots  = (Slot *)(pgb.data + sizeof(PageHeader));

                for (int sib = 0; sib < (int)phb->nslots; sib++) {
                    if (sb_slots[sib].length == SLOT_DELETED) continue;
                    char *vb[MAX_COLS] = {NULL};
                    int ncb = read_row(tb->heap, pb, (uint16_t)sib, vb, MAX_COLS);
                    if (ncb < 0) continue;

                    /* Join filter (INNER JOIN ON) */
                    bool match = (cia >= 0 && cib >= 0 &&
                                  strcmp(va[cia], vb[cib]) == 0);
                    if (!match) { free_values(vb, ncb); continue; }

                    /* Build combined row */
                    char *out[MAX_COLS * 2];
                    for (int i = 0; i < nca; i++) out[i] = va[i];
                    for (int i = 0; i < ncb; i++) out[nca+i] = vb[i];

                    char *proj_vals[MAX_COLS * 2];
                    char *proj_cnames[MAX_COLS * 2];
                    if (st->sel_mode == SELECT_STAR) {
                        for (int i = 0; i < total_cols; i++) {
                            proj_vals[i] = out[i];
                            proj_cnames[i] = cnames[i];
                        }
                    } else {
                        for (int i = 0; i < st->nsel_cols; i++) {
                            proj_vals[i] = proj_from_b[i] ? vb[proj_idx[i]] : va[proj_idx[i]];
                            proj_cnames[i] = (char *)proj_names[i];
                        }
                    }

                    /* WHERE on combined */
                    if (st->has_where && where_ci >= 0 && where_ci < total_cols) {
                        ColType ct = (where_ci < sa->ncols)
                            ? sa->cols[where_ci].type
                            : sb->cols[where_ci - sa->ncols].type;
                        if (!where_match(out[where_ci], st->where.op, st->where.val, ct)) {
                            free_values(vb, ncb);
                            continue;
                        }
                    }

                    if (cb) {
                        int r = cb(arg, proj_cols, proj_vals, proj_cnames);
                        free_values(vb, ncb);
                        if (r) { free_values(va, nca); return FLEXQL_OK; }
                    } else {
                        free_values(vb, ncb);
                    }
                }
            }
            free_values(va, nca);
        }
    }
    return FLEXQL_OK;
}

/* Utility: split "table.col" → column part */
static void split_table_col_s(const char *s, char *col_out) {
    const char *dot = strchr(s, '.');
    if (dot) strncpy(col_out, dot+1, MAX_NAME_LEN-1);
    else      strncpy(col_out, s, MAX_NAME_LEN-1);
}

/* ── SELECT ─────────────────────────────────────────────── */

static int exec_select(const ParsedStmt *st, RowCallback cb, void *arg,
                       char *errbuf, size_t esz) {
    if (st->has_join) return exec_join(st, cb, arg, errbuf, esz);
    if (strcasecmp(st->tbl_name, "__CATALOG__") == 0)
        return exec_catalog_select(st, cb, arg, errbuf, esz);

    pthread_rwlock_rdlock(&g_catalog.lock);
    TableEntry *te = catalog_find(st->tbl_name);
    pthread_rwlock_unlock(&g_catalog.lock);
    if (!te) {
        snprintf(errbuf, esz, "Table '%s' not found", st->tbl_name);
        return FLEXQL_ERROR;
    }

    if (st->sel_mode == SELECT_COLS) {
        for (int i = 0; i < st->nsel_cols; i++) {
            if (find_col(&te->schema, st->sel_cols[i]) < 0) {
                snprintf(errbuf, esz, "Unknown column '%s'", st->sel_cols[i]);
                return FLEXQL_ERROR;
            }
        }
    }
    if (st->has_where && find_col(&te->schema, st->where.col) < 0) {
        snprintf(errbuf, esz, "Unknown column '%s'", st->where.col);
        return FLEXQL_ERROR;
    }

    /* Use index if WHERE is on PK column and op is '=' */
    if (st->has_where && te->idx && te->schema.pk_col >= 0 &&
        strcasecmp(st->where.col, te->schema.cols[te->schema.pk_col].name) == 0 &&
        strcmp(st->where.op, "=") == 0) {
        return index_lookup(te, st, cb, arg);
    }

    return scan_table(te, st, cb, arg, errbuf, esz);
}

/* ── Main dispatch ──────────────────────────────────────── */

int exec_stmt(const ParsedStmt *stmt, RowCallback cb, void *arg,
              char *errbuf, size_t errbuf_sz) {
    switch (stmt->type) {
    case STMT_CREATE_TABLE: return exec_create(stmt, errbuf, errbuf_sz);
    case STMT_INSERT:       return exec_insert(stmt, errbuf, errbuf_sz);
    case STMT_SELECT:       return exec_select(stmt, cb, arg, errbuf, errbuf_sz);
    case STMT_EXIT:         return FLEXQL_OK;
    default:
        snprintf(errbuf, errbuf_sz, "Unsupported statement type");
        return FLEXQL_ERROR;
    }
}
