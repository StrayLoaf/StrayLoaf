
MAKEFILE_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
REPO_ROOT := $(abspath $(MAKEFILE_DIR)/../../../../../..)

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
