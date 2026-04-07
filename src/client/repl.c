/*
 * repl.c — FlexQL interactive terminal (REPL)
 *
 * Usage:  ./flexql-client <host> <port>
 *
 * The REPL reads multi-line SQL statements terminated by ';'
 * (or single-line dot-commands like .exit / .help / .tables).
 * Each statement is sent via flexql_exec() and results are
 * pretty-printed to stdout.
 *
 * This file uses ONLY the public flexql.h API — it never touches
 * internal headers, demonstrating the clean API boundary.
 */
#include "flexql.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>

#ifdef USE_READLINE
#  include <readline/readline.h>
#  include <readline/history.h>
#endif

/* ── Pretty-print callback ──────────────────────────────── */

typedef struct {
    int  row_count;
    int  ncols;
    int  col_widths[256];
    char col_names[256][128];
    int  header_printed;
} PrintCtx;

static void print_separator(PrintCtx *ctx) {
    printf("+");
    for (int i = 0; i < ctx->ncols; i++) {
        for (int j = 0; j < ctx->col_widths[i] + 2; j++) printf("-");
        printf("+");
    }
    printf("\n");
}

static void print_header(PrintCtx *ctx) {
    print_separator(ctx);
    printf("|");
    for (int i = 0; i < ctx->ncols; i++) {
        printf(" %-*s |", ctx->col_widths[i], ctx->col_names[i]);
    }
    printf("\n");
    print_separator(ctx);
}

static int print_callback(void *arg, int ncols, char **values, char **colnames) {
    PrintCtx *ctx = (PrintCtx *)arg;

    if (!ctx->header_printed) {
        ctx->ncols = ncols;
        for (int i = 0; i < ncols; i++) {
            int nw = (int)strlen(colnames[i] ? colnames[i] : "");
            int vw = (int)strlen(values[i]   ? values[i]   : "NULL");
            ctx->col_widths[i] = nw > vw ? nw : vw;
            /* We don't know future rows — use a minimum of 10 */
            if (ctx->col_widths[i] < 6) ctx->col_widths[i] = 6;
            strncpy(ctx->col_names[i],
                    colnames[i] ? colnames[i] : "",
                    sizeof(ctx->col_names[i]) - 1);
        }
        print_header(ctx);
        ctx->header_printed = 1;
    }

    printf("|");
    for (int i = 0; i < ncols; i++) {
        const char *v = values[i] ? values[i] : "NULL";
        printf(" %-*s |", ctx->col_widths[i], v);
    }
    printf("\n");
    ctx->row_count++;
    return 0;
}

/* ── Input reading ──────────────────────────────────────── */

static char *read_line(const char *prompt) {
#if USE_READLINE
    char *line = readline(prompt);
    if (line && *line) add_history(line);
    return line;
#else
    printf("%s", prompt);
    fflush(stdout);
    char *buf = malloc(4096);
    if (!buf) return NULL;
    if (!fgets(buf, 4096, stdin)) { free(buf); return NULL; }
    /* Strip trailing newline */
    size_t l = strlen(buf);
    if (l > 0 && buf[l-1] == '\n') buf[l-1] = '\0';
    return buf;
#endif
}

/* ── REPL loop ──────────────────────────────────────────── */

static void run_repl(FlexQL *db) {
    char  stmt_buf[65536];
    int   stmt_len = 0;
    bool  in_stmt  = false;

    printf("Connected to FlexQL server\n");
    printf("Type SQL statements terminated with ';', or .help / .exit\n\n");

    for (;;) {
        const char *prompt = in_stmt ? "     -> " : "flexql> ";
        char *line = read_line(prompt);
        if (!line) {
            /* EOF (Ctrl-D) */
            printf("\n");
            break;
        }

        /* Trim leading whitespace */
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;

        /* Empty line */
        if (!*p) { free(line); continue; }

        /* ── Dot commands (must be on their own line) ── */
        if (p[0] == '.' && !in_stmt) {
            if (strncasecmp(p, ".exit", 5) == 0 ||
                strncasecmp(p, ".quit", 5) == 0) {
                free(line);
                break;
            }
            if (strncasecmp(p, ".help", 5) == 0) {
                printf("Commands:\n");
                printf("  CREATE TABLE name (col TYPE [NOT NULL] [PRIMARY KEY], ...);\n");
                printf("  INSERT INTO name VALUES (v1, v2, ...) [EXPIRES <unix_ts>];\n");
                printf("  SELECT * | col,... FROM name [WHERE col op val];\n");
                printf("  SELECT * FROM a INNER JOIN b ON a.col = b.col;\n");
                printf("  .tables   — list all tables\n");
                printf("  .exit     — disconnect\n");
                free(line);
                continue;
            }
            if (strncasecmp(p, ".tables", 7) == 0) {
                char *err = NULL;
                PrintCtx ctx = {0};
                flexql_exec(db, "SELECT * FROM __CATALOG__", print_callback, &ctx, &err);
                if (err) { fprintf(stderr, "Error: %s\n", err); flexql_free(err); }
                free(line);
                continue;
            }
            /* Unknown dot command */
            fprintf(stderr, "Unknown command: %s\n", p);
            free(line);
            continue;
        }

        /* ── Accumulate SQL lines ── */
        size_t pl = strlen(p);
        if (stmt_len + (int)pl + 2 >= (int)sizeof(stmt_buf)) {
            fprintf(stderr, "Statement too long\n");
            stmt_len = 0; in_stmt = false;
            free(line); continue;
        }
        if (in_stmt) stmt_buf[stmt_len++] = ' ';
        memcpy(stmt_buf + stmt_len, p, pl);
        stmt_len += (int)pl;
        stmt_buf[stmt_len] = '\0';
        in_stmt = true;

        /* Check if statement is complete (ends with ';') */
        /* Walk back through trailing whitespace */
        int end = stmt_len - 1;
        while (end >= 0 && isspace((unsigned char)stmt_buf[end])) end--;
        if (end < 0 || stmt_buf[end] != ';') {
            free(line); continue; /* need more input */
        }

        /* Strip the trailing semicolon for the parser */
        stmt_buf[end] = '\0';

        /* ── Execute ── */
        char *errmsg = NULL;
        PrintCtx ctx = {0};

        int rc = flexql_exec(db, stmt_buf, print_callback, &ctx, &errmsg);

        if (rc != FLEXQL_OK) {
            fprintf(stderr, "\033[31mError: %s\033[0m\n",
                    errmsg ? errmsg : "Unknown error");
            flexql_free(errmsg);
        } else {
            if (ctx.row_count > 0) {
                print_separator(&ctx);
                printf("(%d row%s)\n", ctx.row_count, ctx.row_count == 1 ? "" : "s");
            } else if (ctx.header_printed) {
                print_separator(&ctx);
                printf("(0 rows)\n");
            } else {
                printf("OK\n");
            }
        }

        printf("\n");
        stmt_len = 0;
        in_stmt  = false;
        free(line);
    }
}

/* ── main ───────────────────────────────────────────────── */

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <host> <port>\n", argv[0]);
        fprintf(stderr, "  e.g. %s 127.0.0.1 9000\n", argv[0]);
        return 1;
    }

    const char *host = argv[1];
    int         port = atoi(argv[2]);

    FlexQL *db = NULL;
    int rc = flexql_open(host, port, &db);
    if (rc != FLEXQL_OK) {
        fprintf(stderr, "Cannot connect to FlexQL server at %s:%d\n", host, port);
        return 1;
    }

    run_repl(db);

    flexql_close(db);
    printf("Connection closed\n");
    return 0;
}
