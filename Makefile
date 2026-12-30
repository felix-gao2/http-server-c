CC         = gcc
STD_CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -Isrc
CFLAGS     = $(STD_CFLAGS) -O2 -g
LDFLAGS    = -lsqlite3 -pthread -lm

ASAN_CFLAGS = $(STD_CFLAGS) -O1 -g -fno-omit-frame-pointer \
              -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all
TSAN_CFLAGS = $(STD_CFLAGS) -O1 -g -fno-omit-frame-pointer -fsanitize=thread

SRC_DIR   = src
TEST_DIR  = tests
BUILD_DIR = build

SRCS     := $(wildcard $(SRC_DIR)/*.c)
MAIN_SRC := $(SRC_DIR)/main.c
LIB_SRCS := $(filter-out $(MAIN_SRC),$(SRCS))
LIB_OBJS := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(LIB_SRCS))
MAIN_OBJ := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(MAIN_SRC))

TEST_SRCS := $(wildcard $(TEST_DIR)/test_*.c)
TEST_BINS := $(patsubst $(TEST_DIR)/%.c,$(BUILD_DIR)/tests/%,$(TEST_SRCS))

BIN = $(BUILD_DIR)/http-server

.PHONY: all test unit-test sanitize tsan valgrind clean

all: $(BIN)

$(BIN): $(MAIN_OBJ) $(LIB_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD_DIR)/tests/%: $(TEST_DIR)/%.c $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -o $@ $< $(LIB_OBJS) $(LDFLAGS)

unit-test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do echo "== $$t =="; $$t; done

test: all unit-test
	@if [ -f $(TEST_DIR)/integration.py ]; then HTTP_SERVER_BIN=$(abspath $(BIN)) python3 $(TEST_DIR)/integration.py; fi

sanitize:
	$(MAKE) BUILD_DIR=build/asan CFLAGS="$(ASAN_CFLAGS)" test

tsan:
	TSAN_OPTIONS=halt_on_error=1 $(MAKE) BUILD_DIR=build/tsan CFLAGS="$(TSAN_CFLAGS)" test

valgrind: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do \
		echo "== memcheck: $$t =="; \
		valgrind --error-exitcode=1 --leak-check=full --quiet $$t; \
	done
	@echo "== helgrind: $(BUILD_DIR)/tests/test_pool =="
	@valgrind --error-exitcode=1 --tool=helgrind --quiet $(BUILD_DIR)/tests/test_pool

clean:
	rm -rf $(BUILD_DIR)
