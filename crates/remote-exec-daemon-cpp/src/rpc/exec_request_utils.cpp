#include "rpc/exec_request_utils.h"

#include <cerrno>

#include "exec/exec_types.h"
#include "platform/path_encoding.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"
#include "runtime/route_context.h"

namespace {

ExecPtySizeSpec requested_pty_size(bool has_size, const remote_exec::wire::ExecPtySize& size) {
    ExecPtySizeSpec result;
    result.present = false;
    result.rows = 0U;
    result.cols = 0U;
    if (!has_size) {
        return result;
    }
    if (size.rows == 0U || size.cols == 0U) {
        throw ExecRequestFailure(
            rpc_error_spec("invalid_pty_size")->kind,
            "invalid_pty_size",
            "PTY rows and cols must be between 1 and 65535"
        );
    }
    result.present = true;
    result.rows = size.rows;
    result.cols = size.cols;
    return result;
}

} // namespace

ExecRequestFailure::ExecRequestFailure(
    remote_exec::contract::ErrorKind kind_value,
    const std::string& code_value,
    const std::string& message_value,
    const char* reason_value,
    const std::string& workdir_value,
    int native_code_value
)
    : std::runtime_error(message_value), kind(kind_value), code(code_value), message(message_value),
      reason(reason_value ? reason_value : ""), workdir(workdir_value),
      native_code(native_code_value) {
}

void validate_exec_workdir(const std::string& workdir) {
    path_utils::PathMetadata metadata;
    errno = 0;
    if (!path_utils::path_metadata(workdir, &metadata)) {
        const int native_code = errno;
        const char* reason = native_code == ENOENT    ? "not_found"
                             : native_code == ENOTDIR ? "not_directory"
                                                      : "unavailable";
        throw ExecRequestFailure(
            rpc_error_spec("invalid_workdir")->kind,
            "invalid_workdir",
            "",
            reason,
            workdir,
            native_code
        );
    }
    if (!metadata.is_directory) {
        throw ExecRequestFailure(
            rpc_error_spec("invalid_workdir")->kind,
            "invalid_workdir",
            "",
            "not_directory",
            workdir
        );
    }
}

ExecStartRequestSpec prepare_exec_start_request(
    const ExecRequestContext& context,
    const remote_exec::wire::ExecStartRequest& request
) {
    ExecStartRequestSpec parsed;
    parsed.tty_requested = request.tty;
    if (parsed.tty_requested && !context.capabilities.supports_pty) {
        throw ExecRequestFailure(
            rpc_error_spec("tty_unsupported")->kind,
            "tty_unsupported",
            "tty is not supported on this host"
        );
    }

    parsed.login_requested = request.login.has ? request.login.value : context.allow_login_shell;
    if (parsed.login_requested && !context.allow_login_shell) {
        throw ExecRequestFailure(
            rpc_error_spec("login_shell_disabled")->kind,
            "login_shell_disabled",
            "login shells are disabled by daemon config"
        );
    }

    const std::string empty;
    const auto& shell_override = request.shell.has ? request.shell.value : empty;
    parsed.shell = platform::selected_shell(
        path_encoding::to_native_path(shell_override, context.paths.filename_encoding),
        context.default_shell,
        context.paths.windows_posix_root
    );
    parsed.windows_posix_root = context.paths.windows_posix_root;
    const auto& raw_workdir = request.workdir.has ? request.workdir.value : empty;
    try {
        parsed.workdir = resolve_typed_workdir(context.paths, raw_workdir);
    } catch (const path_encoding::Error&) {
        throw ExecRequestFailure(
            rpc_error_spec("invalid_workdir")->kind,
            "invalid_workdir",
            "",
            "filename_encoding",
            raw_workdir
        );
    }
    PathAuthority(context.paths).authorize(SANDBOX_EXEC_CWD, parsed.workdir);
    validate_exec_workdir(parsed.workdir);
    parsed.cmd = request.cmd;
    return parsed;
}

ExecWriteRequestSpec prepare_exec_write_request(const remote_exec::wire::ExecWriteStart& request) {
    ExecWriteRequestSpec parsed;
    parsed.daemon_session_id = request.daemon_session_id;
    parsed.pty_size = requested_pty_size(request.pty_size.has, request.pty_size.value);
    return parsed;
}
