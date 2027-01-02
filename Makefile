PREFIX ?= /usr/local
BLOOD ?= blood

BINDIR = $(DESTDIR)$(PREFIX)/bin
MANDIR = $(DESTDIR)$(PREFIX)/share/man/man1
SHAREDIR = $(DESTDIR)$(PREFIX)/share
UNITDIR = $(DESTDIR)$(PREFIX)/lib/systemd/user

# Desktops find a new file type in a database. Whoever makes a package updates it there.
ifeq ($(DESTDIR),)
refresh = @update-mime-database $(SHAREDIR)/mime; update-desktop-database $(SHAREDIR)/applications; true
endif

# Blood leaves drawing out without a word if the headers for it are missing on Linux.
draws = [ "$$(uname)" != Linux ] || { grep -qa libwgpu_native out/blood-rdp-manager && grep -qa libharfbuzz out/blood-rdp-manager; }

all: client server manager

client:
	$(BLOOD) build blood_rdp.main -o out/blood-rdp

server:
	$(BLOOD) build blood_rdp_server.main -o out/blood-rdp-server

manager:
	$(BLOOD) build blood_rdp_manager.main -o out/blood-rdp-manager
	@$(draws) || { rm -f out/blood-rdp-manager; echo "the manager cannot draw: a library from BUILDING.md is missing"; exit 1; }

test:
	$(BLOOD) check
	$(BLOOD) test

# Installs what has been built, so that root needs no Blood.
install:
	@test -n "$(wildcard out/blood-rdp out/blood-rdp-server out/blood-rdp-manager)" || { echo "run make first"; exit 1; }
	install -d $(BINDIR) $(MANDIR)
	for p in $(wildcard out/blood-rdp out/blood-rdp-server out/blood-rdp-manager); do \
		install -m 755 $$p $(BINDIR) || exit 1; \
		install -m 644 share/man/$$(basename $$p).1 $(MANDIR) || exit 1; \
	done
ifneq ($(wildcard out/blood-rdp-manager),)
	install -d $(SHAREDIR)/applications $(SHAREDIR)/icons/hicolor/scalable/apps $(SHAREDIR)/mime/packages
	install -m 644 share/blood-rdp.desktop $(SHAREDIR)/applications
	install -m 644 share/blood-rdp.svg $(SHAREDIR)/icons/hicolor/scalable/apps
	install -m 644 share/blood-rdp.xml $(SHAREDIR)/mime/packages
	$(call refresh)
endif
ifneq ($(wildcard out/blood-rdp-server),)
	install -d $(UNITDIR)
	sed 's|@BINDIR@|$(PREFIX)/bin|' share/blood-rdp-server.service > $(UNITDIR)/blood-rdp-server.service
	chmod 644 $(UNITDIR)/blood-rdp-server.service
endif

uninstall:
	rm -f $(BINDIR)/blood-rdp $(BINDIR)/blood-rdp-server $(BINDIR)/blood-rdp-manager
	rm -f $(MANDIR)/blood-rdp.1 $(MANDIR)/blood-rdp-server.1 $(MANDIR)/blood-rdp-manager.1
	rm -f $(SHAREDIR)/applications/blood-rdp.desktop $(SHAREDIR)/icons/hicolor/scalable/apps/blood-rdp.svg
	rm -f $(SHAREDIR)/mime/packages/blood-rdp.xml
	$(call refresh)
	rm -f $(UNITDIR)/blood-rdp-server.service

rpm:
	BLOOD_CPU=$${BLOOD_CPU:-generic} sh share/package.sh rpm

deb:
	BLOOD_CPU=$${BLOOD_CPU:-generic} sh share/package.sh deb

.PHONY: all client server manager test install uninstall rpm deb
