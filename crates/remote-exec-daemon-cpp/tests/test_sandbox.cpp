#include "platform/platform_macro.h"
#include "test_assert.h"
#include <algorithm>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "platform/host_path.h"
#include "platform/path_utils.h"
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "../src/transfer/transfer_glob.h"
#include "policy/filesystem_sandbox.h"
#include "policy/path_authority.h"
#include "policy/path_compare.h"
#include "rpc/rpc_failures.h"
#include "runtime/start_gate.h"
#include "test_contract_fixtures.h"
#include "test_filesystem.h"
#include "transfer/transfer_stream.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include <windows.h>

#include "platform/win32_utf8.h"
#endif

namespace fs = test_fs;

namespace {

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
bool ansi_represents_wide(const wchar_t* text) {
    BOOL used_default = FALSE;
    const int length = WideCharToMultiByte(CP_ACP, 0, text, -1, nullptr, 0, nullptr, &used_default);
    return length > 0 && used_default == FALSE;
}
#endif

bool ansi_represents_paths(const std::wstring* paths, std::size_t count) {
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    for (std::size_t i = 0; i < count; ++i) {
        if (!ansi_represents_wide(paths[i].c_str())) {
            return false;
        }
    }
#else
    (void)paths;
    (void)count;
#endif
    return true;
}

void assert_unicode_path_case_folding() {
    const std::wstring upper = L"C:\\R\u00C9SUM\u00C9\\\u00C4rger.txt";
    const std::wstring lower = L"c:/r\u00E9sum\u00E9/\u00E4rger.TXT";
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    // The ANSI Win9x path API is limited to the active code page. Do not
    // assume Western accented characters are representable there (for
    // example, a CP936 host maps them through a lossy fallback).
    if (!ansi_represents_wide(upper.c_str()) || !ansi_represents_wide(lower.c_str())) {
        return;
    }
#endif
    TEST_ASSERT(
        host_path_equal(win32_utf8::utf8_from_wide(upper), win32_utf8::utf8_from_wide(lower))
    );
}

void test_concurrent_first_path_comparison() {
    StartGate start;
    std::vector<std::thread> workers;
    for (unsigned int i = 0; i < 8U; ++i) {
        workers.push_back(std::thread([&start]() {
            TEST_ASSERT(start.wait());
            for (unsigned int iteration = 0; iteration < 100U; ++iteration) {
                TEST_ASSERT(host_path_equal("C:/Work/File.txt", "c:\\work\\FILE.TXT"));
                TEST_ASSERT(!host_path_equal("C:/Work/File.txt", "c:\\work\\other.txt"));
                TEST_ASSERT(host_path_has_prefix("C:/Work/File.txt", "c:\\WORK"));
            }
        }));
    }
    start.release();
    for (std::size_t i = 0; i < workers.size(); ++i) {
        workers[i].join();
    }
}
#endif

void test_native_path_roots() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    TEST_ASSERT_EQ((path_utils::parent_directory("C:\\file")), ("C:\\"));
    TEST_ASSERT_EQ((path_utils::parent_directory("C:/dir/file/")), ("C:/dir"));
    TEST_ASSERT(path_utils::parent_directory("C:\\").empty());
    TEST_ASSERT(path_utils::leaf_name("C:\\").empty());
    TEST_ASSERT_EQ((path_utils::leaf_name("C:\\file")), ("file"));
    TEST_ASSERT(!path_utils::is_absolute_path("C:file"));
    TEST_ASSERT(!path_utils::is_absolute_path("\\file"));
    TEST_ASSERT(!path_utils::is_absolute_path("/c/file"));
    path_utils::AbsolutePathPrefix prefix;
    TEST_ASSERT(path_utils::parse_absolute_path_prefix("//server/share/dir/file", &prefix));
    TEST_ASSERT_EQ((prefix.value), ("\\\\server\\share\\"));
    TEST_ASSERT(prefix.start == std::string("//server/share/").size());
    TEST_ASSERT(path_utils::parent_directory("//server/share/file") == prefix.value);
    TEST_ASSERT(path_utils::parent_directory("//server/share").empty());
    TEST_ASSERT(path_utils::parent_directory("//server/share/").empty());
    TEST_ASSERT(path_utils::leaf_name("//server/share").empty());
    TEST_ASSERT(!path_utils::is_absolute_path("//server"));
    TEST_ASSERT(!path_utils::is_absolute_path("//server/"));
    TEST_ASSERT(
        path_utils::lexical_normalize("//server/share/../file") == "\\\\server\\share\\file"
    );
    TEST_ASSERT(
        path_utils::lexical_normalize("//server/share/a/../../file") == "\\\\server\\share\\file"
    );
    TEST_ASSERT_EQ((path_utils::lexical_normalize("C:/a/../../file")), ("C:\\file"));
    TEST_ASSERT(path_utils::parse_absolute_path_prefix("\\\\?\\UNC\\server\\share\\dir", &prefix));
    TEST_ASSERT_EQ((prefix.value), ("\\\\?\\UNC\\server\\share\\"));
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    TEST_ASSERT_EQ((path_utils::parent_directory("/file")), ("/"));
    TEST_ASSERT(path_utils::parent_directory("/").empty());
    TEST_ASSERT_EQ((path_utils::leaf_name("/dir/a\\b")), ("a\\b"));
    TEST_ASSERT_EQ((path_utils::parent_directory("/dir/a\\b")), ("/dir"));
#endif
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
class ScopedCurrentDirectory {
public:
    explicit ScopedCurrentDirectory(const std::string& path) {
        remote_exec_win32::NativeChar saved[32768];
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
        const DWORD size = GetCurrentDirectoryA(32768U, saved);
#else
        const DWORD size = GetCurrentDirectoryW(32768U, saved);
#endif
        TEST_ASSERT(size > 0U && size < 32768U);
        saved_.assign(saved, size);
        const auto native = fs::native_from_utf8(path);
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
        TEST_ASSERT(SetCurrentDirectoryA(native.c_str()));
#else
        TEST_ASSERT(SetCurrentDirectoryW(native.c_str()));
#endif
    }
    ~ScopedCurrentDirectory() {
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
        (void)SetCurrentDirectoryA(saved_.c_str());
#else
        (void)SetCurrentDirectoryW(saved_.c_str());
#endif
    }

private:
    remote_exec_win32::NativeString saved_;
};

void test_cached_authorization_preserves_drive_root(const fs::path& root) {
    const fs::path allowed = root / "cached-allowed";
    fs::create_directories(allowed);
    const std::string full_allowed = canonicalize_for_sandbox(allowed.string());
    path_utils::AbsolutePathPrefix prefix;
    TEST_ASSERT(path_utils::parse_absolute_path_prefix(full_allowed, &prefix));
    if (prefix.value.size() != 3U || prefix.value[1] != ':')
        return; // UNC shares have no drive-relative current-directory state.
    const std::string leaf =
        "remote-exec-root-authority-" + std::to_string(GetCurrentProcessId()) + ".tmp";
    const std::string root_file = path_utils::join_path(prefix.value, leaf);
    TEST_ASSERT(!fs::exists(root_file));
    FilesystemSandbox sandbox;
    sandbox.read.allow.push_back(full_allowed);
    sandbox.write.allow.push_back(full_allowed);
    const auto compiled = compile_filesystem_sandbox(sandbox);
    const std::string empty_root;
    const PathResolutionContext context(full_allowed, empty_root, &compiled);
    const PathAuthority authority(context);
    std::map<std::string, std::string> cache;
    ScopedCurrentDirectory current(full_allowed);
    auto rejected = [&](SandboxAccess access) {
        try {
            (void)authority.resolve_cached_from(full_allowed, root_file, access, &cache);
            return false;
        } catch (const SandboxError&) {
            return true;
        }
    };
    // Missing leaves exercise the same Win32 drive-relative parent resolution
    // without requiring permission to create files in the drive root.
    TEST_ASSERT(rejected(SANDBOX_WRITE));
    ScopedFile file(path_utils::open_file(root_file, "wb"));
    if (file.valid()) {
        TEST_ASSERT_EQ((std::fwrite("outside", 1U, 7U, file.get())), (7U));
        TEST_ASSERT_EQ((file.close()), (0));
        TEST_ASSERT(rejected(SANDBOX_READ));
        TEST_ASSERT(path_utils::remove_path(root_file));
    }
    // Ordinary children retain the cached-parent fast path.
    const std::string inside = path_utils::join_path(full_allowed, "new.txt");
    TEST_ASSERT_EQ(
        (authority.resolve_cached_from(full_allowed, inside, SANDBOX_WRITE, &cache)),
        (inside)
    );
    TEST_ASSERT(!cache.empty());
}
#endif

fs::path make_test_root() {
    const fs::path root = fs::unique_test_root("remote-exec-cpp-sandbox-test");
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

bool path_text_supported(const std::string& utf8) {
#if defined(REMOTE_EXEC_CPP_PLATFORM_WIN32) && defined(REMOTE_EXEC_CPP_WINDOWS_ANSI_API)
    try {
        return ansi_represents_wide(win32_utf8::wide_from_utf8(utf8).c_str());
    } catch (const std::exception&) {
        return false;
    }
#else
    (void)utf8;
    return true;
#endif
}

bool denied(
    const CompiledFilesystemSandbox* sandbox,
    SandboxAccess access,
    const std::string& path
) {
    try {
        authorize_path(sandbox, access, path);
        return false;
    } catch (const SandboxError&) {
        return true;
    }
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
std::string short_path_for_test(const fs::path& path) {
    std::string full = path.string();
    std::replace(full.begin(), full.end(), '/', '\\');

    std::string root;
    std::string rest = full;
    if (rest.size() >= 2U && rest[1] == ':') {
        root = rest.substr(0U, 2U);
        rest = rest.substr(2U);
        if (!rest.empty() && rest[0] == '\\') {
            root += '\\';
            rest = rest.substr(1U);
        }
    } else if (rest.size() >= 2U && rest[0] == '\\' && rest[1] == '\\') {
        const std::size_t server_end = rest.find('\\', 2U);
        if (server_end != std::string::npos) {
            const std::size_t share_end = rest.find('\\', server_end + 1U);
            if (share_end == std::string::npos) {
                root = rest + "\\";
                rest.clear();
            } else {
                root = rest.substr(0U, share_end + 1U);
                rest = rest.substr(share_end + 1U);
            }
        }
    } else if (!rest.empty() && rest[0] == '\\') {
        root = "\\";
        rest = rest.substr(1U);
    }

    std::string current = root;
    std::size_t start = 0U;
    while (start <= rest.size()) {
        const std::size_t end = rest.find('\\', start);
        const std::string component =
            rest.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!component.empty()) {
            std::string candidate = current;
            if (!candidate.empty() && candidate[candidate.size() - 1U] != '\\') {
                candidate += '\\';
            }
            candidate += component;
            const remote_exec_win32::NativeString native = test_fs::native_from_utf8(candidate);
            remote_exec_win32::NativeFindData data;
            HANDLE find = remote_exec_win32::find_first_file_native(native.c_str(), &data);
            std::string short_component = component;
            if (find != INVALID_HANDLE_VALUE) {
                FindClose(find);
                if (data.cAlternateFileName[0] != 0) {
                    short_component = remote_exec_win32::utf8_from_native(
                        data.cAlternateFileName,
                        "cAlternateName"
                    );
                }
            }
            std::string base = current;
            if (!base.empty() && base[base.size() - 1U] != '\\') {
                base += '\\';
            }
            current = base + short_component;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    return current;
}

bool distinct_short_path_for_test(const fs::path& path, std::string* short_path) {
    *short_path = short_path_for_test(path);
    return !short_path->empty() && !host_path_equal(*short_path, path.string());
}
#endif

std::string host_platform_label() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    return "windows";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    return "posix";
#endif
}

SandboxAccess access_for_label(const std::string& label) {
    if (label == "exec_cwd") {
        return SANDBOX_EXEC_CWD;
    }
    if (label == "read") {
        return SANDBOX_READ;
    }
    if (label == "write") {
        return SANDBOX_WRITE;
    }
    throw std::runtime_error("unknown sandbox access `" + label + "`");
}

void assign_sandbox_list(
    FilesystemSandbox* sandbox,
    SandboxAccess access,
    const SandboxPathList& list
) {
    switch (access) {
    case SANDBOX_EXEC_CWD:
        sandbox->exec_cwd = list;
        return;
    case SANDBOX_READ:
        sandbox->read = list;
        return;
    case SANDBOX_WRITE:
        sandbox->write = list;
        return;
    }
}

FilesystemSandbox sandbox_for_case(const Json& case_json, const fs::path& root) {
    SandboxPathList list;
    const Json& allow = case_json.at("allow");
    if (!allow.is_null()) {
        list.allow_present = true;
        for (Json::const_iterator it = allow.begin(); it != allow.end(); ++it) {
            list.allow.push_back(test_contract::apply_template(it->get<std::string>(), root));
        }
    }
    const Json& deny = case_json.at("deny");
    for (Json::const_iterator it = deny.begin(); it != deny.end(); ++it) {
        list.deny.push_back(test_contract::apply_template(it->get<std::string>(), root));
    }

    FilesystemSandbox sandbox;
    assign_sandbox_list(
        &sandbox,
        access_for_label(case_json.at("access").get<std::string>()),
        list
    );
    return sandbox;
}

void run_shared_path_policy_cases() {
    const Json& cases = test_contract::path_policy_cases();
    const std::string host = host_platform_label();

    const Json& absolute_cases = cases.at("is_absolute");
    for (Json::const_iterator it = absolute_cases.begin(); it != absolute_cases.end(); ++it) {
        if (it->at("style") != host)
            continue;
        std::string resolved;
        TEST_ASSERT_EQ(
            (host_path::resolve_absolute_input(it->at("raw").get<std::string>(), "", &resolved)),
            (it->at("expected").get<bool>())
        );
    }

    const Json& normalize_cases = cases.at("normalize_for_system");
    for (Json::const_iterator it = normalize_cases.begin(); it != normalize_cases.end(); ++it) {
        if (it->at("style") != host)
            continue;
        TEST_ASSERT_EQ(
            (host_path::normalize_input(it->at("raw").get<std::string>())),
            (it->at("expected").get<std::string>())
        );
    }

    const Json& syntax_cases = cases.at("syntax_eq");
    for (Json::const_iterator it = syntax_cases.begin(); it != syntax_cases.end(); ++it) {
        if (it->at("style") != host)
            continue;
        TEST_ASSERT_EQ(
            ((host_path::normalize_input(it->at("left").get<std::string>())
              == host_path::normalize_input(it->at("right").get<std::string>()))),
            (it->at("expected").get<bool>())
        );
    }

    const Json& join_cases = cases.at("join");
    for (Json::const_iterator it = join_cases.begin(); it != join_cases.end(); ++it) {
        if (it->at("style") != host)
            continue;
        TEST_ASSERT_EQ(
            (host_path::resolve_input(
                it->at("base").get<std::string>(),
                it->at("child").get<std::string>(),
                ""
            )),
            (it->at("expected").get<std::string>())
        );
    }

    const Json& basename_cases = cases.at("basename");
    for (Json::const_iterator it = basename_cases.begin(); it != basename_cases.end(); ++it) {
        if (it->at("style") != host)
            continue;
        const auto basename =
            path_utils::leaf_name(host_path::normalize_input(it->at("raw").get<std::string>()));
        if (it->at("expected").is_null()) {
            TEST_ASSERT(basename.empty());
        } else {
            TEST_ASSERT_EQ((basename), (it->at("expected").get<std::string>()));
        }
    }
}

void run_shared_path_compare_cases() {
    const Json& cases = test_contract::path_compare_cases();
    const std::string platform = host_platform_label();

    const Json& equal_cases = cases.at("path_eq");
    for (Json::const_iterator it = equal_cases.begin(); it != equal_cases.end(); ++it) {
        if (it->at("platform").get<std::string>() != platform) {
            continue;
        }
        const std::string left = it->at("left").get<std::string>();
        const std::string right = it->at("right").get<std::string>();
        if (!path_text_supported(left) || !path_text_supported(right)) {
            continue;
        }
        TEST_ASSERT_EQ((host_path_equal(left, right)), (it->at("expected").get<bool>()));
    }

    const Json& prefix_cases = cases.at("path_has_prefix");
    for (Json::const_iterator it = prefix_cases.begin(); it != prefix_cases.end(); ++it) {
        if (it->at("platform").get<std::string>() != platform) {
            continue;
        }
        const std::string path = it->at("path").get<std::string>();
        const std::string prefix = it->at("prefix").get<std::string>();
        if (!path_text_supported(path) || !path_text_supported(prefix)) {
            continue;
        }
        TEST_ASSERT_EQ((host_path_has_prefix(path, prefix)), (it->at("expected").get<bool>()));
    }

    const Json& within_cases = cases.at("path_is_within");
    for (Json::const_iterator it = within_cases.begin(); it != within_cases.end(); ++it) {
        if (it->at("platform").get<std::string>() != platform) {
            continue;
        }
        const std::string path = it->at("path").get<std::string>();
        const std::string root = it->at("root").get<std::string>();
        if (!path_text_supported(path) || !path_text_supported(root)) {
            continue;
        }
        TEST_ASSERT_EQ((host_path_is_within(path, root)), (it->at("expected").get<bool>()));
    }
}

void run_shared_sandbox_cases() {
    const Json& cases = test_contract::sandbox_cases();

    const Json& compile_cases = cases.at("compile");
    for (Json::const_iterator it = compile_cases.begin(); it != compile_cases.end(); ++it) {
        const fs::path root = make_test_root();
        test_contract::apply_setup(root, it->contains("setup") ? it->at("setup") : Json());
        const FilesystemSandbox sandbox = sandbox_for_case(*it, root);
        const std::string expected = it->at("expected").get<std::string>();

        if (expected == "ok") {
            (void)compile_filesystem_sandbox(sandbox);
            continue;
        }

        bool failed = false;
        try {
            (void)compile_filesystem_sandbox(sandbox);
        } catch (const SandboxError& ex) {
            failed = true;
            if (it->contains("expected_message_fragment")) {
                TEST_ASSERT_NE(
                    (std::string(ex.what()).find(
                        it->at("expected_message_fragment").get<std::string>()
                    )),
                    (std::string::npos)
                );
            }
        }
        TEST_ASSERT(failed);
    }

    const Json& authorize_cases = cases.at("authorize");
    for (Json::const_iterator it = authorize_cases.begin(); it != authorize_cases.end(); ++it) {
        if (!test_contract::case_applies_to_host(*it)) {
            continue;
        }

        const fs::path root = make_test_root();
        test_contract::apply_setup(root, it->contains("setup") ? it->at("setup") : Json());
        const FilesystemSandbox sandbox = sandbox_for_case(*it, root);
        const CompiledFilesystemSandbox compiled = compile_filesystem_sandbox(sandbox);
        const std::string path =
            test_contract::apply_template(it->at("path").get<std::string>(), root);
        const SandboxAccess access = access_for_label(it->at("access").get<std::string>());
        const std::string expected = it->at("expected").get<std::string>();

        if (expected == "allow") {
            authorize_path(&compiled, access, path);
            continue;
        }

        bool failed = false;
        try {
            authorize_path(&compiled, access, path);
        } catch (const SandboxError& ex) {
            failed = true;
            if (it->contains("expected_message_fragment")) {
                TEST_ASSERT_NE(
                    (std::string(ex.what()).find(
                        it->at("expected_message_fragment").get<std::string>()
                    )),
                    (std::string::npos)
                );
            }
        }
        TEST_ASSERT(failed);
    }
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
void run_windows_short_alias_sandbox_cases() {
    if (fs::current_name_profile() == fs::name_profile::dos83)
        return;
    const fs::path root = make_test_root();
    const fs::path allowed = root / "Eight Three Allowed Directory";
    const fs::path public_root = allowed / "Eight Three Public Directory";
    const fs::path denied_root = allowed / "Eight Three Denied Directory";
    fs::create_directories(public_root);
    fs::create_directories(denied_root);
    fs::write_file_bytes(public_root / "ok.txt", "ok");
    fs::write_file_bytes(denied_root / "key.txt", "secret");

    std::string short_allowed;
    if (!distinct_short_path_for_test(allowed, &short_allowed)) {
        return;
    }

    FilesystemSandbox long_rule_sandbox;
    long_rule_sandbox.read.allow.push_back(allowed.string());
    long_rule_sandbox.read.deny.push_back(denied_root.string());
    const CompiledFilesystemSandbox long_rule_compiled =
        compile_filesystem_sandbox(long_rule_sandbox);
    authorize_path(
        &long_rule_compiled,
        SANDBOX_READ,
        short_allowed + "\\Eight Three Public Directory\\ok.txt"
    );
    authorize_path(
        &long_rule_compiled,
        SANDBOX_READ,
        short_allowed + "\\Eight Three Public Directory\\new.txt"
    );
    TEST_ASSERT(denied(
        &long_rule_compiled,
        SANDBOX_READ,
        short_allowed + "\\Eight Three Denied Directory\\key.txt"
    ));
    TEST_ASSERT(denied(
        &long_rule_compiled,
        SANDBOX_READ,
        short_allowed + "\\Eight Three Denied Directory\\new.txt"
    ));

    std::string short_denied;
    const std::string denied_rule = distinct_short_path_for_test(denied_root, &short_denied)
                                        ? short_denied
                                        : short_allowed + "\\Eight Three Denied Directory";
    TEST_ASSERT(denied(&long_rule_compiled, SANDBOX_READ, denied_rule + "\\key.txt"));
    TEST_ASSERT(denied(&long_rule_compiled, SANDBOX_READ, denied_rule + "\\new.txt"));

    FilesystemSandbox short_rule_sandbox;
    short_rule_sandbox.read.allow.push_back(short_allowed);
    short_rule_sandbox.read.deny.push_back(denied_rule);
    const CompiledFilesystemSandbox short_rule_compiled =
        compile_filesystem_sandbox(short_rule_sandbox);
    authorize_path(&short_rule_compiled, SANDBOX_READ, (public_root / "ok.txt").string());
    authorize_path(&short_rule_compiled, SANDBOX_READ, (public_root / "new.txt").string());
    TEST_ASSERT(denied(&short_rule_compiled, SANDBOX_READ, (denied_root / "key.txt").string()));
    TEST_ASSERT(denied(&short_rule_compiled, SANDBOX_READ, (denied_root / "new.txt").string()));
}
#endif

remote_exec::wire::ImportOpen transfer_destination(
    const fs::path& destination,
    remote_exec::wire::RootKind kind = remote_exec::wire::RootKind::Directory
) {
    remote_exec::wire::ImportOpen request;
    request.destination = destination.string();
    request.mode = remote_exec::wire::TransferMode::Exact;
    request.overwrite = remote_exec::wire::TransferOverwrite::Replace;
    request.create_parent = true;
    request.source_endpoint_id = "another-instance";
    remote_exec::wire::Root source;
    source.name = "source";
    source.kind = kind;
    request.roots.push_back(source);
    return request;
}

void transfer_entry(
    transfer_stream::ImportWriter& writer,
    remote_exec::wire::EntryKind kind,
    const std::string& relative,
    const std::string& data = std::string(),
    bool map_name = true
) {
    remote_exec::wire::EntryStart entry;
    entry.kind = kind;
    entry.rel_path = map_name ? test_fs::name_string(relative) : relative;
    entry.size = data.size();
    writer.begin_entry(entry);
    if (!data.empty())
        writer.data(std::vector<std::uint8_t>(data.begin(), data.end()));
    writer.end_entry();
}

void run_transfer_destination_boundary_cases() {
    const fs::path root = fs::unique_test_root("cpp-transfer-destination-boundaries");
    fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    const PathResolutionContext paths(root.string(), "", nullptr);
    const std::string endpoint = "daemon/instance";
    const fs::path source = root / "source.txt";
    fs::write_file_bytes(source, "source must survive");
    remote_exec::wire::ExportOpen export_open;
    export_open.sources.push_back(source.string());
    const auto exported = transfer_stream::prepare_export(config, paths, endpoint, export_open);
    TEST_ASSERT(exported.roots.size() == 1U && exported.roots[0].source_path.has);
    auto request =
        transfer_destination(root / "." / "source.txt", remote_exec::wire::RootKind::File);
    request.roots = exported.roots;
    request.source_endpoint_id = endpoint;
    bool overlap = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request, {}, endpoint);
    } catch (const TransferFailure& error) {
        overlap = error.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists;
    }
    TEST_ASSERT(overlap);
    TEST_ASSERT_EQ((fs::read_file_bytes(source)), ("source must survive"));
    request.roots[0].source_path.has = false;
    bool missing_path = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request, {}, endpoint);
    } catch (const TransferFailure& error) {
        missing_path = error.code == remote_exec::contract::RpcErrorCode::BadRequest;
    }
    TEST_ASSERT(missing_path);
    // A foreign endpoint's spelling is opaque; it may even name a path which
    // does not exist here. Shared storage across instances is outside this guard.
    request.source_endpoint_id = "foreign-instance";
    (void)transfer_stream::prepare_import(config, paths, request, {}, endpoint);

    const fs::path tree = root / "tree";
    fs::create_directories(tree);
    export_open.sources[0] = tree.string();
    const auto exported_tree =
        transfer_stream::prepare_export(config, paths, endpoint, export_open);
    request = transfer_destination(tree / "new-parent" / "copy");
    request.roots = exported_tree.roots;
    request.source_endpoint_id = endpoint;
    overlap = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request, {}, endpoint);
    } catch (const TransferFailure& error) {
        overlap = error.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists;
    }
    TEST_ASSERT(overlap && !fs::exists(tree / "new-parent"));

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    fs::create_symlink(tree.string(), root / "tree-alias");
    request.destination = (root / "tree-alias" / "copy").string();
    overlap = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request, {}, endpoint);
    } catch (const TransferFailure& error) {
        overlap = error.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists;
    }
    TEST_ASSERT(overlap && !fs::exists(tree / "copy"));
    const auto source_alias = root / "source-hardlink";
    TEST_ASSERT_EQ((::link(source.c_str(), source_alias.c_str())), (0));
    request = transfer_destination(source_alias, remote_exec::wire::RootKind::File);
    request.roots = exported.roots;
    request.source_endpoint_id = endpoint;
    overlap = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request, {}, endpoint);
    } catch (const TransferFailure& error) {
        overlap = error.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists
                  && std::string(error.what()).find("identify the same file") != std::string::npos;
    }
    TEST_ASSERT(overlap);
    TEST_ASSERT_EQ((fs::read_file_bytes(source)), ("source must survive"));
    TEST_ASSERT_EQ((fs::read_file_bytes(source_alias)), ("source must survive"));
#endif

    // Existing destination spelling, duplicate detection and stale pruning use
    // the same native entry names. This runs under both POSIX and XP/Wine.
    const fs::path destination = root / "case-destination";
    fs::create_directories(destination);
    fs::write_file_bytes(destination / "FILE.txt", "old");
    const bool insensitive = fs::exists(destination / "file.txt");
    request = transfer_destination(destination);
    const auto plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter writer(plan);
    writer.begin_root(0U, plan.accept.root_plan[0]);
    transfer_entry(writer, remote_exec::wire::EntryKind::Directory, "");
    transfer_entry(writer, remote_exec::wire::EntryKind::File, "file.txt", "new");
    const auto complete = writer.finish();
    TEST_ASSERT_EQ((complete.files), (1U));
    TEST_ASSERT_EQ((fs::read_file_bytes(destination / "file.txt")), ("new"));
    if (!insensitive)
        TEST_ASSERT(!fs::exists(destination / "FILE.txt"));

    const auto duplicate_plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter duplicate(duplicate_plan);
    duplicate.begin_root(0U, duplicate_plan.accept.root_plan[0]);
    transfer_entry(duplicate, remote_exec::wire::EntryKind::Directory, "");
    transfer_entry(duplicate, remote_exec::wire::EntryKind::File, "file.txt", "first");
    bool duplicate_rejected = false;
    try {
        transfer_entry(duplicate, remote_exec::wire::EntryKind::File, "FILE.txt", "second");
    } catch (const TransferFailure& error) {
        duplicate_rejected =
            error.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists;
    }
    TEST_ASSERT_EQ((duplicate_rejected), (insensitive));
    if (insensitive) {
        TEST_ASSERT_EQ(
            (duplicate.abort().destination_state),
            (remote_exec::wire::DestinationState::Partial)
        );
        TEST_ASSERT_EQ((fs::read_file_bytes(destination / "file.txt")), ("first"));
    } else {
        (void)duplicate.finish();
        TEST_ASSERT_EQ((fs::read_file_bytes(destination / "FILE.txt")), ("second"));
    }

    request = transfer_destination(root / "case-roots");
    request.mode = remote_exec::wire::TransferMode::IntoDirectory;
    request.roots[0].name = "ROOT";
    remote_exec::wire::Root second = request.roots[0];
    second.name = "root";
    request.roots.push_back(second);
    const auto root_plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter roots(root_plan);
    roots.begin_root(0U, root_plan.accept.root_plan[0]);
    transfer_entry(roots, remote_exec::wire::EntryKind::Directory, "");
    bool root_alias = false;
    try {
        roots.begin_root(1U, root_plan.accept.root_plan[1]);
    } catch (const TransferFailure& error) {
        root_alias = error.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists;
    }
    TEST_ASSERT_EQ((root_alias), (insensitive));
    (void)roots.abort();

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    // Replacing a symlink modifies the link's location, never its referent.
    const fs::path outside = root / "outside.txt";
    fs::write_file_bytes(outside, "outside");
    const fs::path allowed = root / "allowed";
    fs::create_directories(allowed);
    fs::create_symlink(outside.string(), allowed / "link");
    FilesystemSandbox sandbox;
    sandbox.write.allow.push_back(allowed.string());
    const auto compiled = compile_filesystem_sandbox(sandbox);
    const PathResolutionContext restricted(root.string(), "", &compiled);
    request = transfer_destination(allowed / "link", remote_exec::wire::RootKind::File);
    request.overwrite = remote_exec::wire::TransferOverwrite::Merge;
    const auto link_plan = transfer_stream::prepare_import(config, restricted, request);
    transfer_stream::ImportWriter link(link_plan);
    link.begin_root(0U, link_plan.accept.root_plan[0]);
    transfer_entry(link, remote_exec::wire::EntryKind::File, "", "replacement");
    (void)link.finish();
    path_utils::PathMetadata metadata;
    TEST_ASSERT(path_utils::path_metadata_no_follow((allowed / "link").string(), &metadata));
    TEST_ASSERT(!metadata.is_symlink);
    TEST_ASSERT_EQ((fs::read_file_bytes(outside)), ("outside"));
    TEST_ASSERT_EQ((fs::read_file_bytes(allowed / "link")), ("replacement"));

    const fs::path followed_file = root / "followed-file.txt";
    const fs::path file_link = allowed / "file-link";
    fs::write_file_bytes(followed_file, "before");
    fs::create_symlink(followed_file.string(), file_link);
    FilesystemSandbox follow_file_sandbox;
    follow_file_sandbox.write.allow.push_back(allowed.string());
    follow_file_sandbox.write.allow.push_back(root.string());
    const auto follow_file_compiled = compile_filesystem_sandbox(follow_file_sandbox);
    const PathResolutionContext follow_file_paths(root.string(), "", &follow_file_compiled);
    request = transfer_destination(file_link, remote_exec::wire::RootKind::File);
    request.destination_symlink_mode.has = true;
    request.destination_symlink_mode.value =
        remote_exec::wire::TransferDestinationSymlinkMode::Follow;
    request.overwrite = remote_exec::wire::TransferOverwrite::Merge;
    const auto followed_file_plan =
        transfer_stream::prepare_import(config, follow_file_paths, request);
    transfer_stream::ImportWriter followed_file_writer(followed_file_plan);
    followed_file_writer.begin_root(0U, followed_file_plan.accept.root_plan[0]);
    transfer_entry(followed_file_writer, remote_exec::wire::EntryKind::File, "", "after");
    (void)followed_file_writer.finish();
    TEST_ASSERT(path_utils::path_metadata_no_follow(file_link.string(), &metadata));
    TEST_ASSERT(metadata.is_symlink);
    TEST_ASSERT_EQ((fs::read_file_bytes(followed_file)), ("after"));

    const fs::path followed_directory = root / "followed-directory";
    const fs::path directory_link = allowed / "directory-link";
    fs::create_directories(followed_directory);
    fs::create_symlink(followed_directory.string(), directory_link);
    FilesystemSandbox follow_directory_sandbox;
    follow_directory_sandbox.write.allow.push_back(allowed.string());
    follow_directory_sandbox.write.allow.push_back(followed_directory.string());
    const auto follow_directory_compiled = compile_filesystem_sandbox(follow_directory_sandbox);
    const PathResolutionContext follow_directory_paths(
        root.string(),
        "",
        &follow_directory_compiled
    );
    request = transfer_destination(directory_link, remote_exec::wire::RootKind::Directory);
    request.mode = remote_exec::wire::TransferMode::Auto;
    request.destination_symlink_mode.has = true;
    request.destination_symlink_mode.value =
        remote_exec::wire::TransferDestinationSymlinkMode::Follow;
    const auto followed_directory_plan =
        transfer_stream::prepare_import(config, follow_directory_paths, request);
    TEST_ASSERT_EQ(
        (followed_directory_plan.accept.destination_mode),
        (remote_exec::wire::TransferMode::IntoDirectory)
    );
    transfer_stream::ImportWriter followed_directory_writer(followed_directory_plan);
    followed_directory_writer.begin_root(0U, followed_directory_plan.accept.root_plan[0]);
    transfer_entry(followed_directory_writer, remote_exec::wire::EntryKind::Directory, "");
    transfer_entry(
        followed_directory_writer,
        remote_exec::wire::EntryKind::File,
        "child.txt",
        "through-link"
    );
    (void)followed_directory_writer.finish();
    TEST_ASSERT_EQ(
        (fs::read_file_bytes(followed_directory / "source" / "child.txt")),
        ("through-link")
    );
    TEST_ASSERT(path_utils::path_metadata_no_follow(directory_link.string(), &metadata));
    TEST_ASSERT(metadata.is_symlink);

    fs::create_symlink("missing-referent", allowed / "dangling");
    request = transfer_destination(allowed / "dangling", remote_exec::wire::RootKind::File);
    request.overwrite = remote_exec::wire::TransferOverwrite::Fail;
    const auto dangling_plan = transfer_stream::prepare_import(config, restricted, request);
    transfer_stream::ImportWriter dangling(dangling_plan);
    dangling.begin_root(0U, dangling_plan.accept.root_plan[0]);
    bool collided = false;
    try {
        transfer_entry(dangling, remote_exec::wire::EntryKind::File, "", "data");
    } catch (const TransferFailure& error) {
        collided = error.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists;
    }
    TEST_ASSERT(collided);
    TEST_ASSERT_EQ(
        (dangling.abort().destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    TEST_ASSERT(!fs::exists(allowed / "missing-referent"));
    export_open.sources[0] = (allowed / "dangling").string();
    const auto dangling_export =
        transfer_stream::prepare_export(config, paths, endpoint, export_open);
    TEST_ASSERT(dangling_export.roots[0].source_path.has);
    TEST_ASSERT_EQ((dangling_export.roots[0].kind), (remote_exec::wire::RootKind::Symlink));

    const fs::path outside_directory = root / "outside-directory";
    fs::create_directories(outside_directory);
    fs::create_symlink(outside_directory.string(), allowed / "parent-link");
    request = transfer_destination(allowed);
    const auto traversal_plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter traversal(traversal_plan);
    traversal.begin_root(0U, traversal_plan.accept.root_plan[0]);
    bool traversal_rejected = false;
    try {
        transfer_entry(traversal, remote_exec::wire::EntryKind::File, "parent-link/escape", "data");
    } catch (const TransferFailure& error) {
        traversal_rejected = error.code == remote_exec::contract::RpcErrorCode::BadRequest;
    }
    TEST_ASSERT(traversal_rejected);
    TEST_ASSERT_EQ(
        (traversal.abort().destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    TEST_ASSERT(!fs::exists(outside_directory / "escape"));

    const fs::path replaced = allowed / "replace-directory";
    fs::create_directories(replaced / "protected");
    fs::write_file_bytes(replaced / "protected" / "secret", "keep");
    sandbox.write.deny.push_back((replaced / "protected").string());
    const auto denied_rules = compile_filesystem_sandbox(sandbox);
    const PathResolutionContext denied_paths(root.string(), "", &denied_rules);
    request = transfer_destination(replaced, remote_exec::wire::RootKind::File);
    const auto denied_plan = transfer_stream::prepare_import(config, denied_paths, request);
    transfer_stream::ImportWriter denied_writer(denied_plan);
    denied_writer.begin_root(0U, denied_plan.accept.root_plan[0]);
    bool denied_child = false;
    try {
        transfer_entry(denied_writer, remote_exec::wire::EntryKind::File, "", "new");
    } catch (const SandboxError&) {
        denied_child = true;
    }
    TEST_ASSERT(denied_child);
    (void)denied_writer.abort();
    TEST_ASSERT_EQ((fs::read_file_bytes(replaced / "protected" / "secret")), ("keep"));
#endif
    fs::remove_all(root);
}

void test_transfer_glob_matcher() {
    struct MatchCase {
        const char* pattern;
        const char* path;
        bool directory;
        bool excluded;
    };
    const MatchCase cases[] = {
        {"**/*.log", "error.log", false, true},
        {"**/*.log", "nested/error.log", false, true},
        {"**/*.log", "nested/error.txt", false, false},
        {".git/**", ".git", true, true},
        {".git/**", ".git/config", false, true},
        {".git/**", "git/config", false, false},
        {"src/[ab].rs", "src/a.rs", false, true},
        {"src/[ab].rs", "src/b.rs", false, true},
        {"src/[ab].rs", "src/c.rs", false, false},
        {"[!a]", "a", false, false},
        {"[!a]", "b", false, true},
        {"?", "a", false, true},
        {"?", "ab", false, false},
        {"?", "nested/a", false, false},
        {"**", "nested/deep/file", false, true},
        {"cache/", "cache", false, false},
        {"cache/", "cache", true, true},
        {"cache/", "cache/child", false, false},
        {"", "file", false, false},
    };

    for (std::size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        const transfer_glob::Matcher matcher(std::vector<std::string>{cases[index].pattern});
        const bool excluded = cases[index].directory
                                  ? matcher.is_excluded_directory(cases[index].path)
                                  : matcher.is_excluded_path(cases[index].path);
        TEST_ASSERT_EQ((excluded), (cases[index].excluded));
    }

    const transfer_glob::Matcher empty;
    TEST_ASSERT(!empty.is_excluded_path("file"));
    TEST_ASSERT(!empty.is_excluded_directory("directory"));

    bool invalid_pattern_rejected = false;
    try {
        (void)transfer_glob::Matcher(std::vector<std::string>{"["});
    } catch (const TransferFailure& failure) {
        invalid_pattern_rejected =
            failure.code == remote_exec::contract::RpcErrorCode::TransferFailed
            && std::string(failure.what()).find("unterminated character class")
                   != std::string::npos;
    }
    TEST_ASSERT(invalid_pattern_rejected);
}

void test_transfer_excludes_export_and_import() {
    const fs::path root = fs::unique_test_root("cpp-transfer-exclude-integration");
    const fs::path source = root / "source";
    const fs::path destination = root / "destination";
    // Match the exact physical spelling on DOS/FAT, which enumerates 8.3 names
    // in uppercase even when they were created through a lowercase path.
    fs::create_directories(source / "NESTED");
    fs::create_directories(source / ".git");
    fs::create_directories(source / "SRC");
    fs::create_directories(source / "CACHE");
    fs::write_file_bytes(source / "KEEP.TXT", "kept");
    fs::write_file_bytes(source / "ERROR.LOG", "excluded root log");
    fs::write_file_bytes(source / "NESTED" / "ERROR.LOG", "excluded nested log");
    fs::write_file_bytes(source / ".git" / "config", "excluded metadata");
    fs::write_file_bytes(source / "SRC" / "A.RS", "excluded a");
    fs::write_file_bytes(source / "SRC" / "B.RS", "excluded b");
    fs::write_file_bytes(source / "SRC" / "C.RS", "kept c");
    fs::write_file_bytes(source / "CACHE" / "ENTRY.TXT", "excluded directory");

    DaemonConfig config;
    config.default_workdir = root.string();
    const PathResolutionContext paths(root.string(), "", nullptr);
    const auto git_dir = fs::name_string(".git");
    remote_exec::wire::ExportOpen request;
    request.sources.push_back(source.string());
    request.exclude = {"**/*.LOG", git_dir + "/**", "SRC/[AB].RS", "CACHE/"};
    const auto prepared =
        transfer_stream::prepare_export(config, paths, "source-instance", request);
    auto import_request = transfer_destination(destination);
    import_request.roots = prepared.roots;
    const auto import_plan = transfer_stream::prepare_import(config, paths, import_request);
    transfer_stream::ExportStream exported(prepared, import_plan.accept.root_plan);
    transfer_stream::ImportWriter imported(import_plan);

    std::set<std::string> exported_paths;
    remote_exec::wire::TransferComplete completion;
    transfer_stream::ExportStep step;
    std::string error;
    bool complete = false;
    while (!complete) {
        TEST_ASSERT(exported.next(&step, &error));
        TEST_ASSERT(error.empty());
        switch (step.kind) {
        case transfer_stream::ExportStep::RootStart:
            imported.begin_root(step.root_start.root_index, step.root_start.name);
            break;
        case transfer_stream::ExportStep::EntryStart:
            exported_paths.insert(step.entry_start.rel_path);
            imported.begin_entry(step.entry_start);
            break;
        case transfer_stream::ExportStep::Data:
            imported.data(step.data);
            break;
        case transfer_stream::ExportStep::EntryEnd:
            imported.end_entry();
            break;
        case transfer_stream::ExportStep::Complete:
            completion = imported.finish();
            complete = true;
            break;
        }
    }

    TEST_ASSERT_EQ((completion.files), (2U));
    TEST_ASSERT_EQ((completion.directories), (3U));
    TEST_ASSERT_EQ((completion.bytes), (10U));
    TEST_ASSERT_EQ((exported_paths.count("KEEP.TXT")), (1U));
    TEST_ASSERT_EQ((exported_paths.count("NESTED")), (1U));
    TEST_ASSERT_EQ((exported_paths.count("SRC/C.RS")), (1U));
    TEST_ASSERT_EQ((exported_paths.count("ERROR.LOG")), (0U));
    TEST_ASSERT_EQ((exported_paths.count("NESTED/ERROR.LOG")), (0U));
    TEST_ASSERT_EQ((exported_paths.count(git_dir)), (0U));
    TEST_ASSERT_EQ((exported_paths.count(git_dir + "/config")), (0U));
    TEST_ASSERT_EQ((exported_paths.count("SRC/A.RS")), (0U));
    TEST_ASSERT_EQ((exported_paths.count("SRC/B.RS")), (0U));
    TEST_ASSERT_EQ((exported_paths.count("CACHE")), (0U));
    TEST_ASSERT_EQ((exported_paths.count("CACHE/ENTRY.TXT")), (0U));
    TEST_ASSERT_EQ((fs::read_file_bytes(destination / "KEEP.TXT")), ("kept"));
    TEST_ASSERT(fs::is_directory(destination / "NESTED"));
    TEST_ASSERT_EQ((fs::read_file_bytes(destination / "SRC" / "C.RS")), ("kept c"));
    TEST_ASSERT(!fs::exists(destination / "ERROR.LOG"));
    TEST_ASSERT(!fs::exists(destination / "NESTED" / "ERROR.LOG"));
    TEST_ASSERT(!fs::exists(destination / ".git"));
    TEST_ASSERT(!fs::exists(destination / "SRC" / "A.RS"));
    TEST_ASSERT(!fs::exists(destination / "SRC" / "B.RS"));
    TEST_ASSERT(!fs::exists(destination / "CACHE"));
    fs::remove_all(root);
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
remote_exec::wire::TransferComplete copy_streamed_tree(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const fs::path& source,
    const fs::path& destination,
    remote_exec::wire::TransferSymlinkMode symlink_mode =
        remote_exec::wire::TransferSymlinkMode::Preserve,
    remote_exec::wire::TransferComplete* exported = nullptr
) {
    remote_exec::wire::ExportOpen request;
    request.sources.push_back(source.string());
    request.symlink_mode = symlink_mode;
    const auto prepared =
        transfer_stream::prepare_export(config, paths, "source-instance", request);
    auto incoming = transfer_destination(destination);
    incoming.roots = prepared.roots;
    const auto plan = transfer_stream::prepare_import(config, paths, incoming);
    transfer_stream::ImportWriter writer(plan);
    transfer_stream::ExportStream stream(prepared, plan.accept.root_plan);
    transfer_stream::ExportStep step;
    std::string error;
    for (;;) {
        TEST_ASSERT(stream.next(&step, &error));
        TEST_ASSERT(error.empty());
        switch (step.kind) {
        case transfer_stream::ExportStep::RootStart:
            writer.begin_root(
                step.root_start.root_index,
                test_fs::name_string(step.root_start.name)
            );
            break;
        case transfer_stream::ExportStep::EntryStart:
            step.entry_start.rel_path = test_fs::name_string(step.entry_start.rel_path);
            writer.begin_entry(step.entry_start);
            break;
        case transfer_stream::ExportStep::Data:
            writer.data(step.data);
            break;
        case transfer_stream::ExportStep::EntryEnd:
            writer.end_entry();
            break;
        case transfer_stream::ExportStep::Complete:
            if (exported != nullptr)
                *exported = std::move(step.complete);
            return writer.finish();
        }
    }
}

void test_transfer_skip_warnings_and_unsupported_roots() {
    const auto root = fs::unique_test_root("cpp-transfer-skip");
    const auto source = root / "source";
    const auto destination = root / "destination";
    fs::create_directories(source);
    fs::write_file_bytes(source / "keep.txt", "keep");
    fs::create_symlink(fs::name("keep.txt"), source / "skipped-link");
    const auto fifo = source / "skipped-fifo";
    TEST_ASSERT_EQ((::mkfifo(fifo.c_str(), 0600)), (0));

    DaemonConfig config;
    config.default_workdir = root.string();
    const PathResolutionContext paths(root.string(), "", nullptr);
    remote_exec::wire::TransferComplete exported;
    const auto imported = copy_streamed_tree(
        config,
        paths,
        source,
        destination,
        remote_exec::wire::TransferSymlinkMode::Skip,
        &exported
    );
    TEST_ASSERT(exported.entries == 2U && exported.bytes == 4U);
    TEST_ASSERT_EQ((exported.warnings.size()), (2U));
    std::set<std::string> warning_codes;
    for (const auto& warning : exported.warnings) {
        warning_codes.insert(warning.code);
        const auto name =
            warning.code == "transfer_skipped_symlink" ? fs::name("skipped-link") : fifo.filename();
        TEST_ASSERT_NE((warning.message.find(name.string())), (std::string::npos));
    }
    TEST_ASSERT_EQ((warning_codes.count("transfer_skipped_symlink")), (1U));
    TEST_ASSERT_EQ((warning_codes.count("transfer_skipped_unsupported_entry")), (1U));
    TEST_ASSERT(imported.files == 1U && imported.directories == 1U && imported.bytes == 4U);
    TEST_ASSERT_EQ((fs::read_file_bytes(destination / "keep.txt")), ("keep"));
    TEST_ASSERT(!fs::exists(destination / "skipped-link"));
    TEST_ASSERT(!fs::exists(destination / "skipped-fifo"));

    for (const auto& unsupported : {source / "skipped-link", fifo}) {
        remote_exec::wire::ExportOpen request;
        request.sources = {unsupported.string()};
        request.symlink_mode = remote_exec::wire::TransferSymlinkMode::Skip;
        bool rejected = false;
        try {
            (void)transfer_stream::prepare_export(config, paths, "source-instance", request);
        } catch (const TransferFailure& failure) {
            rejected =
                failure.code == remote_exec::contract::RpcErrorCode::TransferSourceUnsupported;
        }
        TEST_ASSERT(rejected);
    }
    fs::remove_all(root);
}

void test_transfer_ambiguous_destination_hardlinks() {
    const auto root = fs::unique_test_root("cpp-transfer-hardlink-alias");
    const auto original = root / "original.txt";
    const auto second = root / "second.txt";
    const auto alias = root / "late-hardlink.txt";
    fs::write_file_bytes(original, "untouched");
    TEST_ASSERT_EQ((::link(original.c_str(), second.c_str())), (0));
    fs::write_file_bytes(root / "seen.txt", "old");
    DaemonConfig config;
    config.default_workdir = root.string();
    const PathResolutionContext paths(root.string(), "", nullptr);
    const auto plan = transfer_stream::prepare_import(config, paths, transfer_destination(root));
    transfer_stream::ImportWriter writer(plan);
    writer.begin_root(0U, plan.accept.root_plan[0]);
    transfer_entry(writer, remote_exec::wire::EntryKind::Directory, "");
    transfer_entry(writer, remote_exec::wire::EntryKind::File, "seen.txt", "applied");

    // Another writer publishes an alias after this import has read the directory.
    TEST_ASSERT_EQ((::link(original.c_str(), alias.c_str())), (0));
    bool rejected = false;
    try {
        transfer_entry(
            writer,
            remote_exec::wire::EntryKind::File,
            alias.filename().string(),
            "changed"
        );
    } catch (const TransferFailure& failure) {
        rejected =
            failure.code == remote_exec::contract::RpcErrorCode::TransferDestinationExists
            && std::string(failure.what()).find("ambiguous hardlink names") != std::string::npos;
    }
    TEST_ASSERT(rejected);
    const auto partial = writer.abort();
    TEST_ASSERT_EQ((partial.destination_state), (remote_exec::wire::DestinationState::Partial));
    TEST_ASSERT(partial.files == 1U && partial.committed_roots.empty());
    for (const auto& name : {original, second, alias})
        TEST_ASSERT_EQ((fs::read_file_bytes(name)), ("untouched"));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "seen.txt")), ("applied"));
    fs::remove_all(root);
}

#endif

void test_transfer_nul_destination_components() {
    const auto root = fs::unique_test_root("cpp-transfer-nul-path");
    const auto destination = root / "destination";
    const auto victim = destination / "victim";
    fs::create_directories(destination);
    fs::write_file_bytes(victim, "untouched");
    DaemonConfig config;
    config.default_workdir = root.string();
    const PathResolutionContext paths(root.string(), "", nullptr);
    const std::string invalid_name = "victim" + std::string(1U, '\0') + "suffix";
    auto request = transfer_destination(destination);
    const auto plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter writer(plan);
    writer.begin_root(0U, plan.accept.root_plan[0]);
    for (const auto& path : {invalid_name, invalid_name + "/child"}) {
        bool rejected = false;
        try {
            transfer_entry(writer, remote_exec::wire::EntryKind::File, path, "changed", false);
        } catch (const TransferFailure& failure) {
            rejected = failure.code == remote_exec::contract::RpcErrorCode::BadRequest
                       && std::string(failure.what()).find("contains NUL") != std::string::npos;
        }
        TEST_ASSERT(rejected);
    }
    TEST_ASSERT_EQ(
        (writer.abort().destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );

    request.mode = remote_exec::wire::TransferMode::IntoDirectory;
    request.roots[0].name = invalid_name;
    bool root_rejected = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request);
    } catch (const TransferFailure& failure) {
        root_rejected = failure.code == remote_exec::contract::RpcErrorCode::BadRequest
                        && std::string(failure.what()).find("contains NUL") != std::string::npos;
    }
    TEST_ASSERT(root_rejected);
    TEST_ASSERT_EQ((fs::read_file_bytes(victim)), ("untouched"));
    fs::remove_all(root);
}

void run_transfer_content_and_completion_cases() {
    const fs::path root = fs::unique_test_root("cpp-transfer-content-completion");
    fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    const PathResolutionContext paths(root.string(), "", nullptr);
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const auto destination = root / "unrepresentable";
    auto request = transfer_destination(destination);
    const auto plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter writer(plan);
    writer.begin_root(0U, plan.accept.root_plan[0]);
    for (const std::string name :
         {"a\\b", "name:stream", "trailing.", "NUL", "COM1.txt", "has?wildcard"}) {
        bool rejected = false;
        try {
            transfer_entry(writer, remote_exec::wire::EntryKind::File, name, "data", false);
        } catch (const TransferFailure& failure) {
            rejected =
                failure.code == remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported;
        }
        TEST_ASSERT(rejected);
    }
    TEST_ASSERT_EQ(
        (writer.abort().destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    TEST_ASSERT(!fs::exists(destination));
    request.mode = remote_exec::wire::TransferMode::IntoDirectory;
    request.roots[0].name = "a\\b";
    bool root_rejected = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request);
    } catch (const TransferFailure& failure) {
        root_rejected =
            failure.code == remote_exec::contract::RpcErrorCode::TransferDestinationUnsupported;
    }
    TEST_ASSERT(root_rejected && !fs::exists(destination));
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    const auto file = root / "full-file";
    const std::string contents = "0123456789abcdefghijklmnopqrstuvwxyz";
    fs::write_file_bytes(file, contents);
    fs::create_symlink("full-file", root / "link");
    const auto follow = copy_streamed_tree(
        config,
        paths,
        root / "link",
        root / "follow-copy",
        remote_exec::wire::TransferSymlinkMode::Follow
    );
    TEST_ASSERT_EQ((follow.bytes), (contents.size()));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "follow-copy")), (contents));

    const auto source = root / "source";
    fs::create_directories(source / "real");
    fs::write_file_bytes(source / "real" / "child", "child");
    fs::create_symlink("real", source / "alias-one");
    fs::create_symlink("real", source / "alias-two");
    const auto aliases = copy_streamed_tree(
        config,
        paths,
        source,
        root / "aliases",
        remote_exec::wire::TransferSymlinkMode::Follow
    );
    TEST_ASSERT_EQ((aliases.files), (3U));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "aliases" / "real" / "child")), ("child"));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "aliases" / "alias-one" / "child")), ("child"));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "aliases" / "alias-two" / "child")), ("child"));
    fs::create_symlink("..", source / "real" / "cycle");
    bool cycle_rejected = false;
    try {
        (void)copy_streamed_tree(
            config,
            paths,
            source,
            root / "cycle-copy",
            remote_exec::wire::TransferSymlinkMode::Follow
        );
    } catch (const TransferFailure& failure) {
        cycle_rejected =
            failure.code == remote_exec::contract::RpcErrorCode::TransferSourceUnsupported;
    }
    TEST_ASSERT(cycle_rejected);

    const auto readonly_source = root / "readonly-source";
    fs::create_directories(readonly_source / "child-dir");
    fs::write_file_bytes(readonly_source / "child-dir" / "file", "readable");
    TEST_ASSERT(path_utils::set_path_mode(readonly_source.string(), 0555U));
    TEST_ASSERT(path_utils::set_path_mode((readonly_source / "child-dir").string(), 0555U));
    const auto readonly_destination = root / "readonly-copy";
    fs::create_directories(readonly_destination);
    fs::write_file_bytes(readonly_destination / "stale", "remove after reception");
    const auto copied = copy_streamed_tree(config, paths, readonly_source, readonly_destination);
    TEST_ASSERT(copied.directories == 2U && copied.files == 1U);
    TEST_ASSERT_EQ(
        (fs::read_file_bytes(readonly_destination / "child-dir" / "file")),
        ("readable")
    );
    TEST_ASSERT(!fs::exists(readonly_destination / "stale"));
    path_utils::PathMetadata metadata;
    TEST_ASSERT(path_utils::path_metadata(readonly_destination.string(), &metadata));
    TEST_ASSERT_EQ(((metadata.mode_bits & 0777U)), (0555U));
    TEST_ASSERT(
        path_utils::path_metadata((readonly_destination / "child-dir").string(), &metadata)
    );
    TEST_ASSERT_EQ(((metadata.mode_bits & 0777U)), (0555U));

    const auto names = root / "native-names";
    fs::create_directories(names / "a");
    fs::create_directories(names / "directory\\");
    fs::write_file_bytes(names / "a\\b", "backslash");
    fs::write_file_bytes(names / "a" / "b", "slash");
    fs::write_file_bytes(names / "directory\\" / "child", "child");
    (void)copy_streamed_tree(config, paths, names, root / "native-copy");
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "native-copy" / "a\\b")), ("backslash"));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "native-copy" / "a" / "b")), ("slash"));
    TEST_ASSERT_EQ(
        (fs::read_file_bytes(root / "native-copy" / "directory\\" / "child")),
        ("child")
    );
    auto incoming = transfer_destination(root / "native-multiple");
    incoming.mode = remote_exec::wire::TransferMode::IntoDirectory;
    incoming.roots[0].name = fs::name_string("a\\b");
    incoming.roots[0].kind = remote_exec::wire::RootKind::File;
    const auto placement = transfer_stream::prepare_import(config, paths, incoming);
    transfer_stream::ImportWriter named_root(placement);
    named_root.begin_root(0U, placement.accept.root_plan[0]);
    transfer_entry(named_root, remote_exec::wire::EntryKind::File, "", "root-backslash");
    (void)named_root.finish();
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "native-multiple" / "a\\b")), ("root-backslash"));

    // Root completion includes mode application. A mode failure cannot mark
    // that root committed or count its directory as completed.
    const auto failed_path = root / "mode-failure";
    auto failed_request = transfer_destination(failed_path);
    const auto failed_plan = transfer_stream::prepare_import(config, paths, failed_request);
    transfer_stream::ImportWriter failed(failed_plan);
    failed.begin_root(0U, failed_plan.accept.root_plan[0]);
    remote_exec::wire::EntryStart directory;
    directory.kind = remote_exec::wire::EntryKind::Directory;
    directory.mode.has = true;
    directory.mode.value = 0555U;
    failed.begin_entry(directory);
    failed.end_entry();
    fs::remove_all(failed_path);
    bool mode_failed = false;
    try {
        (void)failed.finish();
    } catch (const TransferFailure& failure) {
        mode_failed = failure.code == remote_exec::contract::RpcErrorCode::FileWriteFailed;
        TEST_ASSERT_EQ((failure.native_code), (ENOENT));
    }
    TEST_ASSERT(mode_failed);
    const auto partial = failed.abort();
    TEST_ASSERT(partial.directories == 0U && partial.committed_roots.empty());
    TEST_ASSERT(!partial.warnings.empty());

    // Cleanup after an ordinary failure restores already-ended directory
    // modes, while cancellation never starts new mode changes.
    const auto stop = std::make_shared<transfer_stream::StopSignal>();
    auto cancelled_plan = transfer_stream::prepare_import(
        config,
        paths,
        transfer_destination(root / "cancelled-modes"),
        stop
    );
    transfer_stream::ImportWriter cancelled(cancelled_plan);
    cancelled.begin_root(0U, cancelled_plan.accept.root_plan[0]);
    cancelled.begin_entry(directory);
    cancelled.end_entry();
    stop->cancel();
    const auto cancelled_result = cancelled.abort();
    TEST_ASSERT_EQ((cancelled_result.directories), (0U));
    TEST_ASSERT(path_utils::path_metadata((root / "cancelled-modes").string(), &metadata));
    TEST_ASSERT_NE(((metadata.mode_bits & 0200U)), (0U));
    TEST_ASSERT(path_utils::set_path_mode(readonly_source.string(), 0755U));
    TEST_ASSERT(path_utils::set_path_mode((readonly_source / "child-dir").string(), 0755U));
    TEST_ASSERT(path_utils::set_path_mode(readonly_destination.string(), 0755U));
    TEST_ASSERT(path_utils::set_path_mode((readonly_destination / "child-dir").string(), 0755U));
#endif
    fs::remove_all(root);
}

void run_transfer_local_limit_cases() {
    const auto root = fs::unique_test_root("cpp-transfer-local-limits");
    fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    config.transfer_limits.max_entries = 2U;
    config.transfer_limits.max_path_bytes = 8U;
    config.transfer_limits.max_archive_bytes = 4U;
    config.transfer_limits.max_entry_bytes = 4U;
    const PathResolutionContext paths(root.string(), "", nullptr);
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    // Native spelling lookup may enumerate siblings concurrently removed by
    // another caller. Skip only their no-follow ENOENT, including dangling
    // symlinks as real directory entries rather than following their targets.
    const auto disappearing = root / "disappearing";
    fs::create_directories(disappearing);
    fs::write_file_bytes(disappearing / "removed", "old");
    fs::create_symlink("missing", disappearing / "dangling");
    const auto stable = path_utils::read_directory_entries(
        disappearing.string(),
        [&](const std::string& name) {
            if (name == "removed")
                TEST_ASSERT(path_utils::remove_path((disappearing / name).string()));
        },
        true
    );
    TEST_ASSERT(stable.size() == 1U && stable[0].name == "dangling" && stable[0].is_symlink);
#endif
    auto request = transfer_destination(root / "incoming");
    const auto plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter writer(plan);
    writer.begin_root(0U, plan.accept.root_plan[0]);
    transfer_entry(writer, remote_exec::wire::EntryKind::Directory, "");
    transfer_entry(writer, remote_exec::wire::EntryKind::File, "12345678", "1234");
    bool entry_limited = false;
    try {
        transfer_entry(writer, remote_exec::wire::EntryKind::File, "extra");
    } catch (const TransferFailure& failure) {
        entry_limited = failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(entry_limited);
    const auto partial = writer.abort();
    TEST_ASSERT(partial.files == 1U && partial.bytes == 4U && partial.directories == 1U);
    TEST_ASSERT(!fs::exists(root / "incoming" / "extra"));

    request.destination = (root / "long-path").string();
    auto long_plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter long_writer(long_plan);
    long_writer.begin_root(0U, long_plan.accept.root_plan[0]);
    bool path_limited = false;
    try {
        transfer_entry(
            long_writer,
            remote_exec::wire::EntryKind::File,
            "123456789",
            std::string(),
            false
        );
    } catch (const TransferFailure& failure) {
        path_limited = failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(path_limited && !fs::exists(root / "long-path"));
    TEST_ASSERT_EQ(
        (long_writer.abort().destination_state),
        (remote_exec::wire::DestinationState::Unchanged)
    );
    request.roots[0].name = "123456789";
    bool root_limited = false;
    try {
        (void)transfer_stream::prepare_import(config, paths, request);
    } catch (const TransferFailure& failure) {
        root_limited = failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(root_limited);

    request = transfer_destination(root / "multiple");
    request.mode = remote_exec::wire::TransferMode::IntoDirectory;
    remote_exec::wire::Root second = request.roots[0];
    second.name = "second";
    request.roots.push_back(second);
    config.transfer_limits.max_entries = 3U;
    const auto multi_plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter multi(multi_plan);
    multi.begin_root(0U, multi_plan.accept.root_plan[0]);
    transfer_entry(multi, remote_exec::wire::EntryKind::File, "", "123");
    multi.begin_root(1U, multi_plan.accept.root_plan[1]);
    remote_exec::wire::EntryStart second_entry;
    second_entry.kind = remote_exec::wire::EntryKind::File;
    second_entry.root_index = 1U;
    second_entry.size = 2U;
    multi.begin_entry(second_entry);
    bool byte_limited = false;
    try {
        multi.data(std::vector<std::uint8_t>(2U, 'x'));
    } catch (const TransferFailure& failure) {
        byte_limited = failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(byte_limited);
    TEST_ASSERT_EQ((multi.abort().bytes), (3U));

    // Source directory metadata is admitted before vector append/sort and
    // before its first EntryStart. Empty files still consume entry budget.
    const auto source = root / "source";
    fs::create_directories(source);
    for (int i = 0; i < 4; ++i)
        fs::write_file_bytes(source / ("file" + std::to_string(i)), "");
    config.transfer_limits.max_entries = 2U;
    remote_exec::wire::ExportOpen outgoing;
    outgoing.sources.push_back(source.string());
    const auto prepared = transfer_stream::prepare_export(config, paths, "other", outgoing);
    transfer_stream::ExportStream exported(prepared, {"source"});
    transfer_stream::ExportStep step;
    std::string error;
    TEST_ASSERT(exported.next(&step, &error));
    TEST_ASSERT_EQ((step.kind), (transfer_stream::ExportStep::RootStart));
    bool enumeration_limited = false;
    try {
        (void)exported.next(&step, &error);
    } catch (const TransferFailure& failure) {
        enumeration_limited =
            failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(enumeration_limited);

    // Name lookup metadata on an existing directory is bounded too. It must
    // not first materialize all native names and only then discover overflow.
    const auto names = root / "names";
    fs::create_directories(names);
    for (int i = 0; i < 4; ++i)
        fs::write_file_bytes(names / ("file" + std::to_string(i)), "old");
    request = transfer_destination(names);
    const auto names_plan = transfer_stream::prepare_import(config, paths, request);
    transfer_stream::ImportWriter names_writer(names_plan);
    names_writer.begin_root(0U, names_plan.accept.root_plan[0]);
    transfer_entry(names_writer, remote_exec::wire::EntryKind::Directory, "");
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    bool names_limited = false;
    try {
        transfer_entry(names_writer, remote_exec::wire::EntryKind::File, "file0", "new");
    } catch (const TransferFailure& failure) {
        names_limited = failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(names_limited);
    TEST_ASSERT_EQ((fs::read_file_bytes(names / "file0")), ("old"));
#endif
    bool cleanup_limited = false;
    try {
        (void)names_writer.finish();
    } catch (const TransferFailure& failure) {
        cleanup_limited =
            failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(cleanup_limited);
    const auto names_partial = names_writer.abort();
    TEST_ASSERT(names_partial.committed_roots.empty());
    for (int i = 0; i < 4; ++i)
        TEST_ASSERT(fs::exists(names / ("file" + std::to_string(i))));
    fs::remove_all(root);
}

void run_transfer_size_hint_cases() {
    const auto root = fs::unique_test_root("cpp-transfer-size-hint");
    fs::create_directories(root);
    DaemonConfig config;
    config.default_workdir = root.string();
    config.transfer_limits.max_entry_bytes = 4U;
    config.transfer_limits.max_archive_bytes = 4U;
    const PathResolutionContext paths(root.string(), "", nullptr);

    auto importing =
        transfer_destination(root / "hinted-destination", remote_exec::wire::RootKind::File);
    auto plan = transfer_stream::prepare_import(config, paths, importing);
    transfer_stream::ImportWriter writer(plan);
    writer.begin_root(0U, plan.accept.root_plan[0]);
    remote_exec::wire::EntryStart entry;
    entry.root_index = 0U;
    entry.kind = remote_exec::wire::EntryKind::File;
    entry.size = 100U;
    writer.begin_entry(entry);
    writer.data(std::vector<std::uint8_t>{'f', 'o', 'u', 'r'});
    writer.end_entry();
    const auto imported = writer.finish();
    TEST_ASSERT_EQ((imported.bytes), (4U));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "hinted-destination")), ("four"));

    auto oversized = transfer_destination(root / "over-limit", remote_exec::wire::RootKind::File);
    const auto oversized_plan = transfer_stream::prepare_import(config, paths, oversized);
    transfer_stream::ImportWriter oversized_writer(oversized_plan);
    oversized_writer.begin_root(0U, oversized_plan.accept.root_plan[0]);
    entry.size = 0U;
    oversized_writer.begin_entry(entry);
    bool actual_bytes_limited = false;
    try {
        oversized_writer.data(std::vector<std::uint8_t>{'f', 'i', 'v', 'e', '!'});
    } catch (const TransferFailure& failure) {
        actual_bytes_limited =
            failure.code == remote_exec::contract::RpcErrorCode::TransferLimitExceeded;
    }
    TEST_ASSERT(actual_bytes_limited);
    TEST_ASSERT_EQ((oversized_writer.abort().bytes), (0U));

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    const auto source = root / "source";
    fs::write_file_bytes(source, "abc");
    remote_exec::wire::ExportOpen opening;
    opening.sources.push_back(source.string());
    const auto prepared =
        transfer_stream::prepare_export(config, paths, "daemon/instance", opening);
    auto receiving = transfer_destination(root / "grown-copy", remote_exec::wire::RootKind::File);
    receiving.roots = prepared.roots;
    const auto receiving_plan = transfer_stream::prepare_import(config, paths, receiving);
    transfer_stream::ImportWriter receiver(receiving_plan);
    const std::vector<std::string> root_plan{receiving_plan.accept.root_plan[0]};
    transfer_stream::ExportStream exporter(prepared, root_plan);
    std::vector<remote_exec::wire::TransferWarning> warnings;
    transfer_stream::ExportStep step;
    std::string error;
    while (exporter.next(&step, &error)) {
        switch (step.kind) {
        case transfer_stream::ExportStep::RootStart:
            receiver.begin_root(step.root_start.root_index, step.root_start.name);
            break;
        case transfer_stream::ExportStep::EntryStart: {
            TEST_ASSERT_EQ((step.entry_start.size), (3U));
            receiver.begin_entry(step.entry_start);
            ScopedFile append(path_utils::open_file(source.string(), "ab"));
            TEST_ASSERT(append.valid());
            TEST_ASSERT_EQ((std::fwrite("d", 1U, 1U, append.get())), (1U));
            break;
        }
        case transfer_stream::ExportStep::Data:
            receiver.data(step.data);
            break;
        case transfer_stream::ExportStep::EntryEnd:
            receiver.end_entry();
            break;
        case transfer_stream::ExportStep::Complete:
            warnings = step.complete.warnings;
            break;
        }
    }
    const auto result = receiver.finish();
    TEST_ASSERT_EQ((result.bytes), (4U));
    TEST_ASSERT_EQ((fs::read_file_bytes(root / "grown-copy")), ("abcd"));
    TEST_ASSERT_EQ((warnings.size()), (1U));
    TEST_ASSERT_EQ((warnings[0].code), ("transfer_source_size_changed"));
    TEST_ASSERT(warnings[0].message.find("reported 3 bytes") != std::string::npos);
    TEST_ASSERT(warnings[0].message.find("transferred 4 bytes") != std::string::npos);
#endif
    fs::remove_all(root);
}

} // namespace

int main() {
    TEST_SUITE("sandbox");
    test_native_path_roots();
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    test_concurrent_first_path_comparison();
#endif
    const fs::path root = make_test_root();
    const fs::path allowed = root / "allowed";
    const fs::path denied_root = allowed / "secret";
    const fs::path sibling = root / "allowed-sibling";
    fs::create_directories(allowed);
    fs::create_directories(denied_root);
    fs::create_directories(sibling);

    FilesystemSandbox write_sandbox;
    write_sandbox.write.allow.push_back(allowed.string());
    write_sandbox.write.deny.push_back(denied_root.string());
    const CompiledFilesystemSandbox compiled = compile_filesystem_sandbox(write_sandbox);

    authorize_path(&compiled, SANDBOX_WRITE, (allowed / "new.txt").string());
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const std::string short_allowed = short_path_for_test(allowed);
    if (!short_allowed.empty() && !host_path_equal(short_allowed, allowed.string())) {
        authorize_path(&compiled, SANDBOX_WRITE, short_allowed + "\\new-short-name.txt");
    }
#endif
    TEST_ASSERT(denied(&compiled, SANDBOX_WRITE, (denied_root / "key.txt").string()));
    TEST_ASSERT(denied(&compiled, SANDBOX_WRITE, (sibling / "nope.txt").string()));

    FilesystemSandbox deny_only;
    deny_only.read.deny.push_back(denied_root.string());
    const CompiledFilesystemSandbox deny_only_compiled = compile_filesystem_sandbox(deny_only);
    authorize_path(&deny_only_compiled, SANDBOX_READ, (sibling / "ok.txt").string());
    TEST_ASSERT(denied(&deny_only_compiled, SANDBOX_READ, (denied_root / "blocked.txt").string()));

    FilesystemSandbox empty_allow;
    empty_allow.read.allow_present = true;
    const CompiledFilesystemSandbox empty_allow_compiled = compile_filesystem_sandbox(empty_allow);
    TEST_ASSERT(denied(&empty_allow_compiled, SANDBOX_READ, (sibling / "ok.txt").string()));

    FilesystemSandbox invalid;
    invalid.exec_cwd.allow.push_back("relative/path");
    bool rejected = false;
    try {
        (void)compile_filesystem_sandbox(invalid);
    } catch (const SandboxError&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    std::string resolved_windows_posix_path;
    TEST_ASSERT(
        host_path::resolve_absolute_input(
            "/usr/bin/bash",
            "C:\\msys64",
            &resolved_windows_posix_path
        )
    );
    TEST_ASSERT_EQ((resolved_windows_posix_path), ("C:\\msys64\\usr\\bin\\bash"));
    TEST_ASSERT(host_path::resolve_absolute_input("/", "C:\\msys64", &resolved_windows_posix_path));
    TEST_ASSERT_EQ((resolved_windows_posix_path), ("C:\\msys64"));
    TEST_ASSERT(
        host_path::resolve_absolute_input(
            "/c/Work/file.txt",
            "D:/ignored",
            &resolved_windows_posix_path
        )
    );
    TEST_ASSERT_EQ((resolved_windows_posix_path), ("C:\\Work\\file.txt"));
    TEST_ASSERT(
        host_path::resolve_absolute_input(
            "//server/share/file.txt",
            "C:/msys64",
            &resolved_windows_posix_path
        )
    );
    TEST_ASSERT_EQ((resolved_windows_posix_path), ("\\\\server\\share\\file.txt"));

    TEST_ASSERT(host_path_equal("C:/WORK/File.txt", "c:\\work\\file.txt"));
    assert_unicode_path_case_folding();
    TEST_ASSERT(host_path_is_within("C:\\WORK\\SECRET\\key.txt", "c:/work/secret"));
    TEST_ASSERT(!host_path_is_within("C:\\Worker\\out.txt", "c:/work"));

    FilesystemSandbox windows_sandbox;
    windows_sandbox.read.allow.push_back("C:\\Work");
    windows_sandbox.read.deny.push_back("C:\\Work\\Secret");
    const CompiledFilesystemSandbox windows_compiled = compile_filesystem_sandbox(windows_sandbox);
    authorize_path(&windows_compiled, SANDBOX_READ, "c:/work/out.txt");
    TEST_ASSERT(denied(&windows_compiled, SANDBOX_READ, "C:\\WORK\\SECRET\\key.txt"));
    TEST_ASSERT(denied(&windows_compiled, SANDBOX_READ, "C:\\Worker\\out.txt"));

    const std::wstring unicode_allow = L"C:\\R\u00C9SUM\u00C9";
    const std::wstring unicode_deny = L"C:\\R\u00C9SUM\u00C9\\\u00C4rger";
    const std::wstring unicode_authorized = L"c:/r\u00E9sum\u00E9/out.txt";
    const std::wstring unicode_denied = L"C:\\r\u00E9sum\u00E9\\\u00E4rger\\key.txt";
    const std::wstring unicode_paths[] = {
        unicode_allow,
        unicode_deny,
        unicode_authorized,
        unicode_denied,
    };
    if (ansi_represents_paths(unicode_paths, 4U)) {
        FilesystemSandbox unicode_windows_sandbox;
        unicode_windows_sandbox.read.allow.push_back(win32_utf8::utf8_from_wide(unicode_allow));
        unicode_windows_sandbox.read.deny.push_back(win32_utf8::utf8_from_wide(unicode_deny));
        const CompiledFilesystemSandbox unicode_windows_compiled =
            compile_filesystem_sandbox(unicode_windows_sandbox);
        authorize_path(
            &unicode_windows_compiled,
            SANDBOX_READ,
            win32_utf8::utf8_from_wide(unicode_authorized)
        );
        TEST_ASSERT(denied(
            &unicode_windows_compiled,
            SANDBOX_READ,
            win32_utf8::utf8_from_wide(unicode_denied)
        ));
    }

    run_windows_short_alias_sandbox_cases();
    test_cached_authorization_preserves_drive_root(root);
#endif

    test_transfer_glob_matcher();
    test_transfer_excludes_export_and_import();
    run_transfer_destination_boundary_cases();
    test_transfer_nul_destination_components();
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    test_transfer_skip_warnings_and_unsupported_roots();
    test_transfer_ambiguous_destination_hardlinks();
#endif
    run_transfer_content_and_completion_cases();
    run_transfer_local_limit_cases();
    run_transfer_size_hint_cases();
    run_shared_path_policy_cases();
    run_shared_path_compare_cases();
    run_shared_sandbox_cases();

    return 0;
}
