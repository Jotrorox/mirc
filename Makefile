CC = gcc
CFLAGS = -Wall -Wextra -Wpedantic

mirc: main.c
	$(CC) $(CFLAGS) $< -o $@

debug: CFLAGS += -g -O0
debug: mirc

release: CFLAGS += -O3 -DNDEBUG
release: mirc

all: mirc

clean:
	rm -f mirc

.PHONY: clean release debug all