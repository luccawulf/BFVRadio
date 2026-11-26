# The radio relay, built once per game from a single source.
#
#   bf42radiod   Battlefield 1942    binds 16509  (game 14567 + 1942)
#   bfvradiod    Battlefield Vietnam binds 17571  (game 15567 + 2004)
#
# The protocol is identical and the relay never looks inside a packet, so the
# two binaries differ only in the name they print and the port they bind. They
# are separate so a box running both games can start, stop and read the logs of
# one without touching the other -- and because the ports cannot collide, they
# need no coordination at all.
#
# No dependencies beyond libc. Copy this directory and ../src/protocol.h to the
# server and run `make`.
#
# The optional Discord announcements (-w) are the one thing that reaches
# outside: they shell out to the curl BINARY rather than linking libcurl, so
# there is still nothing to build against. If curl is not installed the posts
# simply do not happen and everything else carries on.
#
#   make                      build both
#   make bf42radiod           build just the BF1942 relay
#   make bfvradiod            build just the Vietnam relay
#   make run                  build and run the BF1942 relay on 16509, verbose
#   make runv                 ...the Vietnam relay on 17571
#   make PORT=18509 run       override the port
#   make install              copy both to /usr/local/bin
#
# NOTE: the source used to be bf42radiod.c and is now bfradiod.c, because it
# builds both. When updating an existing checkout, delete the old bf42radiod.c
# -- this Makefile ignores it, but a stale copy beside the new one is confusing.

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c99
PORT    ?= 16509
PORTV   ?= 17571
PREFIX  ?= /usr/local

all: bf42radiod bfvradiod

bf42radiod: bfradiod.c ../src/protocol.h
	$(CC) $(CFLAGS) -o $@ bfradiod.c

bfvradiod: bfradiod.c ../src/protocol.h
	$(CC) $(CFLAGS) -DBFR_DAEMON_BFV -o $@ bfradiod.c

run: bf42radiod
	./bf42radiod $(PORT) -v

runv: bfvradiod
	./bfvradiod $(PORTV) -v

install: bf42radiod bfvradiod
	install -m 0755 bf42radiod $(PREFIX)/bin/bf42radiod
	install -m 0755 bfvradiod  $(PREFIX)/bin/bfvradiod

clean:
	rm -f bf42radiod bfvradiod

.PHONY: all run runv install clean
