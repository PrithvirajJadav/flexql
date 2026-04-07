/*
 * test_all.c — FlexQL unit + integration tests
 *
 * Compile with the server-side sources (no network):
 *   gcc -std=c11 -Iinclude -D_GNU_SOURCE \
 *       tests/test_all.c \
 *       src/storage/storage.c src/storage/catalog.c \
 *       src/cache/buffer_pool.c src/index/btree.c \
 *       src/parser/parser.c src/query/executor.c \
 *       src/network/protocol.c \
 *       -lpthread -o bin/test_all
 *
 * Or: make test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>

#include "common/common.h"
#include "storage/storage.h"
#include "storage/catalog.h"
#include "cache/buffer_pool.h"
#include "index/btree.h"
#include "parser/parser.h"
#include "query/executor.h"

/* ── Test harness ───────────────────────────────────────── */

static int tests_run  = 0;
static int tests_fail = 0;

#define TEST(name) do { \
    printf("  %-50s", name); tests_run++; } while(0)
#define PASS() printf("PASS\n")
#define FAIL(msg) do { printf("FAIL — %s\n", msg); tests_fail++; } while(0)
#define ASSERT_EQ(a,b,msg) do { \
    if ((a)!=(b)) { FAIL(msg); return; } } while(0)
#define ASSERT_STR(a,b,msg) do { \
    if (strcmp((a),(b))!=0) { FAIL(msg); return; } } while(0)

/* ── Test: row encoding / decoding ─────────────────────── */

static void test_row_encode_decode(void) {
    TEST("row encode/decode round-trip");
    const char *vals[] = {"42", "Alice", "3.14", "hello world"};
    uint8_t buf[4096];
    int n = row_encode(buf, sizeof(buf), 4, vals, 12345ULL);
    if (n < 0) { FAIL("encode returned -1"); return; }

    char *out[8] = {NULL};
    uint64_t ts;
    int nc = row_decode(buf, (size_t)n, 8, out, &ts);
    ASSERT_EQ(nc, 4, "ncols");
    ASSERT_STR(out[0], "42",          "col0");
    ASSERT_STR(out[1], "Alice",       "col1");
    ASSERT_STR(out[2], "3.14",        "col2");
    ASSERT_STR(out[3], "hello world", "col3");
    ASSERT_EQ((int)ts, 12345,         "expire_ts");
    for (int i = 0; i < nc; i++) free(out[i]);
    PASS();
}

/* ── Test: heap file insert/fetch ───────────────────────── */

static void test_heap_insert_fetch(void) {
    TEST("heap file insert + fetch");
    system("rm -f /tmp/flexql_test.dat");
    HeapFile *hf = heap_open("/tmp/flexql_test.dat");
    if (!hf) { FAIL("heap_open"); return; }

    const char *vals[] = {"1", "Bob"};
    uint8_t rec[4096];
    int rlen = row_encode(rec, sizeof(rec), 2, vals, 0);
    ASSERT_EQ(rlen > 0, 1, "encode");

    PageID pid; uint16_t slot;
    int rc = heap_insert_record(hf, rec, (size_t)rlen, &pid, &slot);
    ASSERT_EQ(rc, FLEXQL_OK, "insert");

    uint8_t rbuf[4096];
    int got = heap_fetch_record(hf, pid, slot, rbuf, sizeof(rbuf));
    ASSERT_EQ(got, rlen, "fetch length");
    ASSERT_EQ(memcmp(rec, rbuf, (size_t)rlen), 0, "fetch content");

    heap_close(hf);
    unlink("/tmp/flexql_test.dat");
    PASS();
}

/* ── Test: B+ tree insert/lookup ────────────────────────── */

static void test_btree_basic(void) {
    TEST("B+ tree insert + lookup");
    system("rm -f /tmp/flexql_test.idx");
    BTreeIndex *idx = btree_open("/tmp/flexql_test.idx");
    if (!idx) { FAIL("btree_open"); return; }

    for (int i = 1; i <= 200; i++) {
        BTreeKey k;
        btree_key_from_int(&k, i);
        BTreeVal v = { .page_id = (uint32_t)i, .slot = (uint16_t)(i*2) };
        btree_insert(idx, &k, v);
    }

    for (int i = 1; i <= 200; i++) {
        BTreeKey k;
        btree_key_from_int(&k, i);
        BTreeVal v = {0};
        int rc = btree_lookup(idx, &k, &v);
        if (rc != FLEXQL_OK || v.page_id != (uint32_t)i) {
            btree_close(idx);
            unlink("/tmp/flexql_test.idx");
            FAIL("lookup mismatch");
            return;
        }
    }
    btree_close(idx);
    unlink("/tmp/flexql_test.idx");
    PASS();
}

/* ── Test: parser — CREATE TABLE ───────────────────────── */

static void test_parse_create(void) {
    TEST("parse CREATE TABLE");
    ParsedStmt st; char err[256];
    int rc = sql_parse(
        "CREATE TABLE student (id INT PRIMARY KEY NOT NULL, name VARCHAR NOT NULL)",
        &st, err, sizeof(err));
    ASSERT_EQ(rc, FLEXQL_OK, "parse");
    ASSERT_EQ(st.type, STMT_CREATE_TABLE, "stmt type");
    ASSERT_STR(st.tbl_name, "student", "table name");
    ASSERT_EQ(st.ncols, 2, "ncols");
    ASSERT_STR(st.cols[0].name, "id", "col0 name");
    ASSERT_EQ(st.cols[0].primary_key, 1, "pk flag");
    ASSERT_STR(st.cols[1].name, "name", "col1 name");
    PASS();
}

/* ── Test: parser — INSERT ──────────────────────────────── */

static void test_parse_insert(void) {
    TEST("parse INSERT");
    ParsedStmt st; char err[256];
    int rc = sql_parse(
        "INSERT INTO student VALUES (1, 'Alice')",
        &st, err, sizeof(err));
    ASSERT_EQ(rc, FLEXQL_OK, "parse");
    ASSERT_EQ(st.type, STMT_INSERT, "stmt type");
    ASSERT_STR(st.tbl_name, "student", "table");
    ASSERT_EQ(st.nvals, 2, "nvals");
    ASSERT_STR(st.vals[0], "1",     "val0");
    ASSERT_STR(st.vals[1], "Alice", "val1");
    PASS();
}

/* ── Test: parser — SELECT WHERE ────────────────────────── */


static void test_parse_insert_batch(void) {
    TEST("parse batched INSERT");
    ParsedStmt st; char err[256];
    int rc = sql_parse(
        "INSERT INTO student VALUES (1, 'Alice'), (2, 'Bob')",
        &st, err, sizeof(err));
    ASSERT_EQ(rc, FLEXQL_OK, "parse");
    ASSERT_EQ(st.type, STMT_INSERT, "stmt type");
    ASSERT_STR(st.tbl_name, "student", "table");
    ASSERT_EQ(st.nvals, 2, "first row nvals");
    ASSERT_STR(st.vals[0], "1", "first row val0");
    ASSERT_STR(st.vals[1], "Alice", "first row val1");
    ASSERT_EQ(strstr(st.insert_values_sql, "(2, 'Bob')") != NULL, 1, "raw payload");
    PASS();
}

static void test_parse_select_where(void) {
    TEST("parse SELECT WHERE");
    ParsedStmt st; char err[256];
    int rc = sql_parse(
        "SELECT * FROM student WHERE id = 42",
        &st, err, sizeof(err));
    ASSERT_EQ(rc, FLEXQL_OK, "parse");
    ASSERT_EQ(st.type, STMT_SELECT, "stmt type");
    ASSERT_EQ(st.sel_mode, SELECT_STAR, "star");
    ASSERT_EQ(st.has_where, 1, "has_where");
    ASSERT_STR(st.where.col, "id", "where col");
    ASSERT_STR(st.where.op,  "=",  "where op");
    ASSERT_STR(st.where.val, "42", "where val");
    PASS();
}

/* ── Test: parser — INNER JOIN ──────────────────────────── */

static void test_parse_join(void) {
    TEST("parse INNER JOIN");
    ParsedStmt st; char err[256];
    int rc = sql_parse(
        "SELECT * FROM orders INNER JOIN customers ON orders.cid = customers.id",
        &st, err, sizeof(err));
    ASSERT_EQ(rc, FLEXQL_OK, "parse");
    ASSERT_EQ(st.has_join, 1, "has_join");
    ASSERT_STR(st.join.table_b, "customers", "table_b");
    PASS();
}

/* ── Integration: catalog + executor ────────────────────── */

static int g_row_count = 0;
static char g_last_val[256];

static int integ_cb(void *arg, int ncols, char **vals, char **names) {
    (void)arg; (void)names;
    g_row_count++;
    if (ncols > 1 && vals[1]) strncpy(g_last_val, vals[1], sizeof(g_last_val)-1);
    return 0;
}

static void test_integration(void) {
    TEST("integration: create/insert/select");

    system("rm -rf data/tables data/indexes data/wal data/catalog.bin");
    system("mkdir -p data/tables data/indexes data/wal");

    bp_init();
    catalog_init();
    catalog_load();

    ParsedStmt st; char err[256];

    /* CREATE */
    sql_parse("CREATE TABLE itest (id INT PRIMARY KEY NOT NULL, val VARCHAR NOT NULL)",
              &st, err, sizeof(err));
    int rc = exec_stmt(&st, NULL, NULL, err, sizeof(err));
    ASSERT_EQ(rc, FLEXQL_OK, "create");

    /* INSERT 3 rows in one statement */
    sql_parse("INSERT INTO itest VALUES (1, 'value_1'), (2, 'value_2'), (3, 'value_3')",
              &st, err, sizeof(err));
    rc = exec_stmt(&st, NULL, NULL, err, sizeof(err));
    if (rc != FLEXQL_OK) { FAIL("insert"); catalog_shutdown(); bp_shutdown(); return; }

    /* SELECT * */
    g_row_count = 0;
    sql_parse("SELECT * FROM itest", &st, err, sizeof(err));
    rc = exec_stmt(&st, integ_cb, NULL, err, sizeof(err));
    ASSERT_EQ(rc, FLEXQL_OK, "select");
    ASSERT_EQ(g_row_count, 3, "row count");

    /* SELECT WHERE id = 2 (uses B+ tree) */
    g_row_count = 0; g_last_val[0] = '\0';
    sql_parse("SELECT * FROM itest WHERE id = 2", &st, err, sizeof(err));
    exec_stmt(&st, integ_cb, NULL, err, sizeof(err));
    ASSERT_EQ(g_row_count, 1, "pk lookup hit");
    ASSERT_STR(g_last_val, "value_2", "pk lookup value");

    catalog_shutdown();
    bp_shutdown();
    system("rm -rf data/tables data/indexes data/wal data/catalog.bin");
    PASS();
}

/* ── Test: B+ tree ordering / range scan ────────────────── */

static int range_count = 0;
static int range_cb(const BTreeKey *k, BTreeVal v, void *arg) {
    range_count++;
    (void)k; (void)v; (void)arg;
    return 0;
}

static void test_btree_range(void) {
    TEST("B+ tree range scan [50, 150]");
    system("rm -f /tmp/flexql_range.idx");
    BTreeIndex *idx = btree_open("/tmp/flexql_range.idx");
    if (!idx) { FAIL("btree_open"); return; }

    for (int i = 1; i <= 300; i++) {
        BTreeKey k; btree_key_from_int(&k, i);
        BTreeVal v = { .page_id = (uint32_t)i, .slot = 0 };
        btree_insert(idx, &k, v);
    }

    BTreeKey lo, hi;
    btree_key_from_int(&lo, 50);
    btree_key_from_int(&hi, 150);
    range_count = 0;
    btree_range(idx, &lo, &hi, range_cb, NULL);
    btree_close(idx);
    unlink("/tmp/flexql_range.idx");

    ASSERT_EQ(range_count, 101, "range count");
    PASS();
}

/* ── main ───────────────────────────────────────────────── */

int main(void) {
    printf("\nFlexQL Test Suite\n");
    printf("══════════════════════════════════════════════════════\n");

    test_row_encode_decode();
    test_heap_insert_fetch();
    test_btree_basic();
    test_btree_range();
    test_parse_create();
    test_parse_insert();
    test_parse_insert_batch();
    test_parse_select_where();
    test_parse_join();
    test_integration();

    printf("══════════════════════════════════════════════════════\n");
    printf("Results: %d/%d passed", tests_run - tests_fail, tests_run);
    if (tests_fail == 0) printf("  ✓ All tests passed!\n");
    else printf("  ✗ %d FAILED\n", tests_fail);
    printf("\n");
    return tests_fail ? 1 : 0;
}
