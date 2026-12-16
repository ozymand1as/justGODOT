#include "core/jc_error.hpp"

#include <array>

namespace just_godot {

namespace {

struct ErrorCodeEntry {
    JCErrorCode code;
    const char *name;
};

constexpr std::array<ErrorCodeEntry, 6> kErrorCodes{{
    {JCErrorCode::invalid_argument, "invalid_argument"},
    {JCErrorCode::out_of_range, "out_of_range"},
    {JCErrorCode::malformed, "malformed"},
    {JCErrorCode::unsupported, "unsupported"},
    {JCErrorCode::io, "io"},
    {JCErrorCode::unknown, "unknown"},
}};

std::string format_hex_offset(JCOffset offset) {
    std::array<char, 16> digits{};
    int index = static_cast<int>(digits.size());
    do {
        const auto nibble = static_cast<unsigned>(offset & 0xFU);
        digits[static_cast<std::size_t>(--index)] =
            static_cast<char>(nibble < 10 ? ('0' + nibble) : ('a' + (nibble - 10)));
        offset >>= 4U;
    } while (offset != 0);
    return std::string(digits.data() + index, digits.size() - static_cast<std::size_t>(index));
}

} // namespace

const char *jc_error_code_name(JCErrorCode code) noexcept {
    for (const auto &entry : kErrorCodes) {
        if (entry.code == code) {
            return entry.name;
        }
    }
    return "unknown";
}

std::optional<JCErrorCode> jc_error_code_from_name(std::string_view name) noexcept {
    for (const auto &entry : kErrorCodes) {
        if (name == entry.name) {
            return entry.code;
        }
    }
    return std::nullopt;
}

std::string JCError::format() const {
    std::string formatted;
    formatted.reserve(source.size() + reason.size() + 32);
    formatted += source.empty() ? "<unknown>" : source;
    formatted += "@0x";
    formatted += format_hex_offset(offset);
    formatted += ": ";
    formatted += reason.empty() ? "unspecified error" : reason;
    formatted += " (";
    formatted += jc_error_code_name(code);
    formatted += ")";
    return formatted;
}

} // namespace just_godot
