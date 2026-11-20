#pragma once

#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/stdio_retry.h"
#include "platform/path_utils.h"

namespace tls_native {

inline std::vector<unsigned char> read_pem(const std::string& path) {
    typedef std::unique_ptr<FILE, int (*)(FILE*)> File;
    File file(path_utils::open_file(path, "rb"), std::fclose);
    if (!file)
        throw std::runtime_error("unable to open TLS PEM file `" + path + "`");
    std::vector<unsigned char> result;
    unsigned char bytes[4096];
    for (;;) {
        const auto count =
            stdio_retry::fread_some(file.get(), reinterpret_cast<char*>(bytes), sizeof(bytes));
        result.insert(result.end(), bytes, bytes + count);
        if (!count) {
            if (std::ferror(file.get()))
                throw std::runtime_error("unable to read TLS PEM file `" + path + "`");
            break;
        }
    }
    result.push_back(0); // PEM parsers include the terminator in the supplied length.
    return result;
}

} // namespace tls_native
