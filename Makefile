CC ?= gcc
GO ?= go
CFLAGS ?= -O2 -static -Wall -Wextra -Wno-unused-result -Wno-unused-function -Wno-format-truncation
LDFLAGS ?= -s -Wl,-z,noexecstack

all: dist/ngwnflag dist/ngwnflag-gui

third_party/pcx/pcx:
	sh scripts/prepare-pcx.sh

build/pcx_blob.bin: third_party/pcx/pcx
	mkdir -p build
	cp third_party/pcx/pcx build/pcx_blob.bin

build/pcx_blob.o: build/pcx_blob.bin
	cd build && ld -r -b binary -o pcx_blob.o pcx_blob.bin

dist/ngwnflag: src/ngwnflag.c build/pcx_blob.o
	mkdir -p dist
	$(CC) $(CFLAGS) -o $@ src/ngwnflag.c build/pcx_blob.o $(LDFLAGS)

GO_SOURCES := $(shell find cmd internal -name '*.go' 2>/dev/null)

dist/ngwnflag-gui: $(GO_SOURCES) go.mod go.sum
	mkdir -p dist
	CGO_ENABLED=0 $(GO) build -trimpath -ldflags="-s -w" -o $@ ./cmd/ngwnflag-gui

gui: dist/ngwnflag dist/ngwnflag-gui

test: dist/ngwnflag
	sh tests/smoke.sh
	$(GO) test ./...

clean:
	rm -rf build dist third_party/pcx

.PHONY: all gui test clean
