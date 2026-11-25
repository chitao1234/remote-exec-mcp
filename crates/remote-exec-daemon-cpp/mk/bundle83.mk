# GNU make-only 8.3 test bundle profile.

BUNDLE_NAME_PROFILE := $(strip $(BUNDLE_NAME_PROFILE))
ifeq ($(filter $(BUNDLE_NAME_PROFILE),native 83),)
$(error unsupported BUNDLE_NAME_PROFILE '$(BUNDLE_NAME_PROFILE)'; use native or 83)
endif

BUNDLE83 := $(if $(filter 83,$(BUNDLE_NAME_PROFILE)),1,)

BUNDLE83_FIXTURE_DIR := FX
BUNDLE83_NAMES_FILE := NAMES.TXT
BUNDLE83_RUNNER := RT
BUNDLE83_DAEMON := DAEMON
BUNDLE83_APPLY_PATCH := PATCH
BUNDLE83_EXEC_HOLD := THOLD

# Program names are explicit: the set is finite and stable.
BUNDLE83_PROGRAM_test_basic_mutex := TBMUTEX
BUNDLE83_PROGRAM_test_patch := TPATCH
BUNDLE83_PROGRAM_test_config := TCONFIG
BUNDLE83_PROGRAM_test_sandbox := TSANDBOX
BUNDLE83_PROGRAM_test_path_authority := TPATH
BUNDLE83_PROGRAM_test_yamux := TMUX
BUNDLE83_PROGRAM_test_mux_connection := TMUXCONN
BUNDLE83_PROGRAM_test_canonical_text := TCANON
BUNDLE83_PROGRAM_test_control_sequence_filter := TCSF
BUNDLE83_PROGRAM_test_exec_replay_log := TEXECRP
BUNDLE83_PROGRAM_test_reactor_core := TREACTOR
BUNDLE83_PROGRAM_test_wire_codecs := TWIRE
BUNDLE83_PROGRAM_test_id_tlv_extensions := TIDTLV
BUNDLE83_PROGRAM_test_console_output := TCONSOLE
BUNDLE83_PROGRAM_test_winsock1_socket_backend := TWINSOCK

bundle83_program = $(if $(BUNDLE83),$(BUNDLE83_PROGRAM_$(1)),$(1))

BUNDLE83_MAP := $(BUILD_DIR)/bundle83.map
BUNDLE83_MAP_SCRIPT := $(MAKEFILE_DIR)scripts/gen_bundle83_map.sh
BUNDLE83_STAGE_SCRIPT := $(MAKEFILE_DIR)scripts/stage_bundle83_fixtures.sh
BUNDLE83_CHECK_SCRIPT := $(MAKEFILE_DIR)scripts/check_bundle83.sh

define bundle83_fixture_sources
	--source "config=$(MAKEFILE_DIR)config" \
	--source "tests/fixtures=$(MAKEFILE_DIR)tests/fixtures" \
	--source "tests/contracts=$(MAKEFILE_DIR)../../tests/contracts" \
	--source "tests/wire-fixtures=$(MAKEFILE_DIR)../remote-exec-proto/tests/fixtures"
endef

$(BUNDLE83_MAP): $(BUNDLE83_MAP_SCRIPT) force-bundle83-map
	@mkdir -p $(dir $@)
	sh $(BUNDLE83_MAP_SCRIPT) --output $@ $(call bundle83_fixture_sources)

.PHONY: force-bundle83-map

force-bundle83-map:

check-bundle83-posix: test-bundle-posix
	sh $(BUNDLE83_CHECK_SCRIPT) $(POSIX_TEST_BUNDLE_DIR)

check-bundle83-windows: test-bundle-windows
	sh $(BUNDLE83_CHECK_SCRIPT) $(WINDOWS_TEST_BUNDLE_DIR)

.PHONY: check-bundle83-posix check-bundle83-windows
