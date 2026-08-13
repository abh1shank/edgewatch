CC ?= gcc

CFLAGS := \
	-std=c11 \
	-Wall \
	-Wextra \
	-Wpedantic \
	-Werror \
	-O2 \
	-g

CPPFLAGS := -I$(CURDIR)/include

BUILD_DIR := $(CURDIR)/build

MONITOR := $(BUILD_DIR)/edgewatch_monitor
CTL     := $(BUILD_DIR)/edgewatch_ctl
TEST    := $(BUILD_DIR)/test_core

.PHONY: \
	all \
	userspace \
	kernel \
	overlay \
	test \
	load \
	unload \
	reload \
	loopback-test \
	clean

all: userspace kernel overlay

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

userspace: $(MONITOR) $(CTL)

$(MONITOR): \
	userspace/edgewatch_monitor.c \
	userspace/edgewatch_core.c \
	include/edgewatch_core.h \
	include/edgewatch_uapi.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) \
		userspace/edgewatch_monitor.c \
		userspace/edgewatch_core.c \
		-o $@

$(CTL): \
	userspace/edgewatch_ctl.c \
	include/edgewatch_uapi.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) \
		userspace/edgewatch_ctl.c \
		-o $@

$(TEST): \
	tests/test_core.c \
	userspace/edgewatch_core.c \
	include/edgewatch_core.h \
	include/edgewatch_uapi.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) \
		tests/test_core.c \
		userspace/edgewatch_core.c \
		-o $@

kernel:
	$(MAKE) -C kernel

overlay:
	dtc -@ \
		-I dts \
		-O dtb \
		-o dts/edgewatch.dtbo \
		dts/edgewatch-overlay.dts

test: $(TEST)
	$(TEST)

load: kernel
	sudo insmod kernel/edgewatch_driver.ko

unload:
	sudo rmmod edgewatch_driver

reload:
	-sudo rmmod edgewatch_driver
	sudo insmod kernel/edgewatch_driver.ko

loopback-test: userspace
	sudo tests/test_loopback.sh

clean:
	rm -rf $(BUILD_DIR)
	rm -f dts/edgewatch.dtbo
	$(MAKE) -C kernel clean
