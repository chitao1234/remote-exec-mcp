#include "rpc/file_request_utils.h"

#include "http/http_helpers.h"

namespace {

FileFailure bad_request(const std::string& message) {
    return FileFailure(FileRpcCode::InvalidRequest, message);
}

// Reads an unsigned JSON number as u64 without going through unsigned long,
// which is 32-bit on Windows and would silently truncate.
std::uint64_t required_u64_member(const Json& body, const std::string& key) {
    const Json::const_iterator it = body.find(key);
    if (it == body.end() || it->is_null()) {
        throw bad_request("missing `" + key + "`");
    }
    if (!it->is_number_unsigned()) {
        if (!it->is_number_integer()) {
            throw bad_request("`" + key + "` must be a non-negative integer");
        }
        const std::int64_t signed_value = it->get<std::int64_t>();
        if (signed_value < 0) {
            throw bad_request("`" + key + "` must be a non-negative integer");
        }
        return static_cast<std::uint64_t>(signed_value);
    }
    return it->get<std::uint64_t>();
}

bool optional_u64_member(const Json& body, const std::string& key, std::uint64_t* out) {
    const Json::const_iterator it = body.find(key);
    if (it == body.end() || it->is_null()) {
        return false;
    }
    *out = required_u64_member(body, key);
    return true;
}

} // namespace

FileFailure::FileFailure(FileRpcCode code_value, const std::string& message)
    : std::runtime_error(message), code(code_value) {
}

namespace {

const remote_exec::contract::ErrorSpec* file_spec(FileRpcCode code) {
    const char* variant = "Internal";
    switch (code) {
    case FileRpcCode::InvalidRequest:
        variant = "BadRequest";
        break;
    case FileRpcCode::SandboxDenied:
        variant = "SandboxDenied";
        break;
    case FileRpcCode::Missing:
        variant = "FileMissing";
        break;
    case FileRpcCode::NotFile:
        variant = "FileNotFile";
        break;
    case FileRpcCode::DecodeFailed:
        variant = "FileDecodeFailed";
        break;
    case FileRpcCode::TooLarge:
        variant = "FileTooLarge";
        break;
    case FileRpcCode::OldStringNotFound:
        variant = "FileOldStringNotFound";
        break;
    case FileRpcCode::OldStringAmbiguous:
        variant = "FileOldStringAmbiguous";
        break;
    case FileRpcCode::ReadFailed:
        variant = "FileReadFailed";
        break;
    case FileRpcCode::WriteFailed:
        variant = "FileWriteFailed";
        break;
    case FileRpcCode::Internal:
        variant = "Internal";
        break;
    }
    const remote_exec::contract::ErrorSpec* spec =
        remote_exec::contract::error_spec_by_variant(variant);
    if (spec == nullptr) {
        spec = remote_exec::contract::error_spec_by_variant("Internal");
    }
    return spec;
}

} // namespace

const char* file_error_code_name(FileRpcCode code) {
    return file_spec(code)->wire;
}

remote_exec::contract::ErrorKind file_error_kind(FileRpcCode code) {
    return file_spec(code)->kind;
}

int file_error_status(FileRpcCode code) {
    return static_cast<int>(remote_exec::contract::error_kind_status(file_error_kind(code)));
}

FileReadRequestSpec prepare_file_read_request(const HttpRequest& request) {
    try {
        const Json body = parse_json_body(request);
        FileReadRequestSpec parsed;
        parsed.path = body.at("path").get<std::string>();
        parsed.has_offset = optional_u64_member(body, "offset", &parsed.offset);
        parsed.limit = required_u64_member(body, "limit");
        parsed.max_bytes = required_u64_member(body, "max_bytes");
        return parsed;
    } catch (const FileFailure&) {
        throw;
    } catch (const Json::exception& ex) {
        throw bad_request(ex.what());
    }
}

FileWriteRequestSpec prepare_file_write_request(const HttpRequest& request) {
    try {
        const Json body = parse_json_body(request);
        FileWriteRequestSpec parsed;
        parsed.path = body.at("path").get<std::string>();
        parsed.content = body.at("content").get<std::string>();
        parsed.max_bytes = required_u64_member(body, "max_bytes");
        return parsed;
    } catch (const FileFailure&) {
        throw;
    } catch (const Json::exception& ex) {
        throw bad_request(ex.what());
    }
}

FileEditRequestSpec prepare_file_edit_request(const HttpRequest& request) {
    try {
        const Json body = parse_json_body(request);
        FileEditRequestSpec parsed;
        parsed.path = body.at("path").get<std::string>();
        parsed.old_string = body.at("old_string").get<std::string>();
        parsed.new_string = body.at("new_string").get<std::string>();
        parsed.replace_all = body.value("replace_all", false);
        parsed.max_bytes = required_u64_member(body, "max_bytes");
        return parsed;
    } catch (const FileFailure&) {
        throw;
    } catch (const Json::exception& ex) {
        throw bad_request(ex.what());
    }
}
