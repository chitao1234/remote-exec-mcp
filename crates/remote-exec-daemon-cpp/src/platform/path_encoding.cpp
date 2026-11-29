#include "platform/path_encoding.h"

#include "platform/platform_macro.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "core/utf8_text.h"

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_ICONV
#include <iconv.h>
#endif
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_LOCALE_CODESET
#include <langinfo.h>
#include <locale.h>
#endif
#endif

namespace path_encoding {
namespace {

const char UTF8[] = "UTF-8";

bool is_utf8_name(const std::string& value) {
    std::string normalized;
    for (const unsigned char ch : value) {
        if (ch == '-' || ch == '_' || ch == '.')
            continue;
        normalized.push_back(static_cast<char>(std::tolower(ch)));
    }
    return normalized == "utf8";
}

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
bool is_ascii_name(const std::string& value) {
    std::string normalized;
    for (const unsigned char ch : value) {
        if (ch == '-' || ch == '_' || ch == '.')
            continue;
        normalized.push_back(static_cast<char>(std::tolower(ch)));
    }
    return normalized == "ascii" || normalized == "usascii" || normalized == "ansix341968"
           || normalized == "posix" || normalized == "c";
}
#endif

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_ICONV

class IconvDescriptor {
public:
    explicit IconvDescriptor(iconv_t descriptor) : descriptor_(descriptor) {}
    ~IconvDescriptor() {
        if (descriptor_ != reinterpret_cast<iconv_t>(static_cast<std::intptr_t>(-1)))
            iconv_close(descriptor_);
    }
    iconv_t get() const { return descriptor_; }
    IconvDescriptor(const IconvDescriptor&) = delete;
    IconvDescriptor& operator=(const IconvDescriptor&) = delete;

private:
    iconv_t descriptor_;
};

// POSIX implementations differ on whether iconv's input cursor is char** or
// const char**. Keep that ABI detail inside this adapter.
template <typename Function> struct IconvInvoker;

template <
    typename Return,
    typename Descriptor,
    typename Input,
    typename InputLeft,
    typename Output,
    typename OutputLeft>
struct IconvInvoker<Return (*)(Descriptor, Input, InputLeft, Output, OutputLeft)> {
    using InputCursor = typename std::conditional<
        std::is_const<
            typename std::remove_pointer<typename std::remove_pointer<Input>::type>::type>::value,
        const char*,
        char*>::type;

    static Return convert(
        iconv_t descriptor,
        const char** bytes,
        std::size_t* input_left,
        char* output,
        std::size_t* output_left
    ) {
        InputCursor input = const_cast<char*>(*bytes);
        const auto result = iconv(descriptor, &input, input_left, &output, output_left);
        *bytes = input;
        return result;
    }
};

bool convert_bytes(
    const std::string& input,
    const std::string& to,
    const std::string& from,
    std::string* output
) {
    if (input.size() > (std::numeric_limits<std::size_t>::max() - 32U) / 4U)
        return false;
    iconv_t raw = iconv_open(to.c_str(), from.c_str());
    if (raw == reinterpret_cast<iconv_t>(static_cast<std::intptr_t>(-1)))
        return false;
    IconvDescriptor descriptor(raw);

    std::vector<char> bytes(std::max<std::size_t>(32U, input.size() * 4U + 32U));
    std::size_t input_left = input.size();
    std::size_t output_at = 0U;
    std::size_t non_reversible = 0U;
    const char* input_data = input.empty() ? "" : input.data();
    for (;;) {
        char* output_data = bytes.data() + output_at;
        std::size_t output_left = bytes.size() - output_at;
        non_reversible = IconvInvoker<decltype(&iconv)>::convert(
            descriptor.get(),
            &input_data,
            &input_left,
            output_data,
            &output_left
        );
        if (non_reversible != static_cast<std::size_t>(-1)) {
            output_at = bytes.size() - output_left;
            break;
        }
        if (errno != E2BIG || bytes.size() > std::numeric_limits<std::size_t>::max() / 2U)
            return false;
        output_at = bytes.size() - output_left;
        bytes.resize(bytes.size() * 2U);
    }
    if (input_left != 0U || non_reversible != 0U)
        return false;

    // Flush shift state for stateful encodings, expanding only on E2BIG.
    for (;;) {
        char* output_data = bytes.data() + output_at;
        std::size_t output_left = bytes.size() - output_at;
        const auto flushed = iconv(descriptor.get(), nullptr, nullptr, &output_data, &output_left);
        if (flushed != static_cast<std::size_t>(-1)) {
            if (flushed != 0U)
                return false;
            output_at = bytes.size() - output_left;
            break;
        }
        if (errno != E2BIG || bytes.size() > std::numeric_limits<std::size_t>::max() / 2U)
            return false;
        output_at = bytes.size() - output_left;
        bytes.resize(bytes.size() * 2U);
    }
    output->assign(bytes.data(), output_at);
    return true;
}

bool available_both_ways(const std::string& codeset) {
    iconv_t decode = iconv_open(UTF8, codeset.c_str());
    if (decode == reinterpret_cast<iconv_t>(static_cast<std::intptr_t>(-1)))
        return false;
    iconv_close(decode);
    iconv_t encode = iconv_open(codeset.c_str(), UTF8);
    if (encode == reinterpret_cast<iconv_t>(static_cast<std::intptr_t>(-1)))
        return false;
    iconv_close(encode);
    // Native path routines split on byte '/' and recognize literal dot entries.
    // Reject UTF-16 and other encodings that cannot preserve that POSIX syntax.
    std::string encoded;
    return convert_bytes("./../", codeset, UTF8, &encoded) && encoded == "./../";
}

#endif

std::string system_codeset() {
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_LOCALE_CODESET
    locale_t locale = newlocale(LC_CTYPE_MASK, "", static_cast<locale_t>(nullptr));
    if (locale == static_cast<locale_t>(nullptr))
        return std::string(UTF8);
    const char* raw = nl_langinfo_l(CODESET, locale);
    const std::string result = raw == nullptr ? std::string() : std::string(raw);
    freelocale(locale);
    return result.empty() ? std::string(UTF8) : result;
#else
    return std::string(UTF8);
#endif
}
#endif

std::string convert_component(
    const std::string& bytes,
    const std::string& to,
    const std::string& from
) {
    std::string result;
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_ICONV
    if (!convert_bytes(bytes, to, from, &result))
        throw Error("filename cannot be converted from " + from + " to " + to + " without loss");
    std::string restored;
    if (!convert_bytes(result, from, to, &restored) || restored != bytes)
        throw Error("filename encoding conversion is not reversible");
#else
    (void)to;
    (void)from;
    throw Error("native filename conversion is unavailable in this build");
#endif
#else
    (void)to;
    (void)from;
    throw Error("native filename conversion is only supported on POSIX");
#endif
    if (bytes.find('\0') != std::string::npos || bytes.find('/') != std::string::npos
        || result.find('\0') != std::string::npos || result.find('/') != std::string::npos)
        throw Error("filename conversion produced a path separator or NUL");
    return result;
}

std::string convert_path(const std::string& path, const std::string& to, const std::string& from) {
    std::string result;
    result.reserve(path.size());
    std::size_t start = 0U;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = slash == std::string::npos ? path.size() : slash;
        result += convert_component(path.substr(start, end - start), to, from);
        if (slash == std::string::npos)
            break;
        result.push_back('/');
        start = slash + 1U;
    }
    return result;
}

} // namespace

std::string resolve_codeset(const std::string& configured) {
#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
    std::string codeset = configured.empty() ? system_codeset() : configured;
    if (is_utf8_name(codeset) || is_ascii_name(codeset))
        return std::string(UTF8);
#ifdef REMOTE_EXEC_CPP_HAS_POSIX_ICONV
    if (available_both_ways(codeset))
        return codeset;
#endif
    if (!configured.empty())
        throw Error("posix_filename_encoding is not supported by this build/system: " + codeset);
#else
    if (!configured.empty() && !is_utf8_name(configured))
        throw Error("posix_filename_encoding is only supported on POSIX");
#endif
    return std::string(UTF8);
}

std::string to_native_path(const std::string& utf8, const std::string& codeset) {
    if (utf8.find('\0') != std::string::npos)
        throw Error("filename contains NUL");
    if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(utf8.data()), utf8.size()))
        throw Error("filename input is not valid UTF-8");
    if (is_utf8_name(codeset))
        return utf8;
    return convert_path(utf8, codeset, UTF8);
}

std::string to_utf8_path(const std::string& native, const std::string& codeset) {
    if (native.find('\0') != std::string::npos)
        throw Error("filename contains NUL");
    const auto result = is_utf8_name(codeset) ? native : convert_path(native, UTF8, codeset);
    if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(result.data()), result.size()))
        throw Error("native filename is not valid UTF-8");
    return result;
}

std::string component_to_native(const std::string& utf8, const std::string& codeset) {
    if (utf8.find('/') != std::string::npos || utf8.find('\0') != std::string::npos)
        throw Error("filename component contains a separator or NUL");
    return to_native_path(utf8, codeset);
}

std::string component_to_utf8(const std::string& native, const std::string& codeset) {
    if (native.find('/') != std::string::npos || native.find('\0') != std::string::npos)
        throw Error("filename component contains a separator or NUL");
    return to_utf8_path(native, codeset);
}

} // namespace path_encoding
