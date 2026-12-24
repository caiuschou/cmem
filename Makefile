# Linux, macOS and other Unix systems. On Windows use build.bat.
#   make                                     build/cmem
#   make ARCH="-arch arm64 -arch x86_64"     universal macOS binary
#   make test                                needs PowerShell 7 (pwsh)
#   make install PREFIX=~/.local
CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local
WARN    ?= -Wall -Wextra
ARCH    ?=

OS      := $(shell uname -s)
ALL_C   := -std=gnu11 -D_GNU_SOURCE $(ARCH) $(CFLAGS)
LIBS    := -lpthread -lm
ifeq ($(OS),Darwin)
LIBS    += -framework CoreServices
endif

# Keep in step with build.bat.
SQLITE  := -DSQLITE_ENABLE_FTS5 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=2 -DSQLITE_DQS=0

OBJS    := $(patsubst src/%.c,build/%.o,$(wildcard src/*.c)) build/sqlite3.o build/yyjson.o

build/cmem: $(OBJS)
	$(CC) $(ARCH) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

build/%.o: src/%.c src/cmem.h src/plat.h | build
	$(CC) $(ALL_C) $(WARN) -Ivendor/sqlite -Ivendor/yyjson -c -o $@ $<

build/sqlite3.o: vendor/sqlite/sqlite3.c | build
	$(CC) $(ALL_C) -w $(SQLITE) -c -o $@ $<

build/yyjson.o: vendor/yyjson/yyjson.c | build
	$(CC) $(ALL_C) -w -c -o $@ $<

build:
	mkdir -p build

test: build/cmem
	pwsh -NoProfile tests/all.ps1

install: build/cmem
	mkdir -p "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 build/cmem "$(DESTDIR)$(PREFIX)/bin/cmem"

clean:
	rm -rf build

.PHONY: test install clean
