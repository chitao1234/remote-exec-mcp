#include "platform/platform.h"
#include "platform/platform_macro.h"

#include <cstdlib>
#include <windows.h>

#include "platform/host_path.h"
#include "platform/win32_shell.h"
#include "policy/path_compare.h"

namespace {

using platform_detail::is_windows_bash_family;
using platform_detail::is_windows_cmd_family;
using platform_detail::is_windows_command_family;
using platform_detail::shell_basename_lower;

bool is_windows_powershell_family(const std::string& lower) {
    return lower == "powershell.exe" || lower == "powershell" || lower == "pwsh.exe"
           || lower == "pwsh";
}

bool is_windows_nt_version(DWORD version) {
    return (version & 0x80000000UL) == 0;
}

std::string windows_default_shell_for_version(DWORD version) {
    return is_windows_nt_version(version) ? "cmd.exe" : "command.com";
}

std::string windows_default_shell_fallback() {
    return windows_default_shell_for_version(GetVersion());
}

std::string resolve_windows_shell_path(
    const std::string& shell,
    const std::string& windows_posix_root
) {
    std::string resolved;
    if (host_path::resolve_absolute_input(shell, windows_posix_root, &resolved)) {
        return resolved;
    }
    return shell;
}

} // namespace

namespace platform {

std::string resolve_default_shell(
    const std::string& configured_default_shell,
    const std::string& windows_posix_root
) {
    if (!configured_default_shell.empty()) {
        return resolve_windows_shell_path(configured_default_shell, windows_posix_root);
    }
    const char* comspec = std::getenv("COMSPEC");
    if (comspec != nullptr && comspec[0] != '\0') {
        return comspec;
    }
    return windows_default_shell_fallback();
}

std::string selected_shell(
    const std::string& shell_override,
    const std::string& default_shell,
    const std::string& windows_posix_root
) {
    const std::string shell = shell_override.empty() ? default_shell : shell_override;
    return resolve_windows_shell_path(shell, windows_posix_root);
}

bool should_set_chere_invoking(const std::string& shell, const std::string& windows_posix_root) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_CYGWIN
    (void)shell;
    (void)windows_posix_root;
    return true;
#else
    if (platform_detail::is_windows_bash_family(platform_detail::shell_basename_lower(shell))) {
        return true;
    }
    return !windows_posix_root.empty() && host_path_is_within(shell, windows_posix_root);
#endif
}

std::vector<std::string> shell_argv(
    const std::string& shell,
    bool login,
    const std::string& command
) {
    std::vector<std::string> argv;
    argv.push_back(shell);

    const std::string lower = shell_basename_lower(shell);
    if (is_windows_powershell_family(lower)) {
        if (!login) {
            argv.push_back("-NoProfile");
        }
        argv.push_back("-Command");
        argv.push_back(command);
        return argv;
    }
    if (is_windows_bash_family(lower)) {
        if (login) {
            argv.push_back("-l");
        }
        argv.push_back("-c");
        argv.push_back(command);
        return argv;
    }
    if (is_windows_cmd_family(lower)) {
        if (!login) {
            argv.push_back("/D");
        }
        argv.push_back("/C");
        argv.push_back(command);
        return argv;
    }
    if (is_windows_command_family(lower)) {
        argv.push_back("/C");
        argv.push_back(command);
        return argv;
    }
    argv.push_back("/C");
    argv.push_back(command);

    return argv;
}

} // namespace platform
