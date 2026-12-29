PREFIX ?= /usr/local
BINDIR = $(PREFIX)/bin
LIBDIR = $(PREFIX)/lib/abala-recorder
DATADIR = $(PREFIX)/share

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
PKGS = gtk+-3.0 cairo pangocairo
PKG_CFLAGS = $(shell pkg-config --cflags $(PKGS))
PKG_LIBS = $(shell pkg-config --libs $(PKGS)) -lm
DEFS = -DABLA_DEFAULT_LIB_DIR='"$(LIBDIR)"'

BUILD_DIR = build
BINS = $(BUILD_DIR)/abala-recorder $(BUILD_DIR)/abala-capture

.PHONY: all install uninstall clean test gui-test

all: $(BINS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/abala-recorder: src/abala-recorder.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(DEFS) $(PKG_CFLAGS) -o $@ $< $(PKG_LIBS)

$(BUILD_DIR)/abala-capture: src/abala-capture.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $<

install: all
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(LIBDIR)
	install -m 755 $(BUILD_DIR)/abala-recorder $(DESTDIR)$(BINDIR)/abala-recorder
	install -m 755 $(BUILD_DIR)/abala-capture $(DESTDIR)$(LIBDIR)/abala-capture
	install -m 755 scripts/ffmpeg-wrapper.sh $(DESTDIR)$(LIBDIR)/ffmpeg
	install -m 755 scripts/abala-portal.py $(DESTDIR)$(LIBDIR)/abala-portal.py

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/abala-recorder
	rm -f $(DESTDIR)$(LIBDIR)/abala-capture
	rm -f $(DESTDIR)$(LIBDIR)/ffmpeg
	rm -f $(DESTDIR)$(LIBDIR)/abala-portal.py
	-rmdir $(DESTDIR)$(LIBDIR)

clean:
	rm -rf $(BUILD_DIR)

test: all
	./$(BUILD_DIR)/abala-recorder --test

gui-test: all
	./$(BUILD_DIR)/abala-recorder --gui-test
