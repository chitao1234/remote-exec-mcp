#define WIN32_LEAN_AND_MEAN
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

struct NativeClientId {
    HANDLE process;
    HANDLE thread;
};
struct NativeObjectAttributes {
    ULONG length;
    HANDLE root;
    void* name;
    ULONG attributes;
    void* descriptor;
    void* quality;
};
typedef LONG(WINAPI* QuerySystemFn)(ULONG, void*, ULONG, ULONG*);
typedef LONG(WINAPI* OpenThreadFn)(HANDLE*, DWORD, NativeObjectAttributes*, NativeClientId*);
typedef LONG(WINAPI* QueryProcessFn)(HANDLE, ULONG, void*, ULONG, ULONG*);

static DWORD word(const unsigned char* data, unsigned offset) {
    DWORD value;
    std::memcpy(&value, data + offset, 4);
    return value;
}
static WORD half(const unsigned char* data, unsigned offset) {
    WORD value;
    std::memcpy(&value, data + offset, 2);
    return value;
}
static bool read_memory(HANDLE process, DWORD address, void* data, DWORD bytes, DWORD* got = 0) {
    SIZE_T count = 0;
    const BOOL ok =
        ReadProcessMemory(process, reinterpret_cast<const void*>(address), data, bytes, &count);
    if (got)
        *got = static_cast<DWORD>(count);
    return ok && count == bytes;
}
static void print_unicode(const WCHAR* value, unsigned length) {
    for (unsigned i = 0; i < length; ++i) {
        unsigned c = value[i];
        if (c < 0x80)
            std::putchar(c);
        else if (c < 0x800) {
            std::putchar(0xc0 | (c >> 6));
            std::putchar(0x80 | (c & 63));
        } else {
            std::putchar(0xe0 | (c >> 12));
            std::putchar(0x80 | ((c >> 6) & 63));
            std::putchar(0x80 | (c & 63));
        }
    }
}
static void print_remote_name(HANDLE process, const unsigned char* record, unsigned descriptor) {
    const unsigned bytes = half(record, descriptor);
    const DWORD ptr = word(record, descriptor + 4);
    WCHAR name[512];
    if (bytes && bytes <= sizeof(name) && read_memory(process, ptr, name, bytes))
        print_unicode(name, bytes / 2);
    else
        std::printf("<unreadable name ptr=%08lx bytes=%u>", ptr, bytes);
}
static void dump_memory(HANDLE process, QueryProcessFn query) {
    if (!query)
        return;
    unsigned char vm[48] = {};
    ULONG used = 0;
    LONG status = query(process, 3, vm, 44, &used);
    if (status < 0)
        status = query(process, 3, vm, 48, &used);
    if (status < 0) {
        std::printf("MEMORY ProcessVmCounters status=%08lx\n", static_cast<ULONG>(status));
        return;
    }
    std::printf(
        "MEMORY virtual=%lu peak_virtual=%lu working_set=%lu peak_working_set=%lu page_faults=%lu "
        "pagefile_commit=%lu peak_pagefile_commit=%lu bytes\n",
        word(vm, 4),
        word(vm, 0),
        word(vm, 16),
        word(vm, 12),
        word(vm, 8),
        word(vm, 36),
        word(vm, 40)
    );
}
static void print_parameters(HANDLE process, DWORD parameters) {
    unsigned char data[80] = {};
    if (!parameters || !read_memory(process, parameters, data, sizeof(data))) {
        std::printf("PARAMETERS unreadable address=%08lx error=%lu\n", parameters, GetLastError());
        return;
    }
    const DWORD flags = word(data, 8);
    if (!(flags & 1U)) {
        for (unsigned offset = 56; offset <= 64; offset += 8) {
            DWORD pointer = word(data, offset + 4);
            if (pointer) {
                pointer += parameters;
                std::memcpy(data + offset + 4, &pointer, 4);
            }
        }
    }
    std::printf("PARAMETERS address=%08lx flags=%08lx image=", parameters, flags);
    print_remote_name(process, data, 56);
    std::printf(" command=");
    print_remote_name(process, data, 64);
    std::putchar('\n');
}
static bool pe_image_info(HANDLE process, DWORD base, DWORD* size, DWORD* entry) {
    unsigned char dos[64] = {}, pe[84] = {};
    if (!read_memory(process, base, dos, sizeof(dos)) || half(dos, 0) != 0x5a4dU)
        return false;
    const DWORD offset = word(dos, 60);
    if (offset > 1024U * 1024U || !read_memory(process, base + offset, pe, sizeof(pe))
        || word(pe, 0) != 0x4550U)
        return false;
    *size = word(pe, 80);
    *entry = base + word(pe, 40);
    return true;
}
static void dump_modules(HANDLE process, QueryProcessFn query) {
    if (!query) {
        std::puts("MODULES NtQueryInformationProcess unavailable");
        return;
    }
    unsigned char basic[24] = {};
    ULONG used = 0;
    const LONG status = query(process, 0, basic, sizeof(basic), &used);
    if (status < 0) {
        std::printf(
            "MODULES NtQueryInformationProcess status=%08lx\n",
            static_cast<unsigned long>(status)
        );
        return;
    }
    const DWORD peb = word(basic, 4);
    unsigned char block[32] = {};
    if (!read_memory(process, peb, block, sizeof(block))) {
        std::printf("MODULES unreadable PEB=%08lx error=%lu\n", peb, GetLastError());
        return;
    }
    const DWORD image = word(block, 8), ldr = word(block, 12);
    std::printf("PEB=%08lx image=%08lx loader=%08lx\n", peb, image, ldr);
    print_parameters(process, word(block, 16));
    if (!read_memory(process, ldr, block, sizeof(block))) {
        std::printf("MODULES unreadable loader error=%lu\n", GetLastError());
        return;
    }
    const DWORD head = ldr + 12;
    DWORD next = word(block, 12);
    unsigned count = 0;
    while (next && next != head && ++count <= 256) {
        unsigned char entry[64] = {};
        if (!read_memory(process, next, entry, sizeof(entry))) {
            std::printf("MODULES unreadable entry=%08lx error=%lu\n", next, GetLastError());
            break;
        }
        DWORD image_size = 0, entry_point = word(entry, 28);
        const bool valid_pe = pe_image_info(process, word(entry, 24), &image_size, &entry_point);
        std::printf(
            "MODULE base=%08lx size=%08lx entry=%08lx pe_valid=%u name=",
            word(entry, 24),
            image_size,
            entry_point,
            valid_pe ? 1U : 0U
        );
        print_remote_name(process, entry, 44);
        std::printf(" path=");
        print_remote_name(process, entry, 36);
        std::putchar('\n');
        const DWORD following = word(entry, 0);
        if (following == next)
            break;
        next = following;
    }
}
static unsigned thread_layout(
    const unsigned char* record,
    unsigned bytes,
    unsigned threads,
    DWORD pid
) {
    if (!threads || threads > 65536 || bytes < threads * 64U)
        return 0;
    const unsigned maximum = bytes - threads * 64U < 512U ? bytes - threads * 64U : 512U;
    for (unsigned start = 80; start <= maximum; start += 4) {
        bool valid = true;
        for (unsigned n = 0; n < threads; ++n) {
            const unsigned off = start + n * 64U;
            if (word(record, off + 32) != pid || !word(record, off + 36)
                || word(record, off + 52) > 12U || word(record, off + 56) > 128U) {
                valid = false;
                break;
            }
        }
        if (valid)
            return start;
    }
    return 0;
}
static void dump_thread(
    HANDLE process,
    DWORD pid,
    const unsigned char* info,
    OpenThreadFn open_thread
) {
    const DWORD tid = word(info, 36);
    std::printf(
        "THREAD tid=%lu start=%08lx state=%lu wait_reason=%lu context_switches=%lu\n",
        tid,
        word(info, 28),
        word(info, 52),
        word(info, 56),
        word(info, 48)
    );
    std::fflush(stdout);
    if (tid == GetCurrentThreadId() && pid == GetCurrentProcessId()) {
        std::puts("THREAD skipped own current thread");
        return;
    }
    NativeObjectAttributes attributes = {sizeof(attributes), 0, 0, 0, 0, 0};
    NativeClientId client = {reinterpret_cast<HANDLE>(pid), reinterpret_cast<HANDLE>(tid)};
    HANDLE thread = 0;
    const LONG status = open_thread(
        &thread,
        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
        &attributes,
        &client
    );
    if (status < 0) {
        std::printf("THREAD NtOpenThread status=%08lx\n", static_cast<unsigned long>(status));
        return;
    }
    CONTEXT context = {};
    context.ContextFlags = CONTEXT_FULL;
    DWORD stack[128] = {}, stack_count = 0, frame[32][3] = {}, frames = 0;
    const DWORD previous = SuspendThread(thread);
    if (previous == static_cast<DWORD>(-1)) {
        std::printf("THREAD SuspendThread error=%lu\n", GetLastError());
        CloseHandle(thread);
        return;
    }
    const BOOL captured = GetThreadContext(thread, &context);
    const DWORD context_error = captured ? 0 : GetLastError();
    DWORD stack_error = 0;
    if (captured) {
        DWORD copied = 0;
        while (copied < sizeof(stack)) {
            const DWORD address = context.Esp + copied;
            DWORD ask = static_cast<DWORD>(sizeof(stack)) - copied;
            if (ask > 32U)
                ask = 32U;
            const DWORD page_remaining = 4096U - (address & 4095U);
            if (ask > page_remaining)
                ask = page_remaining;
            DWORD got = 0;
            if (!read_memory(
                    process,
                    address,
                    reinterpret_cast<unsigned char*>(stack) + copied,
                    ask,
                    &got
                )) {
                copied += got;
                stack_error = GetLastError();
                break;
            }
            copied += got;
        }
        stack_count = copied / 4;
        DWORD cursor = context.Ebp;
        for (unsigned n = 0;
             n < 32 && cursor >= context.Esp && cursor - context.Esp < 16U * 1024U * 1024U;
             n++) {
            DWORD pair[2] = {};
            if (!read_memory(process, cursor, pair, sizeof(pair)))
                break;
            frame[frames][0] = cursor;
            frame[frames][1] = pair[0];
            frame[frames][2] = pair[1];
            ++frames;
            if (pair[0] <= cursor || pair[0] - cursor > 16U * 1024U * 1024U)
                break;
            cursor = pair[0];
        }
    }
    const DWORD resumed = ResumeThread(thread);
    const DWORD resume_error = resumed == static_cast<DWORD>(-1) ? GetLastError() : 0;
    CloseHandle(thread);
    std::printf(
        "THREAD suspension previous=%lu resume_previous=%lu resume_error=%lu\n",
        previous,
        resumed,
        resume_error
    );
    if (!captured) {
        std::printf("THREAD GetThreadContext error=%lu\n", context_error);
        return;
    }
    std::printf(
        "REG EIP=%08lx ESP=%08lx EBP=%08lx EFLAGS=%08lx CS=%08lx SS=%08lx\n",
        context.Eip,
        context.Esp,
        context.Ebp,
        context.EFlags,
        context.SegCs,
        context.SegSs
    );
    std::printf(
        "REG EAX=%08lx EBX=%08lx ECX=%08lx EDX=%08lx ESI=%08lx EDI=%08lx\n",
        context.Eax,
        context.Ebx,
        context.Ecx,
        context.Edx,
        context.Esi,
        context.Edi
    );
    std::printf("STACK words=%lu last_error=%lu\n", stack_count, stack_error);
    for (DWORD n = 0; n < stack_count; n += 4) {
        std::printf("%08lx:", context.Esp + n * 4);
        for (DWORD j = n; j < stack_count && j < n + 4; ++j)
            std::printf(" %08lx", stack[j]);
        std::putchar('\n');
    }
    for (unsigned n = 0; n < frames; ++n)
        std::printf(
            "FRAME %u ebp=%08lx next=%08lx return=%08lx\n",
            n,
            frame[n][0],
            frame[n][1],
            frame[n][2]
        );
}

// Snapshot system memory and every process/thread count without suspending
// threads. The watched process gets per-thread wait state and context-switch
// counts, which makes this safe to call while the supervised test is live.
static bool snapshot_system(
    QuerySystemFn query,
    DWORD watched_pid,
    unsigned sample,
    DWORD elapsed
) {
    std::printf(
        "SUPERVISOR_SNAPSHOT_PHASE sample=%u stage=begin elapsed_ms=%lu\n",
        sample,
        static_cast<unsigned long>(elapsed)
    );
    std::fflush(stdout);
    std::printf(
        "SUPERVISOR sample=%u elapsed_ms=%lu watched_pid=%lu\n",
        sample,
        static_cast<unsigned long>(elapsed),
        static_cast<unsigned long>(watched_pid)
    );
    typedef void(WINAPI * MemoryFn)(LPMEMORYSTATUS);
    MemoryFn memory = reinterpret_cast<MemoryFn>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "GlobalMemoryStatus")
    );
    if (memory) {
        MEMORYSTATUS status = {};
        status.dwLength = sizeof(status);
        memory(&status);
        std::printf(
            "SYSTEM_MEMORY load=%lu physical=%lu free_physical=%lu pagefile=%lu "
            "free_pagefile=%lu virtual=%lu free_virtual=%lu\n",
            status.dwMemoryLoad,
            status.dwTotalPhys,
            status.dwAvailPhys,
            status.dwTotalPageFile,
            status.dwAvailPageFile,
            status.dwTotalVirtual,
            status.dwAvailVirtual
        );
    } else {
        std::printf("SYSTEM_MEMORY unavailable error=%lu\n", GetLastError());
    }
    std::printf("SUPERVISOR_SNAPSHOT_PHASE sample=%u stage=memory_done\n", sample);
    std::fflush(stdout);

    std::vector<unsigned char> bytes(65536U);
    ULONG used = 0U;
    LONG status;
    for (;;) {
        used = 0U;
        status = query(5U, bytes.data(), static_cast<ULONG>(bytes.size()), &used);
        if (status >= 0)
            break;
        if (static_cast<ULONG>(status) != 0xc0000004UL || bytes.size() >= 32U * 1024U * 1024U) {
            std::printf(
                "SYSTEM_PROCESSES error status=%08lx allocated=%lu used=%lu\n",
                static_cast<unsigned long>(status),
                static_cast<unsigned long>(bytes.size()),
                static_cast<unsigned long>(used)
            );
            std::fflush(stdout);
            return false;
        }
        bytes.resize(used > bytes.size() ? used + 65536U : bytes.size() * 2U);
    }
    std::printf(
        "SUPERVISOR_SNAPSHOT_PHASE sample=%u stage=process_query_done used=%lu\n",
        sample,
        static_cast<unsigned long>(used)
    );
    std::fflush(stdout);

    const unsigned length = used && used <= bytes.size() ? used : bytes.size();
    unsigned process_count = 0U;
    unsigned long thread_count = 0UL;
    unsigned long long working_set_total = 0ULL;
    unsigned long long commit_total = 0ULL;
    bool watched_found = false;
    for (unsigned offset = 0U; offset + 80U <= length;) {
        const unsigned char* record = bytes.data() + offset;
        const unsigned next = word(record, 0U);
        const unsigned span = next ? next : length - offset;
        const unsigned threads = word(record, 4U);
        const DWORD pid = word(record, 68U);
        if (span < 80U || span > length - offset) {
            std::printf(
                "SYSTEM_PROCESSES invalid_record offset=%u next=%u length=%u\n",
                offset,
                next,
                length
            );
            std::fflush(stdout);
            return false;
        }
        ++process_count;
        thread_count += threads;
        const unsigned start = thread_layout(record, span, threads, pid);
        const unsigned long working_set = start >= 136U ? word(record, 104U) : 0UL;
        const unsigned long pagefile_commit = start >= 136U ? word(record, 124U) : 0UL;
        working_set_total += working_set;
        commit_total += pagefile_commit;
        std::printf(
            "PROCESS pid=%lu parent=%lu threads=%u ws=%lu pagefile_commit=%lu name=",
            static_cast<unsigned long>(pid),
            static_cast<unsigned long>(word(record, 72U)),
            threads,
            working_set,
            pagefile_commit
        );
        const unsigned name_bytes = half(record, 56U);
        const DWORD name_address = word(record, 60U);
        const DWORD buffer_address = reinterpret_cast<DWORD>(bytes.data());
        if (name_bytes && name_address >= buffer_address && name_address - buffer_address < length
            && name_bytes <= length - (name_address - buffer_address)) {
            print_unicode(reinterpret_cast<const WCHAR*>(name_address), name_bytes / sizeof(WCHAR));
        } else {
            std::printf("<none>");
        }
        std::putchar('\n');
        if (watched_pid && pid == watched_pid) {
            watched_found = true;
            if (!start) {
                std::puts("WATCHED_PROCESS thread_layout=unknown");
            } else {
                for (unsigned i = 0U; i < threads; ++i) {
                    const unsigned char* thread = record + start + i * 64U;
                    std::printf(
                        "WATCHED_THREAD tid=%lu start=%08lx state=%lu wait_reason=%lu "
                        "context_switches=%lu\n",
                        static_cast<unsigned long>(word(thread, 36U)),
                        static_cast<unsigned long>(word(thread, 28U)),
                        static_cast<unsigned long>(word(thread, 52U)),
                        static_cast<unsigned long>(word(thread, 56U)),
                        static_cast<unsigned long>(word(thread, 48U))
                    );
                }
            }
        }
        std::fflush(stdout);
        if (!next)
            break;
        offset += next;
    }
    std::printf(
        "SYSTEM_SUMMARY processes=%u threads=%lu working_set_bytes=%llu "
        "pagefile_commit_bytes=%llu watched_found=%u\n",
        process_count,
        thread_count,
        working_set_total,
        commit_total,
        watched_found ? 1U : 0U
    );
    std::fflush(stdout);
    return true;
}

struct SupervisorState {
    SupervisorState(QuerySystemFn query_fn, DWORD child_pid, DWORD start_tick, unsigned period)
        : query(query_fn), pid(child_pid), started(start_tick), interval(period), sample(0U),
          snapshot_started(0U), stop(false), in_snapshot(false), done(false) {}

    QuerySystemFn query;
    DWORD pid;
    DWORD started;
    unsigned interval;
    unsigned sample;
    DWORD snapshot_started;
    bool stop;
    bool in_snapshot;
    bool done;
    std::mutex mutex;
    std::condition_variable condition;
};

static void sample_until_stopped(const std::shared_ptr<SupervisorState>& state) {
    for (;;) {
        unsigned sample = 0U;
        DWORD elapsed = 0U;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            if (state->stop)
                break;
            state->in_snapshot = true;
            state->snapshot_started = GetTickCount();
            sample = ++state->sample;
            elapsed = state->snapshot_started - state->started;
        }

        std::printf(
            "SUPERVISOR_SNAPSHOT_BEGIN sample=%u elapsed_ms=%lu child_pid=%lu\n",
            sample,
            static_cast<unsigned long>(elapsed),
            static_cast<unsigned long>(state->pid)
        );
        std::fflush(stdout);
        const DWORD snapshot_started = GetTickCount();
        const bool snapshot_ok = snapshot_system(state->query, state->pid, sample, elapsed);
        std::printf(
            "SUPERVISOR_SNAPSHOT_END sample=%u duration_ms=%lu ok=%u\n",
            sample,
            static_cast<unsigned long>(GetTickCount() - snapshot_started),
            snapshot_ok ? 1U : 0U
        );
        std::fflush(stdout);
        if (!snapshot_ok) {
            std::puts("SUPERVISOR snapshot returned failure; child remains running");
            std::fflush(stdout);
        }

        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->in_snapshot = false;
        }
        state->condition.notify_all();

        std::unique_lock<std::mutex> lock(state->mutex);
        if (state->condition.wait_for(lock, std::chrono::milliseconds(state->interval), [state]() {
                return state->stop;
            }))
            break;
    }

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->in_snapshot = false;
        state->done = true;
    }
    state->condition.notify_all();
}

static void stop_sampler(std::thread* sampler, const std::shared_ptr<SupervisorState>& state) {
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->stop = true;
    }
    state->condition.notify_all();

    std::unique_lock<std::mutex> lock(state->mutex);
    const bool stopped =
        state->condition.wait_for(lock, std::chrono::seconds(1), [state]() { return state->done; });
    lock.unlock();

    if (stopped) {
        sampler->join();
    } else {
        std::puts("SUPERVISOR sampler still inside a blocked snapshot; detaching before exit");
        std::fflush(stdout);
        sampler->detach();
    }
}

static std::string quote_command_arg(const char* value) {
    const std::string argument(value ? value : "");
    bool quote = argument.empty();
    for (std::string::size_type i = 0U; i < argument.size(); ++i)
        if (argument[i] == ' ' || argument[i] == '\t' || argument[i] == '"')
            quote = true;
    if (!quote)
        return argument;
    std::string result(1U, '"');
    std::size_t slashes = 0U;
    for (std::string::size_type i = 0U; i < argument.size(); ++i) {
        const char ch = argument[i];
        if (ch == '\\') {
            ++slashes;
            continue;
        }
        if (ch == '"') {
            result.append(slashes * 2U + 1U, '\\');
            result.push_back('"');
            slashes = 0U;
            continue;
        }
        result.append(slashes, '\\');
        slashes = 0U;
        result.push_back(ch);
    }
    result.append(slashes * 2U, '\\');
    result.push_back('"');
    return result;
}

static int supervise(int argc, char** argv, QuerySystemFn query) {
    if (argc < 4) {
        std::puts("usage: CTX.EXE --supervise INTERVAL_MS COMMAND [ARG ...]");
        return 2;
    }
    char* end = 0;
    const unsigned long interval = std::strtoul(argv[2], &end, 10);
    if (end == argv[2] || *end || interval < 250UL || interval > 60000UL) {
        std::puts("supervisor interval must be 250..60000 ms");
        return 2;
    }
    std::string command;
    for (int i = 3; i < argc; ++i) {
        if (!command.empty())
            command.push_back(' ');
        command += quote_command_arg(argv[i]);
    }
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');
    STARTUPINFOA startup = {};
    startup.cb = sizeof(startup);
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE error = GetStdHandle(STD_ERROR_HANDLE);
    if (input && input != INVALID_HANDLE_VALUE && output && output != INVALID_HANDLE_VALUE && error
        && error != INVALID_HANDLE_VALUE) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input;
        startup.hStdOutput = output;
        startup.hStdError = error;
    }
    char application[MAX_PATH];
    char* file_part = 0;
    const DWORD application_length = GetFullPathNameA(argv[3], MAX_PATH, application, &file_part);
    if (!application_length || application_length >= MAX_PATH) {
        std::printf(
            "SUPERVISOR GetFullPathName failed error=%lu command=%s\n",
            GetLastError(),
            command.c_str()
        );
        return 3;
    }
    PROCESS_INFORMATION process = {};
    if (!CreateProcessA(
            application,
            mutable_command.data(),
            0,
            0,
            TRUE,
            0,
            0,
            0,
            &startup,
            &process
        )) {
        std::printf(
            "SUPERVISOR CreateProcess failed error=%lu command=%s\n",
            GetLastError(),
            command.c_str()
        );
        return 3;
    }
    CloseHandle(process.hThread);
    const DWORD started = GetTickCount();
    std::printf(
        "SUPERVISOR_STARTED pid=%lu interval_ms=%lu command=%s\n",
        static_cast<unsigned long>(process.dwProcessId),
        interval,
        command.c_str()
    );
    std::fflush(stdout);
    const std::shared_ptr<SupervisorState> state(
        new SupervisorState(query, process.dwProcessId, started, static_cast<unsigned>(interval))
    );
    std::thread sampler([state]() { sample_until_stopped(state); });
    std::printf("SUPERVISOR_SAMPLER_STARTED child_pid=%lu\n", process.dwProcessId);
    std::fflush(stdout);
    bool sampler_stall_reported = false;
    for (;;) {
        const DWORD waited = WaitForSingleObject(process.hProcess, 250UL);
        if (waited == WAIT_OBJECT_0) {
            DWORD exit_code = 1U;
            if (!GetExitCodeProcess(process.hProcess, &exit_code)) {
                std::printf("SUPERVISOR GetExitCodeProcess failed error=%lu\n", GetLastError());
                exit_code = 1U;
            }
            std::printf("SUPERVISOR_EXIT pid=%lu code=%lu\n", process.dwProcessId, exit_code);
            std::fflush(stdout);
            stop_sampler(&sampler, state);
            CloseHandle(process.hProcess);
            return static_cast<int>(exit_code);
        }
        if (waited != WAIT_TIMEOUT) {
            std::printf("SUPERVISOR wait failed error=%lu\n", GetLastError());
            stop_sampler(&sampler, state);
            CloseHandle(process.hProcess);
            return 4;
        }
        DWORD snapshot_started = 0U;
        unsigned sample = 0U;
        bool in_snapshot = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            snapshot_started = state->snapshot_started;
            sample = state->sample;
            in_snapshot = state->in_snapshot;
        }
        if (in_snapshot && !sampler_stall_reported
            && GetTickCount() - snapshot_started >= (interval < 2500UL ? 5000UL : interval * 2UL)) {
            std::printf(
                "SUPERVISOR_SAMPLER_STALLED sample=%u active_ms=%lu child_pid=%lu\n",
                sample,
                static_cast<unsigned long>(GetTickCount() - snapshot_started),
                static_cast<unsigned long>(process.dwProcessId)
            );
            std::fflush(stdout);
            sampler_stall_reported = true;
        }
    }
}

int main(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--read") == 0) {
        const DWORD pid = std::strtoul(argv[2], 0, 0), address = std::strtoul(argv[3], 0, 0),
                    count = std::strtoul(argv[4], 0, 0);
        if (count > 4096)
            return 2;
        HANDLE process = OpenProcess(PROCESS_VM_READ, FALSE, pid);
        if (!process) {
            std::printf("OpenProcess error=%lu\n", GetLastError());
            return 3;
        }
        std::vector<unsigned char> bytes(count);
        DWORD got = 0;
        const bool ok = read_memory(process, address, bytes.data(), count, &got);
        std::printf(
            "READ pid=%lu address=%08lx count=%lu ok=%u got=%lu error=%lu\n",
            pid,
            address,
            count,
            ok ? 1U : 0U,
            got,
            ok ? 0 : GetLastError()
        );
        for (DWORD i = 0; i + 4 <= got; i += 4)
            std::printf("%08lx: %08lx\n", address + i, word(bytes.data(), i));
        CloseHandle(process);
        return ok ? 0 : 1;
    }
    if (argc >= 2 && std::strcmp(argv[1], "--supervise") == 0) {
        const HMODULE native = GetModuleHandleA("ntdll.dll");
        const QuerySystemFn query =
            reinterpret_cast<QuerySystemFn>(GetProcAddress(native, "NtQuerySystemInformation"));
        if (!query) {
            std::puts("SUPERVISOR NtQuerySystemInformation unavailable");
            return 3;
        }
        return supervise(argc, argv, query);
    }

    DWORD wanted = 0;
    if (argc == 3 && std::strcmp(argv[1], "--pid") == 0)
        wanted = std::strtoul(argv[2], 0, 0);
    else if (argc != 1 && !(argc == 2 && std::strcmp(argv[1], "--list") == 0)) {
        std::puts(
            "usage: CTX.EXE [--list | --pid PID | --supervise INTERVAL_MS COMMAND [ARG ...]]"
        );
        return 2;
    }
    std::printf("CTX NT31 safe context probe version=3 self=%lu\n", GetCurrentProcessId());
    std::fflush(stdout);
    const HMODULE native = GetModuleHandleA("ntdll.dll");
    const QuerySystemFn query =
        reinterpret_cast<QuerySystemFn>(GetProcAddress(native, "NtQuerySystemInformation"));
    const OpenThreadFn open_thread =
        reinterpret_cast<OpenThreadFn>(GetProcAddress(native, "NtOpenThread"));
    const QueryProcessFn query_process =
        reinterpret_cast<QueryProcessFn>(GetProcAddress(native, "NtQueryInformationProcess"));
    if (!query || !open_thread) {
        std::printf(
            "missing native entry query=%p open_thread=%p\n",
            reinterpret_cast<void*>(query),
            reinterpret_cast<void*>(open_thread)
        );
        return 3;
    }
    std::vector<unsigned char> bytes(65536);
    ULONG used = 0;
    LONG status;
    for (;;) {
        used = 0;
        status = query(5, bytes.data(), bytes.size(), &used);
        if (status >= 0)
            break;
        if (static_cast<ULONG>(status) != 0xc0000004UL || bytes.size() >= 32U * 1024U * 1024U) {
            std::printf(
                "NtQuerySystemInformation status=%08lx allocated=%lu used=%lu\n",
                static_cast<ULONG>(status),
                static_cast<unsigned long>(bytes.size()),
                used
            );
            return 4;
        }
        bytes.resize(used > bytes.size() ? used + 65536 : bytes.size() * 2);
    }
    const unsigned length = used && used <= bytes.size() ? used : bytes.size();
    bool found = false;
    for (unsigned offset = 0; offset + 80 <= length;) {
        const unsigned char* record = bytes.data() + offset;
        const unsigned next = word(record, 0);
        const unsigned span = next ? next : length - offset;
        const unsigned threads = word(record, 4);
        const DWORD pid = word(record, 68);
        if (span < 80 || span > length - offset) {
            std::printf("invalid record offset=%u next=%u length=%u\n", offset, next, length);
            return 5;
        }
        const unsigned start = thread_layout(record, span, threads, pid);
        std::printf(
            "PROCESS pid=%lu parent=%lu threads=%u record_bytes=%u thread_offset=%u name=",
            pid,
            word(record, 72),
            threads,
            span,
            start
        );
        const unsigned namesize = half(record, 56);
        const DWORD nameptr = word(record, 60);
        const DWORD begin = reinterpret_cast<DWORD>(bytes.data());
        if (namesize && nameptr >= begin && nameptr - begin < length
            && namesize <= length - (nameptr - begin))
            print_unicode(reinterpret_cast<const WCHAR*>(nameptr), namesize / 2);
        else
            std::printf("<none>");
        if (start >= 136)
            std::printf(
                " WS=%lu peakWS=%lu faults=%lu pagefile_commit=%lu",
                word(record, 104),
                word(record, 100),
                word(record, 96),
                word(record, 124)
            );
        std::putchar('\n');
        std::fflush(stdout);
        if (wanted && pid == wanted) {
            found = true;
            if (!start) {
                std::puts("ERROR unable to validate thread layout; raw words:");
                for (unsigned i = 0; i < span && i < 512; i += 4)
                    std::printf("%03u=%08lx%c", i, word(record, i), (i % 32 == 28) ? '\n' : ' ');
                return 6;
            }
            HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            if (!process) {
                std::printf("OpenProcess error=%lu\n", GetLastError());
                return 7;
            }
            dump_memory(process, query_process);
            dump_modules(process, query_process);
            for (unsigned i = 0; i < threads; ++i)
                dump_thread(process, pid, record + start + i * 64U, open_thread);
            CloseHandle(process);
        }
        if (!next)
            break;
        offset += next;
    }
    if (wanted && !found) {
        std::puts("PID not found");
        return 8;
    }
    return 0;
}
