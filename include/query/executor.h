#pragma once
/*
 * Query executor — takes a ParsedStmt and runs it against the catalog.
 * Results are delivered via a callback (mirrors the client API callback).
 */

#include "parser/parser.h"

/* Callback type matching the public API */
typedef int (*RowCallback)(void *arg, int ncols, char **values, char **colNames);

/*
 * Execute a parsed statement.
 * cb / arg: result callback (may be NULL for DDL/DML)
 * errbuf  : filled on error
 * Returns FLEXQL_OK or FLEXQL_ERROR.
 */
int exec_stmt(const ParsedStmt *stmt,
              RowCallback cb, void *arg,
              char *errbuf, size_t errbuf_sz);
