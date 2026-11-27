TARGET ?= posix-test
BUILD_DIR ?= build
CC ?= cc

WATCOM ?= /opt/openwatcom-v2
WCC ?= $(WATCOM)/binl64/wcc386
WLINK ?= $(WATCOM)/binl64/wlink

export WATCOM
export PATH := $(WATCOM)/binl64:$(WATCOM)/binl:$(PATH)
export INCLUDE := $(WATCOM)/h
export LIB = $(WATCOM)/lib386;$(WATCOM)/lib386/os2

CORE_SRCS = \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/log.c \
	src/core/config.c \
	src/core/core.c

COMMON_SRCS = src/main.c $(CORE_SRCS)
POSIX_SRCS = $(COMMON_SRCS) src/port/fake/port_fake.c
OS2_SRCS = $(COMMON_SRCS) src/port/os2/port_os2.c

POSIX_CFLAGS = -std=gnu89 -Wall -Wextra -O2 -g -Iinclude
POSIX_OBJS = $(patsubst %.c,$(BUILD_DIR)/posix/%.o,$(POSIX_SRCS))
POSIX_BIN = $(BUILD_DIR)/remote-exec-daemon-c89

OS2_CFLAGS = -bt=OS2 -q -w4 -ox -i=include -i=$(WATCOM)/h -i=$(WATCOM)/h/os2
OS2_OBJS = $(patsubst %.c,$(BUILD_DIR)/os2/%.o,$(OS2_SRCS))
OS2_BIN = $(BUILD_DIR)/remote-exec-daemon-c89.exe

.PHONY: all posix-test os2 test clean

all: $(TARGET)

posix-test: $(POSIX_BIN)
os2: $(OS2_BIN)

$(POSIX_BIN): $(POSIX_OBJS)
	$(CC) $(POSIX_CFLAGS) -o $@ $(POSIX_OBJS)

$(BUILD_DIR)/posix/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(POSIX_CFLAGS) -c -o $@ $<

$(OS2_BIN): $(OS2_OBJS)
	@mkdir -p $(BUILD_DIR)/os2
	@printf 'system os2v2\nname %s\n' '$@' > $(BUILD_DIR)/os2/link.lnk
	@for f in $(OS2_OBJS); do printf 'file %s\n' "$$f" >> $(BUILD_DIR)/os2/link.lnk; done
	@printf 'lib os2386\n' >> $(BUILD_DIR)/os2/link.lnk
	$(WLINK) @$(BUILD_DIR)/os2/link.lnk

$(BUILD_DIR)/os2/%.o: %.c
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_CFLAGS) -fo=$@ $<

test: posix-test
	./$(POSIX_BIN) --self-test config/daemon-c89.example.ini

clean:
	rm -rf $(BUILD_DIR)
