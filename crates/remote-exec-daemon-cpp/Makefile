# BSD make entry point for remote-exec-daemon-cpp host POSIX builds.
#
# GNUmakefile remains the cross-platform public entry point. Keep this file
# bmake-compatible, match the GNU host POSIX target surface, and intentionally
# leave the Windows cross-build targets to GNU make.

MAKEFILE_DIR = ${.CURDIR}/

.MAIN: all

BUILD_DIR ?= ${MAKEFILE_DIR}build
OBJ_DIR = ${BUILD_DIR}/obj

HOST_CXX ?= c++
STRESS_RUNS ?= 10
STRESS_JOBS ?= 8

COMMON_CPPFLAGS = -I${BUILD_DIR}/generated -I${MAKEFILE_DIR}include -I${MAKEFILE_DIR}third_party
BUILD_VERSION_HEADER = ${BUILD_DIR}/generated/remote_exec_cpp_build_version.h
BUILD_VERSION_SCRIPT = ${MAKEFILE_DIR}scripts/write_build_version_header.sh
TLS ?= auto
.include "${MAKEFILE_DIR}mk/openssl.bsd.mk"
.include "${MAKEFILE_DIR}mk/mbedtls.bsd.mk"
.if "${TLS}" != "auto" && "${TLS}" != "off" && "${TLS}" != "openssl" && "${TLS}" != "mbedtls" && "${TLS}" != "polarssl" && "${TLS}" != "wolfssl"
.error unsupported TLS '${TLS}'; use auto, off, openssl, mbedtls, polarssl, or wolfssl
.endif
# Legacy text encoding autodetection and conversion. When on, the daemon links
# the vendored Mozilla charset detector and the generated WHATWG conversion
# tables; off keeps the UTF-8-only behavior and leaves both data sets out of
# the binary. This file does not include mk/common.mk, so the toggle is
# resolved here as well.
TEXT_ENCODING ?= auto
.if "${TEXT_ENCODING}" != "auto" && "${TEXT_ENCODING}" != "on" && "${TEXT_ENCODING}" != "off"
.error unsupported TEXT_ENCODING '${TEXT_ENCODING}'; use auto, on, or off
.endif
.if "${TEXT_ENCODING}" == "off"
TEXT_ENCODING_RESOLVED = off
TEXT_ENCODING_BUILD_TAG =
.else
TEXT_ENCODING_RESOLVED = on
TEXT_ENCODING_BUILD_TAG = -textenc
.endif
OPENSSL_CANDIDATE_CPPFLAGS = ${OPENSSL_CPPFLAGS}
.if !empty(OPENSSL_ROOT)
OPENSSL_CANDIDATE_CPPFLAGS += -I${OPENSSL_ROOT}/include
.endif
.if empty(OPENSSL_LDLIBS)
OPENSSL_CANDIDATE_LDLIBS =
.if !empty(OPENSSL_ROOT)
OPENSSL_CANDIDATE_LDLIBS += -L${OPENSSL_ROOT}/lib
.endif
OPENSSL_CANDIDATE_LDLIBS += -lssl -lcrypto
.else
OPENSSL_CANDIDATE_LDLIBS = ${OPENSSL_LDLIBS}
.endif
OPENSSL_BUILD_TAG ?= ${OPENSSL_ROOT:C,/+$,,:T}
MBEDTLS_ROOT ?=
MBEDTLS_CPPFLAGS ?=
MBEDTLS_LDLIBS ?=
MBEDTLS_BUILD_TAG ?= ${MBEDTLS_ROOT:C,/+$,,:T}
POLARSSL_ROOT ?=
POLARSSL_CPPFLAGS ?=
POLARSSL_LDLIBS ?=
POLARSSL_BUILD_TAG ?= ${POLARSSL_ROOT:C,/+$,,:T}
.if empty(OPENSSL_BUILD_TAG)
OPENSSL_BUILD_TAG = system
.endif
.if empty(MBEDTLS_BUILD_TAG)
MBEDTLS_BUILD_TAG = system
.endif
.if empty(POLARSSL_BUILD_TAG)
POLARSSL_BUILD_TAG = system
.endif
MBEDTLS_CANDIDATE_CPPFLAGS = ${MBEDTLS_CPPFLAGS}
POLARSSL_CANDIDATE_CPPFLAGS = ${POLARSSL_CPPFLAGS}
.if !empty(MBEDTLS_ROOT)
MBEDTLS_CANDIDATE_CPPFLAGS += -I${MBEDTLS_ROOT}/include
.endif
.if !empty(POLARSSL_ROOT)
POLARSSL_CANDIDATE_CPPFLAGS += -I${POLARSSL_ROOT}/include
.endif
.if empty(MBEDTLS_LDLIBS)
MBEDTLS_CANDIDATE_LDLIBS =
.if !empty(MBEDTLS_ROOT)
MBEDTLS_CANDIDATE_LDLIBS += -L${MBEDTLS_ROOT}/lib
.endif
.if exists(${MBEDTLS_ROOT}/lib/libtfpsacrypto.a) || exists(${MBEDTLS_ROOT}/lib/libtfpsacrypto.so) || exists(${MBEDTLS_ROOT}/lib/libtfpsacrypto.dylib)
MBEDTLS_CANDIDATE_LDLIBS += -lmbedtls -lmbedx509 -ltfpsacrypto
.else
MBEDTLS_CANDIDATE_LDLIBS += -lmbedtls -lmbedx509 -lmbedcrypto
.endif
.else
MBEDTLS_CANDIDATE_LDLIBS = ${MBEDTLS_LDLIBS}
.endif
.if empty(POLARSSL_LDLIBS)
POLARSSL_CANDIDATE_LDLIBS =
.if !empty(POLARSSL_ROOT)
POLARSSL_CANDIDATE_LDLIBS += -L${POLARSSL_ROOT}/lib
.endif
.if exists(${POLARSSL_ROOT}/lib/libpolarssl.a) || exists(${POLARSSL_ROOT}/lib/libpolarssl.so) || exists(${POLARSSL_ROOT}/lib/libpolarssl.dylib)
POLARSSL_CANDIDATE_LDLIBS += -lpolarssl
.elif exists(${POLARSSL_ROOT}/lib/libmbedtls.a) || exists(${POLARSSL_ROOT}/lib/libmbedtls.so) || exists(${POLARSSL_ROOT}/lib/libmbedtls.dylib)
POLARSSL_CANDIDATE_LDLIBS += -lmbedtls
.else
POLARSSL_CANDIDATE_LDLIBS += -lpolarssl
.endif
.else
POLARSSL_CANDIDATE_LDLIBS = ${POLARSSL_LDLIBS}
.endif
WOLFSSL_ROOT ?=
WOLFSSL_CPPFLAGS ?=
WOLFSSL_LDLIBS ?=
WOLFSSL_BUILD_TAG ?= ${WOLFSSL_ROOT:C,/+$,,:T}
.if empty(WOLFSSL_BUILD_TAG)
WOLFSSL_BUILD_TAG = system
.endif
WOLFSSL_CANDIDATE_CPPFLAGS = ${WOLFSSL_CPPFLAGS}
.if !empty(WOLFSSL_ROOT)
WOLFSSL_CANDIDATE_CPPFLAGS += -I${WOLFSSL_ROOT}/include
.endif
.if empty(WOLFSSL_LDLIBS)
WOLFSSL_CANDIDATE_LDLIBS = -lwolfssl
.if !empty(WOLFSSL_ROOT)
WOLFSSL_CANDIDATE_LDLIBS := -L${WOLFSSL_ROOT}/lib ${WOLFSSL_CANDIDATE_LDLIBS}
.endif
.else
WOLFSSL_CANDIDATE_LDLIBS = ${WOLFSSL_LDLIBS}
.endif
DEBUG ?= 0
.if "${DEBUG}" == "1" || "${DEBUG}" == "yes" || "${DEBUG}" == "true" || "${DEBUG}" == "on"
MODE_CXXFLAGS = -O0 -g
.else
MODE_CXXFLAGS = -O2
.endif
BASE_CXXFLAGS = -std=c++11 ${MODE_CXXFLAGS} -Wall -Wextra
POSIX_PTHREAD_FLAGS = -pthread
POSIX_FILE_LOCKS ?= auto
PROD_CXXFLAGS ?= ${BASE_CXXFLAGS}
TEST_CXXFLAGS ?= ${BASE_CXXFLAGS}
PROD_LDFLAGS ?=
TEST_LDFLAGS ?=
DEPFLAGS = -MMD -MP
POSIX_CONFIG_HEADER = ${BUILD_DIR}/generated/remote_exec_cpp_config.h
POSIX_CONFIG_SCRIPT = ${MAKEFILE_DIR}scripts/write_posix_config_header.sh
POSIX_FEATURE_CPPFLAGS_SCRIPT = ${MAKEFILE_DIR}scripts/print_posix_feature_cppflags.sh
POSIX_SOCKET_LDLIBS_SCRIPT = ${MAKEFILE_DIR}scripts/print_posix_socket_ldlibs.sh
POSIX_ATOMIC_LDLIBS_SCRIPT = ${MAKEFILE_DIR}scripts/print_atomic_ldlibs.sh
POSIX_OPENSSL_PROBE_SCRIPT = ${MAKEFILE_DIR}scripts/probe_openssl.sh
POSIX_LINK_CONFIG_SCRIPT = ${MAKEFILE_DIR}scripts/write_link_config.sh
POSIX_BASE_LDLIBS = ${POSIX_PTHREAD_FLAGS}
HOST_PROD_LDFLAGS ?= ${PROD_LDFLAGS}
HOST_TEST_LDFLAGS ?= ${TEST_LDFLAGS}
.if "${TLS}" == "auto"
POSIX_TLS != HOST_CXX="${HOST_CXX}" PROBE_CPPFLAGS="${COMMON_CPPFLAGS} ${OPENSSL_CANDIDATE_CPPFLAGS}" PROBE_CXXFLAGS="${PROD_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}" PROBE_LDFLAGS="${HOST_PROD_LDFLAGS}" PROBE_LDLIBS="${POSIX_BASE_LDLIBS} ${OPENSSL_CANDIDATE_LDLIBS}" sh "${POSIX_OPENSSL_PROBE_SCRIPT}" >/dev/null 2>&1 && printf openssl || printf off
.else
POSIX_TLS = ${TLS}
.endif
.if "${POSIX_TLS}" == "openssl"
POSIX_TLS_CPPFLAGS = -DREMOTE_EXEC_CPP_HAS_OPENSSL ${OPENSSL_CANDIDATE_CPPFLAGS}
POSIX_TLS_LDLIBS = ${OPENSSL_CANDIDATE_LDLIBS}
POSIX_TLS_BUILD_TAG = -${OPENSSL_BUILD_TAG}
.elif "${POSIX_TLS}" == "mbedtls"
POSIX_TLS_CPPFLAGS = -DREMOTE_EXEC_CPP_HAS_MBEDTLS ${MBEDTLS_CANDIDATE_CPPFLAGS}
POSIX_TLS_LDLIBS = ${MBEDTLS_CANDIDATE_LDLIBS}
POSIX_TLS_BUILD_TAG = -${MBEDTLS_BUILD_TAG}
POSIX_TLS_ROOT = ${MBEDTLS_ROOT}
.elif "${POSIX_TLS}" == "polarssl"
POSIX_TLS_CPPFLAGS = -DREMOTE_EXEC_CPP_HAS_POLARSSL ${POLARSSL_CANDIDATE_CPPFLAGS}
POSIX_TLS_LDLIBS = ${POLARSSL_CANDIDATE_LDLIBS}
POSIX_TLS_BUILD_TAG = -${POLARSSL_BUILD_TAG}
POSIX_TLS_ROOT = ${POLARSSL_ROOT}
.elif "${POSIX_TLS}" == "wolfssl"
POSIX_TLS_CPPFLAGS = -DREMOTE_EXEC_CPP_HAS_WOLFSSL ${WOLFSSL_CANDIDATE_CPPFLAGS}
POSIX_TLS_LDLIBS = ${WOLFSSL_CANDIDATE_LDLIBS}
POSIX_TLS_BUILD_TAG = -wolfssl-${WOLFSSL_BUILD_TAG}
.else
POSIX_TLS_CPPFLAGS =
POSIX_TLS_LDLIBS =
.endif
.if "${TEXT_ENCODING_RESOLVED}" == "on"
POSIX_TEXT_ENCODING_CPPFLAGS = -DREMOTE_EXEC_CPP_HAS_TEXT_ENCODING
.else
POSIX_TEXT_ENCODING_CPPFLAGS =
.endif
.if !defined(POSIX_FEATURE_CPPFLAGS)
POSIX_FEATURE_CPPFLAGS != HOST_CXX="${HOST_CXX}" PROBE_CPPFLAGS="${COMMON_CPPFLAGS} ${POSIX_TLS_CPPFLAGS}" PROBE_CXXFLAGS="${PROD_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}" PROBE_LDFLAGS="${HOST_PROD_LDFLAGS}" PROBE_LDLIBS="${POSIX_BASE_LDLIBS}" sh "${POSIX_FEATURE_CPPFLAGS_SCRIPT}"
.endif
HOST_PROD_CPPFLAGS = ${COMMON_CPPFLAGS} ${POSIX_TLS_CPPFLAGS} ${POSIX_TEXT_ENCODING_CPPFLAGS} ${POSIX_FEATURE_CPPFLAGS}
HOST_PROD_CXXFLAGS = ${PROD_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}
HOST_TEST_CPPFLAGS = ${COMMON_CPPFLAGS} ${POSIX_TLS_CPPFLAGS} ${POSIX_TEXT_ENCODING_CPPFLAGS} ${POSIX_FEATURE_CPPFLAGS} -DREMOTE_EXEC_CPP_TESTING
HOST_TEST_CXXFLAGS = ${TEST_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}
.if !defined(POSIX_SOCKET_LDLIBS)
POSIX_SOCKET_LDLIBS != HOST_CXX="${HOST_CXX}" PROBE_CPPFLAGS="${COMMON_CPPFLAGS} ${POSIX_TLS_CPPFLAGS} ${POSIX_FEATURE_CPPFLAGS}" PROBE_CXXFLAGS="${PROD_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}" PROBE_LDFLAGS="${HOST_PROD_LDFLAGS}" PROBE_LDLIBS="${POSIX_BASE_LDLIBS} ${POSIX_TLS_LDLIBS}" sh "${POSIX_SOCKET_LDLIBS_SCRIPT}"
.endif
.if !defined(POSIX_ATOMIC_PROD_LDLIBS)
POSIX_ATOMIC_PROD_LDLIBS != HOST_CXX="${HOST_CXX}" PROBE_CPPFLAGS="${COMMON_CPPFLAGS} ${POSIX_TLS_CPPFLAGS} ${POSIX_FEATURE_CPPFLAGS}" PROBE_CXXFLAGS="${PROD_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}" PROBE_LDFLAGS="${HOST_PROD_LDFLAGS}" PROBE_LDLIBS="${POSIX_BASE_LDLIBS} ${POSIX_SOCKET_LDLIBS} ${POSIX_TLS_LDLIBS}" sh "${POSIX_ATOMIC_LDLIBS_SCRIPT}"
.endif
.if !defined(POSIX_ATOMIC_TEST_LDLIBS)
POSIX_ATOMIC_TEST_LDLIBS != HOST_CXX="${HOST_CXX}" PROBE_CPPFLAGS="${COMMON_CPPFLAGS} ${POSIX_TLS_CPPFLAGS} ${POSIX_FEATURE_CPPFLAGS}" PROBE_CXXFLAGS="${TEST_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}" PROBE_LDFLAGS="${HOST_TEST_LDFLAGS}" PROBE_LDLIBS="${POSIX_BASE_LDLIBS} ${POSIX_SOCKET_LDLIBS} ${POSIX_TLS_LDLIBS}" sh "${POSIX_ATOMIC_LDLIBS_SCRIPT}"
.endif
HOST_PROD_LDLIBS = ${POSIX_BASE_LDLIBS} ${POSIX_SOCKET_LDLIBS} ${POSIX_TLS_LDLIBS} ${POSIX_ATOMIC_PROD_LDLIBS}
HOST_TEST_LDLIBS = ${POSIX_BASE_LDLIBS} ${POSIX_SOCKET_LDLIBS} ${POSIX_TLS_LDLIBS} ${POSIX_ATOMIC_TEST_LDLIBS}
.if defined(REMOTE_EXEC_LOG) && !empty(REMOTE_EXEC_LOG)
TEST_LOG_LEVEL = ${REMOTE_EXEC_LOG}
.elif defined(REMOTE_EXEC_TEST_LOG) && !empty(REMOTE_EXEC_TEST_LOG)
TEST_LOG_LEVEL = ${REMOTE_EXEC_TEST_LOG}
.else
TEST_LOG_LEVEL = off
.endif
TEST_LOG_ENV = REMOTE_EXEC_LOG=${TEST_LOG_LEVEL}
HOST_TEST_LINK = ${HOST_CXX} ${HOST_TEST_CXXFLAGS} ${HOST_TEST_LDFLAGS} -o ${.TARGET} ${.ALLSRC:N*.link-config} ${HOST_TEST_LDLIBS}

HOST_PROD_OBJ_DIR = ${OBJ_DIR}/host-prod-${POSIX_TLS}${POSIX_TLS_BUILD_TAG}${TEXT_ENCODING_BUILD_TAG}
HOST_TEST_OBJ_DIR = ${OBJ_DIR}/host-test-${POSIX_TLS}${POSIX_TLS_BUILD_TAG}${TEXT_ENCODING_BUILD_TAG}
POSIX_TARGET = ${BUILD_DIR}/remote-exec-daemon-cpp
POSIX_APPLY_PATCH_TARGET = ${BUILD_DIR}/apply_patch
POSIX_APPLY_PATCH_TEST_SCRIPT = ${MAKEFILE_DIR}tests/test_apply_patch_cli.sh
POSIX_TEST_BUNDLE_RUNNER_SRC = ${MAKEFILE_DIR}tests/test_bundle_runner.cpp

SOURCE_PREFIX =
.include "${MAKEFILE_DIR}mk/sources.mk"
.if "${TEXT_ENCODING_RESOLVED}" == "on"
TEXT_ENCODING_ACTIVE_SRCS = ${TEXT_ENCODING_SRCS}
.else
TEXT_ENCODING_ACTIVE_SRCS =
.endif
.include "${MAKEFILE_DIR}mk/host-tests.mk"

POSIX_OBJS = ${POSIX_SRCS:C|^|${HOST_PROD_OBJ_DIR}/|:S|.cpp|.o|:O:u}
POSIX_APPLY_PATCH_OBJS = ${APPLY_PATCH_CLI_SRCS:C|^|${HOST_PROD_OBJ_DIR}/|:S|.cpp|.o|:O:u}
POSIX_PROD_COMPILE_SRCS = ${POSIX_SRCS} ${APPLY_PATCH_CLI_SRCS}
DEP_FILES = ${POSIX_OBJS:S|.o|.d|}
DEP_FILES += ${POSIX_APPLY_PATCH_OBJS:S|.o|.d|}

.for test in ${HOST_POSIX_TESTS}
HOST_${test} = ${BUILD_DIR}/${HOST_${test}_BIN}
HOST_${test}_OBJS = ${HOST_${test}_SRCS:C|^|${HOST_TEST_OBJ_DIR}/|:S|.cpp|.o|:O:u}
HOST_TEST_SRCS += ${HOST_${test}_SRCS}
HOST_TEST_BINS += ${HOST_${test}}
HOST_TEST_PHONY_TARGETS += ${HOST_${test}_TEST_TARGET}
DEP_FILES += ${HOST_${test}_OBJS:S|.o|.d|}
.endfor

HOST_TEST_COMPILE_SRCS = ${HOST_TEST_SRCS:O:u}
.if defined(TEST_BUNDLE_DIR) && !empty(TEST_BUNDLE_DIR)
POSIX_TEST_BUNDLE_DIR ?= ${TEST_BUNDLE_DIR}
.else
POSIX_TEST_BUNDLE_DIR ?= ${BUILD_DIR}/test-bundles/posix-${POSIX_TLS}${POSIX_TLS_BUILD_TAG}${TEXT_ENCODING_BUILD_TAG}
.endif
POSIX_TEST_BUNDLE_RUNNER = ${POSIX_TEST_BUNDLE_DIR}/run-tests
POSIX_TEST_BUNDLE_MANIFEST = ${POSIX_TEST_BUNDLE_DIR}/tests.txt
POSIX_EXEC_HOLD_SRC = ${MAKEFILE_DIR}tests/test_exec_hold.cpp
POSIX_EXEC_HOLD = ${BUILD_DIR}/${HOST_EXEC_HOLD_BIN}

.if "${POSIX_TLS}" == "mbedtls" || "${POSIX_TLS}" == "polarssl"
check-posix-tls-provider:
	HOST_CXX="${HOST_CXX}" PROBE_ROOT="${POSIX_TLS_ROOT}" \
	    PROBE_CPPFLAGS="${COMMON_CPPFLAGS} ${POSIX_TLS_CPPFLAGS}" \
	    PROBE_CXXFLAGS="${PROD_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}" \
	    PROBE_LDFLAGS="${HOST_PROD_LDFLAGS}" \
	    PROBE_LDLIBS="${POSIX_BASE_LDLIBS} ${POSIX_TLS_LDLIBS}" \
	    sh "${MAKEFILE_DIR}scripts/probe_mbedtls.sh" "${POSIX_TLS}"
all-posix apply-patch-posix check-posix test-bundle-posix ${HOST_TEST_PHONY_TARGETS}: check-posix-tls-provider .WAIT
.PHONY: check-posix-tls-provider
.endif

all: all-posix

all-posix: ${POSIX_TARGET} ${POSIX_APPLY_PATCH_TARGET}

apply-patch-posix: ${POSIX_APPLY_PATCH_TARGET}

check: check-posix

check-posix: ${HOST_TEST_PHONY_TARGETS} test-host-build-version test-host-apply-patch-cli test-bundle-posix
	REMOTE_EXEC_LOG=${TEST_LOG_LEVEL} ${POSIX_TEST_BUNDLE_RUNNER} --list >/dev/null

force-posix-config:

force-posix-link-config:

force-build-version:

stress-posix:
	@i=1; \
	while [ $$i -le ${STRESS_RUNS} ]; do \
		echo "stress-posix iteration $$i/${STRESS_RUNS}"; \
		${MAKE} check-posix -j ${STRESS_JOBS} || exit $$?; \
		i=$$((i + 1)); \
	done

test-host-apply-patch-cli: ${POSIX_APPLY_PATCH_TARGET} ${POSIX_APPLY_PATCH_TEST_SCRIPT}
	sh ${POSIX_APPLY_PATCH_TEST_SCRIPT} ${POSIX_APPLY_PATCH_TARGET}

test-host-build-version:
	sh ${MAKEFILE_DIR}tests/test_build_version.sh

test-bundle-posix: all-posix ${HOST_TEST_BINS} ${POSIX_TEST_BUNDLE_RUNNER} ${POSIX_EXEC_HOLD}
	mkdir -p ${POSIX_TEST_BUNDLE_DIR}/config ${POSIX_TEST_BUNDLE_DIR}/tests/wire-fixtures
	cp ${POSIX_TARGET} ${POSIX_APPLY_PATCH_TARGET} ${POSIX_EXEC_HOLD} ${HOST_TEST_BINS} ${POSIX_TEST_BUNDLE_DIR}/
	cp ${MAKEFILE_DIR}config/daemon-cpp.example.ini ${POSIX_TEST_BUNDLE_DIR}/config/
	cp -R ${MAKEFILE_DIR}tests/fixtures ${POSIX_TEST_BUNDLE_DIR}/tests/
	cp -R ${MAKEFILE_DIR}../../tests/contracts ${POSIX_TEST_BUNDLE_DIR}/tests/
	cp -R ${MAKEFILE_DIR}../remote-exec-proto/tests/fixtures/. ${POSIX_TEST_BUNDLE_DIR}/tests/wire-fixtures/
	cp ${POSIX_APPLY_PATCH_TEST_SCRIPT} ${POSIX_TEST_BUNDLE_DIR}/tests/
	: > ${POSIX_TEST_BUNDLE_MANIFEST}
.for test in ${HOST_POSIX_TESTS}
	printf '%s %s\n' '${HOST_${test}_NAME}' './${HOST_${test}_BIN} ${HOST_${test}_BUNDLE_ARGS}' >> ${POSIX_TEST_BUNDLE_MANIFEST}
.endfor
	printf '%s %s\n' 'apply-patch-cli' 'sh tests/test_apply_patch_cli.sh ./apply_patch' >> ${POSIX_TEST_BUNDLE_MANIFEST}
	@echo "C++ POSIX test bundle: ${POSIX_TEST_BUNDLE_DIR}"

.for test in ${HOST_POSIX_TESTS}
${HOST_${test}_TEST_TARGET}: ${HOST_${test}}
	${TEST_LOG_ENV} ${HOST_${test}} ${HOST_${test}_ARGS}
.endfor

test-host-mux-connection: ${POSIX_TARGET} ${POSIX_EXEC_HOLD}

# Public binary paths are shared by the cached provider object directories.
# Compare link inputs on each invocation; preserve the stamp when unchanged.
${POSIX_TARGET}.link-config: ${POSIX_LINK_CONFIG_SCRIPT} force-posix-link-config
	sh ${POSIX_LINK_CONFIG_SCRIPT} ${.TARGET} ${POSIX_TARGET:Q} ${HOST_CXX:Q} ${HOST_PROD_CXXFLAGS:Q} ${HOST_PROD_LDFLAGS:Q} ${HOST_PROD_LDLIBS:Q} ${POSIX_OBJS:Q}

${POSIX_APPLY_PATCH_TARGET}.link-config: ${POSIX_LINK_CONFIG_SCRIPT} force-posix-link-config
	sh ${POSIX_LINK_CONFIG_SCRIPT} ${.TARGET} ${POSIX_APPLY_PATCH_TARGET:Q} ${HOST_CXX:Q} ${HOST_PROD_CXXFLAGS:Q} ${HOST_PROD_LDFLAGS:Q} ${HOST_PROD_LDLIBS:Q} ${POSIX_APPLY_PATCH_OBJS:Q}

${POSIX_TARGET}: ${POSIX_OBJS} ${POSIX_TARGET}.link-config
	mkdir -p ${.TARGET:H}
	${HOST_CXX} ${HOST_PROD_CXXFLAGS} ${HOST_PROD_LDFLAGS} -o ${.TARGET} ${POSIX_OBJS} ${HOST_PROD_LDLIBS}

${POSIX_APPLY_PATCH_TARGET}: ${POSIX_APPLY_PATCH_OBJS} ${POSIX_APPLY_PATCH_TARGET}.link-config
	mkdir -p ${.TARGET:H}
	${HOST_CXX} ${HOST_PROD_CXXFLAGS} ${HOST_PROD_LDFLAGS} -o ${.TARGET} ${POSIX_APPLY_PATCH_OBJS} ${HOST_PROD_LDLIBS}

${POSIX_TEST_BUNDLE_RUNNER}: ${POSIX_TEST_BUNDLE_RUNNER_SRC}
	mkdir -p ${.TARGET:H}
	${HOST_CXX} ${HOST_TEST_CXXFLAGS} ${HOST_TEST_LDFLAGS} -o ${.TARGET} ${.ALLSRC}

${POSIX_EXEC_HOLD}: ${POSIX_EXEC_HOLD_SRC}
	mkdir -p ${.TARGET:H}
	${HOST_CXX} ${HOST_TEST_CXXFLAGS} ${HOST_TEST_LDFLAGS} -o ${.TARGET} ${.ALLSRC}

${POSIX_CONFIG_HEADER}: ${POSIX_CONFIG_SCRIPT} ${BUILD_VERSION_HEADER} force-posix-config
	mkdir -p ${.TARGET:H}
	HOST_CXX="${HOST_CXX}" \
	    POSIX_FILE_LOCKS="${POSIX_FILE_LOCKS}" \
	    PROBE_CPPFLAGS="${COMMON_CPPFLAGS} ${POSIX_FEATURE_CPPFLAGS}" \
	    PROBE_CXXFLAGS="${PROD_CXXFLAGS} ${POSIX_PTHREAD_FLAGS}" \
	    PROBE_LDFLAGS="${HOST_PROD_LDFLAGS}" \
	    PROBE_LDLIBS="${HOST_PROD_LDLIBS}" \
	    sh ${POSIX_CONFIG_SCRIPT} ${.TARGET}

.for test in ${HOST_POSIX_TESTS}
${HOST_${test}}.link-config: ${POSIX_LINK_CONFIG_SCRIPT} force-posix-link-config
	sh ${POSIX_LINK_CONFIG_SCRIPT} ${.TARGET} ${HOST_${test}:Q} ${HOST_CXX:Q} ${HOST_TEST_CXXFLAGS:Q} ${HOST_TEST_LDFLAGS:Q} ${HOST_TEST_LDLIBS:Q} ${HOST_${test}_OBJS:Q}
${HOST_${test}}: ${HOST_${test}_OBJS} ${HOST_${test}}.link-config
	mkdir -p ${.TARGET:H}
	${HOST_TEST_LINK}
.endfor

.for src in ${POSIX_PROD_COMPILE_SRCS:O:u}
${HOST_PROD_OBJ_DIR}/${src:S|.cpp|.o|}: ${src} ${POSIX_CONFIG_HEADER}
	mkdir -p ${.TARGET:H}
	${HOST_CXX} ${HOST_PROD_CPPFLAGS} ${HOST_PROD_CXXFLAGS} ${DEPFLAGS} -c -o ${.TARGET} ${src}
.endfor

.for src in ${HOST_TEST_COMPILE_SRCS}
${HOST_TEST_OBJ_DIR}/${src:S|.cpp|.o|}: ${src} ${POSIX_CONFIG_HEADER}
	mkdir -p ${.TARGET:H}
	${HOST_CXX} ${HOST_TEST_CPPFLAGS} ${HOST_TEST_CXXFLAGS} ${DEPFLAGS} -c -o ${.TARGET} ${src}
.endfor

${BUILD_VERSION_HEADER}: ${BUILD_VERSION_SCRIPT} force-build-version
	sh ${BUILD_VERSION_SCRIPT} ${.TARGET}

.for dep in ${DEP_FILES}
.sinclude "${dep}"
.endfor

clean:
	rm -rf ${BUILD_DIR}

.PHONY: force-posix-link-config all all-posix apply-patch-posix check check-posix clean force-posix-config force-build-version stress-posix test-bundle-posix test-host-apply-patch-cli \
	test-host-build-version ${HOST_TEST_PHONY_TARGETS}
