# FlexQL

A flexible SQL-like database driver built from scratch in C11.

FlexQL is a complete client-server relational database engine implementing a meaningful subset of SQL. It was designed to demonstrate how production databases work internally — with a disk-oriented storage engine, LRU buffer pool, B+ tree indexing, and a multithreaded server — without relying on any external database libraries.

---

## Features

| Layer | What was built |
|---|---|
| **Storage** | Slotted-page heap files (4 KB pages), binary row encoding, tombstone deletes |
| **Buffer pool** | 1024-frame LRU cache with dirty writeback and pin/unpin protocol |
| **Indexing** | B+ tree on the primary key column — point lookups in O(log n), range scans via leaf sibling chain |
| **Parser** | Hand-written tokenizer and recursive parser — no lex/yacc |
| **Query engine** | CREATE TABLE, single-row and batched INSERT, SELECT (star and projected), WHERE, INNER JOIN, row expiry |
| **Server** | Fixed thread pool (16 workers), per-table mutex, catalog rwlock, background expiry sweeper, graceful shutdown on `Ctrl+C` |
| **Client API** | `flexql_open / flexql_close / flexql_exec / flexql_free` over TCP |
| **REPL** | Interactive terminal with pretty-printed tabular output and multi-line input |

---

## Quick start

### Requirements

- GCC 11+ or Clang 12+ with C11 support
- Linux x86-64 (uses `pread`/`pwrite`, POSIX threads)
- GNU Make
- `libreadline-dev` *(optional — enables arrow-key history in the REPL)*

### Build

```bash
git clone https://github.com/<your-username>/flexql.git
cd flexql
make all          # → bin/flexql-server + bin/flexql-client
make test         # 10 unit + integration tests
make benchmark    # → bin/flexql-bench
make benchmark-cpp # → bin/benchmark_flexql
```

### Run

**Terminal 1 — start the server:**
```bash
./bin/flexql-server 9000
# FlexQL server listening on port 9000
```

**Terminal 2 — open the interactive client:**
```bash
./bin/flexql-client 127.0.0.1 9000
```

---

## Example session

```
Connected to FlexQL server

flexql> CREATE TABLE student (
     ->   id   INT     PRIMARY KEY NOT NULL,
     ->   name VARCHAR NOT NULL,
     ->   gpa  DECIMAL NOT NULL
     -> );
OK

flexql> INSERT INTO student VALUES (1, 'Alice', 3.9);
OK

flexql> INSERT INTO student VALUES (2, 'Bob', 3.5);
OK

flexql> INSERT INTO student VALUES (3, 'Carol', 3.7);
OK

flexql> SELECT * FROM student;
+------+-------+-----+
| id   | name  | gpa |
+------+-------+-----+
| 1    | Alice | 3.9 |
| 2    | Bob   | 3.5 |
| 3    | Carol | 3.7 |
+------+-------+-----+
(3 rows)

flexql> SELECT * FROM student WHERE id = 2;
+------+------+-----+
| id   | name | gpa |
+------+------+-----+
| 2    | Bob  | 3.5 |
+------+------+-----+
(1 row)

flexql> SELECT * FROM student WHERE gpa > 3.6;
+------+-------+-----+
| id   | name  | gpa |
+------+-------+-----+
| 1    | Alice | 3.9 |
| 3    | Carol | 3.7 |
+------+-------+-----+
(2 rows)

flexql> CREATE TABLE enrol (sid INT NOT NULL, course VARCHAR NOT NULL);
OK

flexql> INSERT INTO enrol VALUES (1, 'Math');
flexql> INSERT INTO enrol VALUES (2, 'Science');

flexql> SELECT * FROM student INNER JOIN enrol ON student.id = enrol.sid;
+------+-------+-----+-----+---------+
| id   | name  | gpa | sid | course  |
+------+-------+-----+-----+---------+
| 1    | Alice | 3.9 | 1   | Math    |
| 2    | Bob   | 3.5 | 2   | Science |
+------+-------+-----+-----+---------+
(2 rows)

flexql> .exit
Connection closed
```

---

## SQL reference

### CREATE TABLE
```sql
CREATE TABLE name (
    col1 TYPE [NOT NULL] [PRIMARY KEY],
    col2 TYPE,
    ...
);
```
Supported types: `INT`, `DECIMAL`, `VARCHAR` (and aliases `TEXT`, `CHAR`, `FLOAT`, `INTEGER`).

### INSERT
```sql
INSERT INTO name VALUES (v1, v2, ...) [EXPIRES <unix_timestamp>];
INSERT INTO name VALUES (v1, v2, ...), (v1b, v2b, ...);
```
`EXPIRES` sets a row TTL as a Unix epoch second. Expired rows are invisible at read time and lazily cleaned by a background thread. Batched multi-row `INSERT` is supported for higher-throughput loads such as the benchmark client.

### SELECT
```sql
SELECT * FROM name;
SELECT col1, col2 FROM name;
SELECT * FROM name WHERE col op value;
SELECT * FROM a INNER JOIN b ON a.col = b.col [WHERE col op value];
```
WHERE operators: `=`, `!=`, `<`, `>`, `<=`, `>=`. One condition per query.

### Dot commands (REPL only)
| Command | Action |
|---|---|
| `.exit` | Close connection |
| `.help` | Show SQL reference |
| `.tables` | List all tables |

---

## Using the C API

```c
#include "flexql.h"

/* Callback invoked once per result row */
int print_row(void *arg, int ncols, char **values, char **colNames) {
    for (int i = 0; i < ncols; i++)
        printf("%s = %s\n", colNames[i], values[i]);
    printf("\n");
    return 0;   /* return 1 to abort early */
}

int main(void) {
    FlexQL *db   = NULL;
    char   *err  = NULL;

    /* Connect */
    if (flexql_open("127.0.0.1", 9000, &db) != FLEXQL_OK) {
        fprintf(stderr, "Connection failed\n");
        return 1;
    }

    /* DDL */
    flexql_exec(db,
        "CREATE TABLE student (id INT PRIMARY KEY NOT NULL, name VARCHAR NOT NULL)",
        NULL, NULL, &err);

    /* DML */
    flexql_exec(db, "INSERT INTO student VALUES (1, 'Alice')", NULL, NULL, &err);
    flexql_exec(db, "INSERT INTO student VALUES (2, 'Bob')",   NULL, NULL, &err);

    /* Query */
    flexql_exec(db, "SELECT * FROM student", print_row, NULL, &err);

    if (err) { fprintf(stderr, "Error: %s\n", err); flexql_free(err); }

    flexql_close(db);
    return 0;
}
```

Compile against the client library:
```bash
gcc myapp.c src/client/client.c src/network/protocol.c \
    -Iinclude -D_GNU_SOURCE -lpthread -o myapp
```

---

## Benchmark

FlexQL currently ships with two benchmark entry points:

```bash
# 1. C benchmark client that measures insert/scan/lookup throughput
./bin/flexql-server 9000 &
./bin/flexql-bench 127.0.0.1 9000 --rows 1000000

# 2. C++ benchmark client with batched INSERT support and built-in checks
./bin/flexql-server 9000 &
./bin/benchmark_flexql --host 127.0.0.1 --port 9000 --rows 1000000
./bin/benchmark_flexql --host 127.0.0.1 --port 9000 --unit-test

# 3. Automated script (starts/stops its own server)
bash scripts/run_benchmark.sh 10000000
```

Notes:
- `benchmark_flexql.cpp` defaults to `127.0.0.1:9000`.
- The C++ benchmark batches inserts (`INSERT_BATCH_SIZE = 128`) and relies on batched multi-row `INSERT` support in the server.
- Large benchmark runs write directly into `data/tables/*.dat` and `data/indexes/*.idx`; the `data/wal/` directory is currently unused scaffolding rather than an active WAL implementation.

> **Performance notes**
> 1. **FSM hint** (`last_writable`) keeps insert placement close to O(1) for append-heavy loads.
> 2. **Direct positional I/O** uses `pread`/`pwrite` in the heap layer to avoid shared-stream races during long runs.
> 3. **Batched client inserts** reduce round trips substantially for the C++ benchmark.
> 4. **Dirty-page buffering** still relies on the OS page cache, with flush/sync at shutdown and buffer-pool flush points.

---

### Storage layer
Each table is stored in a heap file of 4 KB **slotted pages**. A page header tracks the slot array (growing upward) and record data (growing downward toward each other). Rows are binary-encoded: `[expire_ts:8][ncols:4][len:4][bytes]…`.

### Buffer pool
1024 frames of 4 KB each (4 MB total). LRU eviction policy. Dirty pages are written back on eviction or at server shutdown. The pool is guarded by a single mutex; I/O happens outside the lock.

### Persistence and WAL
FlexQL currently uses direct-write persistence: heap pages are written to `data/tables/*.dat`, indexes to `data/indexes/*.idx`, and the schema catalog to `data/catalog.bin`. The `data/wal/` directory exists, but a WAL/replay subsystem is not currently implemented, so crash recovery is not WAL-based.

### B+ tree index
One index file per table with a declared `PRIMARY KEY`. All nodes are 4 KB pages. Integer keys are stored big-endian with the sign bit flipped so lexicographic order matches numeric order. Leaf nodes form a doubly-linked chain for range scans. Splits propagate upward through an explicit path stack, creating a new root when necessary.

### Concurrency
| Resource | Lock |
|---|---|
| Schema catalog reads | `pthread_rwlock` shared |
| Schema catalog writes | `pthread_rwlock` exclusive |
| Per-table DML / INSERT | `pthread_mutex` per table |
| B+ tree structure | `pthread_rwlock` inside `BTreeIndex` |
| Buffer pool frame table | `pthread_mutex` global |

---

## Project layout

```
flexql/
├── include/
│   ├── flexql.h              ← public client API
│   ├── common/common.h       ← page layout, types, Schema
│   ├── storage/storage.h     ← heap file API
│   ├── storage/catalog.h     ← schema catalog
│   ├── cache/buffer_pool.h   ← LRU buffer pool
│   ├── index/btree.h         ← B+ tree index
│   ├── parser/parser.h       ← SQL parser / AST
│   ├── query/executor.h      ← query executor
│   └── network/protocol.h    ← wire protocol
├── src/
│   ├── storage/storage.c
│   ├── storage/catalog.c
│   ├── cache/buffer_pool.c
│   ├── index/btree.c
│   ├── parser/parser.c
│   ├── query/executor.c
│   ├── network/protocol.c
│   ├── server/server.c       ← main server binary
│   └── client/
│       ├── client.c          ← flexql_open/close/exec/free
│       └── repl.c            ← interactive REPL
├── benchmark_flexql.cpp      ← C++ benchmark client with batched inserts
├── tests/test_all.c          ← 10 unit + integration tests
├── scripts/
│   ├── benchmark.c           ← C benchmark tool source
│   ├── bench_inproc.c        ← in-process storage benchmark
│   └── run_benchmark.sh      ← automated benchmark script
└── Makefile
```

---

## Make targets

| Target | Action |
|---|---|
| `make all` | Build server + client |
| `make server` | Build `bin/flexql-server` only |
| `make client` | Build `bin/flexql-client` only |
| `make test` | Build and run all tests |
| `make benchmark` | Build `bin/flexql-bench` |
| `make benchmark-cpp` | Build `bin/benchmark_flexql` |
| `make run-server` | Start server on port 9000 |
| `make clean` | Remove build artefacts and data files |

---

## Implementation constraints

- No external database libraries
- No lex/yacc — parser is hand-written
- C11 only (`-std=c11`)
- All storage logic implemented from scratch
- Client API surface matches the assignment specification exactly

---

*FlexQL — Design Lab Project*
