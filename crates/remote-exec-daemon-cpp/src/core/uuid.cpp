#include "core/uuid.h"
#include "platform/platform_macro.h"

#include <cstdio>

#include "uuid_random.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
UuidWords uuid_random_words() {
    return standard_uuid_random_words();
}
#endif

std::string generate_uuid() {
    auto words = uuid_random_words();
    auto high = words.high;
    auto low = words.low;
    high = (high & 0xFFFFFFFFFFFF0FF0ULL) | 0x0000000000004000ULL;
    low = (low & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    char buffer[37];
    std::snprintf(
        buffer,
        sizeof(buffer),
        "%08x-%04x-%04x-%04x-%012llx",
        static_cast<unsigned>((high >> 32U) & 0xFFFFFFFFU),
        static_cast<unsigned>((high >> 16U) & 0xFFFFU),
        static_cast<unsigned>(high & 0xFFFFU),
        static_cast<unsigned>((low >> 48U) & 0xFFFFU),
        static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFULL)
    );
    return std::string(buffer, 36);
}
