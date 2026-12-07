CC      ?= gcc
CFLAGS  ?= -std=gnu11 -Wall -Wextra -O2

all: bin/vari bin/server

bin/vari: client/vari.c client/net_client.c client/net_client.h
	mkdir -p bin
	$(CC) $(CFLAGS) client/vari.c client/net_client.c -o bin/vari $$(sdl2-config --cflags --libs) -lm

bin/server: server/server.c
	mkdir -p bin
	$(CC) $(CFLAGS) server/server.c -o bin/server -lsqlite3 -lsodium -lpthread

clean:
	rm -rf bin

.PHONY: all clean
