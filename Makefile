# MyTerminal
#   make            build ./myterminal
#   make test       unit tests, bash comparison and GUI tests
#   make SAN=address,undefined   (or SAN=thread) build with sanitizers
CC      ?= gcc
PKGS     = x11 xft fontconfig
CFLAGS  ?= -O2 -g
WARN     = -Wall -Wextra -Wpedantic -Wshadow -Wpointer-arith -Wstrict-prototypes
ALLCFLAGS = -std=c11 -D_GNU_SOURCE $(WARN) $(CFLAGS) $(shell pkg-config --cflags $(PKGS))
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lpthread

BUILD    = build$(if $(SAN),-$(firstword $(subst $(comma), ,$(SAN))))
comma   := ,
ifneq ($(SAN),)
# the instrumentation confuses gcc's format checks
ALLCFLAGS += -fsanitize=$(SAN) -fno-omit-frame-pointer -O1 -Wno-format-truncation -Wno-format-overflow
LDFLAGS   += -fsanitize=$(SAN)
BIN = $(BUILD)/myterminal
else
BIN = myterminal
endif

SRC  = $(wildcard src/*.c)
OBJ  = $(SRC:src/%.c=$(BUILD)/%.o)
CORE = $(filter-out $(BUILD)/main.o $(BUILD)/gui.o $(BUILD)/render.o,$(OBJ))

.PHONY: all test unit compat gui fuzz asan tsan oracle clean install
.DELETE_ON_ERROR:

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(ALLCFLAGS) -MMD -MP -c $< -o $@

$(BUILD):
	mkdir -p $@

-include $(OBJ:.o=.d)

# ---- tests ----------------------------------------------------------------
$(BUILD)/unit: tests/unit.c $(CORE)
	$(CC) $(ALLCFLAGS) -Isrc $(LDFLAGS) -o $@ $< $(CORE) $(LDLIBS)

$(BUILD)/gui_test: tests/gui_test.c | $(BUILD)
	$(CC) $(ALLCFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

unit: $(BUILD)/unit
	$(BUILD)/unit

compat: $(BIN)
	tests/bash_compat/run.sh $(BIN)

# Runs the real window on a virtual display, in thread and in process mode.
gui: $(BIN) $(BUILD)/gui_test
	xvfb-run -a -s "-screen 0 1280x1024x24" $(BUILD)/gui_test $(BIN)

test: unit compat gui

# Needs clang. FUZZ_TIME is in seconds.
FUZZ_TIME ?= 60
fuzz:
	mkdir -p build-fuzz/corpus build-fuzz/seed
	awk '{ f = "build-fuzz/seed/c" NR; printf "\002%s", $$0 > f; close(f) }' tests/bash_compat/oneline.txt
	clang -std=c11 -D_GNU_SOURCE -g -O1 -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined \
	    -Isrc -o build-fuzz/fuzz tests/fuzz.c $(filter-out src/main.c src/gui.c src/render.c,$(SRC)) -lpthread
	build-fuzz/fuzz -max_total_time=$(FUZZ_TIME) -max_len=2048 -timeout=5 -rss_limit_mb=1500 -close_fd_mask=2 \
	    -artifact_prefix=build-fuzz/ build-fuzz/corpus build-fuzz/seed

$(BUILD)/vtdump: tests/vtdump.c $(CORE)
	$(CC) $(ALLCFLAGS) -Isrc $(LDFLAGS) -o $@ $< $(CORE) $(LDLIBS)

# Needs python3 and tmux: the same byte streams must give the same screens.
oracle: $(BUILD)/vtdump
	python3 tests/vt_oracle.py $(BUILD)/vtdump 150

# ThreadSanitizer run of the GUI tests in thread mode.
tsan: $(BUILD)/gui_test
	$(MAKE) SAN=thread
	rm -rf build-thread/logs && mkdir -p build-thread/logs
	LOG_DIR=build-thread/logs SLOW=4 TSAN_OPTIONS=exitcode=0 \
	    xvfb-run -a -s "-screen 0 1280x1024x24" $(BUILD)/gui_test build-thread/myterminal thread
	python3 tests/tsan_filter.py build-thread/logs/

# AddressSanitizer and UBSan: every test, in both modes. ASan's allocator, unlike
# glibc's, is not safe across fork() in a threaded program, so in thread mode a
# child can very rarely hang inside ASan itself. Run again if that happens.
asan: $(BUILD)/gui_test
	$(MAKE) SAN=address,undefined all unit compat
	LSAN_OPTIONS=suppressions=$(CURDIR)/tests/lsan.supp:print_suppressions=0 SLOW=4 \
	    xvfb-run -a -s "-screen 0 1280x1024x24" $(BUILD)/gui_test build-address/myterminal

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(or $(PREFIX),/usr/local)/bin/myterminal

clean:
	rm -rf build build-* myterminal
