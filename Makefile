# Baton build.
#
#   make test                 host unit tests (Linux/macOS, no QNX SDP needed)
#   make qnx                  QNX 8.0 binaries (needs `source qnxsdp-env.sh`)
#   make qnx ARCH=aarch64le   for a Raspberry Pi 5 or an aarch64 QEMU target
#   make deploy TARGET=qnxuser@10.0.2.15   copy binaries + scripts to a target
#   make demo                 Mac: build if needed, boot the QNX VM, deploy,
#                             start the demo and the dashboard, open it
#
# SPDX-License-Identifier: Apache-2.0

ARCH    ?= x86_64
OUT     := build/$(ARCH)
HOSTOUT := build/host

CFLAGS_COMMON := -std=gnu11 -O2 -Wall -Wextra -Werror -Iinclude -Ilib -Idrivers -Isim

# ------------------------------------------------------------------ host

HOST_CC ?= cc
HOST_CFLAGS := $(CFLAGS_COMMON) -g

host_motor_obj = $(HOSTOUT)/motor_v$(1).o
HOST_MOTORS := $(foreach v,1 2 3 4 6,$(HOSTOUT)/motor_v$(v).o)

$(HOSTOUT):
	mkdir -p $@

$(HOSTOUT)/motor_v%.o: drivers/motor/motor_ops.c drivers/motor/motor.h include/baton/baton.h include/baton/dcmd.h | $(HOSTOUT)
	$(HOST_CC) $(HOST_CFLAGS) -DMOTOR_VARIANT=$* -Dmotor_driver=motor_driver_v$* -c $< -o $@

# OpenSSL 3 for the Ed25519 half of lib/trust (Homebrew on macOS, the
# system's libcrypto on Linux)
OPENSSL_PREFIX ?= $(shell brew --prefix openssl@3 2>/dev/null)
HOST_SSL := $(if $(OPENSSL_PREFIX),-I$(OPENSSL_PREFIX)/include -L$(OPENSSL_PREFIX)/lib) -lcrypto
TRUST_SRC := lib/trust.c lib/trust_ossl.c lib/cover.c
TRUST_HDR := lib/trust.h lib/cover.h

$(HOSTOUT)/test_baton: test/test_main.c test/test_trust.c test/test_rollout.c lib/core.c lib/flight.c lib/rollout.c lib/rollout.h drivers/imu/imu_ops.c sim/model.c $(HOST_MOTORS) lib/core.h lib/flight.h drivers/imu/imu.h include/baton/baton.h $(TRUST_SRC) $(TRUST_HDR) | $(HOSTOUT)
	$(HOST_CC) $(HOST_CFLAGS) test/test_main.c test/test_trust.c test/test_rollout.c lib/core.c lib/flight.c lib/rollout.c drivers/imu/imu_ops.c sim/model.c $(HOST_MOTORS) $(TRUST_SRC) $(HOST_SSL) -lm -o $@

# keygen / sign / verify / audit verify / policy check on the Mac
# replay on the Mac: links host builds of the drivers
$(HOSTOUT)/baton: cli/host_main.c cli/offline.c cli/offline.h lib/core.c lib/flight.c lib/flight.h drivers/imu/imu_ops.c $(HOST_MOTORS) $(TRUST_SRC) $(TRUST_HDR) | $(HOSTOUT)
	$(HOST_CC) $(HOST_CFLAGS) cli/host_main.c cli/offline.c lib/core.c lib/flight.c drivers/imu/imu_ops.c $(HOST_MOTORS) $(TRUST_SRC) $(HOST_SSL) -o $@

.PHONY: test host-tools
test: $(HOSTOUT)/test_baton $(HOSTOUT)/baton
	./$(HOSTOUT)/test_baton
	python3 host/dashboard/test_server.py
	docs/codelab/check.sh

host-tools: $(HOSTOUT)/baton

# ------------------------------------------------------------------- QNX

QCC    ?= qcc
QFLAGS := -Vgcc_nto$(ARCH) $(CFLAGS_COMMON)

LIB_SRC := lib/core.c lib/qnx_resmgr.c lib/flight.c lib/cover.c
LIB_HDR := include/baton/baton.h include/baton/dcmd.h lib/core.h lib/proto.h lib/flight.h lib/cover.h

QNX_BINS := $(OUT)/motor-1.0.0 $(OUT)/motor-2.0.0 $(OUT)/motor-2.0.1-bad \
            $(OUT)/motor-2.0.2-slow $(OUT)/motor-2.0.3-crash $(OUT)/motor-2.1.0 \
            $(OUT)/imu $(OUT)/batond $(OUT)/baton $(OUT)/plant $(OUT)/balance

.PHONY: qnx
qnx: $(QNX_BINS) $(OUT)/counter

# the codelab's program (docs/codelab), built with the same -Werror flags
$(OUT)/counter: docs/codelab/counter/counter.c | $(OUT)
	$(QCC) $(QFLAGS) docs/codelab/counter/counter.c -o $@

$(OUT):
	mkdir -p $@

$(OUT)/libbaton.a: $(LIB_SRC) $(LIB_HDR) | $(OUT)
	$(QCC) $(QFLAGS) -c lib/core.c -o $(OUT)/core.o
	$(QCC) $(QFLAGS) -c lib/qnx_resmgr.c -o $(OUT)/qnx_resmgr.o
	$(QCC) $(QFLAGS) -c lib/flight.c -o $(OUT)/flight.o
	$(QCC) $(QFLAGS) -c lib/cover.c -o $(OUT)/cover.o
	$(QCC) -Vgcc_nto$(ARCH) -A $@ $(OUT)/core.o $(OUT)/qnx_resmgr.o $(OUT)/flight.o $(OUT)/cover.o

# drivers drop root (libbaton --user) and keep only the abilities they need
motor_variant = $(if $(findstring 2.1.0,$(1)),6,$(if $(findstring crash,$(1)),5,$(if $(findstring slow,$(1)),4,$(if $(findstring bad,$(1)),3,$(if $(findstring 2.0.0,$(1)),2,1)))))

$(OUT)/motor-%: drivers/motor/motor_ops.c drivers/motor/main.c drivers/motor/motor.h $(OUT)/libbaton.a
	$(QCC) $(QFLAGS) -DMOTOR_VARIANT=$(call motor_variant,$*) drivers/motor/motor_ops.c drivers/motor/main.c $(OUT)/libbaton.a -o $@

$(OUT)/imu: drivers/imu/imu_ops.c drivers/imu/main.c drivers/imu/imu.h $(OUT)/libbaton.a
	$(QCC) $(QFLAGS) drivers/imu/imu_ops.c drivers/imu/main.c $(OUT)/libbaton.a -o $@

$(OUT)/batond: batond/batond.c lib/proto.h $(TRUST_SRC) $(TRUST_HDR) cli/offline.h | $(OUT)
	$(QCC) $(QFLAGS) batond/batond.c $(TRUST_SRC) -lslog2 -lsocket -lcrypto -o $@

$(OUT)/baton: cli/baton.c cli/offline.c cli/offline.h lib/proto.h lib/rollout.c lib/rollout.h $(TRUST_SRC) $(TRUST_HDR) | $(OUT)
	$(QCC) $(QFLAGS) cli/baton.c cli/offline.c lib/rollout.c $(TRUST_SRC) -lcrypto -o $@

$(OUT)/plant: apps/plant/plant.c sim/model.c sim/model.h drivers/imu/imu.h | $(OUT)
	$(QCC) $(QFLAGS) apps/plant/plant.c sim/model.c -lm -lsocket -o $@

$(OUT)/balance: apps/balance/balance.c sim/model.c sim/model.h drivers/imu/imu.h | $(OUT)
	$(QCC) $(QFLAGS) apps/balance/balance.c sim/model.c -lm -lsocket -o $@

# ---------------------------------------------------------------- deploy

TARGET ?= qnxuser@10.0.2.15
TARGET_DIR ?= /data/home/qnxuser/baton

.PHONY: deploy
deploy: qnx
	ssh $(TARGET) "mkdir -p $(TARGET_DIR)"
	scp $(QNX_BINS) target/demo.sh target/scenario.sh target/chaos.sh target/health.sh target/setup.sh \
	    target/policy.conf $(TARGET):$(TARGET_DIR)/
	@echo "now sign the driver builds (build/host/baton sign KEY ...), copy the .sig files"
	@echo "and your .pub key next to them, and run $(TARGET_DIR)/setup.sh as root"

.PHONY: demo
demo:
	scripts/demo-up.sh

.PHONY: clean
clean:
	rm -rf build
