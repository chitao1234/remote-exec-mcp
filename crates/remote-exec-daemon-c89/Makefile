TARGET ?= posix
BUILD_DIR ?= build
CC ?= cc

CC_WEXTRA := $(shell printf 'int x;\n' | $(CC) -std=gnu89 -Wextra -Werror -x c -c -o /dev/null - >/dev/null 2>&1 && echo -Wextra)
CC_MP := $(shell if printf 'int x;\n' | $(CC) -std=gnu89 -MP -Werror -x c -c -o /dev/null - 2>&1 | grep -q .; then :; else echo -MP; fi)

WARN_FLAGS = -Wall $(CC_WEXTRA)
DEP_FLAGS = -Wp,-MMD,$(@:.o=.d) $(CC_MP)
POSIX_FEATURE_FLAGS = -D_GNU_SOURCE -D_POSIX_C_SOURCE=200112L

REX_GENERATED_DIR = $(BUILD_DIR)/generated
REX_BUILD_METADATA_HEADER = $(REX_GENERATED_DIR)/rex/rex_build_metadata.h
REX_BUILD_METADATA_SCRIPT = scripts/write_build_version_header.sh

WATCOM ?= /opt/openwatcom-v2
WCC ?= $(WATCOM)/binl64/wcc386
WLINK ?= $(WATCOM)/binl64/wlink
OS2TK ?= /opt/os2tk45

export WATCOM
export PATH := $(WATCOM)/binl64:$(WATCOM)/binl:$(PATH)
export INCLUDE := $(WATCOM)/h
export LIB = $(WATCOM)/lib386;$(WATCOM)/lib386/os2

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
	src/wire/wire.c \
	src/wire/envelope.c \
	src/generated/contract.c \
	src/generated/messages.c \
	src/generated/wire_tlv.c

MUX_SRCS = src/mux/yamux.c
RUNTIME_SRCS = src/runtime/reverse.c src/runtime/transfer.c
NET_POSIX_SRCS = src/net/net_posix.c
NET_OS2_SRCS = src/net/net_os2.c

COMMON_SRCS = src/main.c $(CORE_SRCS) $(WIRE_SRCS) $(MUX_SRCS) $(RUNTIME_SRCS)
POSIX_BACKEND_SRCS = src/port/posix/port_posix.c src/port/posix/fs_posix.c src/core/mutex_posix.c $(NET_POSIX_SRCS)
FAKE_BACKEND_SRCS = src/port/fake/port_fake.c src/port/posix/fs_posix.c src/core/mutex_fake.c $(NET_POSIX_SRCS)
OS2_BACKEND_SRCS = src/port/os2/port_os2.c src/port/os2/encoding_os2.c src/port/os2/fs_os2.c src/core/mutex_os2.c $(NET_OS2_SRCS)

POSIX_CFLAGS = -std=gnu89 $(WARN_FLAGS) -O2 -g -I$(REX_GENERATED_DIR) -Iinclude $(POSIX_FEATURE_FLAGS) -pthread
POSIX_OBJS = $(patsubst %.c,$(BUILD_DIR)/posix/%.o,$(COMMON_SRCS) $(POSIX_BACKEND_SRCS))
POSIX_BIN = $(BUILD_DIR)/remote-exec-daemon-c89

FAKE_CFLAGS = -std=gnu89 $(WARN_FLAGS) -O2 -g -I$(REX_GENERATED_DIR) -Iinclude $(POSIX_FEATURE_FLAGS)
FAKE_OBJS = $(patsubst %.c,$(BUILD_DIR)/fake/%.o,$(COMMON_SRCS) $(FAKE_BACKEND_SRCS))
FAKE_BIN = $(BUILD_DIR)/remote-exec-daemon-c89-fake

WIRE_TEST_CFLAGS = -std=gnu89 $(WARN_FLAGS) -O2 -g -I$(REX_GENERATED_DIR) -Iinclude $(POSIX_FEATURE_FLAGS) -pthread -DREX_PORT_TEST
WIRE_TEST_SRCS = tests/test_wire.c src/core/error.c src/core/buf.c $(WIRE_SRCS)
WIRE_TEST_OBJS = $(patsubst %.c,$(BUILD_DIR)/test/%.o,$(WIRE_TEST_SRCS))
WIRE_TEST_BIN = $(BUILD_DIR)/test-wire

YAMUX_TEST_SRCS = tests/test_yamux.c src/core/error.c src/core/buf.c $(MUX_SRCS)
YAMUX_TEST_CFLAGS = $(WIRE_TEST_CFLAGS) -DREX_YAMUX_TEST
YAMUX_TEST_OBJS = $(patsubst %.c,$(BUILD_DIR)/yamux-test/%.o,$(YAMUX_TEST_SRCS))
YAMUX_TEST_BIN = $(BUILD_DIR)/test-yamux

CORE_TEST_OBJS = $(patsubst %.c,$(BUILD_DIR)/test/%.o,$(CORE_TEST_SRCS))
CORE_TEST_BIN = $(BUILD_DIR)/test-core

RUNTIME_TEST_SRCS = tests/test_runtime.c $(CORE_SRCS) $(WIRE_SRCS) $(MUX_SRCS) \
	src/runtime/transfer.c $(FAKE_BACKEND_SRCS)
RUNTIME_TEST_OBJS = $(patsubst %.c,$(BUILD_DIR)/test/%.o,$(RUNTIME_TEST_SRCS))
RUNTIME_TEST_BIN = $(BUILD_DIR)/test-runtime

TRANSFER_TEST_SRCS = tests/test_transfer.c src/core/error.c src/core/buf.c \
	src/core/log.c src/core/time.c $(WIRE_SRCS) src/port/posix/fs_posix.c
TRANSFER_TEST_OBJS = $(patsubst %.c,$(BUILD_DIR)/test/%.o,$(TRANSFER_TEST_SRCS))
TRANSFER_TEST_BIN = $(BUILD_DIR)/test-transfer

POSIX_PORT_TEST_OBJS = $(patsubst %.c,$(BUILD_DIR)/test/%.o,$(POSIX_PORT_TEST_SRCS))
POSIX_PORT_TEST_BIN = $(BUILD_DIR)/test-posix-port

CORE_TEST_SRCS = \
	src/core/source.c \
	tests/test_core.c \
	src/core/time.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/mutex_fake.c \
	src/core/log.c \
	src/core/config.c \
	src/core/core.c \
	src/port/posix/fs_posix.c \
	src/wire/wire.c \
	src/port/fake/port_fake.c

POSIX_PORT_TEST_SRCS = \
	src/core/source.c \
	tests/test_posix_port.c \
	src/core/time.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/mutex_posix.c \
	src/core/log.c \
	src/port/posix/port_posix.c

YAMUX_PEER_SRCS = \
	tests/yamux_peer.c \
	src/core/error.c \
	src/core/buf.c \
	$(MUX_SRCS) \
	src/wire/wire.c \
	src/wire/envelope.c \
	src/generated/contract.c \
	src/generated/messages.c
YAMUX_PEER_OBJS = $(patsubst %.c,$(BUILD_DIR)/test/%.o,$(YAMUX_PEER_SRCS))
YAMUX_PEER_BIN = $(BUILD_DIR)/test-yamux-peer

OS2TK_INCLUDE = $(BUILD_DIR)/os2tk-h
OS2_CFLAGS = -bt=OS2 -q -w4 -ox -of+ \
	-i=$(REX_GENERATED_DIR) -i=include -i=$(OS2TK_INCLUDE) \
	-i=$(WATCOM)/h -i=$(WATCOM)/h/os2 \
	-DTCPV40HDRS -DBSD_SELECT -DINCL_NOPMAPI
# -add keeps the source path; -adt makes the target match the .o rule.
OS2_DEP_FLAGS = -ad=$(@:.o=.d) -adt=$@ -add=$< -adfs
OS2_OBJS = $(patsubst %.c,$(BUILD_DIR)/os2/%.o,$(COMMON_SRCS) $(OS2_BACKEND_SRCS))
OS2_BIN = $(BUILD_DIR)/remote-exec-daemon-c89.exe
OS2_NET_LIBS = $(OS2TK)/lib/so32dll.lib $(OS2TK)/lib/tcp32dll.lib $(OS2TK)/lib/libconv.lib

OS2_TEST_CFLAGS = $(OS2_CFLAGS) -DREX_PORT_TEST
# Keep objects outside the bundle so dist targets stay incremental.
OS2_TEST_OBJ_DIR = $(BUILD_DIR)/os2-test/obj
OS2_TEST_BIN_DIR = $(BUILD_DIR)/os2-tests

# Optional OS/2 supervising debugger.  It has no dependency on the daemon
# and is not part of the daemon test bundle.
SUPERVISOR_DIR = tools/supervisor
# Keep objects outside the bundle so dist targets stay incremental.
SUPERVISOR_OBJ_DIR = $(BUILD_DIR)/os2-supervisor-build/obj
SUPERVISOR_BIN_DIR = $(BUILD_DIR)/os2-supervisor
SUPERVISOR_SRCS = $(SUPERVISOR_DIR)/supervisor.c $(SUPERVISOR_DIR)/sup_core.c
SUPERVISOR_OBJS = $(patsubst %.c,$(SUPERVISOR_OBJ_DIR)/%.o,$(SUPERVISOR_SRCS))
SUPERVISOR_BIN = $(SUPERVISOR_BIN_DIR)/supervisor.exe
SUPERVISOR_PROBE_OBJS = \
	$(patsubst %.c,$(SUPERVISOR_OBJ_DIR)/%.o,$(SUPERVISOR_DIR)/probe_av.c)
SUPERVISOR_PROBE_BIN = $(SUPERVISOR_BIN_DIR)/supervisor-probe.exe
SUPERVISOR_OS2_TEST_OBJS = \
	$(patsubst %.c,$(SUPERVISOR_OBJ_DIR)/%.o,$(SUPERVISOR_DIR)/test_os2.c)
SUPERVISOR_OS2_TEST_BIN = $(SUPERVISOR_BIN_DIR)/supervisor-test.exe
OS2_TEST_CORE_SRCS = \
	src/core/source.c \
	tests/test_core.c \
	src/core/time.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/mutex_fake.c \
	src/core/log.c \
	src/core/config.c \
	src/core/core.c \
	src/port/os2/fs_os2.c \
	src/wire/wire.c \
	src/port/fake/port_fake.c
OS2_TEST_WIRE_SRCS = \
	tests/test_wire.c \
	src/core/error.c \
	src/core/buf.c \
	$(WIRE_SRCS)
OS2_TEST_YAMUX_SRCS = \
	tests/test_yamux.c \
	src/core/error.c \
	src/core/buf.c \
	$(MUX_SRCS)
OS2_YAMUX_TEST_OBJ_DIR = $(BUILD_DIR)/os2-yamux-test/obj
OS2_YAMUX_TEST_CFLAGS = $(OS2_CFLAGS) -DREX_YAMUX_TEST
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
POSIX_PEER_SRCS = $(PEER_COMMON_SRCS) src/core/mutex_posix.c src/port/posix/port_posix.c src/port/posix/fs_posix.c $(NET_POSIX_SRCS)
POSIX_PEER_OBJS = $(patsubst %.c,$(BUILD_DIR)/peer/%.o,$(POSIX_PEER_SRCS))
POSIX_PEER_BIN = $(BUILD_DIR)/test-peer
OS2_PEER_SRCS = $(PEER_COMMON_SRCS) src/core/mutex_os2.c src/port/os2/port_os2.c src/port/os2/encoding_os2.c src/port/os2/fs_os2.c $(NET_OS2_SRCS)
OS2_PEER_OBJ_DIR = $(BUILD_DIR)/os2-peer-test/obj
OS2_PEER_CFLAGS = $(OS2_CFLAGS) -DREX_OS2_TEST
OS2_TEST_CORE_OBJS = $(patsubst %.c,$(OS2_TEST_OBJ_DIR)/%.o,$(OS2_TEST_CORE_SRCS))
OS2_TEST_WIRE_OBJS = $(patsubst %.c,$(OS2_TEST_OBJ_DIR)/%.o,$(OS2_TEST_WIRE_SRCS))
OS2_TEST_YAMUX_OBJS = $(patsubst %.c,$(OS2_YAMUX_TEST_OBJ_DIR)/%.o,$(OS2_TEST_YAMUX_SRCS))
OS2_PEER_OBJS = $(patsubst %.c,$(OS2_PEER_OBJ_DIR)/%.o,$(OS2_PEER_SRCS))
OS2_TEST_CORE_BIN = $(OS2_TEST_BIN_DIR)/c89-test-core.exe
OS2_TEST_WIRE_BIN = $(OS2_TEST_BIN_DIR)/c89-test-wire.exe
OS2_TEST_YAMUX_BIN = $(OS2_TEST_BIN_DIR)/c89-test-yamux.exe
OS2_PEER_BIN = $(OS2_TEST_BIN_DIR)/c89-peer.exe
OS2_DOSERROR_TEST_SRCS = tests/doserror_test.c
OS2_DOSERROR_PROBE_SRCS = tests/doserror_probe.c
OS2_DOSERROR_TEST_OBJS = \
	$(patsubst %.c,$(OS2_TEST_OBJ_DIR)/%.o,$(OS2_DOSERROR_TEST_SRCS))
OS2_DOSERROR_PROBE_OBJS = \
	$(patsubst %.c,$(OS2_TEST_OBJ_DIR)/%.o,$(OS2_DOSERROR_PROBE_SRCS))
OS2_DOSERROR_TEST_BIN = $(OS2_TEST_BIN_DIR)/c89-test-doserror.exe
OS2_DOSERROR_PROBE_BIN = $(OS2_TEST_BIN_DIR)/c89-doserror-probe.exe
OS2_NET_TEST_OBJ_DIR = $(BUILD_DIR)/os2-net-test/obj
OS2_NET_TEST_CFLAGS = $(OS2_CFLAGS) -DREX_NET_TEST
OS2_NET_TEST_SRCS = tests/test_net.c src/core/error.c src/core/buf.c src/core/log.c src/net/net_os2.c
OS2_NET_TEST_OBJS = \
	$(patsubst %.c,$(OS2_NET_TEST_OBJ_DIR)/%.o,$(OS2_NET_TEST_SRCS))
OS2_NET_TEST_BIN = $(OS2_TEST_BIN_DIR)/c89-test-net.exe
OS2_RUNTIME_TEST_OBJ_DIR = $(BUILD_DIR)/os2-runtime-test/obj
OS2_RUNTIME_TEST_CFLAGS = $(OS2_TEST_CFLAGS)
OS2_RUNTIME_TEST_SRCS = tests/test_runtime.c $(CORE_SRCS) $(WIRE_SRCS) $(MUX_SRCS) \
	src/runtime/transfer.c src/port/fake/port_fake.c src/core/mutex_fake.c \
	src/port/os2/fs_os2.c src/port/os2/encoding_os2.c $(NET_OS2_SRCS)
OS2_RUNTIME_TEST_OBJS = \
	$(patsubst %.c,$(OS2_RUNTIME_TEST_OBJ_DIR)/%.o,$(OS2_RUNTIME_TEST_SRCS))
OS2_RUNTIME_TEST_BIN = $(OS2_TEST_BIN_DIR)/c89-test-runtime.exe
OS2_TEST_BINS = $(OS2_TEST_CORE_BIN) $(OS2_TEST_WIRE_BIN) $(OS2_TEST_YAMUX_BIN) $(OS2_PEER_BIN) $(OS2_RUNTIME_TEST_BIN) $(OS2_DOSERROR_TEST_BIN) $(OS2_DOSERROR_PROBE_BIN) $(OS2_NET_TEST_BIN)

RUNNER_SRCS = \
	src/core/source.c \
	src/core/time.c \
	tests/runner.c \
	src/core/error.c \
	src/core/buf.c \
	src/core/block.c \
	src/core/log.c \
	src/core/crash.c
POSIX_RUNNER_SRCS = $(RUNNER_SRCS) src/core/mutex_posix.c src/port/posix/port_posix.c $(NET_POSIX_SRCS)
POSIX_RUNNER_OBJS = $(patsubst %.c,$(BUILD_DIR)/runner/%.o,$(POSIX_RUNNER_SRCS))
POSIX_RUNNER_BIN = $(BUILD_DIR)/run-tests
OS2_RUNNER_SRCS = $(RUNNER_SRCS) src/core/mutex_os2.c src/port/os2/port_os2.c src/port/os2/encoding_os2.c $(NET_OS2_SRCS)
OS2_RUNNER_OBJS = $(patsubst %.c,$(OS2_TEST_OBJ_DIR)/%.o,$(OS2_RUNNER_SRCS))
OS2_RUNNER_BIN = $(OS2_TEST_BIN_DIR)/run-tests.exe
POSIX_TEST_MANIFEST = $(BUILD_DIR)/tests.txt

SUPERVISOR_HOST_CFLAGS = \
	-std=gnu89 $(WARN_FLAGS) -O2 -g -I$(SUPERVISOR_DIR)
SUPERVISOR_HOST_TEST_SRCS = tests/test_supervisor.c $(SUPERVISOR_DIR)/sup_core.c
SUPERVISOR_HOST_TEST_OBJS = \
	$(patsubst %.c,$(BUILD_DIR)/test/supervisor/%.o,$(SUPERVISOR_HOST_TEST_SRCS))
SUPERVISOR_HOST_TEST_BIN = $(BUILD_DIR)/test-supervisor

NET_TEST_CFLAGS = \
	-std=gnu89 $(WARN_FLAGS) -O2 -g -Iinclude $(POSIX_FEATURE_FLAGS) -pthread -DREX_NET_TEST
NET_TEST_SRCS = tests/test_net.c src/core/error.c src/core/buf.c src/core/log.c src/net/net_posix.c
NET_TEST_OBJS = $(patsubst %.c,$(BUILD_DIR)/net-test/%.o,$(NET_TEST_SRCS))
NET_TEST_BIN = $(BUILD_DIR)/test-net

.PHONY: all posix fake os2 os2-tests dist-os2-tests test test-core test-posix-port test-wire test-yamux test-yamux-peer test-peer test-fake clean supervisor supervisor-test dist-os2-supervisor test-supervisor test-net force-build-version format format-check

all: $(TARGET)

format:
	sh scripts/clang_format.sh format

format-check:
	sh scripts/clang_format.sh check

force-build-version:

$(REX_BUILD_METADATA_HEADER): $(REX_BUILD_METADATA_SCRIPT) force-build-version
	@mkdir -p $(dir $@)
	-@sh $(REX_BUILD_METADATA_SCRIPT) "$@"

posix: $(POSIX_BIN)
fake: $(FAKE_BIN)
os2: $(OS2_BIN)

os2-tests: $(OS2_TEST_BINS) $(OS2_RUNNER_BIN)

dist-os2-tests: os2 os2-tests
	@mkdir -p $(OS2_TEST_BIN_DIR)
	@rm -f $(OS2_TEST_BIN_DIR)/*.lnk $(OS2_TEST_BIN_DIR)/run-tests.cmd $(OS2_TEST_BIN_DIR)/README.txt
	@cp $(OS2_BIN) $(OS2_TEST_BIN_DIR)/remote-exec-daemon-c89.exe
	@cp tests/os2/tests.txt $(OS2_TEST_BIN_DIR)/tests.txt
	@printf 'bundle=c89-os2-tests\ndaemon=remote-exec-daemon-c89.exe\npeer=c89-peer.exe\nrunner=run-tests.exe\ndoserror_test=c89-test-doserror.exe\ndoserror_probe=c89-doserror-probe.exe\nnet_test=c89-test-net.exe\ntests=tests.txt\n' > $(OS2_TEST_BIN_DIR)/manifest.txt

# Supervisor is a separate debug tool: its own build, bundle and tests.
supervisor: $(SUPERVISOR_BIN)

supervisor-test: $(SUPERVISOR_PROBE_BIN) $(SUPERVISOR_OS2_TEST_BIN)

dist-os2-supervisor: supervisor supervisor-test
	@mkdir -p $(SUPERVISOR_BIN_DIR)
	@rm -f $(SUPERVISOR_BIN_DIR)/*.lnk
	@cp $(SUPERVISOR_DIR)/README.md $(SUPERVISOR_BIN_DIR)/README.md
	@printf 'bundle=c89-os2-supervisor\nsupervisor=supervisor.exe\nprobe=supervisor-probe.exe\ntest=supervisor-test.exe\n' > $(SUPERVISOR_BIN_DIR)/manifest.txt


$(POSIX_BIN): $(POSIX_OBJS)
	$(CC) $(POSIX_CFLAGS) -o $@ $(POSIX_OBJS)

$(BUILD_DIR)/posix/%.o: %.c $(REX_BUILD_METADATA_HEADER)
	@mkdir -p $(dir $@)
	$(CC) $(POSIX_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

$(FAKE_BIN): $(FAKE_OBJS)
	$(CC) $(FAKE_CFLAGS) -o $@ $(FAKE_OBJS)

$(BUILD_DIR)/fake/%.o: %.c $(REX_BUILD_METADATA_HEADER)
	@mkdir -p $(dir $@)
	$(CC) $(FAKE_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

$(OS2TK_INCLUDE)/.stamp:
	@rm -rf $(OS2TK_INCLUDE)
	@mkdir -p $(OS2TK_INCLUDE)
	@cp -R $(OS2TK)/h/. $(OS2TK_INCLUDE)/
	@find $(OS2TK_INCLUDE) -type f -name '*.h' -exec sed -i -e '/^[[:space:]]*#[[:space:]]*include/s@\\@/@g' {} +
	@touch $@

$(OS2_BIN): $(OS2_OBJS) $(OS2_NET_LIBS)
	@mkdir -p $(BUILD_DIR)/os2
	@printf 'system os2v2\nname %s\n' '$@' > $(BUILD_DIR)/os2/link.lnk
	@for f in $(OS2_OBJS); do printf 'file %s\n' "$$f" >> $(BUILD_DIR)/os2/link.lnk; done
	@for f in $(OS2_NET_LIBS); do printf 'lib %s\n' "$$f" >> $(BUILD_DIR)/os2/link.lnk; done
	@printf 'lib os2386\n' >> $(BUILD_DIR)/os2/link.lnk
	$(WLINK) @$(BUILD_DIR)/os2/link.lnk

$(BUILD_DIR)/os2/%.o: %.c $(OS2TK_INCLUDE)/.stamp $(REX_BUILD_METADATA_HEADER)
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@ $<

$(OS2_TEST_OBJ_DIR)/%.o: %.c $(OS2TK_INCLUDE)/.stamp $(REX_BUILD_METADATA_HEADER)
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_TEST_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@ $<

$(SUPERVISOR_OBJ_DIR)/%.o: %.c $(OS2TK_INCLUDE)/.stamp
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@ $<

$(SUPERVISOR_BIN): $(SUPERVISOR_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(SUPERVISOR_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(SUPERVISOR_PROBE_BIN): $(SUPERVISOR_PROBE_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(SUPERVISOR_PROBE_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(SUPERVISOR_OS2_TEST_BIN): $(SUPERVISOR_OS2_TEST_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(SUPERVISOR_OS2_TEST_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(BUILD_DIR)/test/supervisor/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(SUPERVISOR_HOST_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

$(SUPERVISOR_HOST_TEST_BIN): $(SUPERVISOR_HOST_TEST_OBJS)
	$(CC) $(SUPERVISOR_HOST_CFLAGS) -o $@ $(SUPERVISOR_HOST_TEST_OBJS)

$(BUILD_DIR)/net-test/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(NET_TEST_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

$(NET_TEST_BIN): $(NET_TEST_OBJS)
	$(CC) $(NET_TEST_CFLAGS) -o $@ $(NET_TEST_OBJS)

test-supervisor: $(SUPERVISOR_HOST_TEST_BIN)
	./$(SUPERVISOR_HOST_TEST_BIN)

test-net: $(NET_TEST_BIN)
	./$(NET_TEST_BIN)

$(OS2_TEST_CORE_BIN): $(OS2_TEST_CORE_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_TEST_CORE_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(OS2_TEST_WIRE_BIN): $(OS2_TEST_WIRE_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_TEST_WIRE_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(OS2_RUNTIME_TEST_OBJ_DIR)/%.o: %.c $(OS2TK_INCLUDE)/.stamp $(REX_BUILD_METADATA_HEADER)
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_RUNTIME_TEST_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@ $<

$(OS2_RUNTIME_TEST_BIN): $(OS2_RUNTIME_TEST_OBJS) $(OS2_NET_LIBS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_RUNTIME_TEST_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@for f in $(OS2_NET_LIBS); do printf 'lib %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(OS2_YAMUX_TEST_OBJ_DIR)/%.o: %.c $(OS2TK_INCLUDE)/.stamp
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_YAMUX_TEST_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@ $<

$(OS2_TEST_YAMUX_BIN): $(OS2_TEST_YAMUX_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_TEST_YAMUX_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(OS2_PEER_OBJ_DIR)/%.o: %.c $(OS2TK_INCLUDE)/.stamp
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_PEER_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@ $<

$(OS2_PEER_BIN): $(OS2_PEER_OBJS) $(OS2_NET_LIBS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_PEER_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@for f in $(OS2_NET_LIBS); do printf 'lib %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(OS2_DOSERROR_TEST_BIN): $(OS2_DOSERROR_TEST_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_DOSERROR_TEST_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(OS2_DOSERROR_PROBE_BIN): $(OS2_DOSERROR_PROBE_OBJS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_DOSERROR_PROBE_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(OS2_NET_TEST_OBJ_DIR)/%.o: %.c $(OS2TK_INCLUDE)/.stamp
	@mkdir -p $(dir $@)
	$(WCC) $(OS2_NET_TEST_CFLAGS) $(OS2_DEP_FLAGS) -fo=$@ $<

$(OS2_NET_TEST_BIN): $(OS2_NET_TEST_OBJS) $(OS2_NET_LIBS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_NET_TEST_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@for f in $(OS2_NET_LIBS); do printf 'lib %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(POSIX_PEER_BIN): $(POSIX_PEER_OBJS)
	$(CC) $(POSIX_CFLAGS) -o $@ $(POSIX_PEER_OBJS)

$(OS2_RUNNER_BIN): $(OS2_RUNNER_OBJS) $(OS2_NET_LIBS)
	@mkdir -p $(dir $@)
	@printf 'system os2v2\nname %s\n' '$@' > $@.lnk
	@for f in $(OS2_RUNNER_OBJS); do printf 'file %s\n' "$$f" >> $@.lnk; done
	@for f in $(OS2_NET_LIBS); do printf 'lib %s\n' "$$f" >> $@.lnk; done
	@printf 'lib os2386\n' >> $@.lnk
	$(WLINK) @$@.lnk

$(POSIX_RUNNER_BIN): $(POSIX_RUNNER_OBJS)
	$(CC) $(POSIX_CFLAGS) -o $@ $(POSIX_RUNNER_OBJS)

$(BUILD_DIR)/runner/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(POSIX_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

$(POSIX_TEST_MANIFEST): tests/posix-tests.txt
	@mkdir -p $(dir $@)
	@cp $< $@

$(BUILD_DIR)/peer/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(POSIX_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

test: $(POSIX_BIN) $(CORE_TEST_BIN) $(RUNTIME_TEST_BIN) $(TRANSFER_TEST_BIN) $(POSIX_PORT_TEST_BIN) $(WIRE_TEST_BIN) $(YAMUX_TEST_BIN) $(POSIX_PEER_BIN) $(POSIX_RUNNER_BIN) $(NET_TEST_BIN) $(POSIX_TEST_MANIFEST)
	./$(POSIX_RUNNER_BIN)

test-core: $(CORE_TEST_BIN) $(POSIX_RUNNER_BIN) $(POSIX_TEST_MANIFEST)
	./$(POSIX_RUNNER_BIN) core

test-posix-port: $(POSIX_PORT_TEST_BIN) $(POSIX_RUNNER_BIN) $(POSIX_TEST_MANIFEST)
	./$(POSIX_RUNNER_BIN) posix-port

$(CORE_TEST_BIN): $(CORE_TEST_OBJS)
	$(CC) $(WIRE_TEST_CFLAGS) -o $@ $(CORE_TEST_OBJS)

$(RUNTIME_TEST_BIN): $(RUNTIME_TEST_OBJS)
	$(CC) $(WIRE_TEST_CFLAGS) -o $@ $(RUNTIME_TEST_OBJS)

.PHONY: test-runtime
test-runtime: $(RUNTIME_TEST_BIN)
	./$(RUNTIME_TEST_BIN)

$(TRANSFER_TEST_BIN): $(TRANSFER_TEST_OBJS)
	$(CC) $(WIRE_TEST_CFLAGS) -o $@ $(TRANSFER_TEST_OBJS)

.PHONY: test-transfer
test-transfer: $(TRANSFER_TEST_BIN)
	./$(TRANSFER_TEST_BIN)

$(POSIX_PORT_TEST_BIN): $(POSIX_PORT_TEST_OBJS)
	$(CC) $(WIRE_TEST_CFLAGS) -o $@ $(POSIX_PORT_TEST_OBJS)

test-wire: $(WIRE_TEST_BIN) $(POSIX_RUNNER_BIN) $(POSIX_TEST_MANIFEST)
	./$(POSIX_RUNNER_BIN) wire

test-yamux: $(YAMUX_TEST_BIN) $(POSIX_RUNNER_BIN) $(POSIX_TEST_MANIFEST)
	./$(POSIX_RUNNER_BIN) yamux

test-peer: posix $(POSIX_PEER_BIN) $(POSIX_RUNNER_BIN) $(POSIX_TEST_MANIFEST)
	./$(POSIX_RUNNER_BIN) peer

test-yamux-peer: $(YAMUX_PEER_BIN)

$(YAMUX_PEER_BIN): $(YAMUX_PEER_OBJS)
	$(CC) $(WIRE_TEST_CFLAGS) -o $@ $(YAMUX_PEER_OBJS)

$(WIRE_TEST_BIN): $(WIRE_TEST_OBJS)
	$(CC) $(WIRE_TEST_CFLAGS) -o $@ $(WIRE_TEST_OBJS)

$(YAMUX_TEST_BIN): $(YAMUX_TEST_OBJS)
	$(CC) $(YAMUX_TEST_CFLAGS) -o $@ $(YAMUX_TEST_OBJS)

$(BUILD_DIR)/yamux-test/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(YAMUX_TEST_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

$(BUILD_DIR)/test/%.o: %.c $(REX_BUILD_METADATA_HEADER)
	@mkdir -p $(dir $@)
	$(CC) $(WIRE_TEST_CFLAGS) $(DEP_FLAGS) -c -o $@ $<

test-fake: fake
	./$(FAKE_BIN) --self-test config/daemon-c89.example.ini

# Generated by POSIX dependency flags and Watcom -ad.  Reading them here makes header
# edits rebuild every object that includes the header, so struct layout changes
# cannot leave stale objects behind.
REX_DEPS := $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)
ifneq ($(strip $(REX_DEPS)),)
include $(REX_DEPS)
endif

clean:
	rm -rf $(BUILD_DIR)
