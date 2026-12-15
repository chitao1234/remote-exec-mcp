#pragma once

#include "test_file_ops.h"

#include "platform/path_encoding.h"
#include "platform/platform_macro.h"

namespace path_encoding_test {

template <typename Action> inline void rejects(const Action& action) {
    bool rejected = false;
    try {
        action();
    } catch (const path_encoding::Error&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
}

inline void run_basic() {
    using namespace path_encoding;
    TEST_ASSERT_EQ((resolve_codeset("utf8")), ("UTF-8"));
    TEST_ASSERT_EQ((to_native_path("/\xE4\xB8\xAD", "UTF-8")), ("/\xE4\xB8\xAD"));
    TEST_ASSERT_EQ((to_utf8_path("/\xE4\xB8\xAD", "UTF-8")), ("/\xE4\xB8\xAD"));
    rejects([]() { (void)resolve_codeset("missing-codec-name"); });
    rejects([]() { (void)resolve_codeset("UTF-16LE"); });
    rejects([]() { (void)to_native_path("\xFF", "UTF-8"); });
    rejects([]() { (void)to_utf8_path("\xFF", "UTF-8"); });
    rejects([]() { (void)to_native_path(std::string("one\0two", 7U), "UTF-8"); });
    rejects([]() { (void)component_to_native("one/two", "UTF-8"); });
#if !defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) || !defined(REMOTE_EXEC_CPP_HAS_POSIX_ICONV)
    rejects([]() { (void)resolve_codeset("GBK"); });
#endif
}

} // namespace path_encoding_test

#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && defined(REMOTE_EXEC_CPP_HAS_POSIX_ICONV)
#include <clocale>
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_LOCALE_CODESET
#include <cstdlib>
#include <locale.h>
#endif

#include "patch/patch_engine.h"
#include "policy/file_ops.h"
#include "rpc/file_request_utils.h"

namespace path_encoding_test {

inline bool supported(const char* codeset) {
    try {
        return path_encoding::resolve_codeset(codeset) == codeset;
    } catch (const path_encoding::Error&) {
        return false;
    }
}

inline void run(const test_fs::path& root) {
    using namespace path_encoding;
    const std::string original_locale = std::setlocale(LC_CTYPE, nullptr);
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_LOCALE_CODESET
    // This test executable is single-threaded. Environment selection must not
    // require changing the process-global C locale used by other subsystems.
    const char* previous = std::getenv("LC_ALL");
    const bool had_locale = previous != nullptr;
    const std::string saved_locale = previous ? previous : "";
    TEST_ASSERT_EQ((::setenv("LC_ALL", "C", 1)), (0));
    TEST_ASSERT_EQ((resolve_codeset("")), ("UTF-8"));
    for (const char* candidate : {"zh_CN.GBK", "zh_CN.gbk"}) {
        if (!supported("GBK"))
            break;
        locale_t locale = newlocale(LC_CTYPE_MASK, candidate, static_cast<locale_t>(nullptr));
        if (!locale)
            continue;
        freelocale(locale);
        TEST_ASSERT_EQ((::setenv("LC_ALL", candidate, 1)), (0));
        TEST_ASSERT_EQ((to_native_path("\xE4\xB8\xAD", resolve_codeset(""))), ("\xD6\xD0"));
        break;
    }
    if (had_locale)
        TEST_ASSERT_EQ((::setenv("LC_ALL", saved_locale.c_str(), 1)), (0));
    else
        TEST_ASSERT_EQ((::unsetenv("LC_ALL")), (0));
#endif
    const struct {
        const char* codeset;
        const char* native;
        const char* utf8;
    } samples[] = {
        {"GBK", "\xD6\xD0\xCE\xC4.txt", "\xE4\xB8\xAD\xE6\x96\x87.txt"},
        {"EUC-JP", "\xC6\xFC\xCB\xDC.txt", "\xE6\x97\xA5\xE6\x9C\xAC.txt"},
        {"CP932", "\x95\x5C.txt", "\xE8\xA1\xA8.txt"},
        {"ISO-2022-JP", "\x1B$BF|K\\\x1B(B.txt", "\xE6\x97\xA5\xE6\x9C\xAC.txt"},
    };
    for (const auto& sample : samples) {
        if (!supported(sample.codeset))
            continue;
        TEST_ASSERT_EQ((component_to_utf8(sample.native, sample.codeset)), (sample.utf8));
        TEST_ASSERT_EQ((component_to_native(sample.utf8, sample.codeset)), (sample.native));
        const std::string native = std::string("/one/") + sample.native + "/../two/";
        const std::string utf8 = std::string("/one/") + sample.utf8 + "/../two/";
        TEST_ASSERT_EQ((to_native_path(utf8, sample.codeset)), (native));
        TEST_ASSERT_EQ((to_utf8_path(native, sample.codeset)), (utf8));
    }
    TEST_ASSERT_EQ((std::string(std::setlocale(LC_CTYPE, nullptr))), (original_locale));

    if (supported("GBK")) {
        // Both byte strings are valid UTF-8 and GBK. The endpoint codeset,
        // rather than a per-name UTF-8 heuristic, determines their meaning.
        TEST_ASSERT_EQ((component_to_utf8("\xC2\xA3", "GBK")), ("\xE6\x8B\xA2"));
        rejects([]() { (void)to_utf8_path("\xD6", "GBK"); });
        rejects([]() { (void)to_native_path("\xF0\x9F\x98\x80", "GBK"); });
        rejects([]() { (void)component_to_native("one/two", "GBK"); });
        rejects([]() { (void)component_to_native(std::string("one\0two", 7U), "GBK"); });
        std::string repeated;
        for (unsigned i = 0U; i < 512U; ++i)
            repeated += "\xE4\xB8\xAD";
        TEST_ASSERT_EQ((to_utf8_path(to_native_path(repeated, "GBK"), "GBK")), (repeated));

        const std::string directory = (root / "native-codec").string();
        test_fs::create_directories(test_fs::path::physical(directory));
        const auto native_file = test_fs::path::physical(directory + "/\xD6\xD0.txt");
        errno = 0;
        FILE* probe = test_fs::open_file(native_file, "wb");
        if (probe == nullptr) {
            if (errno == EILSEQ || errno == EINVAL) {
                std::fprintf(
                    stderr,
                    "[ SKIPPED ] native filename conversion filesystem checks "
                    "(filesystem rejects non-UTF-8 filenames)\n"
                );
                return;
            }
            TEST_FAIL_MESSAGE("unable to probe native non-UTF-8 filename support");
        }
        TEST_ASSERT_EQ((std::fclose(probe)), (0));
        TEST_ASSERT_EQ((std::remove(native_file.c_str())), (0));
        const std::string empty;
        PathResolutionContext paths(directory, empty, nullptr, "GBK");
        FileWriteRequestSpec write;
        write.path = "\xE4\xB8\xAD.txt";
        write.content = "before\n";
        write.max_bytes = 1024U;
        TEST_ASSERT(write_file_text(paths, TextDecodeSettings(), write).created);
        TEST_ASSERT_EQ((test_fs::read_file_bytes(native_file)), (write.content));
        FileReadRequestSpec read;
        read.path = write.path;
        read.has_offset = false;
        read.offset = 0U;
        read.limit = 10U;
        read.max_bytes = 1024U;
        TEST_ASSERT_NE(
            (read_file_text(paths, TextDecodeSettings(), read).output.find("before")),
            (std::string::npos)
        );
        FileEditRequestSpec edit;
        edit.path = write.path;
        edit.old_string = "before";
        edit.new_string = "after";
        edit.replace_all = false;
        edit.max_bytes = 1024U;
        TEST_ASSERT_EQ((edit_file_text(paths, TextDecodeSettings(), edit).replacements), (1U));
        TEST_ASSERT_EQ((test_fs::read_file_bytes(native_file)), ("after\n"));

        const auto outside = root / "outside-codec";
        test_fs::create_directories(outside);
        test_fs::write_file_bytes(outside / "secret", "outside");
        const auto link = test_fs::path::physical(directory + "/\xC1\xB4\xBD\xD3");
        test_fs::create_symlink(outside, link);
        FilesystemSandbox policy;
        policy.read.allow.push_back(directory);
        const auto compiled = compile_filesystem_sandbox(policy, "GBK");
        const PathResolutionContext restricted(directory, empty, &compiled, "GBK");
        const PathAuthority authority(restricted);
        bool denied = false;
        try {
            (void)authority.resolve("\xE9\x93\xBE\xE6\x8E\xA5/secret", SANDBOX_READ);
        } catch (const SandboxError&) {
            denied = true;
        }
        TEST_ASSERT(denied);
        std::map<std::string, std::string> cache;
        denied = false;
        try {
            authority.authorize_cached(link.string() + "/secret", SANDBOX_READ, &cache);
        } catch (const SandboxError&) {
            denied = true;
        }
        TEST_ASSERT(denied);
    }
    if (supported("CP932")) {
        // The native name contains 0x5C as a trail byte. Patch syntax remains
        // UTF-8 until PathAuthority converts the final parsed path.
        const std::string directory = (root / "patch-codec").string();
        test_fs::create_directories(test_fs::path::physical(directory));
        const std::string empty;
        const PathResolutionContext paths(directory, empty, nullptr, "CP932");
        const PathAuthority authority(paths);
        const auto result = apply_patch(
            directory,
            "*** Begin Patch\n*** Add File: \xE8\xA1\xA8.txt\n+contents\n*** End Patch\n",
            &authority
        );
        TEST_ASSERT_EQ((result.updated_paths.size()), (1U));
        TEST_ASSERT_EQ(
            (test_fs::read_file_bytes(test_fs::path::physical(directory + "/\x95\x5C.txt"))),
            ("contents\n")
        );
    }
    if (supported("SHIFT_JIS")) {
        // U+005C and U+00A5 share a legacy byte on this conversion. Only the
        // spelling which decodes back to itself may become a native filename.
        bool exact_backslash = false;
        try {
            const auto native = component_to_native("\\", "SHIFT_JIS");
            exact_backslash = component_to_utf8(native, "SHIFT_JIS") == "\\";
        } catch (const path_encoding::Error&) {
        }
        if (!exact_backslash)
            rejects([]() { (void)component_to_native("\\", "SHIFT_JIS"); });
    }
}

} // namespace path_encoding_test
#endif
