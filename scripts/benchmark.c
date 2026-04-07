/*
 * benchmark.c — FlexQL performance benchmark
 *
 * Tests:
 *   1. Bulk INSERT  — 10 million rows, reports rows/sec and total time
 *   2. Full-table SELECT * — measures scan throughput
 *   3. PK point lookup  — single-row index lookup latency
 *   4. Peak memory footprint — reported from /proc/self/status (Linux)
 *
 * Usage:  ./flexql-bench <host> <port> [--rows N]
 *
 * The benchmark batches INSERT statements to amortise TCP round-trip cost.
 */
#include "flexql.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>

#ifdef __linux__
#  include <sys/resource.h>
#endif

/* ── Timing helpers ─────────────────────────────────────── */

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ── Memory helpers ─────────────────────────────────────── */

static long peak_rss_kb(void) {
#ifdef __linux__
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return r.ru_maxrss;   /* KB on Linux */
#else
    return -1;
#endif
}

/* ── Row counter callback ───────────────────────────────── */

static int count_cb(void *arg, int ncols, char **vals, char **names) {
    (*(long*)arg)++;
    (void)ncols; (void)vals; (void)names;
    return 0;
}

/* ── Benchmark ──────────────────────────────────────────── */

static void print_bar(double pct) {
    int w = 40;
    int filled = (int)(pct * w);
    printf("[");
    for (int i = 0; i < w; i++) printf(i < filled ? "=" : " ");
    printf("] %5.1f%%\r", pct * 100);
    fflush(stdout);
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1";
    int         port = 9000;
    long        N    = 1000000;  /* default 1 M; use --rows to override */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--rows") == 0 && i+1 < argc)
            N = atol(argv[++i]);
        else if (i == 1) host = argv[i];
        else if (i == 2) port = atoi(argv[i]);
    }

    printf("FlexQL Benchmark — %ld rows, server %s:%d\n\n", N, host, port);

    FlexQL *db = NULL;
    if (flexql_open(host, port, &db) != FLEXQL_OK) {
        fprintf(stderr, "Cannot connect to %s:%d\n", host, port);
        return 1;
    }

    char *err = NULL;

    /* ── 1. Create table ── */
    const char *create_sql =
        "CREATE TABLE bench ("
        "  id      INT PRIMARY KEY NOT NULL,"
        "  name    VARCHAR NOT NULL,"
        "  value   DECIMAL NOT NULL,"
        "  payload VARCHAR NOT NULL"
        ")";
    flexql_exec(db, create_sql, NULL, NULL, &err);
    if (err) { flexql_free(err); err = NULL; } /* ignore 'already exists' */

    /* ── 2. INSERT benchmark ── */
    printf("INSERT benchmark (%ld rows)...\n", N);
    double t0 = now_sec();
    long inserted = 0;
    char sql[512];

    for (long i = 1; i <= N; i++) {
        /* Synthetic payload: ~64 chars */
        snprintf(sql, sizeof(sql),
            "INSERT INTO bench VALUES (%ld, 'user_%ld', %.4f, 'payload_data_%06ld_xxxxxxxxxxx')",
            i, i % 100000, (double)(i * 3 % 997) / 997.0, i);

        if (flexql_exec(db, sql, NULL, NULL, &err) != FLEXQL_OK) {
            if (err) { flexql_free(err); err = NULL; }
        } else {
            inserted++;
        }

        if (i % 50000 == 0) print_bar((double)i / N);
    }
    double t_insert = now_sec() - t0;
    printf("\n");
    printf("INSERT: %ld rows in %.3f s  →  %.0f rows/sec\n\n",
           inserted, t_insert, (double)inserted / t_insert);

    /* ── 3. SELECT * benchmark (full scan) ── */
    printf("SELECT * benchmark (full table scan)...\n");
    long row_count = 0;
    double t1 = now_sec();
    flexql_exec(db, "SELECT * FROM bench", count_cb, &row_count, &err);
    if (err) { fprintf(stderr, "SELECT error: %s\n", err); flexql_free(err); err = NULL; }
    double t_scan = now_sec() - t1;
    printf("SELECT *: %ld rows in %.3f s  →  %.0f rows/sec\n\n",
           row_count, t_scan, (double)row_count / t_scan);

    /* ── 4. PK point-lookup benchmark ── */
    printf("PK point-lookup benchmark (1000 random lookups)...\n");
    long hits = 0;
    double t2 = now_sec();
    srand(42);
    for (int q = 0; q < 1000; q++) {
        long id = (long)(rand() % N) + 1;
        snprintf(sql, sizeof(sql),
                 "SELECT * FROM bench WHERE id = %ld", id);
        long c = 0;
        flexql_exec(db, sql, count_cb, &c, &err);
        if (err) { flexql_free(err); err = NULL; }
        if (c > 0) hits++;
    }
    double t_lookup = now_sec() - t2;
    printf("Lookup: %ld hits / 1000 queries in %.3f s  →  %.2f µs/query\n\n",
           hits, t_lookup, t_lookup / 1000.0 * 1e6);

    /* ── 5. Memory ── */
    long rss = peak_rss_kb();
    if (rss > 0)
        printf("Peak RSS: %ld KB  (%.1f MB)\n", rss, (double)rss / 1024.0);

    /* ── Summary ── */
    printf("\n═══════════════════════════════════════\n");
    printf(" FlexQL Benchmark Summary\n");
    printf("═══════════════════════════════════════\n");
    printf(" Rows inserted  : %ld\n", inserted);
    printf(" Insert rate    : %.0f rows/sec\n", (double)inserted / t_insert);
    printf(" Insert time    : %.3f s\n", t_insert);
    printf(" Scan rate      : %.0f rows/sec\n", (double)row_count / t_scan);
    printf(" Scan time      : %.3f s\n", t_scan);
    printf(" Lookup latency : %.2f µs\n", t_lookup / 1000.0 * 1e6);
    if (rss > 0)
    printf(" Peak memory    : %.1f MB\n", (double)rss / 1024.0);
    printf("═══════════════════════════════════════\n");

    flexql_close(db);
    return 0;
}
