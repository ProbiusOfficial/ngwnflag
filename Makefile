CC ?= gcc
CFLAGS ?= -O2 -static -Wall -Wextra -Wno-unused-result -Wno-unused-function -Wno-format-truncation
LDFLAGS ?= -s -Wl,-z,noexecstack

all: dist/ngwnflag

vendor/pcx/pcx:
	sh scripts/prepare-pcx.sh

build/pcx_blob.bin: vendor/pcx/pcx
	mkdir -p build
	cp vendor/pcx/pcx build/pcx_blob.bin

build/pcx_blob.o: build/pcx_blob.bin
	cd build && ld -r -b binary -o pcx_blob.o pcx_blob.bin

dist/ngwnflag: src/ngwnflag.c build/pcx_blob.o
	mkdir -p dist
	$(CC) $(CFLAGS) -o $@ src/ngwnflag.c build/pcx_blob.o $(LDFLAGS)

test: dist/ngwnflag
	sh tests/smoke.sh

clean:
	rm -rf build dist vendor

.PHONY: all test clean
