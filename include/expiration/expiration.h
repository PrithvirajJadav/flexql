#pragma once
/*
 * expiration.h — Row TTL management
 *
 * The expiry timestamp (uint64_t Unix seconds) is embedded directly in
 * every row's binary header.  The executor skips expired rows at read
 * time (lazy expiry).  The background sweeper thread in server.c does
 * eager cleanup every 60 seconds (eager expiry).
 *
 * To insert a row that expires in 3600 seconds from now:
 *   uint64_t ts = (uint64_t)time(NULL) + 3600;
 *   INSERT INTO t VALUES (...) EXPIRES <ts>;
 *
 * expire_ts == 0 means the row never expires.
 */
#include <stdint.h>
#include <stdbool.h>
#include <time.h>

static inline bool expiry_check(uint64_t ts) {
    return (ts != 0 && ts <= (uint64_t)time(NULL));
}
