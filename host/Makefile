CC = gcc
CFLAGS = -O2 -Wall -Wextra
LDFLAGS = -lX11

all: doom_x11

doom_x11: doom_x11.c ../port/doom_proto.h
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f doom_x11
