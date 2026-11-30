BUILD_DIR ?= $(MAKEFILE_DIR)build
OBJ_DIR := $(BUILD_DIR)/obj

COMMON_CPPFLAGS := -I$(MAKEFILE_DIR)include -I$(MAKEFILE_DIR)third_party
BUILD_VERSION_SCRIPT := $(MAKEFILE_DIR)scripts/write_build_version_header.sh
BUILD_CONFIG_SCRIPT := $(MAKEFILE_DIR)scripts/check_build_config.sh
# Preserve literal compiler and linker arguments in the directory configuration.
quote_shell_arg = '$(subst ','"'"',$(1))'

# GNU make supplies built-in tool names such as CXX=g++ and AR=ar.
# Only an explicit setting should override the selected target's defaults.
build_option = $(if $(filter undefined default,$(origin $1)),$2,$($1))

force-build-version:

.PHONY: force-build-version

TLS ?= auto
include $(MAKEFILE_DIR)mk/openssl.mk
include $(MAKEFILE_DIR)mk/mbedtls.mk
ifeq ($(filter $(TLS),auto off openssl mbedtls polarssl wolfssl),)
$(error unsupported TLS '$(TLS)'; use auto, off, openssl, mbedtls, polarssl, or wolfssl)
endif
# Legacy text encoding autodetection and conversion. When on, the daemon links
# the vendored Mozilla charset detector and the generated WHATWG conversion
# tables, which is a few megabytes of data. Off keeps the historical UTF-8-only
# behavior and leaves both data sets out of the binary entirely.
TEXT_ENCODING ?= auto
ifeq ($(filter $(TEXT_ENCODING),auto on off),)
$(error unsupported TEXT_ENCODING '$(TEXT_ENCODING)'; use auto, on, or off)
endif
ifeq ($(TEXT_ENCODING),auto)
TEXT_ENCODING_RESOLVED := on
else
TEXT_ENCODING_RESOLVED := $(TEXT_ENCODING)
endif
# Transcript sink implementation is optional; exec replay is independent.
TRANSCRIPT_SINK ?= off
ifeq ($(TRANSCRIPT_SINK),on)
COMMON_CPPFLAGS += -DREMOTE_EXEC_CPP_HAS_TRANSCRIPT_SINK
TRANSCRIPT_SINK_MUX_SRCS = $(SOURCE_PREFIX)src/mux/mux_transcript.cpp
TRANSCRIPT_SINK_STORE_SRCS = $(SOURCE_PREFIX)src/exec/transcript_store.cpp
else ifneq ($(TRANSCRIPT_SINK),off)
$(error unsupported TRANSCRIPT_SINK '$(TRANSCRIPT_SINK)'; use on or off)
endif
OPENSSL_CANDIDATE_CPPFLAGS := $(if $(OPENSSL_ROOT),-I$(OPENSSL_ROOT)/include) $(OPENSSL_CPPFLAGS)
OPENSSL_CANDIDATE_LDLIBS := $(if $(OPENSSL_LDLIBS),$(OPENSSL_LDLIBS),$(if $(OPENSSL_ROOT),-L$(OPENSSL_ROOT)/lib) -lssl -lcrypto)
MBEDTLS_ROOT ?=
MBEDTLS_CPPFLAGS ?=
MBEDTLS_LDLIBS ?=
MBEDTLS_CANDIDATE_CPPFLAGS := $(if $(MBEDTLS_ROOT),-I$(MBEDTLS_ROOT)/include) $(MBEDTLS_CPPFLAGS)
MBEDTLS_CRYPTO_LDLIB := $(if $(wildcard $(MBEDTLS_ROOT)/lib/libtfpsacrypto.*),-ltfpsacrypto,-lmbedcrypto)
MBEDTLS_CANDIDATE_LDLIBS := $(if $(MBEDTLS_LDLIBS),$(MBEDTLS_LDLIBS),$(if $(MBEDTLS_ROOT),-L$(MBEDTLS_ROOT)/lib) -lmbedtls -lmbedx509 $(MBEDTLS_CRYPTO_LDLIB))
POLARSSL_ROOT ?=
POLARSSL_CPPFLAGS ?=
POLARSSL_LDLIBS ?=
POLARSSL_CANDIDATE_CPPFLAGS := $(if $(POLARSSL_ROOT),-I$(POLARSSL_ROOT)/include) $(POLARSSL_CPPFLAGS)
POLARSSL_CRYPTO_LDLIB := $(if $(wildcard $(POLARSSL_ROOT)/lib/libpolarssl.*),-lpolarssl,$(if $(wildcard $(POLARSSL_ROOT)/lib/libmbedtls.*),-lmbedtls,-lpolarssl))
POLARSSL_CANDIDATE_LDLIBS := $(if $(POLARSSL_LDLIBS),$(POLARSSL_LDLIBS),$(if $(POLARSSL_ROOT),-L$(POLARSSL_ROOT)/lib) $(POLARSSL_CRYPTO_LDLIB))
WOLFSSL_ROOT ?=
WOLFSSL_CPPFLAGS ?=
WOLFSSL_LDLIBS ?=
WOLFSSL_CANDIDATE_CPPFLAGS := $(if $(WOLFSSL_ROOT),-I$(WOLFSSL_ROOT)/include) $(WOLFSSL_CPPFLAGS)
WOLFSSL_CANDIDATE_LDLIBS := $(if $(WOLFSSL_LDLIBS),$(WOLFSSL_LDLIBS),$(if $(WOLFSSL_ROOT),-L$(WOLFSSL_ROOT)/lib) -lwolfssl)
DEBUG ?= 0
ifeq ($(filter 1 yes true on,$(DEBUG)),)
MODE_CXXFLAGS := -O2
else
MODE_CXXFLAGS := -O0 -g
endif
BASE_CXXFLAGS := -std=c++11 $(MODE_CXXFLAGS) -Wall -Wextra
PROD_CXXFLAGS ?= $(BASE_CXXFLAGS)
TEST_CXXFLAGS ?= $(BASE_CXXFLAGS)
DEPFLAGS := -MMD -MP
DEP_FILES :=
TEST_LOG_LEVEL := $(if $(REMOTE_EXEC_LOG),$(REMOTE_EXEC_LOG),$(if $(REMOTE_EXEC_TEST_LOG),$(REMOTE_EXEC_TEST_LOG),off))

SOURCE_PREFIX := $(MAKEFILE_DIR)
include $(MAKEFILE_DIR)mk/sources.mk

cpp_objs = $(patsubst $(MAKEFILE_DIR)%.cpp,$(1)/%.o,$(2))

define compile_cpp
mkdir -p $(dir $@)
$1 $2 $(DEPFLAGS) -c -o $@ $<
endef

define link_cpp
mkdir -p $(dir $@)
$1 $2 -o $@ $3 $4
endef
