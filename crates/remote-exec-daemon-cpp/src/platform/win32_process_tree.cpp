#include "platform/platform_macro.h"
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32

#include "platform/win32_process_tree.h"

#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <tlhelp32.h>

#include "core/exception_message.h"
#include "core/logging.h"
#include "platform/win32_dynamic.h"
#include "platform/win32_error.h"
#include "platform/win32_native_string.h"
#include "platform/win32_scoped.h"

namespace {

typedef HANDLE(WINAPI* CreateToolhelp32SnapshotFn)(DWORD, DWORD);
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
typedef BOOL(WINAPI* Process32FirstFn)(HANDLE, LPPROCESSENTRY32);
typedef BOOL(WINAPI* Process32NextFn)(HANDLE, LPPROCESSENTRY32);
#else
typedef BOOL(WINAPI* Process32FirstWFn)(HANDLE, LPPROCESSENTRY32W);
typedef BOOL(WINAPI* Process32NextWFn)(HANDLE, LPPROCESSENTRY32W);
#endif

struct ToolhelpApi {
    ToolhelpApi()
        : create_snapshot(nullptr), process_first(nullptr), process_next(nullptr), loaded(false) {}

    CreateToolhelp32SnapshotFn create_snapshot;
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    Process32FirstFn process_first;
    Process32NextFn process_next;
#else
    Process32FirstWFn process_first;
    Process32NextWFn process_next;
#endif
    bool loaded;
};

ToolhelpApi load_toolhelp_api() {
    ToolhelpApi api;
    HMODULE kernel32 = GetModuleHandleA("kernel32.dll");
    if (kernel32 == nullptr) {
        return api;
    }

    api.create_snapshot = remote_exec_win32::proc_address_as<CreateToolhelp32SnapshotFn>(
        GetProcAddress(kernel32, "CreateToolhelp32Snapshot")
    );
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    api.process_first = remote_exec_win32::proc_address_as<Process32FirstFn>(
        GetProcAddress(kernel32, "Process32First")
    );
    if (api.process_first == nullptr) {
        api.process_first = remote_exec_win32::proc_address_as<Process32FirstFn>(
            GetProcAddress(kernel32, "Process32FirstA")
        );
    }
    api.process_next = remote_exec_win32::proc_address_as<Process32NextFn>(
        GetProcAddress(kernel32, "Process32Next")
    );
    if (api.process_next == nullptr) {
        api.process_next = remote_exec_win32::proc_address_as<Process32NextFn>(
            GetProcAddress(kernel32, "Process32NextA")
        );
    }
#else
    api.process_first = remote_exec_win32::proc_address_as<Process32FirstWFn>(
        GetProcAddress(kernel32, "Process32FirstW")
    );
    api.process_next = remote_exec_win32::proc_address_as<Process32NextWFn>(
        GetProcAddress(kernel32, "Process32NextW")
    );
#endif
    api.loaded = api.create_snapshot != nullptr && api.process_first != nullptr
                 && api.process_next != nullptr;
    return api;
}

const ToolhelpApi& toolhelp_api() {
    static const ToolhelpApi api = load_toolhelp_api();
    return api;
}

struct ProcessEntry {
    ProcessEntry() : pid(0U), parent_pid(0U), waitable(true) {}

    DWORD pid;
    DWORD parent_pid;
    bool waitable;
};

bool is_win9x_vdm_host(const PROCESSENTRY32& entry) {
#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    if ((GetVersion() & 0x80000000UL) == 0U)
        return false;
    const char* name = entry.szExeFile;
    const char* leaf = name;
    for (const char* current = name; *current != '\0'; ++current) {
        if (*current == '/' || *current == '\\')
            leaf = current + 1;
    }
    const char vdm_host[] = "winoa386.mod";
    if (std::strlen(leaf) != sizeof(vdm_host) - 1U)
        return false;
    for (std::size_t i = 0U; i < sizeof(vdm_host) - 1U; ++i) {
        if (static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(leaf[i])))
            != static_cast<unsigned char>(vdm_host[i]))
            return false;
    }
    return true;
#else
    (void)entry;
    return false;
#endif
}

std::vector<ProcessEntry> snapshot_processes(const ToolhelpApi& api, bool* supported) {
    std::vector<ProcessEntry> entries;
    *supported = false;

    if (!api.loaded) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "process_tree",
            "Toolhelp process snapshot APIs are unavailable"
        );
        return entries;
    }

    UniqueHandle snapshot(api.create_snapshot(TH32CS_SNAPPROCESS, 0U));
    if (!snapshot.valid()) {
        const auto error = GetLastError();
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "process_tree",
            std::string("CreateToolhelp32Snapshot failed: ")
                + error_message_from_code("CreateToolhelp32Snapshot", error)
        );
        return entries;
    }

#ifdef REMOTE_EXEC_CPP_WINDOWS_ANSI_API
    PROCESSENTRY32 raw_entry;
#else
    PROCESSENTRY32W raw_entry;
#endif
    ZeroMemory(&raw_entry, sizeof(raw_entry));
    raw_entry.dwSize = sizeof(raw_entry);

    if (api.process_first(snapshot.get(), &raw_entry) == 0) {
        const DWORD error = GetLastError();
        if (error != ERROR_NO_MORE_FILES) {
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "process_tree",
                std::string("Process32First failed: ")
                    + error_message_from_code(
                        remote_exec_win32::native_api_name("Process32First").c_str(),
                        error
                    )
            );
        }
        return entries;
    }

    *supported = true;
    for (;;) {
        ProcessEntry entry;
        entry.pid = raw_entry.th32ProcessID;
        entry.parent_pid = raw_entry.th32ParentProcessID;
        // Toolhelp on Win9x exposes the Win16 compatibility host as a
        // process-tree node. Its descendants are real processes, but the host
        // itself is not waitable after TerminateProcess.
        entry.waitable = !is_win9x_vdm_host(raw_entry);
        entries.push_back(entry);

        raw_entry.dwSize = sizeof(raw_entry);
        if (api.process_next(snapshot.get(), &raw_entry) == 0) {
            const DWORD error = GetLastError();
            if (error != ERROR_NO_MORE_FILES) {
                REMOTE_EXEC_CPP_LOG(
                    LOG_WARN,
                    "process_tree",
                    std::string("Process32Next failed: ")
                        + error_message_from_code(
                            remote_exec_win32::native_api_name("Process32Next").c_str(),
                            error
                        )
                );
            }
            break;
        }
    }

    return entries;
}

void append_descendants(
    DWORD pid,
    const std::map<DWORD, std::vector<DWORD>>& children_by_parent,
    std::vector<DWORD>* process_ids
) {
    std::map<DWORD, std::vector<DWORD>>::const_iterator children = children_by_parent.find(pid);
    if (children == children_by_parent.end()) {
        return;
    }

    for (std::size_t i = 0; i < children->second.size(); ++i) {
        const DWORD child_pid = children->second[i];
        append_descendants(child_pid, children_by_parent, process_ids);
        process_ids->push_back(child_pid);
    }
}

} // namespace

namespace win32_process_tree {

namespace {

bool terminate_process_tree_impl(DWORD root_pid) {
    if (root_pid == 0U) {
        return false;
    }

    bool supported = false;
    const std::vector<ProcessEntry> entries = snapshot_processes(toolhelp_api(), &supported);
    if (!supported) {
        return false;
    }

    std::map<DWORD, std::vector<DWORD>> children_by_parent;
    std::set<DWORD> non_waitable;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].waitable)
            non_waitable.insert(entries[i].pid);
        if (entries[i].parent_pid != 0U && entries[i].pid != 0U
            && entries[i].pid != entries[i].parent_pid) {
            children_by_parent[entries[i].parent_pid].push_back(entries[i].pid);
        }
    }

    std::vector<DWORD> process_ids;
    append_descendants(root_pid, children_by_parent, &process_ids);
    // Pin all discovered identities before terminating a parent or waiting on
    // one child. No later action reopens a possibly reused descendant PID.
    std::vector<std::pair<DWORD, UniqueHandle>> targets;
    std::string failure;
    const auto remember_failure = [&](DWORD pid, const std::string& cause) {
        if (failure.empty())
            failure = "descendant " + std::to_string(pid) + ": " + cause;
        else
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "process_tree",
                LogMessageBuilder("additional process tree cleanup failure")
                    .field("root_pid", root_pid)
                    .field("pid", pid)
                    .quoted_field("reason", cause)
                    .str()
            );
    };
    for (const DWORD pid : process_ids) {
        if (non_waitable.find(pid) != non_waitable.end())
            continue;
        UniqueHandle process(OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid));
        if (process.valid()) {
            targets.emplace_back(pid, std::move(process));
        } else {
            const DWORD error = GetLastError();
            if (error != ERROR_INVALID_PARAMETER)
                remember_failure(pid, error_message_from_code("OpenProcess", error));
        }
    }
    for (const auto& process : targets) {
        try {
            (void)win32_process_tree::terminate_and_wait(process.second.get());
        } catch (...) {
            remember_failure(process.first, exception_message(std::current_exception()));
        }
    }
    if (!failure.empty())
        throw std::runtime_error(failure);
    return true;
}

} // namespace

bool terminate_and_wait(HANDLE process) {
    DWORD state = WaitForSingleObject(process, 0U);
    if (state == WAIT_OBJECT_0)
        return true;
    if (state == WAIT_FAILED)
        throw std::runtime_error(last_error_message("WaitForSingleObject(process)"));
    if (!TerminateProcess(process, 1U)) {
        const DWORD error = GetLastError();
        // A process can begin exiting between the initial wait and the
        // termination request. ERROR_ACCESS_DENIED then means termination is
        // already underway, and its owned handle remains safe to wait on.
        if (error == ERROR_ACCESS_DENIED) {
            const DWORD state = WaitForSingleObject(process, 100U);
            if (state == WAIT_OBJECT_0)
                return true;
            if (state == WAIT_FAILED)
                throw std::runtime_error(last_error_message("WaitForSingleObject(process)"));
        }
        throw std::runtime_error(error_message_from_code("TerminateProcess", error));
    }
    if (WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0)
        throw std::runtime_error(last_error_message("WaitForSingleObject(terminated process)"));
    return true;
}

bool process_tree_snapshot_supported() {
    return toolhelp_api().loaded;
}

bool terminate_process_descendants(DWORD root_pid) {
    return terminate_process_tree_impl(root_pid);
}

} // namespace win32_process_tree

#endif
