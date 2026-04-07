/*
 * client.c — FlexQL client library
 *
 * Implements the public flexql.h API.
 * Each FlexQL handle owns one persistent TCP connection to the server.
 * flexql_exec() sends the SQL string, then reads MSG_RESULT_ROW frames
 * until MSG_DONE or MSG_ERROR arrives, invoking the callback per row.
 */
#include "flexql.h"
#include "network/protocol.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>

/* ── Internal handle structure ──────────────────────────── */
struct FlexQL {
    int  fd;       /* TCP socket to server */
};

/* ── flexql_open ────────────────────────────────────────── */

int flexql_open(const char *host, int port, FlexQL **db) {
    if (!host || !db) return FLEXQL_ERROR;

    /* Resolve host */
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0) return FLEXQL_ERROR;

    int fd = -1;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        close(fd); fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return FLEXQL_ERROR;

    /* TCP_NODELAY — avoid Nagle delay on small query messages */
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    FlexQL *h = malloc(sizeof(FlexQL));
    if (!h) { close(fd); return FLEXQL_ERROR; }
    h->fd = fd;
    *db = h;
    return FLEXQL_OK;
}

/* ── flexql_close ───────────────────────────────────────── */

int flexql_close(FlexQL *db) {
    if (!db) return FLEXQL_ERROR;
    /* Send .exit so the server closes cleanly */
    net_send(db->fd, MSG_QUERY, ".exit", 6);
    /* Drain the OK response */
    uint8_t type; uint8_t *buf = NULL; uint32_t plen;
    net_recv(db->fd, &type, &buf, &plen);
    free(buf);
    close(db->fd);
    free(db);
    return FLEXQL_OK;
}

/* ── flexql_exec ────────────────────────────────────────── */

/*
 * Row wire format (from protocol.c net_send_row):
 *   [ncols:4][val0_len:4][val0…]…[valN…][name0_len:4][name0…]…[nameN…]
 */
static int parse_row_payload(const uint8_t *buf, uint32_t buflen,
                              int (*callback)(void*, int, char**, char**),
                              void *arg) {
    if (buflen < 4) return 0;
    uint32_t pos = 0;

#define R4(v) do { \
    if (pos+4 > buflen) return -1; \
    (v) = decode_u32(buf+pos); pos += 4; \
} while(0)
#define RS(ptr, len) do { \
    uint32_t _l; R4(_l); \
    if (pos + _l > buflen) return -1; \
    (ptr) = malloc(_l+1); if (!(ptr)) return -1; \
    memcpy((ptr), buf+pos, _l); ((char*)(ptr))[_l] = '\0'; \
    pos += _l; (len) = _l; \
} while(0)

    uint32_t ncols;
    R4(ncols);
    if (ncols > 256) return -1;

    char **values   = calloc(ncols, sizeof(char*));
    char **colnames = calloc(ncols, sizeof(char*));
    if (!values || !colnames) { free(values); free(colnames); return -1; }

    for (uint32_t i = 0; i < ncols; i++) {
        uint32_t dummy;
        RS(values[i], dummy);
        (void)dummy;
    }
    for (uint32_t i = 0; i < ncols; i++) {
        uint32_t dummy;
        RS(colnames[i], dummy);
        (void)dummy;
    }

    int r = 0;
    if (callback)
        r = callback(arg, (int)ncols, values, colnames);

    for (uint32_t i = 0; i < ncols; i++) { free(values[i]); free(colnames[i]); }
    free(values);
    free(colnames);
    return r;

#undef R4
#undef RS
}

int flexql_exec(FlexQL *db, const char *sql,
                int (*callback)(void*, int, char**, char**),
                void *arg, char **errmsg) {
    if (!db || !sql) return FLEXQL_ERROR;

    /* Send query */
    uint32_t sqllen = (uint32_t)strlen(sql) + 1;
    if (net_send(db->fd, MSG_QUERY, sql, sqllen) < 0) {
        if (errmsg) *errmsg = strdup("Failed to send query");
        return FLEXQL_ERROR;
    }

    /* Read responses until DONE or ERROR */
    int aborted = 0;
    for (;;) {
        uint8_t type;
        uint8_t *buf = NULL;
        uint32_t plen;
        if (net_recv(db->fd, &type, &buf, &plen) < 0) {
            if (errmsg) *errmsg = strdup("Connection lost");
            free(buf);
            return FLEXQL_ERROR;
        }

        if (type == MSG_DONE || type == MSG_OK) {
            free(buf);
            return FLEXQL_OK;
        }

        if (type == MSG_ERROR) {
            if (errmsg) *errmsg = buf ? strdup((char*)buf) : strdup("Unknown error");
            free(buf);
            return FLEXQL_ERROR;
        }

        if (type == MSG_RESULT_ROW && !aborted) {
            int r = parse_row_payload(buf, plen, callback, arg);
            if (r) aborted = 1; /* callback asked to abort; drain remaining */
        }
        free(buf);
    }
}

/* ── flexql_free ────────────────────────────────────────── */

void flexql_free(void *ptr) {
    free(ptr);
}
