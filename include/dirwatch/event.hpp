// SPDX-License-Identifier: MIT
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

namespace dirwatch {

/// Identifies one watched root inside a Watcher.
using WatchId = std::uint64_t;

/// What happened to an entry.
///
///  * Created  - entry appeared (includes "moved in from outside every watched root").
///  * Modified - content changed (and, if enabled, metadata changed).
///  * Deleted  - entry disappeared (includes "moved out of every watched root").
///  * Renamed  - entry changed name, staying in the same parent directory.
///  * Moved    - entry changed parent directory (it may also have changed name).
///  * Settled  - a file has finished being written: it stopped changing for WatchOptions::settle
///               (on Linux also: it was closed after writing). Only for watches that enable it;
///               always follows the file's Created/Modified/Renamed/Moved event.
enum class Action : std::uint8_t {
    Created  = 1u << 0,
    Modified = 1u << 1,
    Deleted  = 1u << 2,
    Renamed  = 1u << 3,
    Moved    = 1u << 4,
    Settled  = 1u << 5,
};

/// Kind of filesystem entry the event refers to.
///
/// `Unknown` appears only when the platform cannot tell (e.g. a deletion reported
/// by the legacy Windows API). Type filters treat `Unknown` as matching any type.
enum class EntryType : std::uint8_t {
    Unknown   = 0,
    File      = 1u << 0,
    Directory = 1u << 1,
    Symlink   = 1u << 2,
    Other     = 1u << 3,  // fifo, socket, device, ...
};

/// A set of Actions. Built implicitly from a single Action or with operator|.
class ActionMask {
public:
    constexpr ActionMask() noexcept = default;
    constexpr ActionMask(Action a) noexcept : bits_(static_cast<std::uint8_t>(a)) {}  // NOLINT(implicit)

    [[nodiscard]] static constexpr ActionMask all() noexcept { return ActionMask{std::uint8_t{0x3F}}; }
    [[nodiscard]] static constexpr ActionMask none() noexcept { return ActionMask{}; }

    [[nodiscard]] constexpr bool contains(Action a) const noexcept {
        return (bits_ & static_cast<std::uint8_t>(a)) != 0;
    }
    [[nodiscard]] constexpr bool empty() const noexcept { return bits_ == 0; }
    [[nodiscard]] constexpr std::uint8_t bits() const noexcept { return bits_; }

    constexpr ActionMask& operator|=(ActionMask o) noexcept { bits_ |= o.bits_; return *this; }
    friend constexpr ActionMask operator|(ActionMask a, ActionMask b) noexcept { return a |= b; }
    friend constexpr bool operator==(ActionMask, ActionMask) noexcept = default;

private:
    constexpr explicit ActionMask(std::uint8_t b) noexcept : bits_(b) {}
    std::uint8_t bits_ = 0;
};

constexpr ActionMask operator|(Action a, Action b) noexcept { return ActionMask{a} | ActionMask{b}; }

/// A set of EntryTypes.
class TypeMask {
public:
    constexpr TypeMask() noexcept = default;
    constexpr TypeMask(EntryType t) noexcept : bits_(static_cast<std::uint8_t>(t)) {}  // NOLINT(implicit)

    [[nodiscard]] static constexpr TypeMask all() noexcept { return TypeMask{std::uint8_t{0x0F}}; }

    /// Unknown matches every non-empty mask: we never drop an event just because
    /// the platform could not classify it.
    [[nodiscard]] constexpr bool contains(EntryType t) const noexcept {
        return t == EntryType::Unknown ? bits_ != 0 : (bits_ & static_cast<std::uint8_t>(t)) != 0;
    }

    constexpr TypeMask& operator|=(TypeMask o) noexcept { bits_ |= o.bits_; return *this; }
    friend constexpr TypeMask operator|(TypeMask a, TypeMask b) noexcept { return a |= b; }
    friend constexpr bool operator==(TypeMask, TypeMask) noexcept = default;

private:
    constexpr explicit TypeMask(std::uint8_t b) noexcept : bits_(b) {}
    std::uint8_t bits_ = 0x0F;
};

constexpr TypeMask operator|(EntryType a, EntryType b) noexcept { return TypeMask{a} | TypeMask{b}; }

/// One filesystem change, delivered to handlers.
struct Event {
    Action action = Action::Modified;
    EntryType type = EntryType::Unknown;

    /// Absolute path of the entry (for Renamed/Moved: the new path).
    std::filesystem::path path;
    /// Previous absolute path. Set only for Renamed and Moved.
    std::filesystem::path old_path;

    /// Which watch produced this event and its (canonical) root directory.
    WatchId watch = 0;
    std::filesystem::path root;

    /// When the change was observed (first observation, if coalesced).
    std::chrono::system_clock::time_point time{};

    /// True for Created events that come from a scan of what already exists (WatchOptions::
    /// report_existing, Watcher::rescan(), a lost root coming back) rather than from a live change.
    bool scanned = false;

    /// `path` relative to `root`.
    [[nodiscard]] std::filesystem::path relative_path() const { return path.lexically_relative(root); }
    /// `old_path` relative to `root` (empty unless Renamed/Moved).
    [[nodiscard]] std::filesystem::path relative_old_path() const {
        return old_path.empty() ? std::filesystem::path{} : old_path.lexically_relative(root);
    }
};

[[nodiscard]] constexpr std::string_view to_string(Action a) noexcept {
    switch (a) {
        case Action::Created:  return "created";
        case Action::Modified: return "modified";
        case Action::Deleted:  return "deleted";
        case Action::Renamed:  return "renamed";
        case Action::Moved:    return "moved";
        case Action::Settled:  return "settled";
    }
    return "?";
}

[[nodiscard]] constexpr std::string_view to_string(EntryType t) noexcept {
    switch (t) {
        case EntryType::Unknown:   return "unknown";
        case EntryType::File:      return "file";
        case EntryType::Directory: return "dir";
        case EntryType::Symlink:   return "symlink";
        case EntryType::Other:     return "other";
    }
    return "?";
}

/// UTF-8 rendering of a path, safe on every platform (no locale-dependent conversion).
[[nodiscard]] inline std::string to_utf8(const std::filesystem::path& p) {
    const auto u8 = p.generic_u8string();
    return {reinterpret_cast<const char*>(u8.data()), u8.size()};
}

/// "created   file  /abs/path" or "renamed   file  /abs/old -> /abs/new"
[[nodiscard]] inline std::string to_string(const Event& e) {
    if (e.action == Action::Renamed || e.action == Action::Moved)
        return std::format("{:<9} {:<7} {} -> {}", to_string(e.action), to_string(e.type),
                           to_utf8(e.old_path), to_utf8(e.path));
    return std::format("{:<9} {:<7} {}", to_string(e.action), to_string(e.type), to_utf8(e.path));
}

}  // namespace dirwatch

template <>
struct std::formatter<dirwatch::Action> : std::formatter<std::string_view> {
    template <class FormatContext>
    auto format(dirwatch::Action a, FormatContext& ctx) const {
        return std::formatter<std::string_view>::format(dirwatch::to_string(a), ctx);
    }
};

template <>
struct std::formatter<dirwatch::EntryType> : std::formatter<std::string_view> {
    template <class FormatContext>
    auto format(dirwatch::EntryType t, FormatContext& ctx) const {
        return std::formatter<std::string_view>::format(dirwatch::to_string(t), ctx);
    }
};

template <>
struct std::formatter<dirwatch::Event> : std::formatter<std::string> {
    template <class FormatContext>
    auto format(const dirwatch::Event& e, FormatContext& ctx) const {
        return std::formatter<std::string>::format(dirwatch::to_string(e), ctx);
    }
};
