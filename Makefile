CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wshadow
# A static binary needs no library pages during a stall; fall back where static libc is missing.
STATIC := $(shell echo 'int main(void){return 0;}' | $(CC) -static -x c - -o /dev/null 2>/dev/null && echo -static)
SRC = src/config.c src/proc.c src/shm.c src/policy.c src/helper.c src/guard.c src/doctor.c

server-guard: $(SRC) src/main.c src/guard.h
	$(CC) $(CFLAGS) $(SRC) src/main.c $(STATIC) $(LDFLAGS) -o $@

test: tests/unit tests/sim
	./tests/unit
	./tests/sim

tests/unit: tests/unit.c $(SRC) src/guard.h
	$(CC) $(CFLAGS) -fsanitize=address,undefined -Isrc $(SRC) tests/unit.c -o $@

tests/sim: tests/sim.c $(SRC) src/guard.h
	$(CC) $(CFLAGS) -fsanitize=address,undefined -Isrc $(filter-out src/guard.c,$(SRC)) tests/sim.c -lm -o $@

clean:
	rm -f server-guard tests/unit tests/sim

.PHONY: test clean
