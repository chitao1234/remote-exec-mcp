#!/bin/sh
set -eu

# Both names use this upstream's CMake build, but retain distinct header/API
# families and explicit build selectors. Only complete release bundles are used.
provider=${1:?provider must be mbedtls or polarssl}
case "$provider" in
    mbedtls)
        version=${MBEDTLS_VERSION:-3.6.8}
        sha256=${MBEDTLS_SHA256:-}
        url=${MBEDTLS_URL:-}
        deps_dir=${MBEDTLS_DEPS_DIR:-build/deps}
        source_cache_dir=${MBEDTLS_SOURCE_CACHE_DIR:-}
        archive=${MBEDTLS_ARCHIVE:-}
        source_dir=${MBEDTLS_SOURCE_DIR:-}
        install_dir=${MBEDTLS_INSTALL_DIR:-}
        profile=${MBEDTLS_PROFILE:-posix}
        cross_compile=${MBEDTLS_CROSS_COMPILE:-}
        cmake_command=${MBEDTLS_CMAKE:-cmake}
        cmake_options=${MBEDTLS_CMAKE_OPTIONS:-}
        jobs=${MBEDTLS_JOBS:-1}
        ;;
    polarssl)
        version=${POLARSSL_VERSION:-1.3.9}
        sha256=${POLARSSL_SHA256:-}
        url=${POLARSSL_URL:-}
        deps_dir=${POLARSSL_DEPS_DIR:-build/deps}
        source_cache_dir=${POLARSSL_SOURCE_CACHE_DIR:-}
        archive=${POLARSSL_ARCHIVE:-}
        source_dir=${POLARSSL_SOURCE_DIR:-}
        install_dir=${POLARSSL_INSTALL_DIR:-}
        profile=${POLARSSL_PROFILE:-posix}
        cross_compile=${POLARSSL_CROSS_COMPILE:-}
        cmake_command=${POLARSSL_CMAKE:-cmake}
        cmake_options=${POLARSSL_CMAKE_OPTIONS:-}
        jobs=${POLARSSL_JOBS:-1}
        ;;
    *) echo "unsupported TLS dependency '$provider'" >&2; exit 1 ;;
esac

# Modern hashes are published in the upstream release notes. Legacy snapshots
# are pinned to complete upstream 1.3 tags; their original download site is gone.
case "$provider/$version" in
    mbedtls/3.6.8)
        default_sha256=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
        archive_name=mbedtls-3.6.8.tar.bz2
        ;;
    mbedtls/2.28.10)
        default_sha256=19e5b81fdac0fe22009b9e2bdcd52d7dcafbf62bc67fc59cf0a76b5b5540d149
        archive_name=mbedtls-2.28.10.tar.bz2
        ;;
    mbedtls/4.3.0)
        default_sha256=1c87cba094cb40f097ebe0eba440a74939b71dab4e1d0d566bc90749ff381d18
        archive_name=mbedtls-4.3.0.tar.bz2
        ;;
    polarssl/1.3.6)
        default_sha256=e63d3bdd0745eed2a581f65d5f06d06adbf5681703fa7432dfd2bf6753599709
        archive_name=polarssl-1.3.6-source.tar.gz
        default_url=https://codeload.github.com/Mbed-TLS/mbedtls/tar.gz/refs/tags/polarssl-1.3.6
        ;;
    polarssl/1.3.9)
        default_sha256=cdff95a7163da4b1952f998222c282e419c683a06c59b42eb8a79e43cbec7ff7
        archive_name=polarssl-1.3.9-source.tar.gz
        default_url=https://codeload.github.com/Mbed-TLS/mbedtls/tar.gz/refs/tags/polarssl-1.3.9
        ;;
    polarssl/1.3.22)
        default_sha256=c8f63edd72f9e7a16ac88949a893a57150e7a3242f46b7fec5417ba012bcb2dd
        archive_name=mbedtls-1.3.22-source.tar.gz
        default_url=https://codeload.github.com/Mbed-TLS/mbedtls/tar.gz/refs/tags/mbedtls-1.3.22
        ;;
    *)
        if [ -z "$sha256" ] || [ -z "$url" ]; then
            echo "unlisted $provider version '$version' requires an explicit SHA256 and URL" >&2
            exit 1
        fi
        default_sha256=$sha256
        archive_name=$provider-$version.tar.gz
        ;;
esac
sha256=${sha256:-$default_sha256}
if [ -z "$url" ]; then
    case "$provider" in
        mbedtls) url=https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$version/$archive_name ;;
        polarssl) url=${default_url:-https://codeload.github.com/Mbed-TLS/mbedtls/tar.gz/refs/tags/polarssl-$version} ;;
    esac
fi
case "$profile" in
    posix) ;;
    windows-xp)
        if [ -z "$cross_compile" ]; then
            echo "the windows-xp profile requires CROSS_COMPILE for the selected dependency" >&2
            exit 1
        fi
        # 2.28 and 1.3 use CryptoAPI. Newer native entropy implementations
        # depend on APIs above the XP floor and need a separate native profile.
        case "$provider/$version" in
            mbedtls/2.28.*|polarssl/1.3.*) ;;
            *) echo "windows-xp preparation supports mbedTLS 2.28 or the PolarSSL 1.3 API family" >&2; exit 1 ;;
        esac
        ;;
    *) echo "unsupported dependency profile '$profile'; use posix or windows-xp" >&2; exit 1 ;;
esac

archive=${archive:-${source_cache_dir:-$deps_dir/downloads}/$archive_name}
source_dir=${source_dir:-$deps_dir/src/$provider-$version-$profile}
install_dir=${install_dir:-$deps_dir/$provider-$version}
case "$archive" in /*) ;; *) archive=$(pwd)/$archive ;; esac
case "$source_dir" in /*) ;; *) source_dir=$(pwd)/$source_dir ;; esac
case "$install_dir" in /*) ;; *) install_dir=$(pwd)/$install_dir ;; esac
build_dir=$source_dir.build
mkdir -p "$(dirname "$archive")" "$(dirname "$source_dir")"

if [ ! -f "$archive" ]; then
    if command -v curl >/dev/null 2>&1; then
        curl -L --fail --show-error --retry 4 --retry-all-errors \
            --connect-timeout 20 --output "$archive.tmp" "$url"
    elif command -v wget >/dev/null 2>&1; then
        wget --tries=5 -O "$archive.tmp" "$url"
    else
        echo "dependency preparation requires curl or wget, or an existing ARCHIVE" >&2
        exit 1
    fi
    mv "$archive.tmp" "$archive"
fi
sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    elif command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 "$1" | awk '{print $NF}'
    else
        echo "dependency preparation requires sha256sum, shasum, or openssl" >&2
        exit 1
    fi
}
actual_sha256=$(sha256_file "$archive")
if [ "$actual_sha256" != "$sha256" ]; then
    echo "$provider archive checksum mismatch: expected $sha256, found $actual_sha256" >&2
    exit 1
fi
if [ ! -f "$source_dir/.remote-exec-source-$sha256" ]; then
    if [ -e "$source_dir" ]; then
        echo "source directory '$source_dir' exists without the matching source checksum marker" >&2
        echo "select a fresh SOURCE_DIR for the requested release" >&2
        exit 1
    fi
    mkdir -p "$source_dir.tmp"
    tar -xf "$archive" -C "$source_dir.tmp" --strip-components=1
    mv "$source_dir.tmp" "$source_dir"
    touch "$source_dir/.remote-exec-source-$sha256"
fi

if [ "$provider/$version" = polarssl/1.3.9 ]; then
    # 1.3.9 discards the signature part of offered TLS 1.2 signature/hash
    # pairs, allowing a hash offered for RSA to be selected for ECDSA. Keep
    # the narrow later-version behavior without changing the daemon's PKI.
    script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
    signature_patch=$script_dir/../patches/polarssl-1.3.9-signature-pairs.patch
    patch_hash=$(sha256_file "$signature_patch")
    patch_marker=$source_dir/.remote-exec-signature-pairs-$patch_hash
    if [ ! -f "$patch_marker" ]; then
        patch -d "$source_dir" -p1 < "$signature_patch"
        touch "$patch_marker"
    fi
fi

case "$provider/$version" in
    mbedtls/4.*)
        config=$source_dir/tf-psa-crypto/include/psa/crypto_config.h
        if [ ! -f "$config" ]; then
            echo "mbedTLS 4 requires the complete upstream release bundle including TF-PSA-Crypto" >&2
            exit 1
        fi
        ;;
    mbedtls/3.*) config=$source_dir/include/mbedtls/mbedtls_config.h ;;
    mbedtls/*) config=$source_dir/include/mbedtls/config.h ;;
    polarssl/*) config=$source_dir/include/polarssl/config.h ;;
esac
case "$provider" in mbedtls) prefix=MBEDTLS ;; polarssl) prefix=POLARSSL ;; esac

# Patch the upstream default configuration rather than maintaining an unrelated
# minimal crypto profile. A missing switch fails visibly when upstream changes.
set_config() {
    macro=$1
    enabled=$2
    awk -v macro="$macro" -v enabled="$enabled" '
        $0 ~ "^[[:space:]]*(//[[:space:]]*)?#[[:space:]]*define[[:space:]]+" macro "([[:space:]]|$)" {
            found = 1
            print (enabled ? "#define " : "//#define ") macro
            next
        }
        { print }
        END { if (!found) exit 1 }
    ' "$config" > "$config.tmp" || {
        rm -f "$config.tmp"
        echo "required configuration switch $macro is missing in $config" >&2
        exit 1
    }
    mv "$config.tmp" "$config"
}
set_config "${prefix}_THREADING_C" 1
case "$profile" in
    posix)
        set_config "${prefix}_THREADING_PTHREAD" 1
        set_config "${prefix}_THREADING_ALT" 0
        ;;
    windows-xp)
        set_config "${prefix}_THREADING_PTHREAD" 0
        set_config "${prefix}_THREADING_ALT" 1
        header_dir=$(dirname "$config")
        case "$provider" in mbedtls) mutex_type=mbedtls_threading_mutex_t ;; polarssl) mutex_type=threading_mutex_t ;; esac
        cat > "$header_dir/threading_alt.h" <<EOF_HEADER
#ifndef REMOTE_EXEC_TLS_THREADING_ALT_H
#define REMOTE_EXEC_TLS_THREADING_ALT_H
#define REMOTE_EXEC_CPP_TLS_THREADING_ALT_WIN32 1
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef struct {
    CRITICAL_SECTION mutex;
    int is_valid;
} $mutex_type;
#endif
EOF_HEADER
        ;;
esac

# MinGW headers define _TRUNCATE even when targeting XP's older MSVCRT, which
# does not export vsnprintf_s. Keep the upstream bounded/zero-terminating
# fallback instead of selecting secure CRT solely from that header constant.
if [ "$profile" = windows-xp ] && [ "$provider" = mbedtls ]; then
    platform_source=$source_dir/library/platform.c
    sed 's/^#if defined(_TRUNCATE)$/#if defined(_TRUNCATE) \&\& !defined(__MINGW32__)/' \
        "$platform_source" > "$platform_source.tmp"
    mv "$platform_source.tmp" "$platform_source"
fi

# The first supported 1.3 releases always enter tests/, whose host-side setup
# uses the target OS to choose symlink commands. Honor our disabled-test build
# on those releases too, including when cross-compiling on a POSIX host.
case "$provider/$version" in
    polarssl/1.3.6|polarssl/1.3.7)
        cmake_source=$source_dir/CMakeLists.txt
        sed 's/^[[:space:]]*add_subdirectory(tests)[[:space:]]*$/# Tests disabled for dependency preparation./' \
            "$cmake_source" > "$cmake_source.tmp"
        mv "$cmake_source.tmp" "$cmake_source"
        ;;
esac

# Build statically and install both the headers and native libraries. CMake
# selects TF-PSA-Crypto transitively for the complete 4.x release bundle.
set -- -S "$source_dir" -B "$build_dir" \
    -DCMAKE_INSTALL_PREFIX="$install_dir" -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
    -DUSE_SHARED_POLARSSL_LIBRARY=OFF -DUSE_STATIC_POLARSSL_LIBRARY=ON
if [ "$profile" = windows-xp ]; then
    # These upstream families use MSVCRT's I64 printf formats. Modern MinGW
    # defaults to GNU printf annotations, which reject those formats under the
    # dependency's -Werror build; select its matching native stdio interface.
    set -- "$@" -DCMAKE_SYSTEM_NAME=Windows \
        "-DCMAKE_C_COMPILER=${cross_compile}gcc" \
        "-DCMAKE_CXX_COMPILER=${cross_compile}g++" \
        '-DCMAKE_C_FLAGS=-DWINVER=0x0501 -D_WIN32_WINNT=0x0501 -D__USE_MINGW_ANSI_STDIO=0'
fi
# CMAKE_OPTIONS intentionally follows the conventional space-separated compiler
# flag interface used by the existing OpenSSL preparation target.
"$cmake_command" "$@" $cmake_options
"$cmake_command" --build "$build_dir" --parallel "$jobs"
"$cmake_command" --install "$build_dir"
# 2.0.x installs a misspelled CMake target name and omits libmbedcrypto.
case "$provider/$version" in
    mbedtls/2.0.*)
        mkdir -p "$install_dir/lib"
        for library in mbedcrypto mbedx509 mbedtls; do
            if [ ! -f "$install_dir/lib/lib$library.a" ] \
                && [ -f "$build_dir/library/lib$library.a" ]; then
                cp "$build_dir/library/lib$library.a" "$install_dir/lib/"
            fi
        done
        ;;
esac
mkdir -p "$install_dir/share/licenses/$provider"
for license in LICENSE LICENSE.txt COPYING; do
    if [ -f "$source_dir/$license" ]; then
        cp "$source_dir/$license" "$install_dir/share/licenses/$provider/"
    fi
done
printf '%s\n' "$install_dir"
