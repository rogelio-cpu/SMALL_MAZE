CC      ?= gcc
CFLAGS  ?= -std=gnu11 -Wall -Wextra -O2 -Wno-format-truncation

all: bin/vari bin/server bin/file_export

CLIENT_SRC = client/vari.c client/net_client.c client/system_info.c client/desktop_explorer.c client/file_export.c

bin/vari: $(CLIENT_SRC) client/net_client.h client/system_info.h client/desktop_explorer.h client/file_export.h
	mkdir -p bin
	$(CC) $(CFLAGS) $(CLIENT_SRC) -o bin/vari $$(sdl2-config --cflags --libs) -lm

bin/server: server/server.c
	mkdir -p bin
	$(CC) $(CFLAGS) server/server.c -o bin/server -lsqlite3 -lsodium -lpthread

bin/file_export: client/file_export.c client/file_export.h client/file_export_cli.c
	mkdir -p bin
	$(CC) $(CFLAGS) client/file_export.c client/file_export_cli.c -o bin/file_export

clean:
	rm -rf bin

.PHONY: all clean
