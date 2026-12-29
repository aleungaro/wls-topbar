PREFIX  ?= /usr/local
DESTDIR ?=

CC      ?= gcc
SCANNER := wayland-scanner
BUILD   := build
PROTO   := protocols
SRC     := src

PKG_DEPS := wayland-client freetype2
CFLAGS   ?= -O2 -g -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE
EXTRA_CFLAGS ?=
ALL_CFLAGS := $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Wno-unused-parameter \
              -D_POSIX_C_SOURCE=200809L -I$(SRC) -I$(BUILD) \
              $(shell pkg-config --cflags $(PKG_DEPS)) $(EXTRA_CFLAGS)
LDFLAGS  ?= -Wl,-z,relro,-z,now -pie
ALL_LDFLAGS := $(LDFLAGS) -Wl,--as-needed $(shell pkg-config --libs $(PKG_DEPS)) -lm

PROTO_HDRS := \
	$(BUILD)/xdg-shell-client-protocol.h \
	$(BUILD)/wlr-layer-shell-unstable-v1-client-protocol.h \
	$(BUILD)/fractional-scale-v1-client-protocol.h \
	$(BUILD)/viewporter-client-protocol.h \
	$(BUILD)/cursor-shape-v1-client-protocol.h \
	$(BUILD)/ext-workspace-v1-client-protocol.h \
	$(BUILD)/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h

PROTO_SRCS := \
	$(BUILD)/xdg-shell-protocol.c \
	$(BUILD)/wlr-layer-shell-unstable-v1-protocol.c \
	$(BUILD)/fractional-scale-v1-protocol.c \
	$(BUILD)/viewporter-protocol.c \
	$(BUILD)/cursor-shape-v1-protocol.c \
	$(BUILD)/ext-workspace-v1-protocol.c \
	$(BUILD)/wlr-foreign-toplevel-management-unstable-v1-protocol.c

APP_SRCS := \
	$(SRC)/main.c \
	$(SRC)/config.c \
	$(SRC)/render.c \
	$(SRC)/ipc_client.c \
	$(SRC)/sysinfo.c \
	$(SRC)/wl_wm.c

APP_OBJS   := $(patsubst $(SRC)/%.c,$(BUILD)/%.o,$(APP_SRCS))
PROTO_OBJS := $(patsubst $(BUILD)/%.c,$(BUILD)/%.o,$(PROTO_SRCS))

.PHONY: all clean test soak bench install uninstall

all: $(BUILD)/wls-topbar

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/%-client-protocol.h: $(PROTO)/%.xml | $(BUILD)
	$(SCANNER) client-header $< $@

$(BUILD)/%-protocol.c: $(PROTO)/%.xml | $(BUILD)
	$(SCANNER) private-code $< $@

$(BUILD)/%.o: $(SRC)/%.c $(SRC)/wls_topbar.h $(PROTO_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

$(BUILD)/%-protocol.o: $(BUILD)/%-protocol.c | $(BUILD)
	$(CC) $(ALL_CFLAGS) -Wno-pedantic -c $< -o $@

$(BUILD)/%-protocol-san.o: $(BUILD)/%-protocol.c | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(SAN_FLAGS) -Wno-pedantic -c $< -o $@

$(BUILD)/wls-topbar: $(APP_OBJS) $(PROTO_OBJS)
	$(CC) $^ $(ALL_LDFLAGS) -o $@

$(BUILD)/test_wls_topbar: tests/test_wls_topbar.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(SRC)/wl_wm.c $(BUILD)/ext-workspace-v1-protocol.o $(BUILD)/wlr-foreign-toplevel-management-unstable-v1-protocol.o $(SRC)/wls_topbar.h $(PROTO_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) -DSTB_TESTING tests/test_wls_topbar.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(SRC)/wl_wm.c $(BUILD)/ext-workspace-v1-protocol.o $(BUILD)/wlr-foreign-toplevel-management-unstable-v1-protocol.o $(ALL_LDFLAGS) -o $@

test: $(BUILD)/test_wls_topbar
	./$(BUILD)/test_wls_topbar

SAN_FLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer

$(BUILD)/test_wls_topbar_san: tests/test_wls_topbar.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(SRC)/wl_wm.c $(BUILD)/ext-workspace-v1-protocol-san.o $(BUILD)/wlr-foreign-toplevel-management-unstable-v1-protocol-san.o $(SRC)/wls_topbar.h $(PROTO_HDRS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(SAN_FLAGS) -DSTB_TESTING tests/test_wls_topbar.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(SRC)/wl_wm.c $(BUILD)/ext-workspace-v1-protocol-san.o $(BUILD)/wlr-foreign-toplevel-management-unstable-v1-protocol-san.o $(ALL_LDFLAGS) -o $@

$(BUILD)/test_soak: tests/test_soak.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(SRC)/wls_topbar.h | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(SAN_FLAGS) tests/test_soak.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(LDFLAGS) -Wl,--as-needed $(shell pkg-config --libs freetype2) -lm -o $@

soak: $(BUILD)/test_soak $(BUILD)/test_wls_topbar_san
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=1 ./$(BUILD)/test_wls_topbar_san
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ASAN_OPTIONS=detect_leaks=1 ./$(BUILD)/test_soak

$(BUILD)/bench: tests/bench.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(SRC)/wls_topbar.h | $(BUILD)
	$(CC) $(ALL_CFLAGS) tests/bench.c $(SRC)/config.c $(SRC)/render.c $(SRC)/ipc_client.c $(SRC)/sysinfo.c $(LDFLAGS) -Wl,--as-needed $(shell pkg-config --libs freetype2) -lm -o $@

bench: $(BUILD)/bench
	./$(BUILD)/bench

install: all
	install -Dm755 $(BUILD)/wls-topbar $(DESTDIR)$(PREFIX)/bin/wls-topbar
	install -Dm644 extra/wls-topbar.1 $(DESTDIR)$(PREFIX)/share/man/man1/wls-topbar.1
	install -dm755 $(DESTDIR)$(PREFIX)/lib/systemd/user
	sed 's|@PREFIX@|$(PREFIX)|g' extra/wls-topbar.service > $(DESTDIR)$(PREFIX)/lib/systemd/user/wls-topbar.service
	chmod 644 $(DESTDIR)$(PREFIX)/lib/systemd/user/wls-topbar.service
	install -Dm644 config.conf $(DESTDIR)$(PREFIX)/share/wls-topbar/config.conf
	install -dm755 $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers
	install -Dm755 extra/status-helpers/wls-status-bt.sh $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/wls-status-bt.sh
	install -Dm755 extra/status-helpers/wls-status-dnd.sh $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/wls-status-dnd.sh
	install -Dm755 extra/status-helpers/wls-status-media.sh $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/wls-status-media.sh
	install -Dm644 extra/status-helpers/README.md $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/README.md
	install -Dm644 LICENSE $(DESTDIR)$(PREFIX)/share/licenses/wls-topbar/LICENSE

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/wls-topbar
	rm -f $(DESTDIR)$(PREFIX)/share/man/man1/wls-topbar.1
	rm -f $(DESTDIR)$(PREFIX)/lib/systemd/user/wls-topbar.service
	rm -f $(DESTDIR)$(PREFIX)/share/wls-topbar/config.conf
	rm -f $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/wls-status-bt.sh
	rm -f $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/wls-status-dnd.sh
	rm -f $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/wls-status-media.sh
	rm -f $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/README.md
	rm -f $(DESTDIR)$(PREFIX)/share/licenses/wls-topbar/LICENSE
	rmdir --ignore-fail-on-non-empty $(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers $(DESTDIR)$(PREFIX)/share/wls-topbar $(DESTDIR)$(PREFIX)/share/licenses/wls-topbar 2>/dev/null || true

clean:
	rm -rf $(BUILD)
