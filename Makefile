CC=gcc
CFLAGS=-std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -O2 -Iinclude
SRC=$(wildcard service/*.c)
all: demo
demo: $(SRC) tests/demo.c
	$(CC) $(CFLAGS) $^ -o $@ -pthread -lrt
test: demo
	python3 tests/test_race_condition.py
clean:
	rm -f demo orders.log
