HOST_CXX ?= c++
POSIX_FILE_LOCKS ?= auto
STRESS_RUNS ?= 10
STRESS_JOBS ?= 8

POSIX_TARGET := $(BUILD_DIR)/remote-exec-daemon-cpp
POSIX_APPLY_PATCH_TARGET := $(BUILD_DIR)/apply_patch
POSIX_APPLY_PATCH_TEST_SCRIPT := $(MAKEFILE_DIR)tests/test_apply_patch_cli.sh
POSIX_TEST_BUNDLE_RUNNER_SRC := $(MAKEFILE_DIR)tests/test_bundle_runner.cpp
POSIX_CONFIG_HEADER := $(BUILD_DIR)/generated/remote_exec_cpp_config.h
POSIX_CONFIG_SCRIPT := $(MAKEFILE_DIR)scripts/write_posix_config_header.sh
POSIX_FEATURE_CPPFLAGS_SCRIPT := $(MAKEFILE_DIR)scripts/print_posix_feature_cppflags.sh
POSIX_SOCKET_LDLIBS_SCRIPT := $(MAKEFILE_DIR)scripts/print_posix_socket_ldlibs.sh
POSIX_ATOMIC_LDLIBS_SCRIPT := $(MAKEFILE_DIR)scripts/print_atomic_ldlibs.sh
POSIX_OPENSSL_PROBE_SCRIPT := $(MAKEFILE_DIR)scripts/probe_openssl.sh
POSIX_LINK_CONFIG_SCRIPT := $(LINK_CONFIG_SCRIPT)

# POSIX builds use pthread APIs. Use the compiler-driver flag, not -lpthread, so
# both compilation and linking get the platform's thread-aware settings.
POSIX_PTHREAD_FLAGS := -pthread
POSIX_BASE_LDLIBS := $(POSIX_PTHREAD_FLAGS)
HOST_PROD_LDFLAGS ?=
HOST_TEST_LDFLAGS ?=

POSIX_TLS := $(TLS)
ifeq ($(TLS),auto)
POSIX_TLS := $(shell HOST_CXX="$(HOST_CXX)" PROBE_CPPFLAGS="$(COMMON_CPPFLAGS) $(OPENSSL_CANDIDATE_CPPFLAGS)" PROBE_CXXFLAGS="$(PROD_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)" PROBE_LDFLAGS="$(HOST_PROD_LDFLAGS)" PROBE_LDLIBS="$(POSIX_BASE_LDLIBS) $(OPENSSL_CANDIDATE_LDLIBS)" sh "$(POSIX_OPENSSL_PROBE_SCRIPT)" && printf openssl || printf off)
endif
ifeq ($(POSIX_TLS),openssl)
POSIX_TLS_CPPFLAGS := -DREMOTE_EXEC_CPP_HAS_OPENSSL $(OPENSSL_CANDIDATE_CPPFLAGS)
POSIX_TLS_LDLIBS := $(OPENSSL_CANDIDATE_LDLIBS)
POSIX_TLS_BUILD_TAG := -$(OPENSSL_BUILD_TAG)
else ifeq ($(POSIX_TLS),mbedtls)
POSIX_TLS_CPPFLAGS := -DREMOTE_EXEC_CPP_HAS_MBEDTLS $(MBEDTLS_CANDIDATE_CPPFLAGS)
POSIX_TLS_LDLIBS := $(MBEDTLS_CANDIDATE_LDLIBS)
POSIX_TLS_BUILD_TAG := -$(MBEDTLS_BUILD_TAG)
else ifeq ($(POSIX_TLS),polarssl)
POSIX_TLS_CPPFLAGS := -DREMOTE_EXEC_CPP_HAS_POLARSSL $(POLARSSL_CANDIDATE_CPPFLAGS)
POSIX_TLS_LDLIBS := $(POLARSSL_CANDIDATE_LDLIBS)
POSIX_TLS_BUILD_TAG := -$(POLARSSL_BUILD_TAG)
else ifeq ($(POSIX_TLS),wolfssl)
POSIX_TLS_CPPFLAGS := -DREMOTE_EXEC_CPP_HAS_WOLFSSL $(WOLFSSL_CANDIDATE_CPPFLAGS)
POSIX_TLS_LDLIBS := $(WOLFSSL_CANDIDATE_LDLIBS)
POSIX_TLS_BUILD_TAG := -wolfssl-$(WOLFSSL_BUILD_TAG)
else
POSIX_TLS_CPPFLAGS :=
POSIX_TLS_LDLIBS :=
endif

# The detector and conversion tables are linked only when the feature is on.
ifeq ($(TEXT_ENCODING_RESOLVED),on)
POSIX_TEXT_ENCODING_CPPFLAGS := -DREMOTE_EXEC_CPP_HAS_TEXT_ENCODING
TEXT_ENCODING_ACTIVE_SRCS := $(TEXT_ENCODING_SRCS)
else
POSIX_TEXT_ENCODING_CPPFLAGS :=
TEXT_ENCODING_ACTIVE_SRCS :=
endif

HOST_PROD_OBJ_DIR := $(OBJ_DIR)/host-prod-$(POSIX_TLS)$(POSIX_TLS_BUILD_TAG)$(TEXT_ENCODING_BUILD_TAG)
HOST_TEST_OBJ_DIR := $(OBJ_DIR)/host-test-$(POSIX_TLS)$(POSIX_TLS_BUILD_TAG)$(TEXT_ENCODING_BUILD_TAG)
POSIX_FEATURE_CPPFLAGS ?= $(shell HOST_CXX="$(HOST_CXX)" PROBE_CPPFLAGS="$(COMMON_CPPFLAGS) $(POSIX_TLS_CPPFLAGS)" PROBE_CXXFLAGS="$(PROD_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)" PROBE_LDFLAGS="$(HOST_PROD_LDFLAGS)" PROBE_LDLIBS="$(POSIX_BASE_LDLIBS)" sh "$(POSIX_FEATURE_CPPFLAGS_SCRIPT)")
HOST_PROD_CPPFLAGS := $(COMMON_CPPFLAGS) $(POSIX_TLS_CPPFLAGS) $(POSIX_TEXT_ENCODING_CPPFLAGS) $(POSIX_FEATURE_CPPFLAGS)
HOST_PROD_CXXFLAGS := $(PROD_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)
HOST_TEST_CPPFLAGS := $(COMMON_CPPFLAGS) $(POSIX_TLS_CPPFLAGS) $(POSIX_TEXT_ENCODING_CPPFLAGS) $(POSIX_FEATURE_CPPFLAGS) -DREMOTE_EXEC_CPP_TESTING
HOST_TEST_CXXFLAGS := $(TEST_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)

POSIX_SOCKET_LDLIBS ?= $(shell HOST_CXX="$(HOST_CXX)" PROBE_CPPFLAGS="$(COMMON_CPPFLAGS) $(POSIX_TLS_CPPFLAGS) $(POSIX_FEATURE_CPPFLAGS)" PROBE_CXXFLAGS="$(PROD_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)" PROBE_LDFLAGS="$(HOST_PROD_LDFLAGS)" PROBE_LDLIBS="$(POSIX_BASE_LDLIBS) $(POSIX_TLS_LDLIBS)" sh "$(POSIX_SOCKET_LDLIBS_SCRIPT)")
POSIX_ATOMIC_PROD_LDLIBS ?= $(shell HOST_CXX="$(HOST_CXX)" PROBE_CPPFLAGS="$(COMMON_CPPFLAGS) $(POSIX_TLS_CPPFLAGS) $(POSIX_FEATURE_CPPFLAGS)" PROBE_CXXFLAGS="$(PROD_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)" PROBE_LDFLAGS="$(HOST_PROD_LDFLAGS)" PROBE_LDLIBS="$(POSIX_BASE_LDLIBS) $(POSIX_SOCKET_LDLIBS) $(POSIX_TLS_LDLIBS)" sh "$(POSIX_ATOMIC_LDLIBS_SCRIPT)")
POSIX_ATOMIC_TEST_LDLIBS ?= $(shell HOST_CXX="$(HOST_CXX)" PROBE_CPPFLAGS="$(COMMON_CPPFLAGS) $(POSIX_TLS_CPPFLAGS) $(POSIX_FEATURE_CPPFLAGS)" PROBE_CXXFLAGS="$(TEST_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)" PROBE_LDFLAGS="$(HOST_TEST_LDFLAGS)" PROBE_LDLIBS="$(POSIX_BASE_LDLIBS) $(POSIX_SOCKET_LDLIBS) $(POSIX_TLS_LDLIBS)" sh "$(POSIX_ATOMIC_LDLIBS_SCRIPT)")
HOST_PROD_LDLIBS := $(POSIX_BASE_LDLIBS) $(POSIX_SOCKET_LDLIBS) $(POSIX_TLS_LDLIBS) $(POSIX_ATOMIC_PROD_LDLIBS)
HOST_TEST_LDLIBS := $(POSIX_BASE_LDLIBS) $(POSIX_SOCKET_LDLIBS) $(POSIX_TLS_LDLIBS) $(POSIX_ATOMIC_TEST_LDLIBS)

ifneq ($(filter $(POSIX_TLS),mbedtls polarssl),)
POSIX_TLS_PROBE_TARGET := check-posix-tls-provider
check-posix-tls-provider:
	HOST_CXX="$(HOST_CXX)" PROBE_ROOT="$(if $(filter mbedtls,$(POSIX_TLS)),$(MBEDTLS_ROOT),$(POLARSSL_ROOT))" \
	    PROBE_CPPFLAGS="$(COMMON_CPPFLAGS) $(POSIX_TLS_CPPFLAGS)" \
	    PROBE_CXXFLAGS="$(PROD_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)" \
	    PROBE_LDFLAGS="$(HOST_PROD_LDFLAGS)" \
	    PROBE_LDLIBS="$(POSIX_BASE_LDLIBS) $(POSIX_TLS_LDLIBS)" \
	    sh "$(MAKEFILE_DIR)scripts/probe_mbedtls.sh" "$(POSIX_TLS)"
.PHONY: check-posix-tls-provider
endif

include $(MAKEFILE_DIR)mk/host-tests.mk

$(foreach test,$(HOST_POSIX_TESTS),$(eval HOST_$(test) := $(BUILD_DIR)/$(HOST_$(test)_BIN)))

HOST_TEST_BINS := $(foreach test,$(HOST_POSIX_TESTS),$(HOST_$(test)))
HOST_TEST_PHONY_TARGETS := $(foreach test,$(HOST_POSIX_TESTS),$(HOST_$(test)_TEST_TARGET))
POSIX_TEST_BUNDLE_DIR ?= $(if $(TEST_BUNDLE_DIR),$(TEST_BUNDLE_DIR),$(if $(BUNDLE83),$(BUILD_DIR)/test-bundles/83p,$(BUILD_DIR)/test-bundles/posix-$(POSIX_TLS)$(POSIX_TLS_BUILD_TAG)$(TEXT_ENCODING_BUILD_TAG)))
POSIX_TEST_BUNDLE_RUNNER := $(POSIX_TEST_BUNDLE_DIR)/$(if $(BUNDLE83),$(BUNDLE83_RUNNER),run-tests)
POSIX_TEST_BUNDLE_MANIFEST := $(POSIX_TEST_BUNDLE_DIR)/tests.txt
POSIX_EXEC_HOLD_SRC := $(SOURCE_PREFIX)tests/test_exec_hold.cpp
POSIX_EXEC_HOLD := $(BUILD_DIR)/$(HOST_EXEC_HOLD_BIN)

POSIX_OBJS := $(sort $(call cpp_objs,$(HOST_PROD_OBJ_DIR),$(POSIX_SRCS)))
POSIX_APPLY_PATCH_OBJS := $(sort $(call cpp_objs,$(HOST_PROD_OBJ_DIR),$(APPLY_PATCH_CLI_SRCS)))
$(foreach test,$(HOST_POSIX_TESTS),$(eval HOST_$(test)_OBJS := $(sort $(call cpp_objs,$(HOST_TEST_OBJ_DIR),$(HOST_$(test)_SRCS)))))

DEP_FILES += $(POSIX_OBJS:.o=.d)
DEP_FILES += $(POSIX_APPLY_PATCH_OBJS:.o=.d)
$(foreach test,$(HOST_POSIX_TESTS),$(eval DEP_FILES += $(patsubst %.o,%.d,$(HOST_$(test)_OBJS))))

# Objects are cached per provider, while the public binaries keep stable paths.
# A content-checked stamp makes A -> B -> cached A relink the public output.
# Rechecking the same inputs preserves its timestamp and avoids another link.
define link_host_test
$1.link-config: $(POSIX_LINK_CONFIG_SCRIPT) force-posix-link-config
	sh $$< $$@ $$(call link_config_quote,$1) $$(call link_config_quote,$$(HOST_CXX)) $$(call link_config_quote,$$(HOST_TEST_CXXFLAGS)) $$(call link_config_quote,$$(HOST_TEST_LDFLAGS)) $$(call link_config_quote,$$(HOST_TEST_LDLIBS)) $$(call link_config_quote,$2)
$1: $2 $1.link-config
	mkdir -p $$(dir $$@)
	$$(HOST_CXX) $$(HOST_TEST_CXXFLAGS) $$(HOST_TEST_LDFLAGS) -o $$@ $2 $$(HOST_TEST_LDLIBS)
endef

define register_host_test
$(call run_test,$(HOST_$(1)_TEST_TARGET),$(HOST_$(1)),$(HOST_$(1)_ARGS))
$(call link_host_test,$(HOST_$(1)),$(HOST_$(1)_OBJS))
endef

all-posix: $(POSIX_TARGET) $(POSIX_APPLY_PATCH_TARGET)

apply-patch-posix: $(POSIX_APPLY_PATCH_TARGET)

$(POSIX_TARGET).link-config: $(POSIX_LINK_CONFIG_SCRIPT) force-posix-link-config
	sh $< $@ $(call link_config_quote,$(POSIX_TARGET)) $(call link_config_quote,$(HOST_CXX)) $(call link_config_quote,$(HOST_PROD_CXXFLAGS)) $(call link_config_quote,$(HOST_PROD_LDFLAGS)) $(call link_config_quote,$(HOST_PROD_LDLIBS)) $(call link_config_quote,$(POSIX_OBJS))

$(POSIX_APPLY_PATCH_TARGET).link-config: $(POSIX_LINK_CONFIG_SCRIPT) force-posix-link-config
	sh $< $@ $(call link_config_quote,$(POSIX_APPLY_PATCH_TARGET)) $(call link_config_quote,$(HOST_CXX)) $(call link_config_quote,$(HOST_PROD_CXXFLAGS)) $(call link_config_quote,$(HOST_PROD_LDFLAGS)) $(call link_config_quote,$(HOST_PROD_LDLIBS)) $(call link_config_quote,$(POSIX_APPLY_PATCH_OBJS))

$(POSIX_TARGET): $(POSIX_OBJS) $(POSIX_TARGET).link-config
	mkdir -p $(dir $@)
	$(HOST_CXX) $(HOST_PROD_CXXFLAGS) $(HOST_PROD_LDFLAGS) -o $@ $(POSIX_OBJS) $(HOST_PROD_LDLIBS)

$(POSIX_APPLY_PATCH_TARGET): $(POSIX_APPLY_PATCH_OBJS) $(POSIX_APPLY_PATCH_TARGET).link-config
	mkdir -p $(dir $@)
	$(HOST_CXX) $(HOST_PROD_CXXFLAGS) $(HOST_PROD_LDFLAGS) -o $@ $(POSIX_APPLY_PATCH_OBJS) $(HOST_PROD_LDLIBS)

$(POSIX_TEST_BUNDLE_RUNNER): $(POSIX_TEST_BUNDLE_RUNNER_SRC)
	mkdir -p $(dir $@)
	$(HOST_CXX) $(HOST_TEST_CXXFLAGS) $(HOST_TEST_LDFLAGS) -o $@ $<

$(POSIX_EXEC_HOLD): $(POSIX_EXEC_HOLD_SRC)
	mkdir -p $(dir $@)
	$(HOST_CXX) $(HOST_TEST_CXXFLAGS) $(HOST_TEST_LDFLAGS) -o $@ $<

$(POSIX_CONFIG_HEADER): $(POSIX_CONFIG_SCRIPT) force-posix-config
	mkdir -p $(dir $@)
	HOST_CXX="$(HOST_CXX)" \
	    POSIX_FILE_LOCKS="$(POSIX_FILE_LOCKS)" \
	    PROBE_CPPFLAGS="$(COMMON_CPPFLAGS) $(POSIX_FEATURE_CPPFLAGS)" \
	    PROBE_CXXFLAGS="$(PROD_CXXFLAGS) $(POSIX_PTHREAD_FLAGS)" \
	    PROBE_LDFLAGS="$(HOST_PROD_LDFLAGS)" \
	    PROBE_LDLIBS="$(HOST_PROD_LDLIBS)" \
	    sh $< $@

$(HOST_PROD_OBJ_DIR)/%.o: $(MAKEFILE_DIR)%.cpp $(POSIX_CONFIG_HEADER) | $(BUILD_VERSION_HEADER) $(POSIX_TLS_PROBE_TARGET)
	mkdir -p $(dir $@)
	$(HOST_CXX) $(HOST_PROD_CPPFLAGS) $(HOST_PROD_CXXFLAGS) $(DEPFLAGS) -c -o $@ $<

$(HOST_TEST_OBJ_DIR)/%.o: $(MAKEFILE_DIR)%.cpp $(POSIX_CONFIG_HEADER) | $(BUILD_VERSION_HEADER) $(POSIX_TLS_PROBE_TARGET)
	mkdir -p $(dir $@)
	$(HOST_CXX) $(HOST_TEST_CPPFLAGS) $(HOST_TEST_CXXFLAGS) $(DEPFLAGS) -c -o $@ $<

# Expand complete rule blocks inside eval; GNU make 3.81 rejects the leftover
# newlines from a foreach whose body contains multiple separate eval calls.
$(foreach test,$(HOST_POSIX_TESTS),$(eval $(call register_host_test,$(test))))

$(HOST_MUX_CONNECTION_TEST_TARGET): $(POSIX_TARGET) $(POSIX_EXEC_HOLD)

ifeq ($(BUNDLE83),1)
test-bundle-posix: all-posix $(HOST_TEST_BINS) $(POSIX_TEST_BUNDLE_RUNNER) $(POSIX_EXEC_HOLD) $(BUNDLE83_MAP)
	mkdir -p $(POSIX_TEST_BUNDLE_DIR)
	cp $(POSIX_TARGET) $(POSIX_TEST_BUNDLE_DIR)/$(BUNDLE83_DAEMON)
	cp $(POSIX_APPLY_PATCH_TARGET) $(POSIX_TEST_BUNDLE_DIR)/$(BUNDLE83_APPLY_PATCH)
	cp $(POSIX_EXEC_HOLD) $(POSIX_TEST_BUNDLE_DIR)/$(BUNDLE83_EXEC_HOLD)
	$(foreach test,$(HOST_POSIX_TESTS),cp $(HOST_$(test)) $(POSIX_TEST_BUNDLE_DIR)/$(call bundle83_program,$(HOST_$(test)_BIN));)
	sh $(BUNDLE83_STAGE_SCRIPT) $(BUNDLE83_MAP) $(POSIX_TEST_BUNDLE_DIR) $(BUNDLE83_FIXTURE_DIR) $(BUNDLE83_NAMES_FILE)
	{ \
		$(foreach test,$(HOST_POSIX_TESTS),printf '%s %s\n' '$(HOST_$(test)_NAME)' './$(call bundle83_program,$(HOST_$(test)_BIN)) $(HOST_$(test)_BUNDLE_ARGS)';) \
	} > $(POSIX_TEST_BUNDLE_MANIFEST)
	@echo "C++ POSIX test bundle: $(POSIX_TEST_BUNDLE_DIR)"
else
test-bundle-posix: all-posix $(HOST_TEST_BINS) $(POSIX_TEST_BUNDLE_RUNNER) $(POSIX_EXEC_HOLD)
	mkdir -p $(POSIX_TEST_BUNDLE_DIR)/config $(POSIX_TEST_BUNDLE_DIR)/tests/wire-fixtures
	cp $(POSIX_TARGET) $(POSIX_APPLY_PATCH_TARGET) $(POSIX_EXEC_HOLD) $(HOST_TEST_BINS) $(POSIX_TEST_BUNDLE_DIR)/
	cp $(MAKEFILE_DIR)config/daemon-cpp.example.ini $(POSIX_TEST_BUNDLE_DIR)/config/
	cp -R $(MAKEFILE_DIR)tests/fixtures $(POSIX_TEST_BUNDLE_DIR)/tests/
	cp -R $(MAKEFILE_DIR)../../tests/contracts $(POSIX_TEST_BUNDLE_DIR)/tests/
	cp -R $(MAKEFILE_DIR)../remote-exec-proto/tests/fixtures/. $(POSIX_TEST_BUNDLE_DIR)/tests/wire-fixtures/
	cp $(POSIX_APPLY_PATCH_TEST_SCRIPT) $(POSIX_TEST_BUNDLE_DIR)/tests/
	{ \
		$(foreach test,$(HOST_POSIX_TESTS),printf '%s %s\n' '$(HOST_$(test)_NAME)' './$(HOST_$(test)_BIN) $(HOST_$(test)_BUNDLE_ARGS)';) \
		printf '%s %s\n' 'apply-patch-cli' 'sh tests/test_apply_patch_cli.sh ./apply_patch'; \
	} > $(POSIX_TEST_BUNDLE_MANIFEST)
	@echo "C++ POSIX test bundle: $(POSIX_TEST_BUNDLE_DIR)"
endif

check-posix: $(HOST_TEST_PHONY_TARGETS) test-host-build-version test-host-apply-patch-cli test-bundle-posix
	REMOTE_EXEC_LOG=$(TEST_LOG_LEVEL) $(POSIX_TEST_BUNDLE_RUNNER) --list >/dev/null

test-host-apply-patch-cli: $(POSIX_APPLY_PATCH_TARGET) $(POSIX_APPLY_PATCH_TEST_SCRIPT)
	sh $(POSIX_APPLY_PATCH_TEST_SCRIPT) $(POSIX_APPLY_PATCH_TARGET)

test-host-build-version:
	sh $(MAKEFILE_DIR)tests/test_build_version.sh

force-posix-config:

force-posix-link-config:

stress-posix:
	@i=1; \
	while [ $$i -le $(STRESS_RUNS) ]; do \
		echo "stress-posix iteration $$i/$(STRESS_RUNS)"; \
		$(MAKE) check-posix -j $(STRESS_JOBS) || exit $$?; \
		i=$$((i + 1)); \
	done

.PHONY: force-posix-link-config all-posix apply-patch-posix $(HOST_TEST_PHONY_TARGETS) test-host-build-version test-host-apply-patch-cli test-bundle-posix check-posix force-posix-config stress-posix
