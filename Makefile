CC ?= cc
CSTD := -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
WARN := -Wall -Wextra -Wno-unused-parameter
OPT ?= -O2

# sqlite3 is an external dependency now: use the system library when present.
SQLITE_CFLAGS := $(shell pkg-config --cflags sqlite3 2>/dev/null)
SQLITE_LIBS := $(shell pkg-config --libs sqlite3 2>/dev/null || echo -lsqlite3)

BUILD := build
SL_FAST_SRC := $(wildcard src/sl_fast/*.c)

.PHONY: all clean
all: $(BUILD)/tlock
ifneq ($(SL_FAST_SRC),)
all: $(BUILD)/sl-fast
endif

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/tlock: src/tlock/tlock.c | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(OPT) -o $@ $<

$(BUILD)/sl-fast: $(SL_FAST_SRC) | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(OPT) $(SQLITE_CFLAGS) -o $@ $^ $(SQLITE_LIBS) -lm

clean:
	rm -rf $(BUILD)
