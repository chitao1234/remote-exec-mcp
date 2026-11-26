#include "platform/platform_macro.h"
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include <windows.h>
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
class ChildStandardHandles {
public:
    ChildStandardHandles() : handles_{} {}
    ~ChildStandardHandles() { close(); }

    bool prepare(STARTUPINFOA& startup) {
        const DWORD standards[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
        const HANDLE process = GetCurrentProcess();
        for (unsigned i = 0U; i < 3U; ++i) {
            const HANDLE original = GetStdHandle(standards[i]);
            if (i == 0U && (original == NULL || original == INVALID_HANDLE_VALUE)) {
                SECURITY_ATTRIBUTES security = {sizeof(security), NULL, TRUE};
                handles_[i] = CreateFileA(
                    "NUL",
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &security,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL,
                    NULL
                );
                if (handles_[i] == INVALID_HANDLE_VALUE) {
                    handles_[i] = NULL;
                    return false;
                }
            } else if (!DuplicateHandle(
                           process,
                           original,
                           process,
                           &handles_[i],
                           0U,
                           TRUE,
                           DUPLICATE_SAME_ACCESS
                       )) {
                return false;
            }
        }
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdInput = handles_[0];
        startup.hStdOutput = handles_[1];
        startup.hStdError = handles_[2];
        return true;
    }

    void close() {
        for (HANDLE& handle : handles_) {
            if (handle != NULL) {
                CloseHandle(handle);
                handle = NULL;
            }
        }
    }

private:
    ChildStandardHandles(const ChildStandardHandles&) = delete;
    ChildStandardHandles& operator=(const ChildStandardHandles&) = delete;
    HANDLE handles_[3];
};
#endif

int run_test_command(const std::string& command) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    std::vector<char> mutable_command(command.begin(), command.end());
    mutable_command.push_back('\0');

    STARTUPINFOA startup;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    ChildStandardHandles standard_handles;
    if (!standard_handles.prepare(startup)) {
        std::cerr << "run-tests: unable to prepare standard handles for '" << command << "' (error "
                  << GetLastError() << ")\n";
        return -1;
    }

    PROCESS_INFORMATION process;
    ZeroMemory(&process, sizeof(process));

    // Do not use std::system here. COMMAND.COM on Windows 9x reports success
    // for an aborting or nonzero child, which makes failing tests look passed.
    if (!CreateProcessA(
            NULL,
            &mutable_command[0],
            NULL,
            NULL,
            TRUE,
            0,
            NULL,
            NULL,
            &startup,
            &process
        )) {
        std::cerr << "run-tests: unable to start '" << command << "' (error " << GetLastError()
                  << ")\n";
        return -1;
    }
    standard_handles.close();

    DWORD exit_code = 1;
    if (WaitForSingleObject(process.hProcess, INFINITE) != WAIT_OBJECT_0
        || !GetExitCodeProcess(process.hProcess, &exit_code)) {
        exit_code = 1;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(exit_code);
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    const int status = std::system(command.c_str());
    if (status == -1) {
        return -1;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return status;
#endif
}

struct TestCase {
    std::string name;
    std::string command;
};

bool set_bundle_working_directory(const char* argv0) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    (void)argv0;
    char path[MAX_PATH + 1];
    const DWORD length = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return false;
    }
    path[length] = '\0';

    std::string executable_path(path);
    const std::string::size_type separator = executable_path.find_last_of("/\\");
    if (separator == std::string::npos) {
        return true;
    }
    const std::string directory = executable_path.substr(0, separator);
    return SetCurrentDirectoryA(directory.c_str()) != 0;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    const std::string executable_path(argv0 == NULL ? "" : argv0);
    const std::string::size_type separator = executable_path.find_last_of('/');
    if (separator == std::string::npos) {
        return true;
    }
    const std::string directory =
        separator == 0 ? std::string("/") : executable_path.substr(0, separator);
    return chdir(directory.c_str()) == 0;
#endif
}

bool configure_test_logging() {
    const char* configured = std::getenv("REMOTE_EXEC_LOG");
    if (configured != NULL && configured[0] != '\0') {
        return true;
    }

    const char* fallback = std::getenv("REMOTE_EXEC_TEST_LOG");
    const char* value = fallback != NULL && fallback[0] != '\0' ? fallback : "off";
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    return SetEnvironmentVariableA("REMOTE_EXEC_LOG", value) != 0;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    return setenv("REMOTE_EXEC_LOG", value, 1) == 0;
#endif
}

bool configure_bundle_profile() {
    std::ifstream probe("NAMES.TXT");
    if (!probe)
        return true;
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    return SetEnvironmentVariableA("REMOTE_EXEC_TEST_BUNDLE83", "1") != 0;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    return setenv("REMOTE_EXEC_TEST_BUNDLE83", "1", 1) == 0;
#endif
}

std::string trim_left(const std::string& value) {
    const std::string::size_type first = value.find_first_not_of(" \t\r");
    return first == std::string::npos ? std::string() : value.substr(first);
}

std::string format_line_number(unsigned long line_number) {
    std::ostringstream output;
    output << line_number;
    return output.str();
}

bool load_manifest(std::vector<TestCase>& tests, std::string& error) {
    std::ifstream input("tests.txt");
    if (!input) {
        error = "unable to open tests.txt";
        return false;
    }

    std::string line;
    unsigned long line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.erase(line.size() - 1);
        }
        const std::string trimmed = trim_left(line);
        if (trimmed.empty() || trimmed[0] == '#') {
            continue;
        }

        const std::string::size_type separator = trimmed.find_first_of(" \t");
        if (separator == std::string::npos) {
            error = "tests.txt line " + format_line_number(line_number) + " is missing a command";
            return false;
        }

        TestCase test;
        test.name = trimmed.substr(0, separator);
        test.command = trim_left(trimmed.substr(separator));
        if (test.command.empty()) {
            error = "tests.txt line " + format_line_number(line_number) + " is missing a command";
            return false;
        }
        tests.push_back(test);
    }

    if (!input.eof()) {
        error = "unable to read tests.txt";
        return false;
    }
    if (tests.empty()) {
        error = "tests.txt does not contain any tests";
        return false;
    }
    return true;
}

const TestCase* find_test(const std::vector<TestCase>& tests, const std::string& name) {
    for (std::vector<TestCase>::const_iterator it = tests.begin(); it != tests.end(); ++it) {
        if (it->name == name) {
            return &*it;
        }
    }
    return NULL;
}

void print_usage(const char* program) {
    std::cout << "Usage: " << program << " [--list] [TEST ...]\n"
              << "Run every bundled test, or only the named tests.\n";
}

} // namespace

int main(int argc, char** argv) {
    if (!set_bundle_working_directory(argc > 0 ? argv[0] : NULL)) {
        std::cerr << "run-tests: unable to use the test bundle directory\n";
        return 2;
    }

    if (argc == 2 && std::string(argv[1]) == "--help") {
        print_usage(argv[0]);
        return 0;
    }

    if (!configure_test_logging()) {
        std::cerr << "run-tests: unable to configure test logging\n";
        return 2;
    }
    if (!configure_bundle_profile()) {
        std::cerr << "run-tests: unable to configure 8.3 bundle profile\n";
        return 2;
    }

    std::vector<TestCase> tests;
    std::string manifest_error;
    if (!load_manifest(tests, manifest_error)) {
        std::cerr << "run-tests: " << manifest_error << '\n';
        return 2;
    }

    if (argc == 2 && std::string(argv[1]) == "--list") {
        for (std::vector<TestCase>::const_iterator it = tests.begin(); it != tests.end(); ++it) {
            std::cout << it->name << '\n';
        }
        return 0;
    }

    std::vector<const TestCase*> selected;
    if (argc <= 1) {
        for (std::vector<TestCase>::const_iterator it = tests.begin(); it != tests.end(); ++it) {
            selected.push_back(&*it);
        }
    } else {
        for (int index = 1; index < argc; ++index) {
            const std::string name(argv[index]);
            if (name == "--help" || name == "--list") {
                std::cerr << "run-tests: " << name << " cannot be combined with test names\n";
                return 2;
            }
            const TestCase* test = find_test(tests, name);
            if (test == NULL) {
                std::cerr << "run-tests: unknown test '" << name << "'\n";
                return 2;
            }
            selected.push_back(test);
        }
    }

    for (std::vector<const TestCase*>::const_iterator it = selected.begin(); it != selected.end();
         ++it) {
        const TestCase& test = **it;
        std::cout << "[ RUN      ] " << test.name << std::endl;
        const int status = run_test_command(test.command);
        if (status != 0) {
            std::cerr << "[  FAILED  ] " << test.name << " (status " << status << ")\n";
            return 1;
        }
        std::cout << "[       OK ] " << test.name << std::endl;
    }

    std::cout << "[  PASSED  ] " << selected.size() << " test(s)\n";
    return 0;
}
