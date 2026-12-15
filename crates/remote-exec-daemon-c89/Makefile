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
FLAGS_SCRIPT := scripts/write_if_changed.sh
MANIFEST_SCRIPT := scripts/write_test_manifest.sh
DEP_SCRIPT := scripts/fix_depfile.sh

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
ICONV_CPPFLAGS ?=
PLATFORM_CFLAGS = -std=gnu89 $(WARN_FLAGS) -O2 -g -I$(GEN_DIR) -Iinclude \
	-D_GNU_SOURCE -D_POSIX_C_SOURCE=200112L -pthread $(ICONV_CPPFLAGS)
# Some systems provide iconv in libc; others need a separate library. Resolve
# this once per invocation, while preserving an explicitly empty override.
ifeq ($(origin ICONV_LDLIBS),undefined)
ICONV_LDLIBS := $(shell CC="$(CC)" PROBE_CFLAGS="$(PLATFORM_CFLAGS)" sh scripts/print_iconv_ldlibs.sh)
endif
COMPILE_DEPS = $(DEP_SCRIPT)
FIX_DEPFILE = @sh $(DEP_SCRIPT) "$(@:.o=.d)" "$@"
BUILD_CC = $(CC)
BUILD_LD = $(CC)
COMPILE_LINE = $(CC) $(PLATFORM_CFLAGS) $(DEP_FLAGS) -c -o $@
define LINK
	@mkdir -p $(dir $@)
	$(CC) $(PLATFORM_CFLAGS) -o $@ $^ $(ICONV_LDLIBS)
endef
EXE =
SYS_STAMP =
SYS_LIBS =
TEXT_CODEC_SRCS = src/core/text_codec.c src/port/posix/text_codec_posix.c
FS_SRCS = src/port/posix/fs_posix.c
NET_SRCS = src/net/net_posix.c
STOP_SRCS = src/port/posix/stop_posix.c
TIME_SRCS = src/port/posix/time_posix.c
RAND_SRCS = src/port/posix/random_posix.c
NATIVE_SRCS = src/port/posix/native_posix.c
PORT_SRCS = src/port/posix/process_posix.c src/port/posix/loop_posix.c \
	src/port/posix/platform_posix.c $(TIME_SRCS) $(RAND_SRCS) \
	$(NATIVE_SRCS) src/core/mutex_posix.c $(STOP_SRCS)
ENC_SRCS =
PEER_PROFILE = port-test
PEER_HOOK_SRCS = $(PEER_SRCS)
RUNNER_PROFILE = plain
else
PLATFORM_CFLAGS = -bt=OS2 -q -w4 -ox -of+ -i=$(GEN_DIR) -i=include \
	-i=$(OS2TK_INCLUDE) -i=$(WATCOM)/h -i=$(WATCOM)/h/os2 \
	-DTCPV40HDRS -DBSD_SELECT -DINCL_NOPMAPI
OS2_DEP_FLAGS = -ad=$(@:.o=.d) -adt=$@ -add=$< -adfs
COMPILE_DEPS =
FIX_DEPFILE =
BUILD_CC = $(WCC)
BUILD_LD = $(WLINK)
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
TEXT_CODEC_SRCS = src/core/text_codec.c src/port/os2/text_codec_os2.c
FS_SRCS = src/port/os2/fs_os2.c
NET_SRCS = src/net/net_os2.c
STOP_SRCS = src/port/os2/stop_os2.c
TIME_SRCS = src/port/os2/time_os2.c
RAND_SRCS = src/port/os2/random_os2.c
NATIVE_SRCS = src/port/os2/native_os2.c
PORT_SRCS = src/port/os2/process_os2.c src/port/os2/helper_os2.c \
	src/port/os2/loop_os2.c src/port/os2/pipe_os2.c \
	src/port/os2/platform_os2.c $(TIME_SRCS) $(RAND_SRCS) \
	$(NATIVE_SRCS) src/core/mutex_os2.c $(STOP_SRCS)
ENC_SRCS = src/port/os2/encoding_os2.c
PEER_PROFILE = os2-test
PEER_HOOK_SRCS = tests/peer.c $(PORT_SRCS)
RUNNER_PROFILE = port-test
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
	src/core/text.c \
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
FILE_OP_SRCS = src/runtime/file_ops.c src/runtime/file_read.c src/runtime/file_edit.c \
	src/runtime/file_text.c src/runtime/patch.c $(TEXT_CODEC_SRCS)
RUNTIME_SRCS = src/runtime/reverse.c src/runtime/reverse_link.c src/runtime/reverse_startup.c \
	src/runtime/reverse_transport.c src/runtime/reverse_exec.c \
	src/runtime/reverse_transfer.c src/runtime/transfer.c \
	src/runtime/reverse_file.c $(FILE_OP_SRCS)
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
	tests/support/test_case.c \
	src/core/core.c \
	src/core/time.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/text.c \
	src/core/block.c \
	src/core/mutex_fake.c \
	src/core/log.c \
	src/core/config.c \
	$(FS_SRCS) \
	src/core/utf8.c \
	src/wire/wire.c \
	src/port/fake/port_fake.c

SELF_TEST_SRCS = tests/test_self_test.c tests/support/self_test_backend.c \
	src/core/core.c src/core/block.c src/core/buf.c src/core/text.c src/core/time.c \
	src/core/error.c src/core/log.c src/core/mutex_fake.c

RUNTIME_TEST_SRCS = tests/test_runtime.c tests/support/test_case.c \
	tests/support/runtime_fixture.c tests/support/runtime_backend.c \
	tests/support/runtime_net.c tests/runtime/exec.c tests/runtime/output.c \
	tests/runtime/link.c \
	tests/runtime/transport.c tests/runtime/transfer.c tests/runtime/file.c \
	$(CORE_SRCS) $(WIRE_SRCS) $(MUX_SRCS) $(RUNTIME_SRCS) \
	src/core/mutex_fake.c $(FS_SRCS) $(ENC_SRCS) $(STOP_SRCS) $(NATIVE_SRCS)

TRANSFER_TEST_SRCS = tests/test_transfer.c tests/support/test_case.c \
	tests/support/transfer_fixture.c tests/transfer/export.c tests/transfer/import.c \
	tests/transfer/delivery.c tests/transfer/rules.c src/runtime/transfer.c \
	src/core/error.c src/core/buf.c src/core/text.c src/core/log.c src/core/time.c \
	$(WIRE_SRCS) $(FS_SRCS) $(ENC_SRCS) $(STOP_SRCS) $(NATIVE_SRCS)

FILE_TEST_SRCS = tests/test_file_tools.c tests/file/read.c tests/file/write.c \
	tests/file/edit.c tests/file/encoding.c tests/support/file_fixture.c tests/support/test_case.c \
	$(FILE_OP_SRCS) src/core/error.c src/core/buf.c src/core/text.c src/core/utf8.c \
	src/core/log.c src/core/time.c $(FS_SRCS) $(ENC_SRCS) $(STOP_SRCS) $(NATIVE_SRCS)

WIRE_TEST_SRCS = tests/test_wire.c tests/test_wire_generated.c src/core/error.c \
	src/core/buf.c $(WIRE_SRCS)
YAMUX_TEST_SRCS = tests/test_yamux.c src/core/error.c src/core/buf.c $(MUX_SRCS)
NET_TEST_SRCS = tests/test_net.c src/core/error.c src/core/buf.c \
	src/core/text.c src/core/log.c src/core/time.c \
	$(NET_SRCS) $(STOP_SRCS) $(TIME_SRCS) $(NATIVE_SRCS)

PEER_COMMON_SRCS = \
	src/core/source.c \
	src/core/time.c \
	tests/peer.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/text.c \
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
RUNNER_SRCS = $(RUNNER_COMMON_SRCS) src/core/text.c src/core/utf8.c $(PORT_SRCS) $(ENC_SRCS) $(NET_SRCS)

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
	src/core/text.c \
	src/core/utf8.c \
	$(PORT_SRCS)

MAIN_CLI_TEST_SRCS = tests/test_main_cli.c src/core/source.c src/core/time.c \
	src/core/error.c src/core/buf.c src/core/text.c src/core/block.c src/core/log.c src/core/crash.c \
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

# Share objects by compiler flags. Extra test hooks affect only the sources
# listed here; the rest of each suite reuses the common port-test profile.
PORT_TEST_CFLAGS = -DREX_PORT_TEST
CONFIG_TEST_CFLAGS = $(PORT_TEST_CFLAGS) -DREX_CONFIG_TEST
RUNTIME_TEST_CFLAGS = $(PORT_TEST_CFLAGS) -DREX_RUNTIME_TEST -DREX_YAMUX_TEST
TRANSFER_TEST_CFLAGS = $(PORT_TEST_CFLAGS) -DREX_TRANSFER_TEST
YAMUX_TEST_CFLAGS = -DREX_YAMUX_TEST
NET_TEST_CFLAGS = -DREX_NET_TEST
OS2_TEST_CFLAGS = $(PORT_TEST_CFLAGS) -DREX_OS2_TEST
ENCODING_TEST_CFLAGS = -DREX_OS2_ENCODING_TEST

CONFIG_HOOK_SRCS = tests/test_core.c src/core/config.c
RUNTIME_HOOK_SRCS = $(filter-out tests/support/test_case.c,\
	$(filter tests/%,$(RUNTIME_TEST_SRCS))) \
	src/runtime/reverse.c src/runtime/reverse_link.c
TRANSFER_HOOK_SRCS = $(filter-out tests/support/test_case.c,\
	$(filter tests/%,$(TRANSFER_TEST_SRCS))) $(FS_SRCS)
FILE_HOOK_SRCS = $(filter tests/%,$(FILE_TEST_SRCS)) $(FS_SRCS)
OS2_PORT_HOOK_SRCS = tests/test_os2_port.c $(PORT_SRCS)

DAEMON_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,$(DAEMON_SRCS))
CORE_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,\
	$(filter-out $(CONFIG_HOOK_SRCS),$(CORE_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/config-test/%.o,$(CONFIG_HOOK_SRCS))
SELF_TEST_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,$(SELF_TEST_SRCS))
RUNTIME_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,\
	$(filter-out $(RUNTIME_HOOK_SRCS) $(MUX_SRCS),$(RUNTIME_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/runtime-test/%.o,$(RUNTIME_HOOK_SRCS)) \
	$(patsubst %.c,$(OBJ_DIR)/yamux-test/%.o,$(MUX_SRCS))
TRANSFER_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,\
	$(filter-out $(TRANSFER_HOOK_SRCS),$(TRANSFER_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/transfer-test/%.o,$(TRANSFER_HOOK_SRCS))
FILE_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,\
	$(filter-out $(FILE_HOOK_SRCS),$(FILE_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/transfer-test/%.o,$(FILE_HOOK_SRCS))

WIRE_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,$(WIRE_TEST_SRCS))
YAMUX_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,\
	$(filter-out tests/test_yamux.c $(MUX_SRCS),$(YAMUX_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/yamux-test/%.o,tests/test_yamux.c $(MUX_SRCS))
NET_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,\
	$(filter-out tests/test_net.c $(NET_SRCS),$(NET_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/net-test/%.o,tests/test_net.c $(NET_SRCS))
PEER_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,\
	$(filter-out $(PEER_HOOK_SRCS),$(PEER_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/$(PEER_PROFILE)/%.o,$(PEER_HOOK_SRCS))
RUNNER_OBJS = $(patsubst %.c,$(OBJ_DIR)/$(RUNNER_PROFILE)/%.o,$(RUNNER_SRCS))
POSIX_PORT_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,$(POSIX_PORT_TEST_SRCS))
MAIN_CLI_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,$(MAIN_CLI_TEST_SRCS))
YAMUX_PEER_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,$(YAMUX_PEER_SRCS))
SUPERVISOR_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,$(SUPERVISOR_SRCS))
SUPERVISOR_PROBE_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,$(SUPERVISOR_PROBE_SRCS))
SUPERVISOR_TEST_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,$(SUPERVISOR_TEST_SRCS))
SUPERVISOR_HOST_OBJS = $(patsubst %.c,$(BUILD_DIR)/host/obj/%.o,$(SUPERVISOR_HOST_SRCS))

DAEMON_BIN = $(BIN_DIR)/$(DAEMON_NAME)$(EXE)
CORE_BIN = $(BIN_DIR)/test-core$(EXE)
SELF_TEST_BIN = $(BIN_DIR)/test-self-test$(EXE)
RUNTIME_BIN = $(BIN_DIR)/test-runtime$(EXE)
TRANSFER_BIN = $(BIN_DIR)/test-transfer$(EXE)
FILE_BIN = $(BIN_DIR)/test-file-tools$(EXE)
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

TEST_BINS = $(CORE_BIN) $(SELF_TEST_BIN) $(RUNTIME_BIN) $(TRANSFER_BIN) $(FILE_BIN) $(WIRE_BIN) \
	$(YAMUX_BIN) $(NET_BIN) $(PEER_BIN)
TEST_BINS += $(MAIN_CLI_BIN)
ifneq ($(TARGET),os2)
TEST_BINS += $(POSIX_PORT_BIN)
else
TEST_BINS += $(DOSERROR_BIN) $(DOSERROR_PROBE_BIN)
endif

MANIFEST_SRC = tests/suites.txt

MANIFEST = $(BIN_DIR)/tests.txt
TEST_CONFIG = $(BIN_DIR)/daemon-c89.example.ini
TEST_BUNDLE = $(DAEMON_BIN) $(TEST_BINS) $(RUNNER_BIN) $(MANIFEST) $(TEST_CONFIG)

DIST_OS2_DIR = $(BUILD_DIR)/os2-tests
SUPERVISOR_DIST_DIR = $(BUILD_DIR)/os2-supervisor

.PHONY: all posix os2 fake test all-tests build-tests test-core test-runtime \
	test-transfer test-file-tools test-posix-port test-wire test-yamux test-net test-peer \
	test-yamux-peer test-fake test-supervisor supervisor supervisor-test \
	build-supervisor build-supervisor-test dist-os2-tests dist-os2-supervisor \
	stage-os2-tests \
	os2-tests format format-check clean force-build-version force-build-flags \
	run-core run-runtime run-transfer run-file-tools run-posix-port run-wire run-yamux \
	run-net run-peer build-yamux-peer

all: $(DAEMON_BIN)

posix os2 fake:
	$(MAKE) TARGET=$@ all

$(META): $(META_SCRIPT) force-build-version
	@mkdir -p $(dir $@)
	@sh $(META_SCRIPT) "$@"

force-build-version force-build-flags:

ifeq ($(TARGET),os2)
$(SYS_STAMP):
	@rm -rf $(OS2TK_INCLUDE)
	@mkdir -p $(OS2TK_INCLUDE)
	@cp -R $(OS2TK)/h/. $(OS2TK_INCLUDE)/
	@find $(OS2TK_INCLUDE) -type f -name '*.h' -exec sed -i -e '/^[[:space:]]*#[[:space:]]*include/s@\\@/@g' {} +
	@touch $@
endif

# Flags are checked on every invocation, but unchanged content preserves the
# stamp timestamp. A compiler/flags change therefore invalidates its profile.
define WRITE_FLAGS
	@sh $(FLAGS_SCRIPT) "$@" compiler $(BUILD_CC) flags $(PLATFORM_CFLAGS) \
		linker $(BUILD_LD) libraries $(SYS_LIBS) $(ICONV_LDLIBS) hooks
endef

$(OBJ_DIR)/plain/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS)
$(OBJ_DIR)/port-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(PORT_TEST_CFLAGS)
$(OBJ_DIR)/config-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(CONFIG_TEST_CFLAGS)
$(OBJ_DIR)/runtime-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(RUNTIME_TEST_CFLAGS)
$(OBJ_DIR)/transfer-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(TRANSFER_TEST_CFLAGS)
$(OBJ_DIR)/yamux-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(YAMUX_TEST_CFLAGS)
$(OBJ_DIR)/net-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(NET_TEST_CFLAGS)
$(OBJ_DIR)/os2-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(OS2_TEST_CFLAGS)
$(OBJ_DIR)/encoding-test/.flags: $(FLAGS_SCRIPT) force-build-flags
	$(WRITE_FLAGS) $(ENCODING_TEST_CFLAGS)

$(OBJ_DIR)/plain/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/plain/.flags $(COMPILE_DEPS)
	$(COMPILE) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/port-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/port-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(PORT_TEST_CFLAGS) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/config-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/config-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(CONFIG_TEST_CFLAGS) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/runtime-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/runtime-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(RUNTIME_TEST_CFLAGS) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/transfer-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/transfer-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(TRANSFER_TEST_CFLAGS) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/yamux-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/yamux-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(YAMUX_TEST_CFLAGS) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/net-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/net-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(NET_TEST_CFLAGS) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/os2-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/os2-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(OS2_TEST_CFLAGS) $<
	$(FIX_DEPFILE)
$(OBJ_DIR)/encoding-test/%.o: %.c $(SYS_STAMP) $(OBJ_DIR)/encoding-test/.flags $(COMPILE_DEPS)
	$(COMPILE) $(ENCODING_TEST_CFLAGS) $<
	$(FIX_DEPFILE)

$(DAEMON_BIN): $(DAEMON_OBJS) $(SYS_LIBS)
	$(LINK)

$(CORE_BIN): $(CORE_OBJS) $(SYS_LIBS)
	$(LINK)

$(SELF_TEST_BIN): $(SELF_TEST_OBJS) $(SYS_LIBS)
	$(LINK)

$(RUNTIME_BIN): $(RUNTIME_OBJS) $(SYS_LIBS)
	$(LINK)

$(TRANSFER_BIN): $(TRANSFER_OBJS) $(SYS_LIBS)
	$(LINK)

$(FILE_BIN): $(FILE_OBJS) $(SYS_LIBS)
	$(LINK)

$(WIRE_BIN): $(WIRE_OBJS) $(SYS_LIBS)
	$(LINK)

$(YAMUX_BIN): $(YAMUX_OBJS) $(SYS_LIBS)
	$(LINK)

$(NET_BIN): $(NET_OBJS) $(SYS_LIBS)
	$(LINK)

$(PEER_BIN): $(PEER_OBJS) $(SYS_LIBS)
	$(LINK)

$(RUNNER_BIN): $(RUNNER_OBJS) $(SYS_LIBS)
	$(LINK)

$(MAIN_CLI_BIN): $(MAIN_CLI_OBJS) $(SYS_LIBS)
	$(LINK)

ifneq ($(TARGET),os2)
$(POSIX_PORT_BIN): $(POSIX_PORT_OBJS) $(SYS_LIBS)
	$(LINK)

$(YAMUX_PEER_BIN): $(YAMUX_PEER_OBJS) $(SYS_LIBS)
	$(LINK)
endif

ifeq ($(TARGET),os2)
DOSERROR_TEST_SRCS = tests/doserror_test.c
DOSERROR_PROBE_SRCS = tests/doserror_probe.c
DOSERROR_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,$(DOSERROR_TEST_SRCS))
DOSERROR_PROBE_OBJS = $(patsubst %.c,$(OBJ_DIR)/plain/%.o,$(DOSERROR_PROBE_SRCS))
DOSERROR_BIN = $(BIN_DIR)/test-doserror$(EXE)
DOSERROR_PROBE_BIN = $(BIN_DIR)/doserror-probe$(EXE)

$(DOSERROR_BIN): $(DOSERROR_OBJS) $(SYS_LIBS)
	$(LINK)

$(DOSERROR_PROBE_BIN): $(DOSERROR_PROBE_OBJS) $(SYS_LIBS)
	$(LINK)

OS2_ENCODING_TEST_SRCS = tests/test_os2_encoding.c src/core/error.c src/core/buf.c \
	src/core/text.c src/core/log.c src/core/time.c src/core/mutex_os2.c src/core/utf8.c \
	src/port/os2/encoding_os2.c
OS2_ENCODING_OBJS = \
	$(patsubst %.c,$(OBJ_DIR)/plain/%.o,\
	$(filter-out tests/test_os2_encoding.c $(ENC_SRCS),$(OS2_ENCODING_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/encoding-test/%.o,tests/test_os2_encoding.c $(ENC_SRCS))
OS2_ENCODING_BIN = $(BIN_DIR)/test-os2-encoding$(EXE)

$(OS2_ENCODING_BIN): $(OS2_ENCODING_OBJS) $(SYS_LIBS)
	$(LINK)

OS2_PORT_TEST_SRCS = tests/test_os2_port.c src/core/source.c src/core/time.c \
	tests/test_port_shared.c \
	src/core/error.c src/core/buf.c src/core/text.c src/core/block.c src/core/log.c \
	src/core/crash.c src/core/utf8.c src/core/mutex_os2.c src/core/core.c src/core/config.c \
	src/port/os2/fs_os2.c $(PORT_SRCS) src/port/os2/encoding_os2.c
OS2_PORT_OBJS = $(patsubst %.c,$(OBJ_DIR)/port-test/%.o,\
	$(filter-out $(OS2_PORT_HOOK_SRCS),$(OS2_PORT_TEST_SRCS))) \
	$(patsubst %.c,$(OBJ_DIR)/os2-test/%.o,$(OS2_PORT_HOOK_SRCS))
OS2_PORT_BIN = $(BIN_DIR)/test-os2-port$(EXE)

$(OS2_PORT_BIN): $(OS2_PORT_OBJS) $(SYS_LIBS)
	$(LINK)

TEST_BINS += $(OS2_ENCODING_BIN) $(OS2_PORT_BIN)

$(SUPERVISOR_BIN): $(SUPERVISOR_OBJS) $(SYS_LIBS)
	$(LINK)

$(SUPERVISOR_PROBE_BIN): $(SUPERVISOR_PROBE_OBJS) $(SYS_LIBS)
	$(LINK)

$(SUPERVISOR_TEST_BIN): $(SUPERVISOR_TEST_OBJS) $(SYS_LIBS)
	$(LINK)
endif

# Only these translation units include the generated version header. Explicit
# prerequisites also make the first build work before compiler .d files exist.
ALL_OBJS = $(DAEMON_OBJS) $(CORE_OBJS) $(SELF_TEST_OBJS) $(RUNTIME_OBJS) \
	$(TRANSFER_OBJS) $(FILE_OBJS) $(WIRE_OBJS) $(YAMUX_OBJS) $(NET_OBJS) $(PEER_OBJS) \
	$(RUNNER_OBJS) $(POSIX_PORT_OBJS) $(MAIN_CLI_OBJS) $(YAMUX_PEER_OBJS) \
	$(DOSERROR_OBJS) $(DOSERROR_PROBE_OBJS) $(OS2_ENCODING_OBJS) $(OS2_PORT_OBJS) \
	$(SUPERVISOR_OBJS) $(SUPERVISOR_PROBE_OBJS) $(SUPERVISOR_TEST_OBJS)
VERSION_OBJS = $(filter %/src/runtime/reverse_link.o \
	%/tests/test_core.o,$(ALL_OBJS))
$(VERSION_OBJS): $(META)

HOST_FLAGS = $(BUILD_DIR)/host/obj/.flags
$(HOST_FLAGS): $(FLAGS_SCRIPT) force-build-flags
	@sh $(FLAGS_SCRIPT) "$@" compiler $(CC) flags -std=gnu89 $(WARN_FLAGS) \
		-O2 -g -Itools/supervisor

$(SUPERVISOR_HOST_OBJS): $(BUILD_DIR)/host/obj/%.o: %.c $(HOST_FLAGS) $(DEP_SCRIPT)
	@mkdir -p $(dir $@)
	$(CC) -std=gnu89 $(WARN_FLAGS) -O2 -g -Itools/supervisor $(DEP_FLAGS) -c -o $@ $<
	@sh $(DEP_SCRIPT) "$(@:.o=.d)" "$@"

$(SUPERVISOR_HOST_BIN): $(SUPERVISOR_HOST_OBJS)
	@mkdir -p $(dir $@)
	$(CC) -std=gnu89 $(WARN_FLAGS) -O2 -g -Itools/supervisor -o $@ $^

$(MANIFEST): $(MANIFEST_SRC) $(MANIFEST_SCRIPT) $(FLAGS_SCRIPT) Makefile
	@sh $(MANIFEST_SCRIPT) "$@" "$(TARGET)" "$(MANIFEST_SRC)"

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

test-file-tools:
	$(MAKE) TARGET=posix run-file-tools

run-file-tools: $(FILE_BIN) $(RUNNER_BIN) $(MANIFEST)
	$(RUNNER_BIN) file-tools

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
