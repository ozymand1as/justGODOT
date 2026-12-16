#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace just_godot {

// Byte offset within a source. Offsets are unsigned because readers seek from
// the start of a file, entry or record.
using JCOffset = std::uint64_t;

// Stable failure categories for reader and importer contracts.
enum class JCErrorCode : std::uint8_t {
    invalid_argument,
    out_of_range,
    malformed,
    unsupported,
    io,
    unknown,
};

// Returns the stable lowercase name of an error code ("malformed", ...).
const char *jc_error_code_name(JCErrorCode code) noexcept;

// Parses the exact name returned by jc_error_code_name; returns nullopt for any
// other input.
std::optional<JCErrorCode> jc_error_code_from_name(std::string_view name) noexcept;

// Structured failure value. `source` names the file/format/entry, `offset` is
// the byte position where decoding failed, and `reason` explains the failure
// without losing the source location.
struct JCError {
    JCErrorCode code = JCErrorCode::unknown;
    std::string source;
    JCOffset offset = 0;
    std::string reason;

    // Formats the error as "<source>@0x<hex offset>: <reason> (<code>)".
    // Empty source becomes "<unknown>"; empty reason becomes
    // "unspecified error". Output is deterministic for logs and tests.
    std::string format() const;
};

// Typed result: holds either a value T or a JCError. Callers must check
// has_value()/operator bool before calling value(); error() is valid only on
// failure and accessors are unchecked in release builds.
template <typename T>
class JCResult {
public:
    static_assert(!std::is_same_v<std::remove_cvref_t<T>, JCError>,
                  "JCResult<T> cannot store JCError as a success value");

    // Constructs a successful result from a value.
    static JCResult ok(T value) { return JCResult(std::move(value)); }

    // Constructs a failed result from a structured error.
    static JCResult err(JCError error) { return JCResult(std::move(error)); }

    // Returns true when the result holds a value.
    bool has_value() const noexcept { return std::holds_alternative<T>(storage_); }

    // Returns true when the result holds a value.
    explicit operator bool() const noexcept { return has_value(); }

    // Returns the stored value. Precondition: has_value() is true.
    T &value() & { return std::get<T>(storage_); }
    const T &value() const & { return std::get<T>(storage_); }
    T &&value() && { return std::get<T>(std::move(storage_)); }

    // Returns the stored error. Precondition: has_value() is false.
    JCError &error() & { return std::get<JCError>(storage_); }
    const JCError &error() const & { return std::get<JCError>(storage_); }
    JCError &&error() && { return std::get<JCError>(std::move(storage_)); }

private:
    explicit JCResult(T value) : storage_(std::move(value)) {}
    explicit JCResult(JCError error) : storage_(std::move(error)) {}

    std::variant<T, JCError> storage_;
};

} // namespace just_godot
