# Makefile for Linux build of TUI client
# Adjust CLIENT_OBJS and INCLUDES to point at your existing client sources/headers.

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?=
LIBS = -lncurses -lpthread

# Point these at your project if you want to link into one binary.
# Otherwise, build tui_client.o and link it with your project's client objects.
CLIENT_OBJS ?=
INCLUDES ?=

all: tui_client

tui_client: tui_client.o $(CLIENT_OBJS)
	$(CC) -o $@ $^ $(LDFLAGS) $(LIBS)

tui_client.o: tui_client.c ft_api.h
	$(CC) $(CFLAGS) $(INCLUDES) -c tui_client.c

clean:
	rm -f tui_client tui_client.o

.PHONY: all clean
