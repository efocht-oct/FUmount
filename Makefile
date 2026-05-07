CC           := gcc
CFLAGS       := -Wall -Wextra -O2 -g $(shell pkg-config --cflags fuse3)
LDFLAGS      := $(shell pkg-config --libs fuse3)
LDFLAGS_STATIC := -static $(shell pkg-config --static --libs fuse3)

.PHONY: all static clean install uninstall

all: fumount fumount2

fumount: fumount.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

fumount2: fumount2.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

static: fumount.c fumount2.c
	$(CC) $(CFLAGS) -o fumount-static fumount.c $(LDFLAGS_STATIC)
	$(CC) $(CFLAGS) -o fumount2-static fumount2.c $(LDFLAGS_STATIC)

clean:
	rm -f fumount fumount2 fumount-static fumount2-static

install: fumount fumount2
	install -D -m 755 fumount /usr/local/bin/fumount
	install -D -m 755 fumount2 /usr/local/bin/fumount2

uninstall:
	rm -f /usr/local/bin/fumount /usr/local/bin/fumount2
