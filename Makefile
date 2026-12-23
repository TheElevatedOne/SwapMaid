VERSION    ?= $(shell cat VERSION)

CC         ?= cc
CFLAGS     ?= -O2 -Wall -Wextra
PREFIX     ?= /usr/local
BINDIR     ?= $(PREFIX)/bin
DATADIR    ?= $(PREFIX)/share
SYSCONFDIR ?= /etc
# systemd units of packages live under /usr/lib, local ones under /etc
UNITDIR    ?= $(if $(filter /usr,$(PREFIX)),/usr/lib/systemd/system,/etc/systemd/system)

BUILD      ?= build

CPPFLAGS   += -D_GNU_SOURCE -DSYSCONFDIR='"$(SYSCONFDIR)"' -DSWAPMAID_VERSION='"$(VERSION)"'
# The program runs as root: build it hardened.
HARDENING  ?= -fstack-protector-strong -fPIE \
              $(if $(findstring _FORTIFY_SOURCE,$(CPPFLAGS) $(CFLAGS)),,-D_FORTIFY_SOURCE=2)
LDHARDEN   ?= -pie -Wl,-z,relro,-z,now

BIN        := $(BUILD)/swapmaid
# Everything but the two files that touch the system; the unit tests link these with a made-up machine.
LOGIC      := src/util.c src/config.c src/proc.c src/clean.c src/watch.c
SRC        := src/main.c src/sys.c $(LOGIC)

ARCH       ?= $(shell uname -m)
DIST       := swapmaid-$(VERSION)-linux-$(ARCH)

.PHONY: all test install uninstall dist clean

all: $(BIN) $(BUILD)/swapmaid.service

$(BIN): $(SRC) src/swapmaid.h VERSION | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(HARDENING) $(LDFLAGS) $(LDHARDEN) -o $@ $(SRC)

$(BUILD)/swapmaid.service: data/swapmaid.service.in | $(BUILD)
	sed 's|@BINDIR@|$(BINDIR)|g' $< > $@

$(BUILD)/unit: tests/unit.c $(LOGIC) src/swapmaid.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ tests/unit.c $(LOGIC)

# Pushes its own memory into swap, for tests/integration.sh.
$(BUILD)/pageout: tests/pageout.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(BUILD):
	mkdir -p $@

# As an ordinary user, against made-up /proc files. Never touches the real swap.
test: $(BIN) $(BUILD)/unit
	./$(BUILD)/unit
	sh tests/run.sh ./$(BIN)

install: all
	install -Dm755 $(BIN) $(DESTDIR)$(BINDIR)/swapmaid
	install -Dm644 $(BUILD)/swapmaid.service $(DESTDIR)$(UNITDIR)/swapmaid.service
	test -e $(DESTDIR)$(SYSCONFDIR)/swapmaid.conf || \
		install -Dm644 data/swapmaid.conf $(DESTDIR)$(SYSCONFDIR)/swapmaid.conf
	install -Dm644 completions/swapmaid.bash $(DESTDIR)$(DATADIR)/bash-completion/completions/swapmaid
	install -Dm644 completions/_swapmaid $(DESTDIR)$(DATADIR)/zsh/site-functions/_swapmaid
	install -Dm644 completions/swapmaid.fish $(DESTDIR)$(DATADIR)/fish/vendor_completions.d/swapmaid.fish

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/swapmaid $(DESTDIR)$(UNITDIR)/swapmaid.service \
		$(DESTDIR)$(DATADIR)/bash-completion/completions/swapmaid \
		$(DESTDIR)$(DATADIR)/zsh/site-functions/_swapmaid \
		$(DESTDIR)$(DATADIR)/fish/vendor_completions.d/swapmaid.fish
	@echo "Leaving $(DESTDIR)$(SYSCONFDIR)/swapmaid.conf in place"

# A release tarball laid out for / (usr and etc), as the -bin package unpacks it.
dist:
	rm -rf dist/$(DIST)
	$(MAKE) PREFIX=/usr BUILD=dist/build-$(ARCH) DESTDIR=$(CURDIR)/dist/$(DIST) install
	install -Dm644 README.md LICENSE -t dist/$(DIST)
	tar -C dist --owner=0 --group=0 --numeric-owner -czf dist/$(DIST).tar.gz $(DIST)
	cd dist && sha256sum $(DIST).tar.gz > $(DIST).tar.gz.sha256
	rm -rf dist/$(DIST) dist/build-$(ARCH)

clean:
	rm -rf $(BUILD) dist
