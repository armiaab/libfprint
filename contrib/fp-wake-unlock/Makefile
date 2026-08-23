CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
PKG      = libsystemd

fp-unlock: fp-unlock.c
	$(CC) $(CFLAGS) $(shell pkg-config --cflags $(PKG)) \
	      -o $@ $< $(shell pkg-config --libs $(PKG))

clean:
	rm -f fp-unlock

.PHONY: clean
