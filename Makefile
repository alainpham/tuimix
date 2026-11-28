CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
APPDIR ?= $(PREFIX)/share/applications
INSTALL ?= install

.PHONY: all install uninstall clean
all: tuimix

tuimix: tuimix.c Makefile
	$(PKG_CONFIG) --exists libpipewire-0.3
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu11 -Wall -Wextra \
		$$($(PKG_CONFIG) --cflags libpipewire-0.3) $(LDFLAGS) -o $@ $< \
		$$($(PKG_CONFIG) --libs libpipewire-0.3) -lm $(LDLIBS)

install: tuimix tuimix.desktop
	$(INSTALL) -D -m 755 tuimix "$(DESTDIR)$(BINDIR)/tuimix"
	mkdir -p "$(DESTDIR)$(APPDIR)"
	sed 's|^Exec=tuimix$$|Exec="$(BINDIR)/tuimix"|' tuimix.desktop \
		> "$(DESTDIR)$(APPDIR)/tuimix.desktop"

uninstall:
	$(RM) -- "$(DESTDIR)$(BINDIR)/tuimix" "$(DESTDIR)$(APPDIR)/tuimix.desktop"

clean:
	$(RM) tuimix
