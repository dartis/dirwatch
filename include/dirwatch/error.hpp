// SPDX-License-Identifier: MIT
#pragma once

#include <dirwatch/event.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace dirwatch {

enum class ErrorCode : std::uint8_t {
    InvalidPath,       ///< Path does not exist or cannot be resolved.
    NotADirectory,     ///< Watch roots must be directories.
    AccessDenied,      ///< Insufficient permissions.
    ResourceLimit,     ///< OS limit hit (e.g. Linux fs.inotify.max_user_watches).
    Overflow,          ///< Kernel event queue overflowed: events were lost; rescan if you need exact state.
    RootRemoved,       ///< The watched root itself was deleted or moved; the watch is now inert.
    BackendFailure,    ///< Unexpected OS error inside a backend.
    HandlerException,  ///< A user handler threw; the exception was caught and the watcher kept running.
    Unsupported,       ///< Requested backend/feature is not available on this platform.
    InvalidArgument,   ///< Bad option value (e.g. an unknown WatchId).
};

[[nodiscard]] constexpr std::string_view to_string(ErrorCode c) noexcept {
    switch (c) {
        case ErrorCode::InvalidPath:      return "invalid path";
        case ErrorCode::NotADirectory:    return "not a directory";
        case ErrorCode::AccessDenied:     return "access denied";
        case ErrorCode::ResourceLimit:    return "resource limit reached";
        case ErrorCode::Overflow:         return "event queue overflow";
        case ErrorCode::RootRemoved:      return "watched root removed";
        case ErrorCode::BackendFailure:   return "backend failure";
        case ErrorCode::HandlerException: return "handler threw an exception";
        case ErrorCode::Unsupported:      return "unsupported";
        case ErrorCode::InvalidArgument:  return "invalid argument";
    }
    return "?";
}

/// Errors are returned synchronously (std::expected) from watch(), and delivered
/// asynchronously to Watcher::on_error() for runtime problems.
struct Error {
    ErrorCode code = ErrorCode::BackendFailure;
    std::error_code system{};               ///< Underlying OS error, if any.
    std::filesystem::path path{};           ///< Path involved, if any.
    std::optional<WatchId> watch{};         ///< Watch involved, if any.
    std::string detail{};                   ///< Extra human-readable context.

    [[nodiscard]] std::string message() const {
        std::string m{to_string(code)};
        if (!path.empty()) m += ": " + to_utf8(path);
        if (!detail.empty()) m += " (" + detail + ")";
        if (system) m += " [" + system.message() + "]";
        return m;
    }
};

}  // namespace dirwatch
