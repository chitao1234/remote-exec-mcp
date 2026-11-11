#include <cstdio>
#include <fstream>
#include <string>

#include "generated/wire_codecs.h"

using remote_exec::wire::Error;
using remote_exec::wire::ExecExit;
using remote_exec::wire::ExecOutputChunk;
using remote_exec::wire::Hello;
using remote_exec::wire::Warning;
using remote_exec::wire::Welcome;

namespace {

template <typename T> bool check(const std::string& path) {
    std::ifstream input(path.c_str());
    if (!input) {
        std::fprintf(stderr, "cannot open %s\n", path.c_str());
        return false;
    }
    Json expected = Json::parse(input, nullptr, false);
    if (expected.is_discarded()) {
        std::fprintf(stderr, "%s is not valid json\n", path.c_str());
        return false;
    }
    T decoded{};
    std::string error;
    if (!remote_exec::wire::decode(expected, &decoded, &error)) {
        std::fprintf(stderr, "%s failed to decode: %s\n", path.c_str(), error.c_str());
        return false;
    }
    const Json actual = remote_exec::wire::encode(decoded);
    if (actual != expected) {
        std::fprintf(stderr, "%s did not round-trip\n", path.c_str());
        std::fprintf(stderr, "expected: %s\n", expected.dump().c_str());
        std::fprintf(stderr, "actual:   %s\n", actual.dump().c_str());
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <fixture-dir>\n", argv[0]);
        return 2;
    }
    const std::string dir = argv[1];
    bool ok = true;
    ok = check<Error>(dir + "/error.json") && ok;
    ok = check<Hello>(dir + "/hello.json") && ok;
    ok = check<Welcome>(dir + "/welcome.json") && ok;
    ok = check<ExecOutputChunk>(dir + "/output_chunk.json") && ok;
    ok = check<ExecExit>(dir + "/exec_exit.json") && ok;
    ok = check<ExecExit>(dir + "/exec_exit_signalled.json") && ok;
    ok = check<Warning>(dir + "/warning.json") && ok;
    ok = check<Warning>(dir + "/warning_detail.json") && ok;
    return ok ? 0 : 1;
}
