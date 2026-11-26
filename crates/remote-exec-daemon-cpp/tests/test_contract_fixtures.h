#pragma once
#include "platform/platform_macro.h"

#include <stdexcept>
#include <string>

#include "core/json_value.h"
#include "test_assert.h"
#include "test_filesystem.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include <direct.h>
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace test_contract {

inline std::string replace_all(
    std::string value,
    const std::string& needle,
    const std::string& replacement
) {
    std::string::size_type position = 0;
    while ((position = value.find(needle, position)) != std::string::npos) {
        value.replace(position, needle.size(), replacement);
        position += replacement.size();
    }
    return value;
}

inline std::string apply_template(const std::string& raw, const test_fs::path& root) {
    return test_fs::path(replace_all(raw, "{root}", root.string())).string();
}

inline bool case_applies_to_host(const Json& case_json) {
    if (!case_json.contains("platforms")) {
        return true;
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    const std::string platform = "windows";
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    const std::string platform = "posix";
#endif
    const Json& platforms = case_json.at("platforms");
    for (Json::const_iterator it = platforms.begin(); it != platforms.end(); ++it) {
        if (it->get<std::string>() == platform) {
            return true;
        }
    }
    return false;
}

inline void apply_setup(const test_fs::path& root, const Json& setup) {
    if (setup.is_null()) {
        return;
    }

    if (setup.contains("dirs")) {
        const Json& dirs = setup.at("dirs");
        for (Json::const_iterator it = dirs.begin(); it != dirs.end(); ++it) {
            test_fs::create_directories(apply_template(it->get<std::string>(), root));
        }
    }

    if (setup.contains("files")) {
        const Json& files = setup.at("files");
        for (Json::const_iterator it = files.begin(); it != files.end(); ++it) {
            const test_fs::path path = apply_template(it->at("path").get<std::string>(), root);
            test_fs::create_directories(path.parent_path());
            test_fs::write_file_bytes(path, it->at("contents").get<std::string>());
        }
    }

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    if (setup.contains("symlinks")) {
        const Json& symlinks = setup.at("symlinks");
        for (Json::const_iterator it = symlinks.begin(); it != symlinks.end(); ++it) {
            const test_fs::path path = apply_template(it->at("path").get<std::string>(), root);
            test_fs::create_directories(path.parent_path());
            test_fs::create_symlink(
                apply_template(it->at("target").get<std::string>(), root),
                path
            );
        }
    }

    if (setup.contains("fifos")) {
        const Json& fifos = setup.at("fifos");
        for (Json::const_iterator it = fifos.begin(); it != fifos.end(); ++it) {
            const test_fs::path path = apply_template(it->get<std::string>(), root);
            test_fs::create_directories(path.parent_path());
            TEST_ASSERT_EQ((mkfifo(path.c_str(), 0600)), (0));
        }
    }
#endif
}

inline test_fs::path current_working_directory() {
    char buffer[4096];
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (_getcwd(buffer, static_cast<int>(sizeof(buffer))) == NULL) {
        throw std::runtime_error("unable to determine current working directory");
    }
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    if (getcwd(buffer, sizeof(buffer)) == NULL) {
        throw std::runtime_error("unable to determine current working directory");
    }
#endif
    return test_fs::path(buffer);
}

inline test_fs::path contract_fixture_root() {
    test_fs::path current = current_working_directory();
    for (int depth = 0; depth < 8; ++depth) {
        const test_fs::path candidate = current / "tests" / "contracts";
        if (test_fs::is_directory(candidate)) {
            return candidate;
        }
        // A deployed DOS 8.3 bundle has encoded fixture names; source checkouts
        // keep their original spellings even when testing the short-name profile.
        const test_fs::path bundled = current / test_fs::name("tests/contracts");
        if (test_fs::is_directory(bundled)) {
            return bundled;
        }
        const test_fs::path parent = current.parent_path();
        if (parent == current || parent.string().empty()) {
            break;
        }
        current = parent;
    }
    throw std::runtime_error("unable to locate tests/contracts fixture directory");
}

inline Json load_contract_fixture(const std::string& relative_path) {
    if (test_fs::bundle_profile_enabled()) {
        return Json::parse(
            test_fs::read_file_bytes(test_fs::bundle_fixture("tests/contracts/" + relative_path))
        );
    }
    const test_fs::path root = contract_fixture_root();
    const test_fs::path native = root / relative_path;
    const test_fs::path file =
        test_fs::exists(native) ? native : root / test_fs::name(relative_path);
    return Json::parse(test_fs::read_file_bytes(file));
}

inline const Json& path_policy_cases() {
    static const Json fixture = load_contract_fixture("path_policy_cases.json");
    return fixture;
}

inline const Json& path_compare_cases() {
    static const Json fixture = load_contract_fixture("path_compare_cases.json");
    return fixture;
}

inline const Json& sandbox_cases() {
    static const Json fixture = load_contract_fixture("sandbox_cases.json");
    return fixture;
}

inline const Json& canonicalization_cases() {
    static const Json fixture = load_contract_fixture("output_canonicalization.json");
    return fixture;
}

} // namespace test_contract
