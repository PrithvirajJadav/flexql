/*
 * parser.c — FlexQL SQL tokenizer and parser
 *
 * Supported:
 *   CREATE TABLE name ( col TYPE [NOT NULL] [PRIMARY KEY], … );
 *   INSERT INTO name VALUES (v1, v2, …) [EXPIRES timestamp];
 *   SELECT * | col,… FROM name [INNER JOIN name2 ON a=b] [WHERE col op val];
 *   .exit
 */
#include "parser/parser.h"
#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ── Tokenizer ──────────────────────────────────────────── */

typedef struct {
    const char *src;
    int         pos;
} Lexer;

static void skip_ws(Lexer *l) {
    while (l->src[l->pos] && isspace((unsigned char)l->src[l->pos])) l->pos++;
}

/* Copy next token into buf; returns length (0 = end of input) */
static int next_token(Lexer *l, char *buf, int bufsz) {
    skip_ws(l);
    int start = l->pos;
    char c = l->src[l->pos];
    if (!c) return 0;

    /* Single-char punctuation */
    if (c == '(' || c == ')' || c == ',' || c == ';' || c == '=') {
        buf[0] = c; buf[1] = '\0'; l->pos++; return 1;
    }
    /* Operators !=, <=, >= */
    if ((c=='!' || c=='<' || c=='>') && l->src[l->pos+1] == '=') {
        buf[0]=c; buf[1]='='; buf[2]='\0'; l->pos+=2; return 2;
    }
    if (c=='<' || c=='>') { buf[0]=c; buf[1]='\0'; l->pos++; return 1; }

    /* Quoted string */
    if (c == '\'' || c == '"') {
        char q = c; l->pos++;
        int n = 0;
        while (l->src[l->pos] && l->src[l->pos] != q && n < bufsz-1) {
            buf[n++] = l->src[l->pos++];
        }
        if (l->src[l->pos] == q) l->pos++;
        buf[n] = '\0';
        return n;
    }

    /* Identifier / number */
    int n = 0;
    while (l->src[l->pos] && !isspace((unsigned char)l->src[l->pos])
           && l->src[l->pos] != '(' && l->src[l->pos] != ')'
           && l->src[l->pos] != ',' && l->src[l->pos] != ';'
           && l->src[l->pos] != '=' && l->src[l->pos] != '\''
           && l->src[l->pos] != '"'
           && n < bufsz-1) {
        buf[n++] = l->src[l->pos++];
    }
    buf[n] = '\0';
    (void)start;
    return n;
}

/* Peek next token without advancing */
static int peek_token(Lexer *l, char *buf, int bufsz) {
    int saved = l->pos;
    int r = next_token(l, buf, bufsz);
    l->pos = saved;
    return r;
}

static int token_eq(const char *a, const char *b) {
    /* Case-insensitive comparison */
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return !*a && !*b;
}

/* ── Type parsing ───────────────────────────────────────── */

static ColType parse_type(const char *tok) {
    if (token_eq(tok, "INT") || token_eq(tok, "INTEGER"))
        return COL_INT;
    if (token_eq(tok, "DECIMAL") || token_eq(tok, "FLOAT") || token_eq(tok, "DOUBLE"))
        return COL_DECIMAL;
    if (token_eq(tok, "VARCHAR") || token_eq(tok, "TEXT") || token_eq(tok, "CHAR"))
        return COL_VARCHAR;
    return COL_VARCHAR; /* default */
}

/* ── Parse helpers ──────────────────────────────────────── */

#define ERR(fmt,...) snprintf(errbuf, errbuf_sz, fmt, ##__VA_ARGS__)
#define TOK(var) next_token(&lex, var, sizeof(var))

static char tmp[MAX_VARCHAR_LEN];

/* Parse "table.col" or "col" into col_out */
static void split_table_col(const char *s, char *col_out) {
    const char *dot = strchr(s, '.');
    if (dot) strncpy(col_out, dot+1, MAX_NAME_LEN-1);
    else      strncpy(col_out, s, MAX_NAME_LEN-1);
}

/* ── Main parse entry ───────────────────────────────────── */

int sql_parse(const char *sql, ParsedStmt *out, char *errbuf, size_t errbuf_sz) {
    memset(out, 0, sizeof(*out));
    out->type = STMT_UNKNOWN;

    char tok[MAX_VARCHAR_LEN];
    Lexer lex = { sql, 0 };

    if (!TOK(tok)) { ERR("Empty query"); return FLEXQL_ERROR; }

    /* ── .exit ── */
    if (tok[0] == '.') {
        if (token_eq(tok+1, "exit") || token_eq(tok, ".exit")) {
            out->type = STMT_EXIT;
            return FLEXQL_OK;
        }
        ERR("Unknown dot command: %s", tok);
        return FLEXQL_ERROR;
    }

    /* ── CREATE TABLE ── */
    if (token_eq(tok, "CREATE")) {
        TOK(tok);
        if (!token_eq(tok, "TABLE")) { ERR("Expected TABLE after CREATE"); return FLEXQL_ERROR; }
        out->type = STMT_CREATE_TABLE;
        TOK(out->tbl_name);
        TOK(tok); /* ( */
        if (tok[0] != '(') { ERR("Expected '(' after table name"); return FLEXQL_ERROR; }

        out->ncols  = 0;
        out->pk_col = -1;
        for (;;) {
            /* Check for closing paren */
            peek_token(&lex, tok, sizeof(tok));
            if (tok[0] == ')' || !tok[0]) { TOK(tok); break; }

            ColDef *cd = &out->cols[out->ncols];
            memset(cd, 0, sizeof(*cd));
            TOK(cd->name);    /* column name */
            TOK(tok);         /* type */

            /* Handle VARCHAR(n) */
            if (token_eq(tok, "VARCHAR") || token_eq(tok, "CHAR")) {
                cd->type = COL_VARCHAR;
                peek_token(&lex, tmp, sizeof(tmp));
                if (tmp[0] == '(') {
                    TOK(tmp); /* ( */
                    TOK(tmp); /* n */
                    cd->size = atoi(tmp);
                    TOK(tmp); /* ) */
                }
            } else {
                cd->type = parse_type(tok);
            }

            /* Modifiers: NOT NULL, PRIMARY KEY */
            for (;;) {
                peek_token(&lex, tmp, sizeof(tmp));
                if (token_eq(tmp, "NOT")) {
                    TOK(tmp); TOK(tmp); /* NOT NULL */
                    cd->not_null = true;
                } else if (token_eq(tmp, "PRIMARY")) {
                    TOK(tmp); TOK(tmp); /* PRIMARY KEY */
                    cd->primary_key = true;
                    out->pk_col = out->ncols;
                } else {
                    break;
                }
            }

            out->ncols++;

            /* Comma or ) */
            peek_token(&lex, tmp, sizeof(tmp));
            if (tmp[0] == ',') { TOK(tmp); }
        }
        return FLEXQL_OK;
    }

    /* ── INSERT ── */
    if (token_eq(tok, "INSERT")) {
        TOK(tok); /* INTO */
        out->type = STMT_INSERT;
        TOK(out->tbl_name);
        TOK(tok); /* VALUES */
        if (!token_eq(tok, "VALUES")) { ERR("Expected VALUES"); return FLEXQL_ERROR; }

        skip_ws(&lex);
        size_t raw_len = strlen(sql + lex.pos);
        if (raw_len >= sizeof(out->insert_values_sql)) {
            ERR("INSERT payload too large");
            return FLEXQL_ERROR;
        }
        memcpy(out->insert_values_sql, sql + lex.pos, raw_len + 1);
        while (raw_len > 0 && isspace((unsigned char)out->insert_values_sql[raw_len - 1]))
            out->insert_values_sql[--raw_len] = '\0';
        if (raw_len > 0 && out->insert_values_sql[raw_len - 1] == ';')
            out->insert_values_sql[--raw_len] = '\0';
        while (raw_len > 0 && isspace((unsigned char)out->insert_values_sql[raw_len - 1]))
            out->insert_values_sql[--raw_len] = '\0';

        TOK(tok); /* ( */
        if (tok[0] != '(') { ERR("Expected '('"); return FLEXQL_ERROR; }

        out->nvals = 0;
        for (;;) {
            peek_token(&lex, tmp, sizeof(tmp));
            if (tmp[0] == ')' || !tmp[0]) break;
            if (out->nvals >= MAX_COLS) { ERR("Too many VALUES in INSERT"); return FLEXQL_ERROR; }
            TOK(out->vals[out->nvals]);
            out->nvals++;
            peek_token(&lex, tmp, sizeof(tmp));
            if (tmp[0] == ',') { TOK(tmp); }
        }
        TOK(tok); /* ) */

        /* Optional EXPIRES <timestamp> for single-row INSERT */
        peek_token(&lex, tmp, sizeof(tmp));
        if (token_eq(tmp, "EXPIRES")) {
            TOK(tmp); TOK(tmp);
            out->expire_ts = (uint64_t)atoll(tmp);
        } else {
            out->expire_ts = 0;
        }
        return FLEXQL_OK;
    }

    /* ── SELECT ── */
    if (token_eq(tok, "SELECT")) {
        out->type = STMT_SELECT;

        peek_token(&lex, tmp, sizeof(tmp));
        if (tmp[0] == '*') {
            TOK(tmp);
            out->sel_mode  = SELECT_STAR;
            out->nsel_cols = 0;
        } else {
            out->sel_mode  = SELECT_COLS;
            out->nsel_cols = 0;
            for (;;) {
                TOK(out->sel_cols[out->nsel_cols]);
                out->nsel_cols++;
                peek_token(&lex, tmp, sizeof(tmp));
                if (tmp[0] == ',') { TOK(tmp); } else break;
            }
        }

        TOK(tok); /* FROM */
        if (!token_eq(tok, "FROM")) { ERR("Expected FROM"); return FLEXQL_ERROR; }
        TOK(out->tbl_name);

        /* Optional INNER JOIN */
        peek_token(&lex, tmp, sizeof(tmp));
        if (token_eq(tmp, "INNER")) {
            TOK(tmp); TOK(tmp); /* INNER JOIN */
            if (!token_eq(tmp, "JOIN")) { ERR("Expected JOIN after INNER"); return FLEXQL_ERROR; }
            out->has_join = true;
            TOK(out->join.table_b);
            TOK(tmp); /* ON */
            if (!token_eq(tmp, "ON")) { ERR("Expected ON after INNER JOIN table name"); return FLEXQL_ERROR; }
            char lhs[MAX_NAME_LEN], rhs[MAX_NAME_LEN];
            TOK(lhs); TOK(tmp); /* = */ TOK(rhs);
            if (strcmp(tmp, "=") != 0) { ERR("Expected '=' in JOIN condition"); return FLEXQL_ERROR; }
            strncpy(out->join.col_a, lhs, MAX_NAME_LEN-1);
            strncpy(out->join.col_b, rhs, MAX_NAME_LEN-1);
        }

        /* Optional WHERE */
        peek_token(&lex, tmp, sizeof(tmp));
        if (token_eq(tmp, "WHERE")) {
            TOK(tmp);
            out->has_where = true;
            char wlhs[MAX_NAME_LEN];
            TOK(wlhs);
            split_table_col(wlhs, out->where.col);
            TOK(out->where.op);
            TOK(out->where.val);
        }

        return FLEXQL_OK;
    }

    ERR("Unknown statement starting with: %s", tok);
    return FLEXQL_ERROR;
}
