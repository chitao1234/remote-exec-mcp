#include "rpc/exec_request_utils.h"

#include "exec/exec_types.h"
#include "platform/platform.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"
#include "rpc/server_request_utils.h"
#include "runtime/route_context.h"

namespace {

unsigned long requested_max_output_tokens(bool has_value, std::uint32_t value) {
    return has_value ? static_cast<unsigned long>(value) : DEFAULT_MAX_OUTPUT_TOKENS;
}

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
    const std::string& message_value
)
    : std::runtime_error(message_value), kind(kind_value), code(code_value),
      message(message_value) {
}

ExecStartRequestSpec prepare_exec_start_request(
    const ExecRequestContext& context,
    const remote_exec::wire::ExecStartRequest& request
) {
    ExecStartRequestSpec parsed;
    parsed.has_yield_time_ms = request.yield_time_ms.has;
    parsed.yield_time_ms =
        request.yield_time_ms.has ? static_cast<unsigned long>(request.yield_time_ms.value) : 0UL;
    parsed.max_output_tokens =
        requested_max_output_tokens(request.max_output_tokens.has, request.max_output_tokens.value);
    parsed.cmd = request.cmd;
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

    const std::string shell_override = request.shell.has ? request.shell.value : std::string();
    parsed.shell = platform::selected_shell(
        shell_override,
        context.default_shell,
        context.paths.windows_posix_root
    );
    parsed.windows_posix_root = context.paths.windows_posix_root;
    const std::string raw_workdir = request.workdir.has ? request.workdir.value : std::string();
    parsed.workdir = resolve_typed_workdir(context.paths, raw_workdir);
    PathAuthority(context.paths).authorize(SANDBOX_EXEC_CWD, parsed.workdir);
    return parsed;
}

ExecWriteRequestSpec prepare_exec_write_request(
    const remote_exec::wire::ExecWriteRequest& request
) {
    ExecWriteRequestSpec parsed;
    parsed.has_yield_time_ms = request.yield_time_ms.has;
    parsed.yield_time_ms =
        request.yield_time_ms.has ? static_cast<unsigned long>(request.yield_time_ms.value) : 0UL;
    parsed.max_output_tokens =
        requested_max_output_tokens(request.max_output_tokens.has, request.max_output_tokens.value);
    parsed.daemon_session_id = request.daemon_session_id;
    parsed.chars = request.chars;
    parsed.pty_size = requested_pty_size(request.pty_size.has, request.pty_size.value);
    return parsed;
}
