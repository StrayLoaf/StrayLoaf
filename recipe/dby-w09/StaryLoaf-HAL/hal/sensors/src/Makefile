
NDK ?= /opt/android-ndk
API ?= 36
TOOLCHAIN := $(NDK)/toolchains/llvm/prebuilt/linux-x86_64
CC := $(TOOLCHAIN)/bin/aarch64-linux-android$(API)-clang
PROTOC ?= protoc
PROTOC_GEN_C ?= $(shell command -v protoc-gen-c)

BUILD := build
PROTO_DIR := proto
PROTO_INPUTS := $(wildcard $(PROTO_DIR)/*.proto)
PROTO_OUTPUTS := $(patsubst $(PROTO_DIR)/%.proto,$(BUILD)/proto/%.pb-c.c,$(PROTO_INPUTS))
PROTO_HEADERS := $(patsubst $(PROTO_DIR)/%.proto,$(BUILD)/proto/%.pb-c.h,$(PROTO_INPUTS))

CFLAGS := -O2 -g -std=gnu11 -fPIC -D_GNU_SOURCE -I$(BUILD)/proto \
	  -Ithird_party -Ithird_party/protobuf-c -Isrc
WARN := -Wall -Wextra -Werror
GEN_WARN := -w

SRCS := src/ssc_qrtr.c src/ssc_qmi.c src/ssc.c src/ssccli.c
OBJS := $(patsubst src/%.c,$(BUILD)/obj/%.o,$(SRCS))
PROTO_OBJS := $(patsubst $(BUILD)/proto/%.pb-c.c,$(BUILD)/obj/%.pb-c.o,$(PROTO_OUTPUTS))
PB_OBJ := $(BUILD)/obj/protobuf-c.o

all: $(BUILD)/ssccli

proto: $(PROTO_OUTPUTS) $(PROTO_HEADERS)

$(BUILD)/proto:
	@mkdir -p $@

$(BUILD)/obj:
	@mkdir -p $@

$(BUILD)/proto/%.pb-c.c $(BUILD)/proto/%.pb-c.h &: $(PROTO_DIR)/%.proto | $(BUILD)/proto
	$(PROTOC) --plugin=protoc-gen-c=$(PROTOC_GEN_C) \
		--c_out=$(BUILD)/proto -I$(PROTO_DIR) $<

$(BUILD)/obj/%.o: src/%.c $(PROTO_HEADERS) | $(BUILD)/obj
	$(CC) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/obj/%.pb-c.o: $(BUILD)/proto/%.pb-c.c $(BUILD)/proto/%.pb-c.h | $(BUILD)/obj
	$(CC) $(CFLAGS) $(GEN_WARN) -c $< -o $@

$(BUILD)/obj/protobuf-c.o: third_party/protobuf-c/protobuf-c.c | $(BUILD)/obj
	$(CC) $(CFLAGS) $(GEN_WARN) -c $< -o $@

$(BUILD)/ssccli: $(OBJS) $(PROTO_OBJS) $(PB_OBJ)
	$(CC) -o $@ $^ -pthread

clean:
	rm -rf $(BUILD)

.PHONY: all proto clean
