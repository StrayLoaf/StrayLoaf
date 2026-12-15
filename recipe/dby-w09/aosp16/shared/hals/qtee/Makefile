# qtee 用户态组件的交叉编译。当前配方未包含本组件，这份 Makefile 作为参考
# 构建入口保留；默认路径按仓库根推导，环境变量与 make 参数均可覆盖。
#
# SRC 只用来取 0014 与 0016 补丁里的 UAPI 头，默认指向内核原料树
# ingredient/kernel/android17-6.18；补丁由 prepare 阶段应用，原料树里还没有
# include/uapi/linux/qcom_qseecom.h，实际编译时把 SRC 指向完成 prepare 的源码树
# out/oven/dby-w09/aosp16/prepare/src/kernel/android17-6.18。
# BUILD_DIR 是产物目录，默认是仓库根的 .tmp/qtee-build。
#
# 产物一律静态链接：首阶段 rdinit 直接把它当 PID 1 执行，那时没有 linker，
# 也没有任何 bionic 兼容层。

MAKEFILE_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
REPO_ROOT := $(abspath $(MAKEFILE_DIR)/../../../../../..)

# CC 在 make 里有内建默认值 cc，?= 不会覆盖它；只在用户未指定时切到交叉编译器。
ifeq ($(origin CC),default)
CC := aarch64-linux-gnu-gcc
endif
SRC ?= $(REPO_ROOT)/ingredient/kernel/android17-6.18
BUILD_DIR ?= $(REPO_ROOT)/.tmp/qtee-build

CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread -static
CFLAGS += -idirafter $(SRC)/include/uapi -I$(MAKEFILE_DIR)/include
LDLIBS := -pthread -static

SOURCES := $(addprefix $(MAKEFILE_DIR)/,client.c devnode.c modprobe.c smoke.c)
HEADERS := $(addprefix $(MAKEFILE_DIR)/include/,devnode.h modprobe.h qseecom_client.h)

all: $(BUILD_DIR)/qtee-smoke

$(BUILD_DIR)/qtee-smoke: $(SOURCES) $(HEADERS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(SOURCES) $(LDLIBS)

clean:
	rm -f $(BUILD_DIR)/qtee-smoke

.PHONY: all clean
