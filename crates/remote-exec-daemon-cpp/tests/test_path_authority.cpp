#include "platform/platform_macro.h"
#include <cstdio>
#include <map>
#include <string>

#include "policy/path_authority.h"
#include "test_assert.h"
#include "test_filesystem.h"
#include "test_path_encoding.h"

namespace fs = test_fs;

namespace {

fs::path make_test_root() {
    const fs::path root = fs::unique_test_root("remote-exec-cpp-path-authority-test");
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

std::string read_all(const ScopedFile& file) {
    std::string text;
    char buffer[64];
    while (true) {
        const std::size_t received = std::fread(buffer, 1, sizeof(buffer), file.get());
        if (received > 0U) {
            text.append(buffer, received);
        }
        if (received < sizeof(buffer)) {
            break;
        }
    }
    return text;
}

} // namespace

int main() {
    TEST_SUITE("path-authority");
    path_encoding_test::run_basic();
    const fs::path root = make_test_root();
    const std::string default_workdir = root.string();
    const std::string empty_root;
    const PathResolutionContext context(default_workdir, empty_root, nullptr);
    const PathAuthority authority(context);

    const std::string source = authority.resolve("nested/one.txt", SANDBOX_WRITE);
    {
        ScopedFile output = authority.open_write(source, true);
        TEST_ASSERT(output.valid());
        TEST_ASSERT_EQ((std::fwrite("hello", 1, 5, output.get())), (5U));
        TEST_ASSERT_EQ((output.close()), (0));
    }

    path_utils::PathMetadata metadata;
    TEST_ASSERT(authority.stat(source, &metadata));
    TEST_ASSERT(metadata.is_regular_file);
    TEST_ASSERT_EQ((metadata.size), (5U));
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    TEST_ASSERT(!metadata.has_mode_bits);
    TEST_ASSERT(authority.stat(root.string(), &metadata));
    TEST_ASSERT(metadata.is_directory);
    TEST_ASSERT(!metadata.has_mode_bits);
    TEST_ASSERT(path_utils::set_path_mode(root.string(), 0444U));
    TEST_ASSERT(authority.stat(root.string(), &metadata));
    TEST_ASSERT(!metadata.has_mode_bits);
    TEST_ASSERT(path_utils::set_path_mode(root.string(), 0666U));
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_ASSERT(metadata.has_mode_bits);
#endif

    {
        ScopedFile input = authority.open_read(source);
        TEST_ASSERT(input.valid());
        TEST_ASSERT_EQ((read_all(input)), ("hello"));
    }

    const std::string destination = authority.resolve("nested/two.txt", SANDBOX_WRITE);
    TEST_ASSERT(authority.rename(source, destination));
    TEST_ASSERT(!authority.open_read(source).valid());
    TEST_ASSERT(authority.stat(destination, &metadata));
    TEST_ASSERT_EQ((metadata.size), (5U));
    TEST_ASSERT(authority.remove(destination));
    TEST_ASSERT(!authority.stat(destination, &metadata));

    FilesystemSandbox sandbox;
    sandbox.write.allow.push_back((root / "allowed").string());
    const CompiledFilesystemSandbox compiled = compile_filesystem_sandbox(sandbox);
    const PathResolutionContext sandboxed_context(default_workdir, empty_root, &compiled);
    const PathAuthority sandboxed(sandboxed_context);
    bool denied = false;
    try {
        (void)sandboxed.resolve("../escape.txt", SANDBOX_WRITE);
    } catch (const SandboxError&) {
        denied = true;
    }
    TEST_ASSERT(denied);

    const fs::path allowed = root / "allowed";
    fs::create_directories(allowed / ".git");
    fs::write_file_bytes(allowed / "ok.txt", "ok");
    fs::write_file_bytes(allowed / ".git" / "config", "secret");
    FilesystemSandbox write_sandbox;
    write_sandbox.write.allow.push_back(allowed.string());
    write_sandbox.write.deny.push_back((allowed / ".git").string());
    const CompiledFilesystemSandbox compiled_write = compile_filesystem_sandbox(write_sandbox);
    const PathResolutionContext cached_context(default_workdir, empty_root, &compiled_write);
    const PathAuthority cached_authority(cached_context);
    std::map<std::string, std::string> cache;
    (
        void
    )cached_authority.resolve_cached_from(default_workdir, "allowed/ok.txt", SANDBOX_WRITE, &cache);
    bool denied_child = false;
    try {
        (void)cached_authority.resolve_cached_from(
            default_workdir,
            fs::name_string("allowed/.git/config"),
            SANDBOX_WRITE,
            &cache
        );
    } catch (const SandboxError&) {
        denied_child = true;
    }
    TEST_ASSERT(denied_child);

    const std::string nul_path =
        (allowed / "ok.txt").string() + std::string("\0/../", 5) + "outside.txt";
    bool denied_nul = false;
    try {
        (void)sandboxed.resolve(nul_path, SANDBOX_READ);
    } catch (const SandboxError&) {
        denied_nul = true;
    }
    TEST_ASSERT(denied_nul);

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    const fs::path outside = root / "outside";
    fs::create_directories(outside / "child");
    fs::write_file_bytes(outside / "secret", "outside");
    fs::create_symlink("../outside/child", allowed / "link");
    bool denied_symlink_parent = false;
    try {
        (void)cached_authority.resolve("allowed/link/../secret", SANDBOX_WRITE);
    } catch (const SandboxError&) {
        denied_symlink_parent = true;
    }
    TEST_ASSERT(denied_symlink_parent);
#endif

#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && defined(REMOTE_EXEC_CPP_HAS_POSIX_ICONV)
    path_encoding_test::run(root);
#endif

    fs::remove_all(root);
    return 0;
}
