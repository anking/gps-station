# Builds and tests the portable firmware core on a PC. The firmware itself builds with PlatformIO, see ../readme.md.
CC ?= gcc
CFLAGS ?= -std=gnu11 -O1 -g -Wall -Wextra -Wno-format-truncation -fsanitize=address,undefined -fno-omit-frame-pointer
CORE := ../src/core/base_station.c ../src/core/caster.c ../src/core/control.c ../src/core/direct_server.c ../src/core/fixed_position.c ../src/core/gnss_clock.c ../src/core/gnss_stream.c ../src/core/position_check.c ../src/core/update_policy.c
# The board has mbedtls for these; the PC has this instead
CRYPTO := crypto_host.c
HEADERS := $(wildcard ../src/core/*.h)

.PHONY: all test e2e clean

all: base_host core_tests

base_host: base_host.c $(CORE) $(CRYPTO) $(HEADERS)
	$(CC) $(CFLAGS) -o $@ base_host.c $(CORE) $(CRYPTO) -lm

core_tests: core_tests.c $(CORE) $(CRYPTO) $(HEADERS)
	$(CC) $(CFLAGS) -o $@ core_tests.c $(CORE) $(CRYPTO) -lm

test: core_tests
	./core_tests

e2e: base_host
	python3 e2e.py ./base_host

clean:
	rm -f base_host core_tests
