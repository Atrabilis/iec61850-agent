# Builds the executables into bin/:
#   iec61850-read    C reader (links libiec61850, GPLv3): read-only snapshot of a device
#   iec61850-listen  C listener (links libiec61850, GPLv3): reports of one buffered RCB, as JSON lines
#   iec61850-agent   Go agent (no cgo): reads the YAML, runs the C programs, writes PostgreSQL
#   iec61850-sim     test-only IEC 61850 server (make sim), used by the listener integration tests
#
# libiec61850 is a git submodule pinned to a release tag; run `git submodule update --init` first.
# Cross builds of the reader: make reader CC=aarch64-linux-gnu-gcc LIBTARGET=LINUX-ARM  (see libiec61850 make/)

LIBIEC  := third_party/libiec61850
CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
GOARCH  ?= $(shell go env GOARCH)
LIBTARGET ?=

LIB_A   := $(LIBIEC)/build/libiec61850.a
INCLUDES := -I$(LIBIEC)/config -I$(LIBIEC)/hal/inc -I$(LIBIEC)/src/common/inc -I$(LIBIEC)/src/mms/inc \
            -I$(LIBIEC)/src/mms/inc_private -I$(LIBIEC)/src/mms/asn1 -I$(LIBIEC)/src/iec61850/inc -I$(LIBIEC)/src/logging

.PHONY: all reader listen sim reader-static agent test test-integration clean

all: reader listen agent

$(LIB_A):
	$(MAKE) -C $(LIBIEC) lib $(if $(LIBTARGET),TARGET=$(LIBTARGET)) CC=$(CC)

COMMON_C := bridge/mms_json.c

reader: $(LIB_A) bridge/iec61850_read.c $(COMMON_C)
	@mkdir -p bin
	$(CC) $(CFLAGS) -o bin/iec61850-read bridge/iec61850_read.c $(COMMON_C) $(INCLUDES) $(LIB_A) -lpthread -lm

listen: $(LIB_A) bridge/iec61850_listen.c $(COMMON_C)
	@mkdir -p bin
	$(CC) $(CFLAGS) -o bin/iec61850-listen bridge/iec61850_listen.c $(COMMON_C) $(INCLUDES) $(LIB_A) -lpthread -lm

sim: $(LIB_A) tests/sim/iec61850_sim.c tests/sim/iec61850_sim_scl.c
	@mkdir -p bin
	$(CC) $(CFLAGS) -o bin/iec61850-sim tests/sim/iec61850_sim.c $(INCLUDES) $(LIB_A) -lpthread -lm
	$(CC) $(CFLAGS) -o bin/iec61850-sim-scl tests/sim/iec61850_sim_scl.c $(INCLUDES) $(LIB_A) -lpthread -lm

# Static reader and listener (musl, Alpine container): run on any Linux host regardless of its glibc
# (a glibc build from Ubuntu 24.04 does not start on Ubuntu 20.04). PLATFORM=linux/arm64 needs qemu.
ALPINE   ?= alpine:3.20.3
PLATFORM ?= linux/amd64
reader-static:
	@mkdir -p bin
	docker run --rm --platform $(PLATFORM) -v "$(CURDIR)":/src:ro -v "$(CURDIR)/bin":/out $(ALPINE) sh -c '\
	  apk add -q build-base linux-headers >/dev/null && cp -r /src /tmp/b && cd /tmp/b && \
	  make -C $(LIBIEC) clean >/dev/null 2>&1; make -C $(LIBIEC) lib >/dev/null && \
	  cc -O2 -Wall -Wextra -static -o /out/iec61850-read-$$(uname -m) bridge/iec61850_read.c $(COMMON_C) $(INCLUDES) $(LIB_A) -lpthread -lm && \
	  cc -O2 -Wall -Wextra -static -o /out/iec61850-listen-$$(uname -m) bridge/iec61850_listen.c $(COMMON_C) $(INCLUDES) $(LIB_A) -lpthread -lm && \
	  chown $(shell id -u):$(shell id -g) /out/iec61850-read-$$(uname -m) /out/iec61850-listen-$$(uname -m)'

agent:
	@mkdir -p bin
	CGO_ENABLED=0 GOARCH=$(GOARCH) go build -o bin/iec61850-agent ./cmd/iec61850-agent

test:
	go vet ./...
	go test ./...

# Listener against the simulated device (needs the C programs; PostgreSQL parts run only with IEC61850_E2E_PG set).
test-integration: listen sim agent
	IEC61850_SIM=$(CURDIR)/bin/iec61850-sim IEC61850_LISTEN=$(CURDIR)/bin/iec61850-listen \
	  go test -count=1 -run Integration -v ./internal/rcblisten/

clean:
	rm -rf bin
	$(MAKE) -C $(LIBIEC) clean
