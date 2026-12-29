CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
PREFIX  ?= $(HOME)/.local
ARCH    ?= x86_64
VERSION ?= $(shell git describe --tags --abbrev=0 2>/dev/null || echo v0.0.0)

# The same source builds both ports; only the binary name differs.
ifeq ($(OS),Windows_NT)
BIN = aqua.exe
LDLIBS += -lgdi32 -lruntimeobject -lole32 -luuid
else
BIN = aqua
LDLIBS += -ldl -lm
endif

DISTDIR = dist/aqua-$(VERSION)-linux-$(ARCH)
DISTTGZ = $(DISTDIR).tar.gz

all: $(BIN)

HEADERS = library.h lyrics.h lyrics_reader.h media_linux.h playlists.h

$(BIN): aqua.c $(HEADERS)
	$(CC) $(CFLAGS) -o $(BIN) aqua.c $(LDLIBS)

ifneq ($(OS),Windows_NT)
tests/test_aqua: tests/test_aqua.c aqua.c $(HEADERS)
	$(CC) $(CFLAGS) -o tests/test_aqua tests/test_aqua.c $(LDLIBS)

tests/test_lyrics: tests/test_lyrics.c lyrics.h lyrics_reader.h
	$(CC) $(CFLAGS) -o tests/test_lyrics tests/test_lyrics.c

tests/test_library: tests/test_library.c aqua.c $(HEADERS)
	$(CC) $(CFLAGS) -o tests/test_library tests/test_library.c $(LDLIBS)

test: tests/test_aqua tests/test_library tests/test_lyrics
	./tests/test_aqua
	./tests/test_library
	./tests/test_lyrics

# A release tarball is built on Linux; on Windows ship the compiled aqua.exe,
# or run install-windows.ps1 to build and install it.
dist: $(BIN) tests/test_aqua tests/test_library tests/test_lyrics
	rm -rf "$(DISTDIR)"
	mkdir -p "$(DISTDIR)/tests"
	cp $(BIN) aqua.c $(HEADERS) Makefile README.md LICENSE "$(DISTDIR)/"
	cp tests/test_aqua.c tests/test_library.c tests/test_lyrics.c tests/test_media_linux.py tests/test_media_disconnect.py "$(DISTDIR)/tests/"
	tar czf "$(DISTTGZ)" -C dist "$(notdir $(DISTDIR))"
	rm -rf "$(DISTDIR)"
	@echo "built $(DISTTGZ)"
else
test:
	@echo "tests are POSIX-only; run 'make test' under Linux or WSL."

dist: $(BIN)
	@echo "built $(BIN) - package it for the Windows release (or run install-windows.ps1)."
endif

install: $(BIN)
	mkdir -p $(PREFIX)/bin
	cp $(BIN) $(PREFIX)/bin/$(BIN)

clean:
	rm -f aqua aqua.exe tests/test_aqua tests/test_library tests/test_lyrics
	rm -rf dist

.PHONY: all test install dist clean
