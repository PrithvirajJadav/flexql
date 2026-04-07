/*
 * protocol.c — FlexQL wire protocol (TCP, length-prefixed)
 */
#include "network/protocol.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

/* ── I/O helpers ────────────────────────────────────────── */

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return -1;
        p += r; n -= (size_t)r;
    }
    return 0;
}

/* ── net_send ───────────────────────────────────────────── */

int net_send(int fd, uint8_t type, const void *payload, uint32_t paylen) {
    uint8_t hdr[5];
    encode_u32(hdr, paylen + 1);   /* total length = 1 (type) + payload */
    hdr[4] = type;
    if (write_all(fd, hdr, 5) < 0) return -1;
    if (paylen && payload)
        if (write_all(fd, payload, paylen) < 0) return -1;
    return 0;
}

/* ── net_recv ───────────────────────────────────────────── */

int net_recv(int fd, uint8_t *type, uint8_t **buf, uint32_t *paylen) {
    uint8_t hdr[5];
    if (read_all(fd, hdr, 5) < 0) return -1;
    uint32_t total = decode_u32(hdr);
    *type = hdr[4];
    uint32_t plen = (total > 0) ? (total - 1) : 0;
    *paylen = plen;
    if (plen > MAX_MSG_SIZE) return -1;
    *buf = NULL;
    if (plen > 0) {
        *buf = malloc(plen + 1);
        if (!*buf) return -1;
        if (read_all(fd, *buf, plen) < 0) { free(*buf); *buf = NULL; return -1; }
        (*buf)[plen] = '\0';
    }
    return 0;
}

/* ── Row sender ─────────────────────────────────────────── */

int net_send_row(int fd, int ncols, char **values, char **colnames) {
    /* Build payload:
     * [ncols:4][val0_len:4][val0…]…[name0_len:4][name0…]…
     */
    uint8_t  buf[MAX_MSG_SIZE];
    uint32_t pos = 0;

#define PUT4(v) do { encode_u32(buf+pos,(v)); pos+=4; } while(0)
#define PUTS(s) do { \
    uint32_t l=(uint32_t)strlen(s?s:"NULL"); \
    if(pos+4+l>=MAX_MSG_SIZE) return -1; \
    PUT4(l); memcpy(buf+pos,s?s:"NULL",l); pos+=l; \
} while(0)

    if (pos + 4 >= MAX_MSG_SIZE) return -1;
    PUT4((uint32_t)ncols);
    for (int i = 0; i < ncols; i++) PUTS(values[i]);
    for (int i = 0; i < ncols; i++) PUTS(colnames[i]);

#undef PUT4
#undef PUTS

    return net_send(fd, MSG_RESULT_ROW, buf, pos);
}

int net_send_ok(int fd)   { return net_send(fd, MSG_OK,   NULL, 0); }
int net_send_done(int fd) { return net_send(fd, MSG_DONE, NULL, 0); }

int net_send_error(int fd, const char *msg) {
    return net_send(fd, MSG_ERROR, msg, (uint32_t)strlen(msg)+1);
}
