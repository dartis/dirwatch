// SPDX-License-Identifier: MIT
// Platforms without a native backend (FreeBSD, ...): BackendKind::Auto falls back to polling.
#include "backend.hpp"

namespace dirwatch::detail {

std::expected<std::unique_ptr<Backend>, Error> make_native_backend(Sink&, const WatcherOptions&) {
    return std::unexpected(Error{.code = ErrorCode::Unsupported, .detail = "no native backend on this platform"});
}

}  // namespace dirwatch::detail
