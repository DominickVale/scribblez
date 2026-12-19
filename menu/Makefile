# Built by the top-level Makefile; `make` here works too.
PKGS = wayland-client cairo freetype2
CFLAGS ?= -O2 -Wall -Wno-unused-parameter -Wno-unused-result
DATADIR ?= /usr/local/share
XDG_SHELL = $(shell pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
LAYER = protocol/wlr-layer-shell-unstable-v1.xml

scribblez-menu: scribblez-menu.c wlr-layer-shell-unstable-v1-client-protocol.h wlr-layer-shell.o xdg-shell.o
	$(CC) $(CFLAGS) -DDATADIR='"$(DATADIR)"' -I. $(shell pkg-config --cflags $(PKGS)) -o $@ scribblez-menu.c \
		wlr-layer-shell.o xdg-shell.o $(shell pkg-config --libs $(PKGS)) -lm

wlr-layer-shell-unstable-v1-client-protocol.h: $(LAYER)
	wayland-scanner client-header $< $@
wlr-layer-shell.c: $(LAYER)
	wayland-scanner private-code $< $@
xdg-shell.c: $(XDG_SHELL)
	wayland-scanner private-code $< $@
%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f scribblez-menu *.o wlr-layer-shell.c xdg-shell.c *-client-protocol.h

.PHONY: clean
