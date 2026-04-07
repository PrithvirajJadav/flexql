/*
 * btree.c — B+ tree primary-key index (disk-based, page-sized nodes).
 *
 * Design inspired by CMU 15-445 B+ tree:
 *  - Fixed KEY_SLOT-byte key slots per node.
 *  - Leaf nodes store sorted (key, BTreeVal) pairs.
 *  - Internal nodes store n keys + n+1 child PageIDs.
 *  - Leaf siblings doubly-linked (next_pid) for range scans.
 *  - Insert walks down recording a path stack, then propagates splits up.
 *  - One rwlock: concurrent reads, exclusive writes.
 */
#include "index/btree.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>

/* ── Capacity ───────────────────────────────────────────── */
#define KEY_SLOT   ((int)(KEY_MAX_LEN + 2))
#define VAL_SIZE   ((int)sizeof(BTreeVal))
#define HDR_SIZE   ((int)sizeof(BTreeNodeHeader))

#define LEAF_CAP   ((PAGE_SIZE - HDR_SIZE) / (KEY_SLOT + VAL_SIZE))
#define INT_CAP    ((PAGE_SIZE - HDR_SIZE - 4) / (KEY_SLOT + 4))

/* ── Key encode/decode/compare ──────────────────────────── */
static void key_enc(uint8_t *s, const BTreeKey *k) {
    uint16_t l = k->len < KEY_MAX_LEN ? k->len : KEY_MAX_LEN;
    memcpy(s, &l, 2); memcpy(s+2, k->data, l);
}
static void key_dec(const uint8_t *s, BTreeKey *k) {
    memcpy(&k->len, s, 2);
    if (k->len > KEY_MAX_LEN) k->len = KEY_MAX_LEN;
    memcpy(k->data, s+2, k->len);
}
static int key_cmp(const BTreeKey *a, const BTreeKey *b) {
    int mn = a->len < b->len ? a->len : b->len;
    int r  = memcmp(a->data, b->data, (size_t)mn);
    return r ? r : (int)a->len - (int)b->len;
}

/* ── Node accessors ─────────────────────────────────────── */
static BTreeNodeHeader *nhdr(Page *p) { return (BTreeNodeHeader *)p->data; }

/* Leaf key/val slot i */
static uint8_t *lk(Page *p, int i) {
    return p->data + HDR_SIZE + i * KEY_SLOT;
}
static uint8_t *lv(Page *p, int i) {
    return p->data + HDR_SIZE + LEAF_CAP * KEY_SLOT + i * VAL_SIZE;
}

/* Internal key slot i */
static uint8_t *ik(Page *p, int i) {
    return p->data + HDR_SIZE + i * KEY_SLOT;
}
/* Internal child pointer i */
static uint32_t ic_get(Page *p, int i) {
    uint32_t v;
    memcpy(&v, p->data + HDR_SIZE + INT_CAP * KEY_SLOT + i * 4, 4);
    return v;
}
static void ic_set(Page *p, int i, uint32_t pid) {
    memcpy(p->data + HDR_SIZE + INT_CAP * KEY_SLOT + i * 4, &pid, 4);
}

/* ── Binary searches ────────────────────────────────────── */
/* Leaf: first i where key[i] >= target */
static int leaf_lb(Page *p, const BTreeKey *t) {
    int lo = 0, hi = (int)nhdr(p)->nkeys;
    while (lo < hi) {
        int m = (lo+hi)/2;
        BTreeKey mk; key_dec(lk(p,m), &mk);
        (key_cmp(&mk, t) < 0) ? (lo = m+1) : (hi = m);
    }
    return lo;
}
/* Internal: child index to follow */
static int int_ci(Page *p, const BTreeKey *t) {
    int lo = 0, hi = (int)nhdr(p)->nkeys;
    while (lo < hi) {
        int m = (lo+hi)/2;
        BTreeKey mk; key_dec(ik(p,m), &mk);
        (key_cmp(&mk, t) <= 0) ? (lo = m+1) : (hi = m);
    }
    return lo;
}

/* ── Raw page I/O ───────────────────────────────────────── */
static int node_rd(BTreeIndex *idx, PageID pid, Page *p) {
    return (pread(idx->fd, p->data, PAGE_SIZE,
                  (off_t)pid*PAGE_SIZE) == PAGE_SIZE) ? FLEXQL_OK : FLEXQL_ERROR;
}
static int node_wr(BTreeIndex *idx, PageID pid, const Page *p) {
    return (pwrite(idx->fd, p->data, PAGE_SIZE,
                   (off_t)pid*PAGE_SIZE) == PAGE_SIZE) ? FLEXQL_OK : FLEXQL_ERROR;
}
static PageID node_alloc(BTreeIndex *idx) {
    PageID pid = idx->n_pages++;
    Page p; memset(&p, 0, PAGE_SIZE);
    node_wr(idx, pid, &p);
    return pid;
}

/* ── Open / close ───────────────────────────────────────── */
BTreeIndex *btree_open(const char *path) {
    BTreeIndex *idx = calloc(1, sizeof(BTreeIndex));
    if (!idx) return NULL;
    strncpy(idx->path, path, sizeof(idx->path)-1);
    pthread_rwlock_init(&idx->rwlock, NULL);
    idx->fd = open(path, O_RDWR|O_CREAT, 0644);
    if (idx->fd < 0) { free(idx); return NULL; }
    struct stat st; fstat(idx->fd, &st);
    if (st.st_size == 0) {
        idx->n_pages  = 0;
        idx->root_pid = node_alloc(idx);
        Page p; memset(&p, 0, PAGE_SIZE);
        BTreeNodeHeader *h = nhdr(&p);
        h->magic=BTREE_MAGIC; h->is_leaf=1; h->nkeys=0;
        h->parent_pid=h->next_pid=h->prev_pid=INVALID_PAGE;
        node_wr(idx, idx->root_pid, &p);
    } else {
        idx->n_pages  = (uint32_t)(st.st_size / PAGE_SIZE);
        idx->root_pid = 0;
    }
    return idx;
}
void btree_close(BTreeIndex *idx) {
    if (!idx) return;
    fsync(idx->fd); close(idx->fd);
    pthread_rwlock_destroy(&idx->rwlock); free(idx);
}

/* ── Key helpers ────────────────────────────────────────── */
void btree_key_from_int(BTreeKey *k, int64_t v) {
    uint64_t u = (uint64_t)v ^ 0x8000000000000000ULL;
    k->len=8;
    for (int i=0;i<8;i++) k->data[i]=(uint8_t)(u>>((7-i)*8));
}
void btree_key_from_str(BTreeKey *k, const char *s) {
    size_t l=strlen(s); if(l>KEY_MAX_LEN) l=KEY_MAX_LEN;
    k->len=(uint16_t)l; memcpy(k->data,s,l);
}

/* ── Lookup ─────────────────────────────────────────────── */
int btree_lookup(BTreeIndex *idx, const BTreeKey *key, BTreeVal *val) {
    pthread_rwlock_rdlock(&idx->rwlock);
    PageID pid=idx->root_pid; int rc=FLEXQL_ERROR;
    for (int d=0;d<64;d++) {
        Page p; if(node_rd(idx,pid,&p)!=FLEXQL_OK) break;
        if (nhdr(&p)->is_leaf) {
            int i=leaf_lb(&p,key);
            if (i<(int)nhdr(&p)->nkeys) {
                BTreeKey k; key_dec(lk(&p,i),&k);
                if (key_cmp(&k,key)==0) { memcpy(val,lv(&p,i),(size_t)VAL_SIZE); rc=FLEXQL_OK; }
            }
            break;
        }
        pid=ic_get(&p, int_ci(&p,key));
    }
    pthread_rwlock_unlock(&idx->rwlock);
    return rc;
}

/* ── Leaf split ─────────────────────────────────────────── */
/*
 * Insert (ins_key,ins_val) at ins_pos into the full leaf at pid.
 * Splits into (pid=left, new_right).
 * *push_up = first key of new right leaf (separator to promote).
 */
static PageID leaf_split(BTreeIndex *idx, PageID pid, Page *lp,
                          int ins_pos, const BTreeKey *ins_key, BTreeVal ins_val,
                          BTreeKey *push_up) {
    int total = LEAF_CAP + 1;
    uint8_t *tk = malloc((size_t)(total * KEY_SLOT));
    uint8_t *tv = malloc((size_t)(total * VAL_SIZE));

    /* Build sorted merged array */
    int src=0;
    for (int dst=0; dst<total; dst++) {
        if (dst == ins_pos) {
            key_enc(tk + dst*KEY_SLOT, ins_key);
            memcpy(tv + dst*VAL_SIZE, &ins_val, (size_t)VAL_SIZE);
        } else {
            memcpy(tk + dst*KEY_SLOT, lk(lp,src), (size_t)KEY_SLOT);
            memcpy(tv + dst*VAL_SIZE, lv(lp,src), (size_t)VAL_SIZE);
            src++;
        }
    }

    int half = total / 2;

    /* Refill left */
    nhdr(lp)->nkeys = (uint32_t)half;
    for (int i=0;i<half;i++) {
        memcpy(lk(lp,i), tk+i*KEY_SLOT, (size_t)KEY_SLOT);
        memcpy(lv(lp,i), tv+i*VAL_SIZE, (size_t)VAL_SIZE);
    }

    /* Build right */
    PageID rpid = node_alloc(idx);
    Page rp; memset(&rp,0,PAGE_SIZE);
    BTreeNodeHeader *rh = nhdr(&rp);
    rh->magic=BTREE_MAGIC; rh->is_leaf=1;
    rh->nkeys=(uint32_t)(total-half);
    rh->prev_pid=pid; rh->next_pid=nhdr(lp)->next_pid;
    nhdr(lp)->next_pid=rpid;
    for (int i=0;i<(int)rh->nkeys;i++) {
        memcpy(lk(&rp,i), tk+(half+i)*KEY_SLOT, (size_t)KEY_SLOT);
        memcpy(lv(&rp,i), tv+(half+i)*VAL_SIZE, (size_t)VAL_SIZE);
    }
    key_dec(lk(&rp,0), push_up);

    free(tk); free(tv);
    node_wr(idx, rpid, &rp);
    node_wr(idx, pid,  lp);

    /* Fix right sibling's prev */
    if (rh->next_pid != INVALID_PAGE) {
        Page sib; node_rd(idx, rh->next_pid, &sib);
        nhdr(&sib)->prev_pid=rpid;
        node_wr(idx, rh->next_pid, &sib);
    }
    return rpid;
}

/* ── Internal split ─────────────────────────────────────── */
static PageID int_split(BTreeIndex *idx, PageID pid, Page *lp,
                         int ins_pos, const BTreeKey *ins_key, uint32_t ins_right,
                         BTreeKey *push_up) {
    int total = INT_CAP + 1;
    uint8_t  *tk = malloc((size_t)(total * KEY_SLOT));
    uint32_t *tc = malloc((size_t)((total+1) * 4));

    /* Build merged key+child arrays */
    tc[0] = ic_get(lp, 0);
    int src=0;
    for (int dst=0; dst<total; dst++) {
        if (dst == ins_pos) {
            key_enc(tk + dst*KEY_SLOT, ins_key);
            tc[dst+1] = ins_right;
        } else {
            memcpy(tk + dst*KEY_SLOT, ik(lp,src), (size_t)KEY_SLOT);
            tc[dst+1] = ic_get(lp, src+1);
            src++;
        }
    }

    int mid = total / 2;
    key_dec(tk + mid*KEY_SLOT, push_up);  /* promoted key */

    /* Left: keys [0,mid), children [0,mid] */
    nhdr(lp)->nkeys=(uint32_t)mid;
    for (int i=0;i<mid;i++) memcpy(ik(lp,i), tk+i*KEY_SLOT, (size_t)KEY_SLOT);
    for (int i=0;i<=mid;i++) ic_set(lp, i, tc[i]);

    /* Right: keys [mid+1,total), children [mid+1,total] */
    PageID rpid=node_alloc(idx);
    Page rp; memset(&rp,0,PAGE_SIZE);
    BTreeNodeHeader *rh=nhdr(&rp);
    rh->magic=BTREE_MAGIC; rh->is_leaf=0;
    rh->nkeys=(uint32_t)(total-mid-1);
    for (int i=0;i<(int)rh->nkeys;i++)
        memcpy(ik(&rp,i), tk+(mid+1+i)*KEY_SLOT, (size_t)KEY_SLOT);
    for (int i=0;i<=(int)rh->nkeys;i++)
        ic_set(&rp, i, tc[mid+1+i]);

    free(tk); free(tc);
    node_wr(idx, rpid, &rp);
    node_wr(idx, pid,  lp);
    return rpid;
}

/* ── Insert ─────────────────────────────────────────────── */
int btree_insert(BTreeIndex *idx, const BTreeKey *key, BTreeVal val) {
    pthread_rwlock_wrlock(&idx->rwlock);
    #define MAX_DEPTH 64
    PageID path_pid[MAX_DEPTH];
    int    path_pos[MAX_DEPTH];
    int    depth = 0;
    PageID pid   = idx->root_pid;

    /* Walk down, record path */
    for (;;) {
        Page p; node_rd(idx, pid, &p);
        if (nhdr(&p)->is_leaf) break;
        int ci = int_ci(&p, key);
        if (depth < MAX_DEPTH) { path_pid[depth]=pid; path_pos[depth]=ci; depth++; }
        pid = ic_get(&p, ci);
    }

    /* Insert into leaf */
    Page lp; node_rd(idx, pid, &lp);
    int pos = leaf_lb(&lp, key);

    /* Duplicate check */
    if (pos < (int)nhdr(&lp)->nkeys) {
        BTreeKey ek; key_dec(lk(&lp,pos), &ek);
        if (key_cmp(&ek, key)==0) {
            pthread_rwlock_unlock(&idx->rwlock);
            return FLEXQL_OK;
        }
    }

    BTreeKey push_key;
    uint32_t push_right = INVALID_PAGE;

    if ((int)nhdr(&lp)->nkeys < LEAF_CAP) {
        /* Simple insert */
        int n = (int)nhdr(&lp)->nkeys;
        for (int i=n;i>pos;i--) {
            memcpy(lk(&lp,i), lk(&lp,i-1), (size_t)KEY_SLOT);
            memcpy(lv(&lp,i), lv(&lp,i-1), (size_t)VAL_SIZE);
        }
        key_enc(lk(&lp,pos), key);
        memcpy(lv(&lp,pos), &val, (size_t)VAL_SIZE);
        nhdr(&lp)->nkeys++;
        node_wr(idx, pid, &lp);
        pthread_rwlock_unlock(&idx->rwlock);
        return FLEXQL_OK;
    }

    /* Leaf split */
    push_right = leaf_split(idx, pid, &lp, pos, key, val, &push_key);

    /* Propagate splits up the path */
    for (int d=depth-1; d>=0 && push_right!=INVALID_PAGE; d--) {
        PageID ppid = path_pid[d];
        int    ppos = path_pos[d];
        Page   pp; node_rd(idx, ppid, &pp);

        if ((int)nhdr(&pp)->nkeys < INT_CAP) {
            /* Room in internal node */
            int n=(int)nhdr(&pp)->nkeys;
            for (int i=n;i>ppos;i--) {
                memcpy(ik(&pp,i), ik(&pp,i-1), (size_t)KEY_SLOT);
                ic_set(&pp, i+1, ic_get(&pp, i));
            }
            key_enc(ik(&pp,ppos), &push_key);
            ic_set(&pp, ppos+1, push_right);
            nhdr(&pp)->nkeys++;
            node_wr(idx, ppid, &pp);
            push_right = INVALID_PAGE;
        } else {
            BTreeKey new_push;
            push_right = int_split(idx, ppid, &pp, ppos, &push_key, push_right, &new_push);
            push_key   = new_push;
        }
    }

    /* Need a new root */
    if (push_right != INVALID_PAGE) {
        PageID nr = node_alloc(idx);
        Page   rp; memset(&rp,0,PAGE_SIZE);
        BTreeNodeHeader *rh=nhdr(&rp);
        rh->magic=BTREE_MAGIC; rh->is_leaf=0; rh->nkeys=1;
        key_enc(ik(&rp,0), &push_key);
        ic_set(&rp, 0, idx->root_pid);
        ic_set(&rp, 1, push_right);
        node_wr(idx, nr, &rp);
        idx->root_pid = nr;
    }
    pthread_rwlock_unlock(&idx->rwlock);
    return FLEXQL_OK;
}

/* ── Delete ─────────────────────────────────────────────── */
int btree_delete(BTreeIndex *idx, const BTreeKey *key) {
    pthread_rwlock_wrlock(&idx->rwlock);
    PageID pid=idx->root_pid;
    for (int d=0;d<64;d++) {
        Page p; node_rd(idx,pid,&p);
        BTreeNodeHeader *h=nhdr(&p);
        if (h->is_leaf) {
            int i=leaf_lb(&p,key);
            if (i<(int)h->nkeys) {
                BTreeKey k; key_dec(lk(&p,i),&k);
                if (key_cmp(&k,key)==0) {
                    int n=(int)h->nkeys;
                    for (int j=i;j<n-1;j++) {
                        memcpy(lk(&p,j),lk(&p,j+1),(size_t)KEY_SLOT);
                        memcpy(lv(&p,j),lv(&p,j+1),(size_t)VAL_SIZE);
                    }
                    h->nkeys--; node_wr(idx,pid,&p);
                }
            }
            break;
        }
        pid=ic_get(&p, int_ci(&p,key));
    }
    pthread_rwlock_unlock(&idx->rwlock);
    return FLEXQL_OK;
}

/* ── Range scan ─────────────────────────────────────────── */
int btree_range(BTreeIndex *idx,
                const BTreeKey *lo, const BTreeKey *hi,
                int (*cb)(const BTreeKey *, BTreeVal, void *), void *arg) {
    pthread_rwlock_rdlock(&idx->rwlock);
    PageID pid=idx->root_pid;
    /* Descend to leftmost leaf */
    for (;;) {
        Page p; node_rd(idx,pid,&p);
        if (nhdr(&p)->is_leaf) break;
        pid=ic_get(&p, lo ? int_ci(&p,lo) : 0);
    }
    /* Scan chain */
    while (pid!=INVALID_PAGE) {
        Page p; node_rd(idx,pid,&p);
        BTreeNodeHeader *h=nhdr(&p);
        int start = lo ? leaf_lb(&p,lo) : 0;
        for (int i=start;i<(int)h->nkeys;i++) {
            BTreeKey k; key_dec(lk(&p,i),&k);
            if (hi && key_cmp(&k,hi)>0) goto done;
            BTreeVal v; memcpy(&v,lv(&p,i),(size_t)VAL_SIZE);
            if (cb(&k,v,arg)) goto done;
        }
        pid=h->next_pid;
    }
done:
    pthread_rwlock_unlock(&idx->rwlock);
    return FLEXQL_OK;
}
