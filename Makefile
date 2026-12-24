# Kage - build with plain gcc, no external libraries.
CC      := gcc
CFLAGS  ?= -Wall -Wextra -O2 -std=gnu11
SRC     := $(wildcard src/*.c)
OBJ     := $(SRC:.c=.o)
HDR     := $(wildcard src/*.h)

all: kage

kage: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ)

# Rebuild objects when any header changes (simple and safe for a small project).
src/%.o: src/%.c $(HDR)
	$(CC) $(CFLAGS) -c -o $@ $<

# Tests need root (namespaces, chroot, cgroups).
test: kage
	./tests/run_all.sh

clean:
	rm -f kage src/*.o

.PHONY: all test clean
