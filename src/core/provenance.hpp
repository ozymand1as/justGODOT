#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace just_godot {

// Evidence label attached to decoded data and replacement behavior.
// The canonical spelling matches docs/implementation-plan.md section 1.3.
enum class JCProvenance : std::uint8_t {
    decoded,         // Shipped bytes or guest execution establish the result.
    oracle_measured, // Original-engine capture measured the value, not decoded.
    native,          // Deliberate native approximation; must be switchable.
    fallback,        // Labeled replacement for absent or unsupported content.
    unknown,         // Not established; keep raw data out of behavior.
};

// Returns the canonical lowercase label: "decoded", "oracle-measured",
// "native", "fallback" or "unknown".
std::string_view jc_provenance_name(JCProvenance value) noexcept;

// Parses an exact canonical label from jc_provenance_name(); returns nullopt
// for any other input.
std::optional<JCProvenance> jc_provenance_from_name(std::string_view name) noexcept;

// Formats a log annotation. Returns "<subject> [<label>]" when subject is
// non-empty, otherwise "[<label>]".
std::string jc_format_provenance(JCProvenance value, std::string_view subject = {});

// Returns true only for decoded evidence. Approximations and fallbacks never
// count as decoded, so passing tests do not promote them.
bool jc_provenance_is_decoded(JCProvenance value) noexcept;

} // namespace just_godot
