BUILD_DIR ?= $(MAKEFILE_DIR)build
OBJ_DIR := $(BUILD_DIR)/obj

COMMON_CPPFLAGS := -I$(BUILD_DIR)/generated -I$(MAKEFILE_DIR)include -I$(MAKEFILE_DIR)third_party
BUILD_VERSION_HEADER := $(BUILD_DIR)/generated/remote_exec_cpp_build_version.h
BUILD_VERSION_SCRIPT := $(MAKEFILE_DIR)scripts/write_build_version_header.sh
LINK_CONFIG_SCRIPT := $(MAKEFILE_DIR)scripts/write_link_config.sh
# Record literal inputs, including shell metacharacters in custom flags.
link_config_quote = '$(subst ','"'"',$(1))'

$(BUILD_VERSION_HEADER): $(BUILD_VERSION_SCRIPT) force-build-version
	sh $< $@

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
TEXT_ENCODING_BUILD_TAG := $(if $(filter on,$(TEXT_ENCODING_RESOLVED)),-textenc,)
OPENSSL_CANDIDATE_CPPFLAGS := $(if $(OPENSSL_ROOT),-I$(OPENSSL_ROOT)/include) $(OPENSSL_CPPFLAGS)
OPENSSL_CANDIDATE_LDLIBS := $(if $(OPENSSL_LDLIBS),$(OPENSSL_LDLIBS),$(if $(OPENSSL_ROOT),-L$(OPENSSL_ROOT)/lib) -lssl -lcrypto)
OPENSSL_BUILD_TAG ?= $(if $(OPENSSL_ROOT),$(notdir $(patsubst %/,%,$(OPENSSL_ROOT))),system)
MBEDTLS_ROOT ?=
MBEDTLS_CPPFLAGS ?=
MBEDTLS_LDLIBS ?=
MBEDTLS_CANDIDATE_CPPFLAGS := $(if $(MBEDTLS_ROOT),-I$(MBEDTLS_ROOT)/include) $(MBEDTLS_CPPFLAGS)
MBEDTLS_CRYPTO_LDLIB := $(if $(wildcard $(MBEDTLS_ROOT)/lib/libtfpsacrypto.*),-ltfpsacrypto,-lmbedcrypto)
MBEDTLS_CANDIDATE_LDLIBS := $(if $(MBEDTLS_LDLIBS),$(MBEDTLS_LDLIBS),$(if $(MBEDTLS_ROOT),-L$(MBEDTLS_ROOT)/lib) -lmbedtls -lmbedx509 $(MBEDTLS_CRYPTO_LDLIB))
MBEDTLS_BUILD_TAG ?= $(if $(MBEDTLS_ROOT),$(notdir $(patsubst %/,%,$(MBEDTLS_ROOT))),system)
POLARSSL_ROOT ?=
POLARSSL_CPPFLAGS ?=
POLARSSL_LDLIBS ?=
POLARSSL_CANDIDATE_CPPFLAGS := $(if $(POLARSSL_ROOT),-I$(POLARSSL_ROOT)/include) $(POLARSSL_CPPFLAGS)
POLARSSL_CRYPTO_LDLIB := $(if $(wildcard $(POLARSSL_ROOT)/lib/libpolarssl.*),-lpolarssl,$(if $(wildcard $(POLARSSL_ROOT)/lib/libmbedtls.*),-lmbedtls,-lpolarssl))
POLARSSL_CANDIDATE_LDLIBS := $(if $(POLARSSL_LDLIBS),$(POLARSSL_LDLIBS),$(if $(POLARSSL_ROOT),-L$(POLARSSL_ROOT)/lib) $(POLARSSL_CRYPTO_LDLIB))
POLARSSL_BUILD_TAG ?= $(if $(POLARSSL_ROOT),$(notdir $(patsubst %/,%,$(POLARSSL_ROOT))),system)
WOLFSSL_ROOT ?=
WOLFSSL_CPPFLAGS ?=
WOLFSSL_LDLIBS ?=
WOLFSSL_CANDIDATE_CPPFLAGS := $(if $(WOLFSSL_ROOT),-I$(WOLFSSL_ROOT)/include) $(WOLFSSL_CPPFLAGS)
WOLFSSL_CANDIDATE_LDLIBS := $(if $(WOLFSSL_LDLIBS),$(WOLFSSL_LDLIBS),$(if $(WOLFSSL_ROOT),-L$(WOLFSSL_ROOT)/lib) -lwolfssl)
WOLFSSL_BUILD_TAG ?= $(if $(WOLFSSL_ROOT),$(notdir $(patsubst %/,%,$(WOLFSSL_ROOT))),system)
DEBUG ?= 0
ifeq ($(filter 1 yes true on,$(DEBUG)),)
MODE_CXXFLAGS := -O2
else
MODE_CXXFLAGS := -O0 -g
endif
BASE_CXXFLAGS := -std=c++11 $(MODE_CXXFLAGS) -Wall -Wextra
PROD_CXXFLAGS ?= $(BASE_CXXFLAGS)
TEST_CXXFLAGS ?= $(BASE_CXXFLAGS)
HOST_TEST_CXXFLAGS := $(TEST_CXXFLAGS)
XP_TEST_CXXFLAGS ?= $(BASE_CXXFLAGS)
DEPFLAGS := -MMD -MP
DEP_FILES :=
TEST_LOG_LEVEL := $(if $(REMOTE_EXEC_LOG),$(REMOTE_EXEC_LOG),$(if $(REMOTE_EXEC_TEST_LOG),$(REMOTE_EXEC_TEST_LOG),off))

SOURCE_PREFIX := $(MAKEFILE_DIR)
include $(MAKEFILE_DIR)mk/sources.mk

cpp_objs = $(patsubst $(MAKEFILE_DIR)%.cpp,$(1)/%.o,$(2))

define run_test
$1: $2
	REMOTE_EXEC_LOG=$(TEST_LOG_LEVEL) $2 $3
endef
