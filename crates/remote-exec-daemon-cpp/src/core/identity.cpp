#include "core/identity.h"

#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "core/json_value.h"
#include "platform/path_utils.h"

namespace {

const unsigned IDENTITY_VERSION = 1U;

class IdentityLock {
public:
    IdentityLock() : held_(false) {}
    ~IdentityLock() { release(); }

    void acquire(const std::string& path) {
#ifdef _WIN32
        const HANDLE handle = CreateFileA(
            path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        );
        if (handle == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("daemon state directory is locked by another process");
        }
        handle_ = handle;
#else
        fd_ = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd_ < 0) {
            throw std::runtime_error("daemon state directory is locked by another process");
        }
#endif
        held_ = true;
        path_ = path;
    }

    void release() {
        if (!held_) {
            return;
        }
#ifdef _WIN32
        CloseHandle(handle_);
#else
        ::close(fd_);
#endif
        std::remove(path_.c_str());
        held_ = false;
    }

private:
    bool held_;
    std::string path_;
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

std::string random_uuid() {
    std::random_device device;
    std::mt19937_64 generator(
        (static_cast<std::uint64_t>(device()) << 32U) ^ static_cast<std::uint64_t>(device())
    );
    std::uint64_t high = generator();
    std::uint64_t low = generator();
    high = (high & 0xFFFFFFFFFFFF0FF0ULL) | 0x0000000000004000ULL;
    low = (low & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    char buffer[37];
    std::snprintf(
        buffer,
        sizeof(buffer),
        "%08x-%04x-%04x-%04x-%012llx",
        static_cast<unsigned>((high >> 32U) & 0xFFFFFFFFU),
        static_cast<unsigned>((high >> 16U) & 0xFFFFU),
        static_cast<unsigned>(high & 0xFFFFU),
        static_cast<unsigned>((low >> 48U) & 0xFFFFU),
        static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFULL)
    );
    return std::string(buffer, 36);
}

void write_atomic(const std::string& path, const std::string& bytes) {
    const std::string temp = path + ".tmp";
    {
        std::ofstream output(temp.c_str(), std::ios::binary | std::ios::trunc);
        if (!output) {
            throw std::runtime_error("unable to create identity temp file " + temp);
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        output.flush();
        if (!output) {
            throw std::runtime_error("unable to write identity temp file " + temp);
        }
    }
#ifdef _WIN32
    if (!MoveFileExA(
            temp.c_str(),
            path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        )) {
        throw std::runtime_error("unable to replace identity file " + path);
    }
#else
    if (!path_utils::rename_path(temp, path)) {
        throw std::runtime_error("unable to replace identity file " + path);
    }
#endif
}

std::string read_file(const std::string& path) {
    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input) {
        throw std::runtime_error("unable to read identity file " + path);
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

bool directory_has_other_entries(const std::string& dir, const std::string& identity_path) {
    const std::vector<path_utils::DirectoryEntryInfo> entries =
        path_utils::read_directory_entries(dir);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::string name = entries[i].name;
        if (name == "identity.json" || name == "identity.json.tmp" || name == "identity.lock") {
            continue;
        }
        (void)identity_path;
        return true;
    }
    return false;
}

} // namespace

std::string daemon_identity_state_dir(const DaemonConfig& config) {
    if (!config.state_dir.empty()) {
        return config.state_dir;
    }
    if (!config.exec_output_dir.empty()) {
        return path_utils::join_path(
            path_utils::parent_directory(config.exec_output_dir),
            "daemon-state"
        );
    }
    return path_utils::join_path(".", "daemon-state");
}

std::string load_or_initialize_daemon_identity(DaemonConfig* config) {
    const std::string state_dir = daemon_identity_state_dir(*config);
    path_utils::make_directory_if_missing(state_dir);
    const std::string identity_path = path_utils::join_path(state_dir, "identity.json");
    IdentityLock lock;
    lock.acquire(path_utils::join_path(state_dir, "identity.lock"));

    path_utils::PathMetadata metadata;
    if (path_utils::path_metadata(identity_path, &metadata) && metadata.exists) {
        const std::string text = read_file(identity_path);
        Json document;
        try {
            document = Json::parse(text);
        } catch (const std::exception& error) {
            throw std::runtime_error(
                "parsing daemon identity " + identity_path + ": " + error.what()
            );
        }
        if (!document.is_object() || document.value("version", 0U) != IDENTITY_VERSION) {
            throw std::runtime_error("unsupported daemon identity version in " + identity_path);
        }
        const std::string stored = document.value("daemon_id", std::string());
        if (stored.empty()) {
            throw std::runtime_error("daemon identity " + identity_path + " has an empty id");
        }
        if (!config->daemon_id.empty() && config->daemon_id != stored) {
            throw std::runtime_error(
                "configured daemon_id `" + config->daemon_id
                + "` does not match persisted daemon identity `" + stored + "`"
            );
        }
        config->daemon_id = stored;
        return stored;
    }

    if (directory_has_other_entries(state_dir, identity_path)) {
        throw std::runtime_error(
            "daemon identity " + identity_path + " is missing but state directory is not empty"
        );
    }

    const std::string daemon_id = config->daemon_id.empty() ? random_uuid() : config->daemon_id;
    Json document;
    document["version"] = IDENTITY_VERSION;
    document["daemon_id"] = daemon_id;
    write_atomic(identity_path, document.dump(2) + "\n");
    config->daemon_id = daemon_id;
    return daemon_id;
}
