#include <cstdio>
#include <windows.h>
int main() {
    typedef void(WINAPI * MemoryFn)(LPMEMORYSTATUS);
    MemoryFn memory = reinterpret_cast<MemoryFn>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "GlobalMemoryStatus")
    );
    if (!memory) {
        std::puts("GlobalMemoryStatus unavailable");
        return 1;
    }
    MEMORYSTATUS status = {};
    status.dwLength = sizeof(status);
    memory(&status);
    std::printf(
        "load=%lu physical=%lu free=%lu page=%lu free=%lu virtual=%lu free=%lu\n",
        status.dwMemoryLoad,
        status.dwTotalPhys,
        status.dwAvailPhys,
        status.dwTotalPageFile,
        status.dwAvailPageFile,
        status.dwTotalVirtual,
        status.dwAvailVirtual
    );
}
