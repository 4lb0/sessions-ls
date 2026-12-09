CC ?= cc
CSTD := -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
WARN := -Wall -Wextra -Wno-unused-parameter
OPT ?= -O2

# Single source of truth for the version: the Python picker.
VERSION := $(shell sed -n 's/^VERSION = "\(.*\)"/\1/p' sessions-ls.py)

# sqlite3 is an external dependency. Use the system library by default; a
# release build sets SQLITE_SRC to an amalgamation and SQLITE_LIBS= so the
# binary can be linked statically (see scripts/build-release.sh).
SQLITE_CFLAGS ?= $(shell pkg-config --cflags sqlite3 2>/dev/null)
SQLITE_LIBS ?= $(shell pkg-config --libs sqlite3 2>/dev/null || echo -lsqlite3)
SQLITE_SRC ?=
CFLAGS_EXTRA ?=
LDFLAGS_EXTRA ?=

BUILD := build
SL_FAST_SRC := $(wildcard src/sl_fast/*.c)
SQLITE_OBJ := $(if $(SQLITE_SRC),$(BUILD)/sqlite3.o)
VERSION_DEF := -DSL_VERSION='"$(VERSION)"'

.PHONY: all clean
all: $(BUILD)/tlock
ifneq ($(SL_FAST_SRC),)
all: $(BUILD)/sl-fast
endif

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/tlock: src/tlock/tlock.c | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(OPT) $(CFLAGS_EXTRA) \
		-o $@ $< $(LDFLAGS_EXTRA)

$(BUILD)/sqlite3.o: $(SQLITE_SRC) | $(BUILD)
	$(CC) $(CSTD) $(WARN) $(OPT) $(SQLITE_CFLAGS) $(CFLAGS_EXTRA) \
		-DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DQS=0 \
		-c -o $@ $<

$(BUILD)/sl-fast: $(SL_FAST_SRC) $(SQLITE_OBJ) | $(BUILD)
	$(CC) $(CSTD) $(VERSION_DEF) $(WARN) $(OPT) $(SQLITE_CFLAGS) \
		$(CFLAGS_EXTRA) -o $@ $(SL_FAST_SRC) $(SQLITE_OBJ) \
		$(SQLITE_LIBS) $(LDFLAGS_EXTRA) -lm

clean:
	rm -rf $(BUILD)
