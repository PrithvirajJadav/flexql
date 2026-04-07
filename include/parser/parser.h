#pragma once
/*
 * FlexQL SQL parser
 * Supports: CREATE TABLE, INSERT, SELECT (*|cols) [WHERE] [INNER JOIN], .exit
 */

#include "common/common.h"
#include "network/protocol.h"
#include <stdint.h>

/* ── Statement types ─────────────────────────────────────── */
typedef enum {
    STMT_CREATE_TABLE,
    STMT_INSERT,
    STMT_SELECT,
    STMT_EXIT,
    STMT_UNKNOWN
} StmtType;

/* ── WHERE condition ─────────────────────────────────────── */
typedef struct {
    char col[MAX_NAME_LEN];      /* "table.col" or "col" */
    char op[4];                  /* "=", "<", ">", "!=", "<=", ">=" */
    char val[MAX_VARCHAR_LEN];
} WhereClause;

/* ── JOIN descriptor ─────────────────────────────────────── */
typedef struct {
    char table_b[MAX_NAME_LEN];
    char col_a[MAX_NAME_LEN];    /* tableA.col */
    char col_b[MAX_NAME_LEN];    /* tableB.col */
} JoinClause;

/* ── Column list for SELECT ──────────────────────────────── */
#define SELECT_STAR  0   /* SELECT * */
#define SELECT_COLS  1

/* ── Parsed statement ────────────────────────────────────── */
typedef struct ParsedStmt {
    StmtType type;

    /* CREATE TABLE */
    char    tbl_name[MAX_NAME_LEN];
    int     ncols;
    ColDef  cols[MAX_COLS];
    int     pk_col;         /* index of primary key col in cols[] */

    /* INSERT */
    /* tbl_name reused */
    int      nvals;
    char     vals[MAX_COLS][MAX_VARCHAR_LEN];
    char     insert_values_sql[MAX_MSG_SIZE];
    uint64_t expire_ts;         /* 0 = never */

    /* SELECT */
    int     sel_mode;           /* SELECT_STAR or SELECT_COLS */
    int     nsel_cols;
    char    sel_cols[MAX_COLS][MAX_NAME_LEN];
    /* tbl_name = table A */
    bool    has_where;
    WhereClause where;
    bool    has_join;
    JoinClause  join;
} ParsedStmt;

/*
 * Parse a null-terminated SQL string.
 * Returns FLEXQL_OK on success.
 * On error, writes a message into errbuf (errbuf_sz bytes).
 */
int sql_parse(const char *sql, ParsedStmt *out, char *errbuf, size_t errbuf_sz);
