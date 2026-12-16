#include "core/provenance.hpp"

#include <array>

namespace just_godot {

namespace {

struct ProvenanceEntry {
    JCProvenance value;
    std::string_view name;
};

constexpr std::array<ProvenanceEntry, 5> kProvenances{{
    {JCProvenance::decoded, "decoded"},
    {JCProvenance::oracle_measured, "oracle-measured"},
    {JCProvenance::native, "native"},
    {JCProvenance::fallback, "fallback"},
    {JCProvenance::unknown, "unknown"},
}};

} // namespace

std::string_view jc_provenance_name(JCProvenance value) noexcept {
    for (const auto &entry : kProvenances) {
        if (entry.value == value) {
            return entry.name;
        }
    }
    return "unknown";
}

std::optional<JCProvenance> jc_provenance_from_name(std::string_view name) noexcept {
    for (const auto &entry : kProvenances) {
        if (entry.name == name) {
            return entry.value;
        }
    }
    return std::nullopt;
}

std::string jc_format_provenance(JCProvenance value, std::string_view subject) {
    const std::string_view label = jc_provenance_name(value);
    if (subject.empty()) {
        return "[" + std::string(label) + "]";
    }
    std::string formatted;
    formatted.reserve(subject.size() + label.size() + 3);
    formatted.append(subject);
    formatted.append(" [");
    formatted.append(label);
    formatted.append("]");
    return formatted;
}

bool jc_provenance_is_decoded(JCProvenance value) noexcept {
    return value == JCProvenance::decoded;
}

} // namespace just_godot
