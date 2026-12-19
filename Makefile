# Scribblez
#   make                              build the menu daemon and the OpenTabletDriver plugin
#   make install [PREFIX=/usr/local]  tools, shared files, desktop entries (sudo for system prefixes)
#   make install-otd                  the OpenTabletDriver plugin, for the current user (no sudo)
#   scribblez setup                   then: add the filters to OpenTabletDriver, copy the example menu
PREFIX ?= /usr/local
DESTDIR ?=
BINDIR = $(PREFIX)/bin
LIBDIR = $(PREFIX)/lib/scribblez
DATADIR = $(PREFIX)/share
OTD_PLUGINS ?= $(or $(XDG_CONFIG_HOME),$(HOME)/.config)/OpenTabletDriver/Plugins
TOOLS = scribblez scribblez-random scribblez-pressure scribblez-sketch
DESKTOP = scribblez scribblez-random scribblez-pressure scribblez-sketch

all: menu otd

menu:
	$(MAKE) -C menu DATADIR=$(DATADIR)

otd:
	cd otd && dotnet build -c Release -o out

install: menu
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR) $(DESTDIR)$(DATADIR)/scribblez $(DESTDIR)$(DATADIR)/applications
	for t in $(TOOLS); do install -m755 bin/$$t $(DESTDIR)$(BINDIR)/$$t; done
	install -m755 menu/scribblez-menu $(DESTDIR)$(BINDIR)/scribblez-menu
	install -m644 lib/scribblez/scribblez_common.py $(DESTDIR)$(LIBDIR)/
	install -m644 examples/menu.conf $(DESTDIR)$(DATADIR)/scribblez/menu.conf
	for d in $(DESKTOP); do sed 's|@BINDIR@|$(BINDIR)|g' share/applications/$$d.desktop \
		> $(DESTDIR)$(DATADIR)/applications/$$d.desktop; done

install-otd: otd
	install -d $(OTD_PLUGINS)/Scribblez
	install -m644 otd/out/Scribblez.dll $(OTD_PLUGINS)/Scribblez/
	@echo "Restart the OpenTabletDriver daemon, then run: scribblez setup"

uninstall:
	for t in $(TOOLS) scribblez-menu; do rm -f $(DESTDIR)$(BINDIR)/$$t; done
	rm -rf $(DESTDIR)$(LIBDIR) $(DESTDIR)$(DATADIR)/scribblez
	for d in $(DESKTOP); do rm -f $(DESTDIR)$(DATADIR)/applications/$$d.desktop; done

clean:
	$(MAKE) -C menu clean
	rm -rf otd/out otd/obj otd/bin

.PHONY: all menu otd install install-otd uninstall clean
