# Unified C89 daemon build.
#
# Platform differences are data in the toolchain block below.  Rules, suite
# definitions, and binary names are shared.  Compatible with GNU make 3.77:
# no eval, call, if, or order-only (|) prerequisites.

TARGET ?= posix
BUILD_DIR ?= build

BUILD_ROOT := $(BUILD_DIR)/$(TARGET)
OBJ_DIR := $(BUILD_ROOT)/obj
BIN_DIR := $(BUILD_ROOT)/bin
GEN_DIR := $(BUILD_ROOT)/generated
SYS_DIR := $(BUILD_ROOT)/sys

META := $(GEN_DIR)/rex/rex_build_metadata.h
META_SCRIPT := scripts/write_build_version_header.sh

WATCOM ?= /opt/openwatcom-v2
WCC = $(WATCOM)/binl64/wcc386
WLINK = $(WATCOM)/binl64/wlink
OS2TK ?= /opt/os2tk45

export WATCOM
export PATH := $(WATCOM)/binl64:$(WATCOM)/binl:$(PATH)
export INCLUDE := $(WATCOM)/h
export LIB = $(WATCOM)/lib386;$(WATCOM)/lib386/os2

CC ?= cc
WARN_FLAGS := -Wall $(shell printf 'int x;\n' | $(CC) -std=gnu89 -Wextra -Werror -x c -c -o /dev/null - >/dev/null 2>&1 && echo -Wextra)
CC_MP := $(shell if printf 'int x;\n' | $(CC) -std=gnu89 -MP -Werror -x c -c -o /dev/null - 2>&1 | grep -q .; then :; else echo -MP; fi)
DEP_FLAGS = -Wp,-MMD,$(@:.o=.d) $(CC_MP)

OS2TK_INCLUDE := $(SYS_DIR)/os2tk-h

ifneq ($(filter posix fake,$(TARGET)),)
PLATFORM_CFLAGS = -std=gnu89 $(WARN_FLAGS) -O2 -g -I$(GEN_DIR) -Iinclude \
	-D_GNU_SOURCE -D_POSIX_C_SOURCE=200112L -pthread
COMPILE_LINE = $(CC) $(PLATFORM_CFLAGS) $(DEP_FLAGS) -c -o $@
define LINK
	@mkdir -p $(dir $@)
	$(CC) $(PLATFORM_CFLAGS) -o $@ $^
endef
EXE =
SYS_STAMP =
SYS_LIBS =
FS_SRCS = src/port/posix/fs_posix.c
NET_SRCS = src/net/net_posix.c
PORT_SRCS = src/port/posix/port_posix.c src/port/posix/loop_posix.c \
	src/port/posix/native_posix.c src/core/mutex_posix.c
ENC_SRCS =
PEER_EXTRA_CFLAGS = -DREX_PORT_TEST
RUNNER_EXTRA_CFLAGS =
else
PLATFORM_CFLAGS = -bt=OS2 -q -w4 -ox -of+ -i=$(GEN_DIR) -i=include \
	-i=$(OS2TK_INCLUDE) -i=$(WATCOM)/h -i=$(WATCOM)/h/os2 \
	-DTCPV40HDRS -DBSD_SELECT -DINCL_NOPMAPI
OS2_DEP_FLAGS = -ad=$(@:.o=.d) -adt=$@ -add=$< -adfs
COMPILE_LINE = $(WCC) $(PLATFORM_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@
define LINK
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $^; do case $$f in *.lib) printf 'lib %s\n' "$$f";; *) printf 'file %s\n' "$$f";; esac; done >> $@.lnk
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk
endef
EXE = .exe
SYS_STAMP = $(OS2TK_INCLUDE)/.stamp
SYS_LIBS = $(OS2TK)/lib/so32dll.lib $(OS2TK)/lib/tcp32dll.lib $(OS2TK)/lib/libconv.lib
FS_SRCS = src/port/os2/fs_os2.c
NET_SRCS = src/net/net_os2.c
PORT_SRCS = src/port/os2/port_os2.c src/port/os2/helper_os2.c \
	src/port/os2/native_os2.c src/core/mutex_os2.c
ENC_SRCS = src/port/os2/encoding_os2.c
PEER_EXTRA_CFLAGS = -DREX_OS2_TEST
RUNNER_EXTRA_CFLAGS = -DREX_PORT_TEST
endif

define COMPILE
	@mkdir -p $(dir $@)
	$(COMPILE_LINE)
endef

CORE_SRCS = \
	src/core/source.c \
	src/core/time.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/log.c \
	src/core/config.c \
	src/core/core.c \
	src/core/crash.c

WIRE_SRCS = \
	src/core/utf8.c \
	src/wire/wire.c \
	src/wire/envelope.c \
	src/generated/contract.c \
	src/generated/messages.c \
	src/generated/wire_tlv.c

MUX_SRCS = src/mux/yamux.c
RUNTIME_SRCS = src/runtime/reverse.c src/runtime/reverse_link.c src/runtime/reverse_transport.c \
	src/runtime/reverse_exec.c src/runtime/reverse_transfer.c src/runtime/transfer.c
COMMON_SRCS = src/main.c $(CORE_SRCS) $(WIRE_SRCS) $(MUX_SRCS) $(RUNTIME_SRCS)

BACKEND_SRCS = $(PORT_SRCS) $(ENC_SRCS) $(FS_SRCS) $(NET_SRCS)
DAEMON_SRCS = $(COMMON_SRCS) $(BACKEND_SRCS)
DAEMON_NAME = remote-exec-daemon-c89
ifeq ($(TARGET),fake)
DAEMON_SRCS = $(COMMON_SRCS) src/port/fake/port_fake.c \
	src/port/posix/fs_posix.c src/core/mutex_fake.c src/net/net_posix.c
DAEMON_NAME = remote-exec-daemon-c89-fake
endif

CORE_TEST_SRCS = \
	src/core/source.c \
	tests/test_core.c \
	src/core/core.c \
	src/core/time.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/mutex_fake.c \
	src/core/log.c \
	src/core/config.c \
	$(FS_SRCS) \
	src/core/utf8.c \
	src/wire/wire.c \
	src/port/fake/port_fake.c

SELF_TEST_SRCS = tests/test_self_test.c tests/support/self_test_backend.c \
	src/core/core.c src/core/block.c src/core/buf.c src/core/time.c \
	src/core/error.c src/core/log.c src/core/mutex_fake.c

RUNTIME_TEST_SRCS = tests/test_runtime.c $(CORE_SRCS) $(WIRE_SRCS) $(MUX_SRCS) \
	src/runtime/reverse_transfer.c src/runtime/transfer.c \
	src/port/fake/port_fake.c src/core/mutex_fake.c \
	$(FS_SRCS) $(ENC_SRCS) $(NET_SRCS)

TRANSFER_TEST_SRCS = tests/test_transfer.c src/core/error.c src/core/buf.c \
	src/core/log.c src/core/time.c $(WIRE_SRCS) $(FS_SRCS) $(ENC_SRCS)

WIRE_TEST_SRCS = tests/test_wire.c tests/test_wire_generated.c src/core/error.c \
	src/core/buf.c $(WIRE_SRCS)
YAMUX_TEST_SRCS = tests/test_yamux.c src/core/error.c src/core/buf.c $(MUX_SRCS)
NET_TEST_SRCS = tests/test_net.c src/core/error.c src/core/buf.c \
	src/core/log.c $(NET_SRCS)

PEER_COMMON_SRCS = \
	src/core/source.c \
	src/core/time.c \
	tests/peer.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/log.c \
	src/core/crash.c \
	$(WIRE_SRCS) \
	$(MUX_SRCS)
PEER_SRCS = $(PEER_COMMON_SRCS) $(PORT_SRCS) $(ENC_SRCS) $(FS_SRCS) $(NET_SRCS)

RUNNER_COMMON_SRCS = \
	src/core/source.c \
	src/core/time.c \
	tests/runner.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/log.c \
	src/core/crash.c
RUNNER_SRCS = $(RUNNER_COMMON_SRCS) src/core/utf8.c $(PORT_SRCS) $(ENC_SRCS) $(NET_SRCS)

POSIX_PORT_TEST_SRCS = \
	src/core/source.c \
	tests/test_port_shared.c \
	tests/test_posix_port.c \
	src/core/time.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/mutex_posix.c \
	src/core/log.c \
	src/core/utf8.c \
	src/port/posix/port_posix.c src/port/posix/loop_posix.c src/port/posix/native_posix.c

MAIN_CLI_TEST_SRCS = tests/test_main_cli.c src/core/source.c src/core/time.c \
	src/core/error.c src/core/buf.c src/core/block.c src/core/log.c src/core/crash.c \
	src/core/utf8.c \
	$(BACKEND_SRCS)

YAMUX_PEER_SRCS = \
	tests/yamux_peer.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/utf8.c \
	$(MUX_SRCS) \
	src/wire/wire.c \
	src/wire/envelope.c \
	src/generated/contract.c \
	src/generated/messages.c

SUPERVISOR_SRCS = tools/supervisor/supervisor.c tools/supervisor/sup_core.c
SUPERVISOR_PROBE_SRCS = tools/supervisor/probe_av.c
SUPERVISOR_TEST_SRCS = tools/supervisor/test_os2.c
SUPERVISOR_HOST_SRCS = tests/test_supervisor.c tools/supervisor/sup_core.c

DAEMON_OBJS = $(patsubst %.c,$(OBJ_DIR)/daemon/%.o,$(DAEMON_SRCS))
CORE_OBJS = $(patsubst %.c,$(OBJ_DIR)/core/%.o,$(CORE_TEST_SRCS))
SELF_TEST_OBJS = $(patsubst %.c,$(OBJ_DIR)/self-test/%.o,$(SELF_TEST_SRCS))
RUNTIME_OBJS = $(patsubst %.c,$(OBJ_DIR)/runtime/%.o,$(RUNTIME_TEST_SRCS))
TRANSFER_OBJS = $(patsubst %.c,$(OBJ_DIR)/transfer/%.o,$(TRANSFER_TEST_SRCS))
WIRE_OBJS = $(patsubst %.c,$(OBJ_DIR)/wire/%.o,$(WIRE_TEST_SRCS))
YAMUX_OBJS = $(patsubst %.c,$(OBJ_DIR)/yamux/%.o,$(YAMUX_TEST_SRCS))
NET_OBJS = $(patsubst %.c,$(OBJ_DIR)/net/%.o,$(NET_TEST_SRCS))
PEER_OBJS = $(patsubst %.c,$(OBJ_DIR)/peer/%.o,$(PEER_SRCS))
RUNNER_OBJS = $(patsubst %.c,$(OBJ_DIR)/runner/%.o,$(RUNNER_SRCS))
POSIX_PORT_OBJS = $(patsubst %.c,$(OBJ_DIR)/posix-port/%.o,$(POSIX_PORT_TEST_SRCS))
MAIN_CLI_OBJS = $(patsubst %.c,$(OBJ_DIR)/main-cli/%.o,$(MAIN_CLI_TEST_SRCS))
YAMUX_PEER_OBJS = $(patsubst %.c,$(OBJ_DIR)/yamux-peer/%.o,$(YAMUX_PEER_SRCS))
SUPERVISOR_OBJS = $(patsubst %.c,$(OBJ_DIR)/supervisor/%.o,$(SUPERVISOR_SRCS))
SUPERVISOR_PROBE_OBJS = $(patsubst %.c,$(OBJ_DIR)/supervisor-probe/%.o,$(SUPERVISOR_PROBE_SRCS))
SUPERVISOR_TEST_OBJS = $(patsubst %.c,$(OBJ_DIR)/supervisor-test/%.o,$(SUPERVISOR_TEST_SRCS))
SUPERVISOR_HOST_OBJS = $(patsubst %.c,$(BUILD_DIR)/host/obj/%.o,$(SUPERVISOR_HOST_SRCS))

DAEMON_BIN = $(BIN_DIR)/$(DAEMON_NAME)$(EXE)
CORE_BIN = $(BIN_DIR)/test-core$(EXE)
SELF_TEST_BIN = $(BIN_DIR)/test-self-test$(EXE)
RUNTIME_BIN = $(BIN_DIR)/test-runtime$(EXE)
TRANSFER_BIN = $(BIN_DIR)/test-transfer$(EXE)
WIRE_BIN = $(BIN_DIR)/test-wire$(EXE)
YAMUX_BIN = $(BIN_DIR)/test-yamux$(EXE)
NET_BIN = $(BIN_DIR)/test-net$(EXE)
PEER_BIN = $(BIN_DIR)/test-peer$(EXE)
RUNNER_BIN = $(BIN_DIR)/run-tests$(EXE)
POSIX_PORT_BIN = $(BIN_DIR)/test-posix-port$(EXE)
MAIN_CLI_BIN = $(BIN_DIR)/test-main-cli$(EXE)
YAMUX_PEER_BIN = $(BIN_DIR)/test-yamux-peer$(EXE)
SUPERVISOR_BIN = $(BIN_DIR)/supervisor$(EXE)
SUPERVISOR_PROBE_BIN = $(BIN_DIR)/supervisor-probe$(EXE)
SUPERVISOR_TEST_BIN = $(BIN_DIR)/supervisor-test$(EXE)
SUPERVISOR_HOST_BIN = $(BUILD_DIR)/host/bin/test-supervisor

TEST_BINS = $(CORE_BIN) $(SELF_TEST_BIN) $(RUNTIME_BIN) $(TRANSFER_BIN) $(WIRE_BIN) \
	$(YAMUX_BIN) $(NET_BIN) $(PEER_BIN)
TEST_BINS += $(MAIN_CLI_BIN)
ifneq ($(TARGET),os2)
TEST_BINS += $(POSIX_PORT_BIN)
else
TEST_BINS += $(DOSERROR_BIN) $(DOSERROR_PROBE_BIN)
endif

ifneq ($(TARGET),os2)
MANIFEST_SRC = tests/posix-tests.txt
else
MANIFEST_SRC = tests/os2/tests.txt
endif
MANIFEST = $(BIN_DIR)/tests.txt
TEST_CONFIG = $(BIN_DIR)/daemon-c89.example.ini
TEST_BUNDLE = $(DAEMON_BIN) $(TEST_BINS) $(RUNNER_BIN) $(MANIFEST) $(TEST_CONFIG)

DIST_OS2_DIR = $(BUILD_DIR)/os2-tests
SUPERVISOR_DIST_DIR = $(BUILD_DIR)/os2-supervisor

.PHONY: all posix os2 fake test all-tests build-tests test-core test-runtime \
	test-transfer test-posix-port test-wire test-yamux test-net test-peer \
	test-yamux-peer test-fake test-supervisor supervisor supervisor-test \
	build-supervisor build-supervisor-test dist-os2-tests dist-os2-supervisor \
	stage-os2-tests \
	os2-tests format format-check clean force-build-version \
	run-core run-runtime run-transfer run-posix-port run-wire run-yamux \
	run-net run-peer build-yamux-peer

all: $(DAEMON_BIN)

posix os2 fake:
	$(MAKE) TARGET=$@ all

$(META): $(META_SCRIPT) force-build-version
	@mkdir -p $(dir $@)
	-@sh $(META_SCRIPT) "$@"

force-build-version:

ifeq ($(TARGET),os2)
$(SYS_STAMP):
	@rm -rf $(OS2TK_INCLUDE)
	@mkdir -p $(OS2TK_INCLUDE)
	@cp -R $(OS2TK)/h/. $(OS2TK_INCLUDE)/
	@find $(OS2TK_INCLUDE) -type f -name '*.h' -exec sed -i -e '/^[[:space:]]*#[[:space:]]*include/s@\\@/@g' {} +
	@touch $@
endif

$(DAEMON_OBJS): $(OBJ_DIR)/daemon/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $<

$(DAEMON_BIN): $(DAEMON_OBJS) $(SYS_LIBS)
	$(LINK)

$(CORE_OBJS): $(OBJ_DIR)/core/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST -DREX_CONFIG_TEST $<

$(CORE_BIN): $(CORE_OBJS) $(SYS_LIBS)
	$(LINK)

$(SELF_TEST_OBJS): $(OBJ_DIR)/self-test/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $<

$(SELF_TEST_BIN): $(SELF_TEST_OBJS) $(SYS_LIBS)
	$(LINK)

$(RUNTIME_OBJS): $(OBJ_DIR)/runtime/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST $<

$(RUNTIME_BIN): $(RUNTIME_OBJS) $(SYS_LIBS)
	$(LINK)

$(TRANSFER_OBJS): $(OBJ_DIR)/transfer/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST $<

$(TRANSFER_BIN): $(TRANSFER_OBJS) $(SYS_LIBS)
	$(LINK)

$(WIRE_OBJS): $(OBJ_DIR)/wire/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST $<

$(WIRE_BIN): $(WIRE_OBJS) $(SYS_LIBS)
	$(LINK)

$(YAMUX_OBJS): $(OBJ_DIR)/yamux/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_YAMUX_TEST $<

$(YAMUX_BIN): $(YAMUX_OBJS) $(SYS_LIBS)
	$(LINK)

$(NET_OBJS): $(OBJ_DIR)/net/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_NET_TEST $<

$(NET_BIN): $(NET_OBJS) $(SYS_LIBS)
	$(LINK)

$(PEER_OBJS): $(OBJ_DIR)/peer/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $(PEER_EXTRA_CFLAGS) $<

$(PEER_BIN): $(PEER_OBJS) $(SYS_LIBS)
	$(LINK)

$(RUNNER_OBJS): $(OBJ_DIR)/runner/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $(RUNNER_EXTRA_CFLAGS) $<

$(RUNNER_BIN): $(RUNNER_OBJS) $(SYS_LIBS)
	$(LINK)

$(MAIN_CLI_OBJS): $(OBJ_DIR)/main-cli/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST $<

$(MAIN_CLI_BIN): $(MAIN_CLI_OBJS) $(SYS_LIBS)
	$(LINK)

ifneq ($(TARGET),os2)
$(POSIX_PORT_OBJS): $(OBJ_DIR)/posix-port/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST $<

$(POSIX_PORT_BIN): $(POSIX_PORT_OBJS) $(SYS_LIBS)
	$(LINK)

$(YAMUX_PEER_OBJS): $(OBJ_DIR)/yamux-peer/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST $<

$(YAMUX_PEER_BIN): $(YAMUX_PEER_OBJS) $(SYS_LIBS)
	$(LINK)
endif

ifeq ($(TARGET),os2)
DOSERROR_TEST_SRCS = tests/doserror_test.c
DOSERROR_PROBE_SRCS = tests/doserror_probe.c
DOSERROR_OBJS = $(patsubst %.c,$(OBJ_DIR)/doserror/%.o,$(DOSERROR_TEST_SRCS))
DOSERROR_PROBE_OBJS = $(patsubst %.c,$(OBJ_DIR)/doserror-probe/%.o,$(DOSERROR_PROBE_SRCS))
DOSERROR_BIN = $(BIN_DIR)/test-doserror$(EXE)
DOSERROR_PROBE_BIN = $(BIN_DIR)/doserror-probe$(EXE)

$(DOSERROR_OBJS): $(OBJ_DIR)/doserror/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_PORT_TEST $<

$(DOSERROR_BIN): $(DOSERROR_OBJS) $(SYS_LIBS)
	$(LINK)

$(DOSERROR_PROBE_OBJS): $(OBJ_DIR)/doserror-probe/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $<

$(DOSERROR_PROBE_BIN): $(DOSERROR_PROBE_OBJS) $(SYS_LIBS)
	$(LINK)

OS2_ENCODING_TEST_SRCS = tests/test_os2_encoding.c src/core/error.c src/core/buf.c \
	src/core/log.c src/core/time.c src/core/mutex_os2.c \
	src/port/os2/encoding_os2.c
OS2_ENCODING_OBJS = \
	$(patsubst %.c,$(OBJ_DIR)/os2-encoding/%.o,$(OS2_ENCODING_TEST_SRCS))
OS2_ENCODING_BIN = $(BIN_DIR)/test-os2-encoding$(EXE)

$(OS2_ENCODING_OBJS): $(OBJ_DIR)/os2-encoding/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_OS2_ENCODING_TEST $<

$(OS2_ENCODING_BIN): $(OS2_ENCODING_OBJS) $(SYS_LIBS)
	$(LINK)

OS2_PORT_TEST_SRCS = tests/test_os2_port.c src/core/source.c src/core/time.c \
	tests/test_port_shared.c \
	src/core/error.c src/core/buf.c src/core/block.c src/core/log.c \
	src/core/crash.c src/core/utf8.c src/core/mutex_os2.c src/core/core.c src/core/config.c \
	src/port/os2/fs_os2.c src/port/os2/port_os2.c src/port/os2/helper_os2.c \
	src/port/os2/native_os2.c src/port/os2/encoding_os2.c
OS2_PORT_OBJS = $(patsubst %.c,$(OBJ_DIR)/os2-port/%.o,$(OS2_PORT_TEST_SRCS))
OS2_PORT_BIN = $(BIN_DIR)/test-os2-port$(EXE)

$(OS2_PORT_OBJS): $(OBJ_DIR)/os2-port/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) -DREX_OS2_TEST -DREX_PORT_TEST $<

$(OS2_PORT_BIN): $(OS2_PORT_OBJS) $(SYS_LIBS)
	$(LINK)

TEST_BINS += $(OS2_ENCODING_BIN) $(OS2_PORT_BIN)

$(SUPERVISOR_OBJS): $(OBJ_DIR)/supervisor/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $<

$(SUPERVISOR_BIN): $(SUPERVISOR_OBJS) $(SYS_LIBS)
	$(LINK)

$(SUPERVISOR_PROBE_OBJS): $(OBJ_DIR)/supervisor-probe/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $<

$(SUPERVISOR_PROBE_BIN): $(SUPERVISOR_PROBE_OBJS) $(SYS_LIBS)
	$(LINK)

$(SUPERVISOR_TEST_OBJS): $(OBJ_DIR)/supervisor-test/%.o: %.c $(SYS_STAMP) $(META)
	$(COMPILE) $<

$(SUPERVISOR_TEST_BIN): $(SUPERVISOR_TEST_OBJS) $(SYS_LIBS)
	$(LINK)
endif

$(SUPERVISOR_HOST_OBJS): $(BUILD_DIR)/host/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu89 $(WARN_FLAGS) -O2 -g -Itools/supervisor $(DEP_FLAGS) -c -o $@ $<

$(SUPERVISOR_HOST_BIN): $(SUPERVISOR_HOST_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -std=gnu89 $(WARN_FLAGS) -O2 -g -Itools/supervisor -o $@ $^

$(MANIFEST): $(MANIFEST_SRC)
	@mkdir -p $(dir $@)
	@cp $< $@

$(TEST_CONFIG): config/daemon-c89.example.ini
	@mkdir -p $(dir $@)
	@cp $< $@

all-tests: build-tests
	$(RUNNER_BIN)

build-tests: $(TEST_BUNDLE)

test:
	$(MAKE) TARGET=posix all-tests

test-core:
	$(MAKE) TARGET=posix run-core

run-core: $(CORE_BIN) $(SELF_TEST_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) core self-test-unit

test-runtime:
	$(MAKE) TARGET=posix run-runtime

run-runtime: $(RUNTIME_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) runtime

test-transfer:
	$(MAKE) TARGET=posix run-transfer

run-transfer: $(TRANSFER_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) transfer

test-posix-port:
	$(MAKE) TARGET=posix run-posix-port

run-posix-port: $(POSIX_PORT_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) port

test-wire:
	$(MAKE) TARGET=posix run-wire

run-wire: $(WIRE_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) wire

test-yamux:
	$(MAKE) TARGET=posix run-yamux

run-yamux: $(YAMUX_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) yamux

test-net:
	$(MAKE) TARGET=posix run-net

run-net: $(NET_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) net

test-peer:
	$(MAKE) TARGET=posix run-peer

run-peer: $(DAEMON_BIN) $(PEER_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) peer

test-yamux-peer:
	$(MAKE) TARGET=posix build-yamux-peer

build-yamux-peer: $(YAMUX_PEER_BIN)

test-fake:
	$(MAKE) TARGET=fake all
	$(BUILD_DIR)/fake/bin/remote-exec-daemon-c89-fake --self-test config/daemon-c89.example.ini

test-supervisor: $(SUPERVISOR_HOST_BIN)
	$(SUPERVISOR_HOST_BIN)

os2-tests:
	$(MAKE) TARGET=os2 build-tests

supervisor:
	$(MAKE) TARGET=os2 build-supervisor

build-supervisor: $(SUPERVISOR_BIN)

supervisor-test:
	$(MAKE) TARGET=os2 build-supervisor-test

build-supervisor-test: $(SUPERVISOR_PROBE_BIN) $(SUPERVISOR_TEST_BIN)

dist-os2-tests:
	$(MAKE) TARGET=os2 stage-os2-tests

stage-os2-tests: build-tests
	@mkdir -p $(DIST_OS2_DIR)
	@rm -f $(DIST_OS2_DIR)/*.lnk $(DIST_OS2_DIR)/run-tests.cmd $(DIST_OS2_DIR)/README.txt \
		$(DIST_OS2_DIR)/test-os2-fs.exe $(DIST_OS2_DIR)/test-os2-errors.exe
	@cp $(TEST_BUNDLE) $(DIST_OS2_DIR)/
	@printf 'bundle=c89-os2-tests\ndaemon=remote-exec-daemon-c89.exe\npeer=test-peer.exe\nrunner=run-tests.exe\ndoserror_test=test-doserror.exe\ndoserror_probe=doserror-probe.exe\nnet_test=test-net.exe\nencoding_test=test-os2-encoding.exe\nport_test=test-os2-port.exe\ncli_test=test-main-cli.exe\ntests=tests.txt\n' > $(DIST_OS2_DIR)/manifest.txt

dist-os2-supervisor:
	$(MAKE) TARGET=os2 build-supervisor build-supervisor-test
	@mkdir -p $(SUPERVISOR_DIST_DIR)
	@rm -f $(SUPERVISOR_DIST_DIR)/*.lnk
	@cp tools/supervisor/README.md $(SUPERVISOR_DIST_DIR)/README.md
	@cp $(BUILD_DIR)/os2/bin/supervisor.exe $(SUPERVISOR_DIST_DIR)/
	@cp $(BUILD_DIR)/os2/bin/supervisor-probe.exe $(SUPERVISOR_DIST_DIR)/
	@cp $(BUILD_DIR)/os2/bin/supervisor-test.exe $(SUPERVISOR_DIST_DIR)/
	@printf 'bundle=c89-os2-supervisor\nsupervisor=supervisor.exe\nprobe=supervisor-probe.exe\ntest=supervisor-test.exe\n' > $(SUPERVISOR_DIST_DIR)/manifest.txt

format:
	sh scripts/clang_format.sh format

format-check:
	sh scripts/clang_format.sh check

clean:
	rm -rf $(BUILD_DIR)

REX_DEPS := $(shell find $(BUILD_ROOT) -name '*.d' 2>/dev/null)
ifneq ($(strip $(REX_DEPS)),)
include $(REX_DEPS)
endif
