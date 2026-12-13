PKGS = wlroots-0.20 wayland-server xkbcommon cairo libdrm
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -DWLR_USE_UNSTABLE -I. $(shell pkg-config --cflags $(PKGS))
LDLIBS = $(shell pkg-config --libs $(PKGS))
PREFIX ?= /usr/local
PROTOCOLS = $(shell pkg-config --variable=pkgdatadir wayland-protocols)

all: arqwm

xdg-shell-protocol.h:
	wayland-scanner server-header $(PROTOCOLS)/stable/xdg-shell/xdg-shell.xml $@

arqwm: arqwm.c xdg-shell-protocol.h
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)

install: arqwm
	install -Dm755 arqwm $(DESTDIR)$(PREFIX)/bin/arqwm

clean:
	rm -f arqwm xdg-shell-protocol.h

.PHONY: all install clean
