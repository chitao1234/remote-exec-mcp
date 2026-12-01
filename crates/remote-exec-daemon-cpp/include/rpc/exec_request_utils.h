#pragma once

#include <stdexcept>
#include <string>

#include "core/id_tlv_extensions.h"
#include "generated/contract.h"
#include "generated/wire_types.h"

struct ExecRequestContext;

class ExecRequestFailure : public std::runtime_error {
public:
    ExecRequestFailure(
        remote_exec::contract::ErrorKind kind,
        const std::string& code,
        const std::string& message,
        const char* reason = nullptr,
        const std::string& workdir = std::string(),
        int native_code = 0
    );

    remote_exec::contract::ErrorKind kind;
    std::string code;
    std::string message;
    std::string reason;
    std::string workdir;
    int native_code;
};

struct ExecPtySizeSpec {
    bool present;
    unsigned short rows;
    unsigned short cols;
};

struct ExecStartRequestSpec {
    std::string cmd;
    std::string workdir;
    std::string shell;
    std::string windows_posix_root;
    bool login_requested;
    bool tty_requested;
};

struct ExecWriteRequestSpec {
    std::string daemon_session_id;
    std::string chars;
    ExecPtySizeSpec pty_size;
};

ExecStartRequestSpec prepare_exec_start_request(
    const ExecRequestContext& context,
    const remote_exec::wire::ExecStartRequest& request
);
void validate_exec_workdir(const std::string& workdir);
ExecWriteRequestSpec prepare_exec_write_request(const remote_exec::wire::ExecWriteStart& request);
