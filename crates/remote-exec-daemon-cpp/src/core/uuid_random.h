#pragma once

#include <cstdint>
#include <random>

struct UuidWords {
    std::uint64_t high;
    std::uint64_t low;
};

UuidWords uuid_random_words();

inline UuidWords standard_uuid_random_words() {
    std::random_device device;
    std::mt19937_64 generator(
        (static_cast<std::uint64_t>(device()) << 32U) ^ static_cast<std::uint64_t>(device())
    );
    return {generator(), generator()};
}
