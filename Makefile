# Baton build.
#
#   make test                 host unit tests (Linux/macOS, no QNX SDP needed)
#   make qnx                  QNX 8.0 binaries (needs `source qnxsdp-env.sh`)
#   make qnx ARCH=aarch64le   for a Raspberry Pi 5 or an aarch64 QEMU target
#   make deploy TARGET=qnxuser@10.0.2.15   copy binaries + scripts to a target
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
HOST_MOTORS := $(foreach v,1 2 3 4,$(HOSTOUT)/motor_v$(v).o)

$(HOSTOUT):
	mkdir -p $@

$(HOSTOUT)/motor_v%.o: drivers/motor/motor_ops.c drivers/motor/motor.h include/baton/baton.h | $(HOSTOUT)
	$(HOST_CC) $(HOST_CFLAGS) -DMOTOR_VARIANT=$* -Dmotor_driver=motor_driver_v$* -c $< -o $@

$(HOSTOUT)/test_baton: test/test_main.c lib/core.c drivers/imu/imu_ops.c sim/model.c $(HOST_MOTORS) lib/core.h | $(HOSTOUT)
	$(HOST_CC) $(HOST_CFLAGS) test/test_main.c lib/core.c drivers/imu/imu_ops.c sim/model.c $(HOST_MOTORS) -lm -o $@

.PHONY: test
test: $(HOSTOUT)/test_baton
	./$(HOSTOUT)/test_baton

# ------------------------------------------------------------------- QNX

QCC    ?= qcc
QFLAGS := -Vgcc_nto$(ARCH) $(CFLAGS_COMMON)

LIB_SRC := lib/core.c lib/qnx_resmgr.c
LIB_HDR := include/baton/baton.h include/baton/dcmd.h lib/core.h lib/proto.h

QNX_BINS := $(OUT)/motor-1.0.0 $(OUT)/motor-2.0.0 $(OUT)/motor-2.0.1-bad \
            $(OUT)/motor-2.0.2-slow $(OUT)/motor-2.0.3-crash \
            $(OUT)/imu $(OUT)/batond $(OUT)/baton $(OUT)/plant $(OUT)/balance

.PHONY: qnx
qnx: $(QNX_BINS)

$(OUT):
	mkdir -p $@

$(OUT)/libbaton.a: $(LIB_SRC) $(LIB_HDR) | $(OUT)
	$(QCC) $(QFLAGS) -c lib/core.c -o $(OUT)/core.o
	$(QCC) $(QFLAGS) -c lib/qnx_resmgr.c -o $(OUT)/qnx_resmgr.o
	$(QCC) -Vgcc_nto$(ARCH) -A $@ $(OUT)/core.o $(OUT)/qnx_resmgr.o

motor_variant = $(if $(findstring crash,$(1)),5,$(if $(findstring slow,$(1)),4,$(if $(findstring bad,$(1)),3,$(if $(findstring 2.0.0,$(1)),2,1))))

$(OUT)/motor-%: drivers/motor/motor_ops.c drivers/motor/main.c drivers/motor/motor.h $(OUT)/libbaton.a
	$(QCC) $(QFLAGS) -DMOTOR_VARIANT=$(call motor_variant,$*) drivers/motor/motor_ops.c drivers/motor/main.c $(OUT)/libbaton.a -o $@

$(OUT)/imu: drivers/imu/imu_ops.c drivers/imu/main.c drivers/imu/imu.h $(OUT)/libbaton.a
	$(QCC) $(QFLAGS) drivers/imu/imu_ops.c drivers/imu/main.c $(OUT)/libbaton.a -o $@

$(OUT)/batond: batond/batond.c lib/proto.h | $(OUT)
	$(QCC) $(QFLAGS) batond/batond.c -lslog2 -lsocket -o $@

$(OUT)/baton: cli/baton.c lib/proto.h | $(OUT)
	$(QCC) $(QFLAGS) cli/baton.c -o $@

$(OUT)/plant: apps/plant/plant.c sim/model.c sim/model.h | $(OUT)
	$(QCC) $(QFLAGS) apps/plant/plant.c sim/model.c -lm -lsocket -o $@

$(OUT)/balance: apps/balance/balance.c sim/model.c sim/model.h | $(OUT)
	$(QCC) $(QFLAGS) apps/balance/balance.c sim/model.c -lm -lsocket -o $@

# ---------------------------------------------------------------- deploy

TARGET ?= qnxuser@10.0.2.15
TARGET_DIR ?= /data/home/qnxuser/baton

.PHONY: deploy
deploy: qnx
	ssh $(TARGET) "mkdir -p $(TARGET_DIR)"
	scp $(QNX_BINS) target/demo.sh target/scenario.sh $(TARGET):$(TARGET_DIR)/

.PHONY: clean
clean:
	rm -rf build
