#include "rpc/server_request_utils.h"

#include <string>

#include "platform/host_path.h"
#include "platform/path_encoding.h"

namespace {

std::string resolve_path_from_base(
    const PathResolutionContext& context,
    const std::string& base,
    const std::string& raw
) {
    return host_path::resolve_input(
        base,
        path_encoding::to_native_path(raw, context.filename_encoding),
        context.windows_posix_root
    );
}

} // namespace

std::string resolve_typed_workdir(
    const PathResolutionContext& context,
    const std::string& raw_workdir
) {
    if (raw_workdir.empty()) {
        return context.default_workdir;
    }
    return resolve_path_from_base(context, context.default_workdir, raw_workdir);
}
