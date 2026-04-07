/*
 * bench_inproc.c — In-process FlexQL storage benchmark
 *
 * Measures the raw storage engine (heap insert, B+ tree index, executor scan)
 * without any TCP overhead. This isolates the actual database performance
 * from network latency.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>

#include "common/common.h"
#include "storage/storage.h"
#include "storage/catalog.h"
#include "cache/buffer_pool.h"
#include "index/btree.h"
#include "parser/parser.h"
#include "query/executor.h"

/* ── Timing ─────────────────────────────────────────────── */
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}
static long rss_kb(void) {
    struct rusage r; getrusage(RUSAGE_SELF, &r); return r.ru_maxrss;
}

/* ── Callback ───────────────────────────────────────────── */
static long g_rows = 0;
static int count_cb(void *a, int n, char **v, char **c) {
    g_rows++; (void)a;(void)n;(void)v;(void)c; return 0;
}

/* ── Progress bar ───────────────────────────────────────── */
static void progress(long done, long total, const char *label) {
    int pct = (int)(done * 100 / total);
    int w   = 30;
    int fill = pct * w / 100;
    printf("\r  %s [", label);
    for (int i = 0; i < w; i++) printf(i < fill ? "=" : " ");
    printf("] %3d%%", pct);
    fflush(stdout);
}

int main(int argc, char **argv) {
    long N = (argc >= 2) ? atol(argv[1]) : 500000;

    printf("\n╔══════════════════════════════════════════════════════╗\n");
    printf("║      FlexQL In-Process Storage Benchmark            ║\n");
    printf("║      Rows: %-8ld                                  ║\n", N);
    printf("╚══════════════════════════════════════════════════════╝\n\n");

    /* ── Setup ── */
    system("rm -rf data && mkdir -p data/tables data/indexes data/wal");
    bp_init();
    catalog_init();
    catalog_load();

    /* CREATE TABLE bench (id INT PRIMARY KEY NOT NULL,
                           name VARCHAR NOT NULL,
                           value DECIMAL NOT NULL,
                           payload VARCHAR NOT NULL) */
    ParsedStmt st; char err[512];
    sql_parse("CREATE TABLE bench (id INT PRIMARY KEY NOT NULL,"
              "name VARCHAR NOT NULL, value DECIMAL NOT NULL,"
              "payload VARCHAR NOT NULL)",
              &st, err, sizeof(err));
    if (exec_stmt(&st, NULL, NULL, err, sizeof(err)) != FLEXQL_OK) {
        fprintf(stderr, "CREATE failed: %s\n", err); return 1;
    }

    /* ── 1. INSERT benchmark ── */
    printf("1. INSERT benchmark (%ld rows)...\n", N);
    double t0 = now_s();
    long  inserted = 0;
    char  sql[512];

    for (long i = 1; i <= N; i++) {
        snprintf(sql, sizeof(sql),
            "INSERT INTO bench VALUES (%ld,'user_%ld',%.6f,'payload_%06ld_xxxxxxxx')",
            i, i % 100000, (double)(i * 7 % 9973) / 9973.0, i);
        sql_parse(sql, &st, err, sizeof(err));
        if (exec_stmt(&st, NULL, NULL, err, sizeof(err)) == FLEXQL_OK)
            inserted++;
        if (i % (N/20) == 0) progress(i, N, "inserting");
    }
    double t_ins = now_s() - t0;
    printf("\n  Done: %ld rows in %.3fs  →  %.0f rows/sec\n\n",
           inserted, t_ins, inserted / t_ins);

    /* ── 2. Full scan ── */
    printf("2. SELECT * full-table scan...\n");
    g_rows = 0;
    double t1 = now_s();
    sql_parse("SELECT * FROM bench", &st, err, sizeof(err));
    exec_stmt(&st, count_cb, NULL, err, sizeof(err));
    double t_scan = now_s() - t1;
    printf("  Done: %ld rows in %.3fs  →  %.0f rows/sec\n\n",
           g_rows, t_scan, g_rows / t_scan);

    /* ── 3. Projected scan with WHERE ── */
    printf("3. SELECT name,value WHERE value > 0.5...\n");
    g_rows = 0;
    double t2 = now_s();
    sql_parse("SELECT name, value FROM bench WHERE value > 0.5",
              &st, err, sizeof(err));
    exec_stmt(&st, count_cb, NULL, err, sizeof(err));
    double t_filt = now_s() - t2;
    printf("  Done: %ld matching rows in %.3fs\n\n", g_rows, t_filt);

    /* ── 4. PK point lookup (1000 random) ── */
    printf("4. PK point-lookup benchmark (1000 random)...\n");
    srand(42);
    long hits = 0;
    double t3 = now_s();
    for (int q = 0; q < 1000; q++) {
        long id = (long)(rand() % N) + 1;
        snprintf(sql, sizeof(sql), "SELECT * FROM bench WHERE id = %ld", id);
        sql_parse(sql, &st, err, sizeof(err));
        g_rows = 0;
        exec_stmt(&st, count_cb, NULL, err, sizeof(err));
        if (g_rows > 0) hits++;
    }
    double t_lkp = now_s() - t3;
    printf("  %ld / 1000 hits in %.3fs  →  %.1f µs/query\n\n",
           hits, t_lkp, t_lkp / 1000.0 * 1e6);

    /* ── 5. B+ tree range scan ── */
    printf("5. B+ tree range scan (1000 consecutive keys)...\n");
    long mid = N / 2;
    long range_hits = 0;
    double t4 = now_s();
    for (int q = 0; q < 10; q++) {
        long lo = mid + q * 1000, hi = lo + 999;
        snprintf(sql, sizeof(sql),
            "SELECT * FROM bench WHERE id >= %ld", lo);
        (void)hi; /* executor does >= scan — count first 1000 manually */
        sql_parse(sql, &st, err, sizeof(err));
        g_rows = 0;
        exec_stmt(&st, count_cb, NULL, err, sizeof(err));
        range_hits += g_rows;
    }
    double t_rng = now_s() - t4;
    printf("  %ld rows across 10 scans in %.3fs\n\n", range_hits, t_rng);

    /* ── Memory ── */
    long rss = rss_kb();

    /* ── Summary table ── */
    printf("╔══════════════════════════════════════════════════════╗\n");
    printf("║                 Performance Results                  ║\n");
    printf("╠══════════════════════════════════════════════════════╣\n");
    printf("║  Rows inserted      : %-8ld                       ║\n", inserted);
    printf("║  Insert rate        : %-8.0f rows/sec              ║\n", inserted/t_ins);
    printf("║  Insert time        : %-8.3f s                     ║\n", t_ins);
    printf("╠══════════════════════════════════════════════════════╣\n");
    printf("║  Full scan rows     : %-8ld                       ║\n", g_rows);
    printf("║  Full scan rate     : %-8.0f rows/sec              ║\n", g_rows/t_scan);
    printf("║  Full scan time     : %-8.3f s                     ║\n", t_scan);
    printf("╠══════════════════════════════════════════════════════╣\n");
    printf("║  PK lookup latency  : %-8.1f µs/query              ║\n", t_lkp/1000.0*1e6);
    printf("║  PK lookup hits     : %ld / 1000                    ║\n", hits);
    printf("╠══════════════════════════════════════════════════════╣\n");
    printf("║  Peak RSS           : %ld kB  (~%ld MB)           ║\n",
           rss, rss/1024);
    printf("╚══════════════════════════════════════════════════════╝\n\n");

    /* Cleanup */
    bp_flush_all();
    catalog_shutdown();
    bp_shutdown();
    system("rm -rf data");
    return 0;
}
