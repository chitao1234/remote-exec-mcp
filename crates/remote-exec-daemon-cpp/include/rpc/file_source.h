#pragma once

#include <cstdint>
#include <utility>

#include "platform/scoped_file.h"

// A sequential, known-length response body. The worker which prepares the
// result transfers this file to the response producer; only its read jobs touch
// the descriptor. Retiring the producer drops its reference on a cleanup worker.
struct RpcFileSource {
    RpcFileSource(ScopedFile input, std::uint64_t size) : file(std::move(input)), length(size) {}

    ScopedFile file;
    const std::uint64_t length;
};
