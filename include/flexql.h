#pragma once
/*
 * FlexQL Client API
 * Include this header and link against libflexql.a / libflexql.so
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Error codes ──────────────────────────────────────────── */
#define FLEXQL_OK    0
#define FLEXQL_ERROR 1

/* ── Opaque database handle ──────────────────────────────── */
typedef struct FlexQL FlexQL;

/*
 * flexql_open — Connect to a FlexQL server.
 *
 * host   : server hostname or IP ("127.0.0.1", "localhost", …)
 * port   : TCP port the server is listening on
 * db     : out-param; *db is set to an allocated handle on success
 *
 * Returns FLEXQL_OK on success, FLEXQL_ERROR on failure.
 */
int flexql_open(const char *host, int port, FlexQL **db);

/*
 * flexql_close — Close connection and free all resources.
 *
 * Returns FLEXQL_OK or FLEXQL_ERROR (invalid handle).
 */
int flexql_close(FlexQL *db);

/*
 * flexql_exec — Execute a SQL-like statement.
 *
 * db       : open database handle
 * sql      : null-terminated SQL string
 * callback : called once per result row; NULL = no results needed
 * arg      : user pointer passed as first arg to callback
 * errmsg   : if non-NULL and execution fails, *errmsg is set to a
 *             malloc'd error string; free it with flexql_free()
 *
 * Callback signature:
 *   int cb(void *arg, int ncols, char **values, char **colNames);
 *   Return 0 to continue, 1 to abort.
 *
 * Returns FLEXQL_OK or FLEXQL_ERROR.
 */
int flexql_exec(
    FlexQL       *db,
    const char   *sql,
    int         (*callback)(void *, int, char **, char **),
    void         *arg,
    char        **errmsg
);

/*
 * flexql_free — Free a pointer returned by the FlexQL API
 *               (e.g., an error message string).
 */
void flexql_free(void *ptr);

#ifdef __cplusplus
}
#endif
