CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
APPDIR ?= $(PREFIX)/share/applications
INSTALL ?= install

.PHONY: all install uninstall clean
all: livemix

livemix: livemix.c Makefile
	$(PKG_CONFIG) --exists libpipewire-0.3
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra \
		$$($(PKG_CONFIG) --cflags libpipewire-0.3) $(LDFLAGS) -o $@ $< \
		$$($(PKG_CONFIG) --libs libpipewire-0.3) -lm $(LDLIBS)

install: livemix livemix.desktop
	$(INSTALL) -D -m 755 livemix "$(DESTDIR)$(BINDIR)/livemix"
	mkdir -p "$(DESTDIR)$(APPDIR)"
	sed 's|^Exec=livemix$$|Exec="$(BINDIR)/livemix"|' livemix.desktop \
		> "$(DESTDIR)$(APPDIR)/livemix.desktop"

uninstall:
	$(RM) -- "$(DESTDIR)$(BINDIR)/livemix" "$(DESTDIR)$(APPDIR)/livemix.desktop"

clean:
	$(RM) livemix
