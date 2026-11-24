#define WIN32_LEAN_AND_MEAN
#include <cstdio>
#include <windows.h>
static void convert(UINT cp, DWORD flags, const char* name, const char* data, int size) {
    wchar_t out[32] = {};
    SetLastError(0);
    const int n = MultiByteToWideChar(cp, flags, data, size, out, 32);
    const DWORD error = GetLastError();
    std::printf("cp=%u flags=%lu input=%s n=%d error=%lu units=", cp, flags, name, n, error);
    for (int i = 0; i < n; ++i)
        std::printf("%04x ", (unsigned)out[i]);
    std::putchar('\n');
}
int main() {
    std::printf("ACP=%u OEM=%u console=%u\n", GetACP(), GetOEMCP(), GetConsoleOutputCP());
    const UINT pages[] = {437, 850, 1252, 932, 936, 949, 950, 1361, 54936, 65001};
    for (unsigned i = 0; i < sizeof(pages) / sizeof(pages[0]); ++i) {
        const UINT cp = pages[i];
        CPINFO info = {};
        SetLastError(0);
        const BOOL ok = GetCPInfo(cp, &info);
        const DWORD error = GetLastError();
        std::printf("INFO cp=%u ok=%d error=%lu max=%u lead=", cp, ok, error, info.MaxCharSize);
        for (unsigned j = 0; j < sizeof(info.LeadByte); ++j)
            std::printf("%02x", info.LeadByte[j]);
        std::putchar('\n');
        for (unsigned flag = 0; flag < 2; ++flag) {
            const DWORD flags = flag ? MB_ERR_INVALID_CHARS : 0;
            convert(cp, flags, "ascii", "x", 1);
            convert(cp, flags, "cafe-e9", "caf\xe9", 4);
            if (cp == 932) {
                convert(cp, flags, "full-82b1", "\x82\xb1", 2);
                convert(cp, flags, "lead-82", "\x82", 1);
            }
            if (cp == 936) {
                convert(cp, flags, "full-c4e3", "\xc4\xe3", 2);
                convert(cp, flags, "lead-c4", "\xc4", 1);
            }
            if (cp == 949) {
                convert(cp, flags, "full-c7d1", "\xc7\xd1", 2);
                convert(cp, flags, "lead-c7", "\xc7", 1);
            }
            if (cp == 950) {
                convert(cp, flags, "full-a4a4", "\xa4\xa4", 2);
                convert(cp, flags, "lead-a4", "\xa4", 1);
            }
            if (cp == 65001) {
                convert(cp, flags, "utf8-full", "\xe4\xbd\xa0", 3);
                convert(cp, flags, "utf8-half", "\xe4\xbd", 2);
                convert(cp, flags, "utf8-invalid", "\xc0\xaf", 2);
            }
        }
    }
    return 0;
}
