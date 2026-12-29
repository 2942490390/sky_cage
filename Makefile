CC ?= clang
PYTHON ?= python3
SRC = src/sky_config.c src/sky_matrix.c src/sky_hwbrk.c src/sky_rebind.c src/sky_ui.c src/sky_entry.c

.PHONY: all test verify clean

all:
	./build.sh

test:
	$(CC) -std=c11 -O2 -Wall -Wextra -Iinclude tests/test_sky_cage.c \
		src/sky_config.c src/sky_matrix.c src/sky_hwbrk.c \
		src/sky_rebind.c src/sky_entry.c -lm -o /tmp/test_sky_cage
	/tmp/test_sky_cage

verify:
	$(PYTHON) tools/verify_dylib.py sky_cage.dylib

clean:
	rm -rf build sky_cage.dylib /tmp/test_sky_cage
