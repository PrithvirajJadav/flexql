#pragma once
/*
 * FlexQL wire protocol (simple length-prefixed messages over TCP)
 *
 * Every message:
 *   [4-byte total length, big-endian][1-byte msg_type][payload…]
 *
 * Client → Server:
 *   MSG_QUERY   : [sql string, null-terminated]
 *
 * Server → Client:
 *   MSG_RESULT_ROW : [ncols:4][col0_len:4][col0…][colN_len:4][colN…]
 *                    [colname0_len:4][name0…]…[colnameN…]
 *   MSG_OK          : (no payload) — for DDL/DML success
 *   MSG_ERROR       : [error string, null-terminated]
 *   MSG_DONE        : signals end of result set
 */

#include <stdint.h>
#include <stddef.h>

#define PROTO_MAGIC     0xF1EC
#define MSG_QUERY       0x01
#define MSG_RESULT_ROW  0x02
#define MSG_OK          0x03
#define MSG_ERROR       0x04
#define MSG_DONE        0x05

/* Max message size: 64 KB (protects server from runaway clients) */
#define MAX_MSG_SIZE    (64 * 1024)

/*
 * Send a full message to fd.
 * type     : one of MSG_* constants
 * payload  : raw bytes (may be NULL if paylen==0)
 * Returns 0 on success, -1 on error.
 */
int net_send(int fd, uint8_t type, const void *payload, uint32_t paylen);

/*
 * Receive a full message from fd.
 * *type is set to the message type.
 * *buf is set to a malloc'd payload (caller must free).
 * *paylen is set to payload length.
 * Returns 0 on success, -1 on EOF/error.
 */
int net_recv(int fd, uint8_t *type, uint8_t **buf, uint32_t *paylen);

/*
 * Send a result row.
 * ncols   : number of columns
 * values  : array of null-terminated strings (NULL → sends "NULL")
 * colnames: array of null-terminated column name strings
 */
int net_send_row(int fd, int ncols, char **values, char **colnames);

/*
 * Send MSG_OK or MSG_DONE.
 */
int net_send_ok  (int fd);
int net_send_done(int fd);

/*
 * Send MSG_ERROR with a message.
 */
int net_send_error(int fd, const char *msg);

/* Helpers: big-endian 32-bit encode/decode */
static inline void encode_u32(uint8_t *b, uint32_t v) {
    b[0]=(v>>24)&0xFF; b[1]=(v>>16)&0xFF;
    b[2]=(v>>8)&0xFF;  b[3]=v&0xFF;
}
static inline uint32_t decode_u32(const uint8_t *b) {
    return ((uint32_t)b[0]<<24)|((uint32_t)b[1]<<16)|
           ((uint32_t)b[2]<<8)|(uint32_t)b[3];
}
