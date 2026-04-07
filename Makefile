# ─────────────────────────────────────────────────────────────
#  FlexQL Makefile
#  Targets:
#    make all          — build server + client
#    make server       — flexql-server only
#    make client       — flexql-client only
#    make benchmark    — build benchmark tool
#    make clean        — remove build artefacts
#    make run-server   — start server on port 9000 (foreground)
# ─────────────────────────────────────────────────────────────

CC      := gcc
CXX     := g++
CFLAGS  := -std=c11 -Wall -Wextra -O2 -g \
           -Iinclude \
           -D_GNU_SOURCE \
           -D_POSIX_C_SOURCE=200809L
LDFLAGS := -lpthread
CXXFLAGS := -std=c++17 -Wall -Wextra -O2 -g -Iinclude -D_GNU_SOURCE

# Optional readline support for the REPL
READLINE_LIBS := -lreadline
READLINE_FLAG := -DUSE_READLINE=1

# Detect readline availability
HAVE_RL := $(shell echo '\#include <readline/readline.h>' | \
              $(CC) -x c - -lreadline -o /dev/null 2>/dev/null && echo yes)
ifeq ($(HAVE_RL),yes)
  CLIENT_CFLAGS  := $(READLINE_FLAG)
  CLIENT_LDFLAGS := $(READLINE_LIBS)
endif

# ── Source groups ─────────────────────────────────────────────

COMMON_SRCS := \
  src/storage/storage.c   \
  src/storage/catalog.c   \
  src/cache/buffer_pool.c \
  src/index/btree.c       \
  src/parser/parser.c     \
  src/query/executor.c    \
  src/network/protocol.c

SERVER_SRCS := $(COMMON_SRCS) src/server/server.c
CLIENT_SRCS := src/client/client.c src/client/repl.c src/network/protocol.c
BENCH_SRCS  := src/client/client.c src/network/protocol.c scripts/benchmark.c

# ── Object files ──────────────────────────────────────────────

BUILDDIR := build

SERVER_OBJS := $(patsubst src/%.c,$(BUILDDIR)/%.o,$(SERVER_SRCS))
CLIENT_OBJS := $(patsubst src/%.c,$(BUILDDIR)/%.o,$(CLIENT_SRCS))
BENCH_OBJS  := $(patsubst src/%.c,$(BUILDDIR)/%.o,\
                 $(filter src/%,$(BENCH_SRCS))) \
               $(BUILDDIR)/scripts/benchmark.o

# ── Top-level targets ─────────────────────────────────────────

.PHONY: all server client benchmark benchmark-cpp clean run-server dirs

all: dirs server client

server: dirs bin/flexql-server

client: dirs bin/flexql-client

benchmark: dirs bin/flexql-bench

benchmark-cpp: dirs bin/benchmark_flexql

# ── Linking ───────────────────────────────────────────────────

bin/flexql-server: $(SERVER_OBJS)
	$(CC) $^ -o $@ $(LDFLAGS)
	@echo "  LD  $@"

bin/flexql-client: $(CLIENT_OBJS)
	$(CC) $^ -o $@ $(LDFLAGS) $(CLIENT_LDFLAGS)
	@echo "  LD  $@"

bin/flexql-bench: $(BENCH_OBJS)
	$(CC) $^ -o $@ $(LDFLAGS)
	@echo "  LD  $@"

bin/benchmark_flexql: $(BUILDDIR)/client/client.o $(BUILDDIR)/network/protocol.o $(BUILDDIR)/benchmark_flexql.o
	$(CXX) $^ -o $@ $(LDFLAGS)
	@echo "  LD  $@"

# ── Compilation rules ─────────────────────────────────────────

# Generic rule: src/**/*.c → build/**/*.o
$(BUILDDIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
	@echo "  CC  $<"

# Client objects get the readline flag
$(BUILDDIR)/client/%.o: src/client/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(CLIENT_CFLAGS) -c $< -o $@
	@echo "  CC  $<"

# Benchmark script
$(BUILDDIR)/scripts/benchmark.o: scripts/benchmark.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
	@echo "  CC  $<"

$(BUILDDIR)/benchmark_flexql.o: benchmark_flexql.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@
	@echo "  CXX $<"

# ── Utility targets ───────────────────────────────────────────

dirs:
	@mkdir -p bin build/storage build/cache build/index \
	          build/parser build/query build/network    \
	          build/server build/client build/scripts   \
	          data/tables data/indexes data/wal

clean:
	rm -rf build bin data/tables data/indexes data/wal data/catalog.bin
	@echo "Cleaned."

run-server: server
	./bin/flexql-server 9000

test: dirs
	$(CC) $(CFLAGS) \
	  tests/test_all.c \
	  $(COMMON_SRCS) \
	  -o bin/test_all $(LDFLAGS)
	@echo "  LD  bin/test_all"
	./bin/test_all

# ── Header dependency tracking ────────────────────────────────
# Let gcc generate .d files automatically
DEPFLAGS = -MMD -MP
$(BUILDDIR)/%.o: CFLAGS += $(DEPFLAGS)
-include $(shell find $(BUILDDIR) -name '*.d' 2>/dev/null)
