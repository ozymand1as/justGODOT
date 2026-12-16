#include "assets/lod_reader.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace just_godot {
namespace {

// Caps bound every allocation before content is inspected (docs section 2.3
// ships at most a handful of levels; these are generous structural guards).
constexpr std::size_t kMaxLodLevels = 4096;
constexpr std::size_t kMaxLodPathLength = 512;

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source.assign(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// Strict finite-float parse of a whole line: the entire text must convert and
// the result must be finite. strtof runs in the default "C" locale (decimal
// point '.'), matching the shipped decoder's tolerance; no host global state is
// read or written beyond that locale.
bool parse_strict_float(std::string_view text, float &out) {
    if (text.empty())
        return false;
    std::string copy(text);
    errno = 0;
    char *end = nullptr;
    const float parsed = std::strtof(copy.c_str(), &end);
    if (errno != 0 || end != copy.c_str() + copy.size() || !std::isfinite(parsed))
        return false;
    out = parsed;
    return true;
}

} // namespace

std::string_view jc_lod_basename(std::string_view path) noexcept {
    const auto slash = path.find_last_of("\\/");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

JCResult<LodFile> jc_parse_lod(std::span<const std::uint8_t> bytes, std::string_view source) {
    LodFile file;

    // Trailing NUL bytes are padding, not content; count them.
    std::size_t content_size = bytes.size();
    while (content_size != 0 && bytes[content_size - 1] == 0)
        --content_size;
    file.padding_bytes = bytes.size() - content_size;
    const std::span<const std::uint8_t> content = bytes.first(content_size);

    // Validate the text: no inner NUL and no non-printable byte besides CR/LF.
    for (std::size_t i = 0; i < content.size(); ++i) {
        const std::uint8_t c = content[i];
        if (c == 0)
            return JCResult<LodFile>::err(make_error(JCErrorCode::malformed, source, i,
                                                     "lod: NUL byte inside the descriptor text"));
        if (c != '\r' && c != '\n' && (c < 0x20 || c > 0x7e))
            return JCResult<LodFile>::err(make_error(JCErrorCode::malformed, source, i,
                                                     "lod: non-printable byte in the descriptor"));
    }

    // Split into non-empty lines (LF or CRLF), remembering each line's offset.
    struct Line {
        JCOffset offset;
        std::string_view text;
    };
    std::vector<Line> lines;
    std::size_t start = 0;
    while (start <= content.size()) {
        std::size_t end = start;
        while (end < content.size() && content[end] != '\n')
            ++end;
        std::size_t text_end = end;
        if (text_end > start && content[text_end - 1] == '\r')
            --text_end; // strip the CRLF carriage return
        if (text_end > start)
            lines.push_back(
                Line{static_cast<JCOffset>(start),
                     std::string_view(reinterpret_cast<const char *>(content.data() + start),
                                      text_end - start)});
        if (end >= content.size())
            break;
        start = end + 1;
    }

    // Empty, padding-only or newline-only content is a valid empty descriptor.
    if (lines.empty())
        return JCResult<LodFile>::ok(std::move(file));

    // The final non-empty line may carry the optional trailing float; its
    // threshold meaning is unknown, so it is preserved raw and never a level.
    const Line &last = lines.back();
    float trailing = 0.0f;
    const bool last_is_float = parse_strict_float(last.text, trailing);
    std::size_t level_lines = lines.size();
    if (last_is_float) {
        file.trailing_value = trailing;
        file.trailing_value_offset = last.offset;
        level_lines = lines.size() - 1;
    }

    if (level_lines > kMaxLodLevels)
        return JCResult<LodFile>::err(
            make_error(JCErrorCode::malformed, source, 0,
                       "lod: implausible level count " + std::to_string(level_lines)));

    file.levels.reserve(level_lines);
    for (std::size_t i = 0; i < level_lines; ++i) {
        const Line &line = lines[i];
        if (line.text == "-") {
            file.levels.push_back(LodLevel{true, std::string(), line.offset});
            continue;
        }
        float number = 0.0f;
        if (parse_strict_float(line.text, number))
            return JCResult<LodFile>::err(
                make_error(JCErrorCode::malformed, source, line.offset,
                           "lod: numeric trailing value is not the last line"));
        if (line.text.size() > kMaxLodPathLength)
            return JCResult<LodFile>::err(make_error(JCErrorCode::malformed, source, line.offset,
                                                     "lod: implausibly long model path"));
        file.levels.push_back(LodLevel{false, std::string(line.text), line.offset});
    }

    return JCResult<LodFile>::ok(std::move(file));
}

} // namespace just_godot
