# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Kuimuztion

APP_ID := io.github.kuimuztion.material-shell
TARGET := gamut
TEST_BIN := build/test_core
PREFIX ?= /usr/local
CC ?= gcc

PKGS := gtk4 gtk4-layer-shell-0 gdk-pixbuf-2.0 gio-2.0 gio-unix-2.0 \
	wayland-client epoxy gstreamer-1.0 gstreamer-app-1.0 \
	gstreamer-video-1.0 liblz4 json-glib-1.0 libpng
INC_DIR := include
HDRS := $(wildcard $(INC_DIR)/*.h)
GEN_DIR := build/gen
GAMMA_XML := protocols/wlr-gamma-control-unstable-v1.xml
GAMMA_HDR := $(GEN_DIR)/wlr-gamma-control-unstable-v1-client-protocol.h
GAMMA_SRC := $(GEN_DIR)/wlr-gamma-control-unstable-v1-client-protocol.c
SHOT_XML := protocols/wlr-screencopy-unstable-v1.xml
SHOT_HDR := $(GEN_DIR)/wlr-screencopy-unstable-v1-client-protocol.h
SHOT_SRC := $(GEN_DIR)/wlr-screencopy-unstable-v1-client-protocol.c
ICON_SVG := data/$(APP_ID).svg
ICON_HDR := $(GEN_DIR)/app_icon_svg.h
PROTO_HDRS := $(GAMMA_HDR) $(SHOT_HDR) $(ICON_HDR)

CORE_SRCS := src/config.c src/i18n.c src/palette.c src/bar_live.c \
	src/render.c src/icons.c \
	src/icon_watch.c src/niri_ws.c src/thumbs.c src/sys_ctrl.c \
	src/default_apps.c src/shot_core.c src/dock_model.c src/shell_ipc.c \
	src/keybinds.c src/panel_core.c src/win_key.c src/wall_lib.c \
	src/we_pkg.c src/we_shader.c src/we_puppet.c src/we_particles.c \
	src/net_bt_core.c src/pkg_core.c
UI_SRCS := src/theme_css.c src/preview.c src/icon_ui.c src/sys_ui.c \
	src/default_apps_ui.c src/keybinds_ui.c src/dev_ui.c src/calendar.c \
	src/launcher.c src/dock.c src/quick_panel.c src/right_panel.c \
	src/m3_widgets.c src/net_bt_ui.c src/hub_ui.c src/shell_daemon.c \
	src/screenshot.c src/we_video.c src/we_scene.c \
	src/wall_daemon.c src/wall_fade.c src/wall_ui.c src/app.c src/main.c
ALL_SRCS := $(CORE_SRCS) $(UI_SRCS)
TEST_SRCS := $(CORE_SRCS) tests/test_core.c

WARN_FLAGS := -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 \
	-Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations \
	-Wundef -Wmisleading-indentation -Wimplicit-fallthrough
PKG_CFLAGS := $(shell pkg-config --cflags $(PKGS) | sed 's/-I/-isystem /g') \
	-isystem $(GEN_DIR)
PKG_LIBS := $(shell pkg-config --libs $(PKGS)) -lm

REL_CFLAGS := -std=gnu17 -O2 $(WARN_FLAGS) -I$(INC_DIR) $(PKG_CFLAGS)
DBG_CFLAGS := -std=gnu17 -g -O0 $(WARN_FLAGS) -fno-omit-frame-pointer \
	-I$(INC_DIR) $(PKG_CFLAGS)
SAN_FLAGS := -fsanitize=address,undefined

REL_OBJS := $(patsubst src/%.c,build/rel/%.o,$(ALL_SRCS)) \
	build/rel/gamma_proto.o build/rel/shot_proto.o
DBG_OBJS := $(patsubst src/%.c,build/dbg/%.o,$(ALL_SRCS)) \
	build/dbg/gamma_proto.o build/dbg/shot_proto.o

all: $(TARGET)

$(GAMMA_HDR): $(GAMMA_XML)
	@mkdir -p $(GEN_DIR)
	wayland-scanner client-header $< $@

$(GAMMA_SRC): $(GAMMA_XML)
	@mkdir -p $(GEN_DIR)
	wayland-scanner private-code $< $@

$(SHOT_HDR): $(SHOT_XML)
	@mkdir -p $(GEN_DIR)
	wayland-scanner client-header $< $@

$(SHOT_SRC): $(SHOT_XML)
	@mkdir -p $(GEN_DIR)
	wayland-scanner private-code $< $@

$(ICON_HDR): $(ICON_SVG)
	@mkdir -p $(GEN_DIR)
	@printf '/* Auto-generated from %s */\nstatic const unsigned char ms_app_icon_svg_bytes[] = {\n' "$<" > $@
	@od -An -tx1 -v "$<" | awk '{ printf "\t"; for (i = 1; i <= NF; i++) printf "0x%s,", $$i; printf "\n" }' >> $@
	@printf '\t0x00\n};\n' >> $@

build/rel/gamma_proto.o: $(GAMMA_SRC) $(GAMMA_HDR)
	@mkdir -p build/rel
	$(CC) -std=gnu17 -O2 $(PKG_CFLAGS) -c -o $@ $<

build/dbg/gamma_proto.o: $(GAMMA_SRC) $(GAMMA_HDR)
	@mkdir -p build/dbg
	$(CC) -std=gnu17 -g -O0 $(PKG_CFLAGS) -c -o $@ $<

build/rel/shot_proto.o: $(SHOT_SRC) $(SHOT_HDR)
	@mkdir -p build/rel
	$(CC) -std=gnu17 -O2 $(PKG_CFLAGS) -c -o $@ $<

build/dbg/shot_proto.o: $(SHOT_SRC) $(SHOT_HDR)
	@mkdir -p build/dbg
	$(CC) -std=gnu17 -g -O0 $(PKG_CFLAGS) -c -o $@ $<

$(TARGET): $(REL_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(PKG_LIBS)

debug: build/dbg/$(TARGET)

build/dbg/$(TARGET): $(DBG_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(PKG_LIBS)

build/rel/%.o: src/%.c $(HDRS) $(PROTO_HDRS)
	@mkdir -p build/rel
	$(CC) $(REL_CFLAGS) $(CFLAGS) -c -o $@ $<

build/dbg/%.o: src/%.c $(HDRS) $(PROTO_HDRS)
	@mkdir -p build/dbg
	$(CC) $(DBG_CFLAGS) $(CFLAGS) -c -o $@ $<

test: $(CORE_SRCS) $(GAMMA_SRC) $(SHOT_SRC) $(PROTO_HDRS) tests/test_core.c $(HDRS)
	@mkdir -p build/rel
	$(CC) -std=gnu17 -O2 $(PKG_CFLAGS) -c -o build/rel/gamma_proto.o \
		$(GAMMA_SRC)
	$(CC) -std=gnu17 -O2 $(PKG_CFLAGS) -c -o build/rel/shot_proto.o \
		$(SHOT_SRC)
	$(CC) $(REL_CFLAGS) $(CFLAGS) -o $(TEST_BIN) $(TEST_SRCS) \
		build/rel/gamma_proto.o build/rel/shot_proto.o $(PKG_LIBS)
	./$(TEST_BIN)

test-debug: $(CORE_SRCS) $(GAMMA_SRC) $(SHOT_SRC) $(PROTO_HDRS) tests/test_core.c $(HDRS)
	@mkdir -p build/dbg
	$(CC) -std=gnu17 -g -O0 $(PKG_CFLAGS) -c -o build/dbg/gamma_proto.o \
		$(GAMMA_SRC)
	$(CC) -std=gnu17 -g -O0 $(PKG_CFLAGS) -c -o build/dbg/shot_proto.o \
		$(SHOT_SRC)
	$(CC) $(DBG_CFLAGS) $(CFLAGS) -o build/test_core_dbg \
		$(TEST_SRCS) build/dbg/gamma_proto.o build/dbg/shot_proto.o \
		$(PKG_LIBS)
	./build/test_core_dbg

test-san: $(CORE_SRCS) $(GAMMA_SRC) $(SHOT_SRC) $(PROTO_HDRS) tests/test_core.c $(HDRS)
	@mkdir -p build/dbg
	$(CC) -std=gnu17 -g -O0 $(SAN_FLAGS) $(PKG_CFLAGS) \
		-c -o build/dbg/gamma_proto_san.o $(GAMMA_SRC)
	$(CC) -std=gnu17 -g -O0 $(SAN_FLAGS) $(PKG_CFLAGS) \
		-c -o build/dbg/shot_proto_san.o $(SHOT_SRC)
	$(CC) $(DBG_CFLAGS) $(SAN_FLAGS) $(CFLAGS) -o build/test_core_san \
		$(TEST_SRCS) build/dbg/gamma_proto_san.o \
		build/dbg/shot_proto_san.o $(PKG_LIBS)
	./build/test_core_san

check-width:
	@python3 -c 'import sys, unicodedata as u; err = 0; \
		[print(f"{p}:{n}: {w} cols") or (err := 1) \
		for p in sys.argv[1:] \
		for n, s in enumerate(open(p, encoding="utf-8"), 1) \
		if (w := sum(2 if u.east_asian_width(c) in "WF" else 1 \
			for c in s.rstrip("\n").expandtabs(8))) > 80]; \
		sys.exit(err)' src/*.c include/*.h tests/*.c

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)
	install -Dm644 data/$(APP_ID).desktop \
		$(DESTDIR)$(PREFIX)/share/applications/$(APP_ID).desktop
	install -Dm644 data/$(APP_ID).svg \
		$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APP_ID).svg
	install -Dm644 data/kitty/kitty.conf \
		$(DESTDIR)$(PREFIX)/share/gamut/kitty/kitty.conf
	install -Dm644 data/kitty/theme.conf \
		$(DESTDIR)$(PREFIX)/share/gamut/kitty/theme.conf
	install -Dm644 data/wallpapers/default.png \
		$(DESTDIR)$(PREFIX)/share/gamut/wallpapers/default.png

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET)
	rm -f $(DESTDIR)$(PREFIX)/share/applications/$(APP_ID).desktop
	rm -f $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APP_ID).svg
	rm -rf $(DESTDIR)$(PREFIX)/share/gamut

clean:
	rm -rf build $(TARGET)

.PHONY: all debug test test-debug test-san check-width install uninstall clean
