#pragma once

#include <exception>
#include <string>

// Format on the reporting thread from the captured exception, never from its
// current errno/GetLastError. Classification remains the caller's typed catch.
inline std::string exception_message(const std::exception_ptr& failure) {
    if (!failure)
        return "unknown C++ exception";
    try {
        // rethrow_exception never returns normally; both handlers below return a message.
        // cppcheck-suppress missingReturn
        std::rethrow_exception(failure);
    } catch (const std::exception& error) {
        std::string message = error.what();
        const auto nested = dynamic_cast<const std::nested_exception*>(&error);
        if (nested && nested->nested_ptr()) {
            const auto cause = exception_message(nested->nested_ptr());
            if (!cause.empty()) {
                if (!message.empty())
                    message += ": ";
                message += cause;
            }
        }
        return message;
    } catch (...) {
        return "non-standard C++ exception";
    }
}
