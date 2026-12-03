# qtee 用户态组件的交叉编译。SRC 与 BUILD_DIR 由 scripts/build-vendor.sh 传入，
# 前者只用来取 0014 补丁里的 UAPI 头，后者是 out/<线名>/vendor/root。
#
# 产物一律静态链接：首阶段 rdinit 直接把它当 PID 1 执行，那时没有 linker，
# 也没有任何 bionic 兼容层。

CC ?= aarch64-linux-gnu-gcc
SRC ?= ../../src/android17-6.18
BUILD_DIR ?= ../../out/android17-6.18/vendor/root

CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -static
CFLAGS += -idirafter $(SRC)/include/uapi -Iinclude
LDLIBS := -pthread -static

all: $(BUILD_DIR)/qtee-smoke

$(BUILD_DIR)/qtee-smoke: client.c devnode.c modprobe.c smoke.c include/devnode.h include/modprobe.h include/qseecom_client.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ client.c devnode.c modprobe.c smoke.c $(LDLIBS)

clean:
	rm -f $(BUILD_DIR)/qtee-smoke

.PHONY: all clean
