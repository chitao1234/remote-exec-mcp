# Shared native test inventory.
#
# Keep this file to plain variable assignments so GNU make, BSD make and
# NMAKE consume the same test names while generating rules in their dialects.

HOST_COMMON_TESTS = \
	PLATFORM_CLOCK \
	PATCH \
	CONFIG \
	SANDBOX \
	MUX \
	CANONICAL_TEXT \
	CONTROL_SEQUENCE_FILTER \
	EXEC_REPLAY \
	REACTOR_CORE \
	WIRE_CODECS \
	ID_TLV_EXTENSIONS

HOST_POSIX_TESTS = $(HOST_COMMON_TESTS) PATH_AUTHORITY MUX_CONNECTION
HOST_WINDOWS_TESTS = $(HOST_COMMON_TESTS) CONSOLE_OUTPUT PATH_AUTHORITY MUX_CONNECTION

HOST_PLATFORM_CLOCK_BIN = test_platform_clock
HOST_PATCH_BIN = test_patch
HOST_CONFIG_BIN = test_config
HOST_SANDBOX_BIN = test_sandbox
HOST_PATH_AUTHORITY_BIN = test_path_authority
HOST_MUX_BIN = test_yamux
HOST_MUX_CONNECTION_BIN = test_mux_connection
HOST_CANONICAL_TEXT_BIN = test_canonical_text
HOST_CONTROL_SEQUENCE_FILTER_BIN = test_control_sequence_filter
HOST_EXEC_REPLAY_BIN = test_exec_replay_log
HOST_REACTOR_CORE_BIN = test_reactor_core
HOST_WIRE_CODECS_BIN = test_wire_codecs
HOST_ID_TLV_EXTENSIONS_BIN = test_id_tlv_extensions
HOST_CONSOLE_OUTPUT_BIN = test_console_output
HOST_WINSOCK1_SOCKET_BACKEND_BIN = test_winsock1_socket_backend
HOST_EXEC_HOLD_BIN = test_exec_hold

HOST_PLATFORM_CLOCK_NAME = platform-clock
HOST_PATCH_NAME = patch
HOST_CONFIG_NAME = config
HOST_SANDBOX_NAME = sandbox
HOST_PATH_AUTHORITY_NAME = path-authority
HOST_MUX_NAME = mux
HOST_MUX_CONNECTION_NAME = mux-connection
HOST_CANONICAL_TEXT_NAME = canonical-text
HOST_CONTROL_SEQUENCE_FILTER_NAME = control-sequence-filter
HOST_EXEC_REPLAY_NAME = exec-replay
HOST_REACTOR_CORE_NAME = reactor-core
HOST_WIRE_CODECS_NAME = wire-codecs
HOST_ID_TLV_EXTENSIONS_NAME = id-tlv-extensions

HOST_WIRE_CODECS_ARGS = $(SOURCE_PREFIX)../remote-exec-proto/tests/fixtures
HOST_ID_TLV_EXTENSIONS_ARGS = $(SOURCE_PREFIX)../remote-exec-proto/tests/fixtures/extension_vectors.txt
HOST_WIRE_CODECS_BUNDLE_ARGS = tests/wire-fixtures
HOST_ID_TLV_EXTENSIONS_BUNDLE_ARGS = tests/wire-fixtures/extension_vectors.txt
HOST_CONSOLE_OUTPUT_NAME = console-output
HOST_WINSOCK1_SOCKET_BACKEND_NAME = winsock1-socket-backend

HOST_PLATFORM_CLOCK_TEST_TARGET = test-host-platform-clock
HOST_PATCH_TEST_TARGET = test-host-patch
HOST_CONFIG_TEST_TARGET = test-host-config
HOST_SANDBOX_TEST_TARGET = test-host-sandbox
HOST_PATH_AUTHORITY_TEST_TARGET = test-host-path-authority
HOST_MUX_TEST_TARGET = test-host-mux
HOST_MUX_CONNECTION_TEST_TARGET = test-host-mux-connection
HOST_CANONICAL_TEXT_TEST_TARGET = test-host-canonical-text
HOST_CONTROL_SEQUENCE_FILTER_TEST_TARGET = test-host-control-sequence-filter
HOST_EXEC_REPLAY_TEST_TARGET = test-host-exec-replay
HOST_REACTOR_CORE_TEST_TARGET = test-host-reactor-core
HOST_WIRE_CODECS_TEST_TARGET = test-host-wire-codecs
HOST_ID_TLV_EXTENSIONS_TEST_TARGET = test-host-id-tlv-extensions
