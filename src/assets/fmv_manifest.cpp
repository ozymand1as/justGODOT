#include "assets/fmv_manifest.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace just_godot {

namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as archive/package_cache.cpp: length-prefixed complete
// strings, fixed field order, no hash-container iteration order. The helpers
// are file-local by design — the seams do not share a hash utility.
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Canonical domain tag: mixed first so an FMV manifest hash never collides
// across domains with the package-cache / mission-seam hashes.
constexpr const char *kFmvManifestDomain = "jc_fmv_manifest";

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_bytes(std::uint64_t &hash, const std::uint8_t *data, std::size_t size) noexcept {
    for (std::size_t index = 0; index < size; ++index) {
        mix_byte(hash, data[index]);
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_string(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    mix_bytes(hash, reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
}

std::string format_u64_hex(std::uint64_t value) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out = "0x";
    out.reserve(18);
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kDigits[(value >> shift) & 0xFU]);
    }
    return out;
}

bool hex_digit_value(char digit, std::uint64_t &value) noexcept {
    if (digit >= '0' && digit <= '9') {
        value = static_cast<std::uint64_t>(digit - '0');
        return true;
    }
    if (digit >= 'a' && digit <= 'f') {
        value = static_cast<std::uint64_t>(digit - 'a') + 10U;
        return true;
    }
    return false;
}

JCError make_error(JCErrorCode code, std::string source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::move(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// --- minimal strict JSON reader (file-local) --------------------------------
// Enough of RFC 8259 to read the canonical metadata.json this seam writes
// (objects, arrays, strings with full escapes, numbers, true/false/null).
// Syntax failures throw JcJsonSyntax (caught at the public boundary and
// reported as JCErrorCode::malformed with the failure offset); the reader is
// depth-limited so hostile nesting cannot exhaust the stack.

constexpr int kJsonMaxDepth = 64;

struct JcJsonSyntax {
    std::string reason;
    JCOffset offset = 0;
};

struct JcJsonValue {
    enum class Kind { Null, True, False, Number, String, Array, Object };
    Kind kind = Kind::Null;
    double number_value = 0.0;
    std::string string_value;
    std::vector<JcJsonValue> array_items;
    std::vector<std::pair<std::string, JcJsonValue>> object_members;
};

class JcJsonReader {
public:
    explicit JcJsonReader(std::string_view text) : text_(text) {}

    JcJsonValue parse_document() {
        skip_whitespace();
        JcJsonValue value = parse_value();
        skip_whitespace();
        if (pos_ != text_.size()) {
            fail("trailing characters after top-level value");
        }
        return value;
    }

private:
    std::string_view text_;
    std::size_t pos_ = 0;
    int depth_ = 0;

    [[noreturn]] void fail(std::string reason) const {
        throw JcJsonSyntax{std::move(reason), static_cast<JCOffset>(pos_)};
    }

    bool at_end() const noexcept { return pos_ >= text_.size(); }

    char peek() const {
        if (at_end()) {
            fail("unexpected end of input");
        }
        return text_[pos_];
    }

    void skip_whitespace() noexcept {
        while (!at_end()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

    void expect(char expected) {
        if (at_end() || text_[pos_] != expected) {
            fail(std::string("expected '") + expected + "'");
        }
        ++pos_;
    }

    JcJsonValue parse_value() {
        if (++depth_ > kJsonMaxDepth) {
            fail("nesting too deep");
        }
        struct DepthGuard {
            int &depth;
            ~DepthGuard() { --depth; }
        } guard{depth_};
        if (at_end()) {
            fail("unexpected end of input");
        }
        const char c = text_[pos_];
        switch (c) {
        case '{':
            return parse_object();
        case '[':
            return parse_array();
        case '"': {
            JcJsonValue value;
            value.kind = JcJsonValue::Kind::String;
            value.string_value = parse_string();
            return value;
        }
        case 't':
            parse_literal("true");
            return make_scalar(JcJsonValue::Kind::True);
        case 'f':
            parse_literal("false");
            return make_scalar(JcJsonValue::Kind::False);
        case 'n':
            parse_literal("null");
            return make_scalar(JcJsonValue::Kind::Null);
        default:
            if (c == '-' || is_digit(c)) {
                return parse_number();
            }
            fail("unexpected character in value");
        }
    }

    static JcJsonValue make_scalar(JcJsonValue::Kind kind) {
        JcJsonValue value;
        value.kind = kind;
        return value;
    }

    void parse_literal(std::string_view literal) {
        if (text_.substr(pos_, literal.size()) != literal) {
            fail("invalid literal");
        }
        pos_ += literal.size();
    }

    JcJsonValue parse_number() {
        const std::size_t start = pos_;
        if (peek() == '-') {
            ++pos_;
        }
        if (peek() == '0') {
            ++pos_;
            if (!at_end() && is_digit(text_[pos_])) {
                fail("leading zero in number");
            }
        } else if (!at_end() && is_digit(peek())) {
            while (!at_end() && is_digit(text_[pos_])) {
                ++pos_;
            }
        } else {
            fail("expected digit");
        }
        if (!at_end() && text_[pos_] == '.') {
            ++pos_;
            if (at_end() || !is_digit(text_[pos_])) {
                fail("expected digit after '.'");
            }
            while (!at_end() && is_digit(text_[pos_])) {
                ++pos_;
            }
        }
        if (!at_end() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (!at_end() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                ++pos_;
            }
            if (at_end() || !is_digit(text_[pos_])) {
                fail("expected digit in exponent");
            }
            while (!at_end() && is_digit(text_[pos_])) {
                ++pos_;
            }
        }
        const std::string digits{text_.substr(start, pos_ - start)};
        JcJsonValue value;
        value.kind = JcJsonValue::Kind::Number;
        value.number_value = std::strtod(digits.c_str(), nullptr);
        return value;
    }

    void append_utf8(std::string &out, std::uint32_t code_point) {
        if (code_point < 0x80) {
            out.push_back(static_cast<char>(code_point));
        } else if (code_point < 0x800) {
            out.push_back(static_cast<char>(0xC0U | (code_point >> 6)));
            out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        } else if (code_point < 0x10000) {
            out.push_back(static_cast<char>(0xE0U | (code_point >> 12)));
            out.push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xF0U | (code_point >> 18)));
            out.push_back(static_cast<char>(0x80U | ((code_point >> 12) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        }
    }

    std::uint32_t parse_hex4() {
        if (pos_ + 4 > text_.size()) {
            fail("truncated \\u escape");
        }
        std::uint32_t code_point = 0;
        for (int index = 0; index < 4; ++index) {
            std::uint64_t digit = 0;
            if (!hex_digit_value(text_[pos_ + static_cast<std::size_t>(index)], digit) ||
                digit > 0xFU) {
                fail("invalid hex digit in \\u escape");
            }
            code_point = (code_point << 4) | static_cast<std::uint32_t>(digit);
        }
        pos_ += 4;
        return code_point;
    }

    std::string parse_string() {
        expect('"');
        std::string out;
        for (;;) {
            if (at_end()) {
                fail("unterminated string");
            }
            const char c = text_[pos_];
            if (c == '"') {
                ++pos_;
                return out;
            }
            if (c == '\\') {
                ++pos_;
                if (at_end()) {
                    fail("unterminated escape");
                }
                const char escape = text_[pos_++];
                switch (escape) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    std::uint32_t code_point = parse_hex4();
                    if (code_point >= 0xD800 && code_point <= 0xDBFF) {
                        // High surrogate: a low surrogate must follow.
                        if (pos_ + 1 >= text_.size() || text_[pos_] != '\\' ||
                            text_[pos_ + 1] != 'u') {
                            fail("unpaired high surrogate");
                        }
                        pos_ += 2;
                        const std::uint32_t low = parse_hex4();
                        if (low < 0xDC00 || low > 0xDFFF) {
                            fail("invalid low surrogate");
                        }
                        code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
                    } else if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
                        fail("unpaired low surrogate");
                    }
                    append_utf8(out, code_point);
                    break;
                }
                default:
                    fail("invalid escape character");
                }
                continue;
            }
            if (static_cast<unsigned char>(c) < 0x20U) {
                fail("unescaped control character in string");
            }
            out.push_back(c);
            ++pos_;
        }
    }

    JcJsonValue parse_array() {
        expect('[');
        JcJsonValue value;
        value.kind = JcJsonValue::Kind::Array;
        skip_whitespace();
        if (!at_end() && text_[pos_] == ']') {
            ++pos_;
            return value;
        }
        for (;;) {
            skip_whitespace();
            value.array_items.push_back(parse_value());
            skip_whitespace();
            if (at_end()) {
                fail("unterminated array");
            }
            const char c = text_[pos_];
            if (c == ',') {
                ++pos_;
                continue;
            }
            if (c == ']') {
                ++pos_;
                return value;
            }
            fail("expected ',' or ']'");
        }
    }

    JcJsonValue parse_object() {
        expect('{');
        JcJsonValue value;
        value.kind = JcJsonValue::Kind::Object;
        skip_whitespace();
        if (!at_end() && text_[pos_] == '}') {
            ++pos_;
            return value;
        }
        for (;;) {
            skip_whitespace();
            std::string key = parse_string();
            skip_whitespace();
            expect(':');
            skip_whitespace();
            value.object_members.emplace_back(std::move(key), parse_value());
            skip_whitespace();
            if (at_end()) {
                fail("unterminated object");
            }
            const char c = text_[pos_];
            if (c == ',') {
                ++pos_;
                continue;
            }
            if (c == '}') {
                ++pos_;
                return value;
            }
            fail("expected ',' or '}'");
        }
    }
};

// Finds `key` in an object's members; `matches` counts duplicates (more than
// one is a schema error). Linear scan: member order is irrelevant here and
// no hash container is involved.
const JcJsonValue *find_member(const JcJsonValue &object, std::string_view key,
                               std::size_t &matches) {
    matches = 0;
    const JcJsonValue *found = nullptr;
    for (const auto &member : object.object_members) {
        if (member.first == key) {
            ++matches;
            found = &member.second;
        }
    }
    return found;
}

bool is_expected_top_level_key(std::string_view key) noexcept {
    static constexpr std::string_view kKeys[] = {
        "schema_version",   "source_path",       "source_hash",  "frame_width",
        "frame_height",     "frame_count",       "fps_num",      "fps_den",
        "duration_seconds", "video_output_name", "video_size",   "video_content_hash",
        "ffmpeg_version",   "backend",           "frame_hashes", "audio_tracks",
    };
    for (const std::string_view known : kKeys) {
        if (known == key) {
            return true;
        }
    }
    return false;
}

bool is_expected_track_key(std::string_view key) noexcept {
    static constexpr std::string_view kKeys[] = {
        "source_index", "output_name", "sample_rate", "channels", "size", "content_hash",
    };
    for (const std::string_view known : kKeys) {
        if (known == key) {
            return true;
        }
    }
    return false;
}

// --- JSON schema extraction -------------------------------------------------

JCError json_schema_error(std::string reason) {
    return make_error(JCErrorCode::invalid_argument, "fmv_manifest_json", 0, std::move(reason));
}

// Extracts one required member with type + range checks. `context` prefixes
// the reason ("audio_tracks[2]").
JCResult<const JcJsonValue *> json_require_member(const JcJsonValue &object, std::string_view key,
                                                  std::string_view context) {
    std::size_t matches = 0;
    const JcJsonValue *member = find_member(object, key, matches);
    if (matches == 0) {
        return JCResult<const JcJsonValue *>::err(
            json_schema_error(std::string(context) + ": missing key \"" + std::string(key) + "\""));
    }
    if (matches > 1) {
        return JCResult<const JcJsonValue *>::err(json_schema_error(
            std::string(context) + ": duplicate key \"" + std::string(key) + "\""));
    }
    return JCResult<const JcJsonValue *>::ok(member);
}

JCResult<std::uint32_t> json_require_u32(const JcJsonValue &object, std::string_view key,
                                         std::uint32_t maximum, std::string_view context) {
    auto member = json_require_member(object, key, context);
    if (!member) {
        return JCResult<std::uint32_t>::err(std::move(member).error());
    }
    const JcJsonValue &value = *member.value();
    if (value.kind != JcJsonValue::Kind::Number) {
        return JCResult<std::uint32_t>::err(json_schema_error(
            std::string(context) + ": key \"" + std::string(key) + "\" must be a number"));
    }
    const double number = value.number_value;
    if (!std::isfinite(number) || number < 0.0 || number > static_cast<double>(maximum) ||
        std::trunc(number) != number) {
        return JCResult<std::uint32_t>::err(json_schema_error(
            std::string(context) + ": key \"" + std::string(key) + "\" out of range for uint32"));
    }
    return JCResult<std::uint32_t>::ok(static_cast<std::uint32_t>(number));
}

JCResult<std::uint64_t> json_require_u64(const JcJsonValue &object, std::string_view key,
                                         std::string_view context) {
    auto member = json_require_member(object, key, context);
    if (!member) {
        return JCResult<std::uint64_t>::err(std::move(member).error());
    }
    const JcJsonValue &value = *member.value();
    if (value.kind != JcJsonValue::Kind::Number) {
        return JCResult<std::uint64_t>::err(json_schema_error(
            std::string(context) + ": key \"" + std::string(key) + "\" must be a number"));
    }
    const double number = value.number_value;
    constexpr double kUint64MaxAsDouble = 18446744073709551615.0;
    if (!std::isfinite(number) || number < 0.0 || number > kUint64MaxAsDouble ||
        std::trunc(number) != number) {
        return JCResult<std::uint64_t>::err(json_schema_error(
            std::string(context) + ": key \"" + std::string(key) + "\" out of range for uint64"));
    }
    return JCResult<std::uint64_t>::ok(static_cast<std::uint64_t>(number));
}

JCResult<double> json_require_duration(const JcJsonValue &object, std::string_view key,
                                       std::string_view context) {
    auto member = json_require_member(object, key, context);
    if (!member) {
        return JCResult<double>::err(std::move(member).error());
    }
    const JcJsonValue &value = *member.value();
    if (value.kind != JcJsonValue::Kind::Number) {
        return JCResult<double>::err(json_schema_error(std::string(context) + ": key \"" +
                                                       std::string(key) + "\" must be a number"));
    }
    if (!std::isfinite(value.number_value) || value.number_value < 0.0) {
        return JCResult<double>::err(json_schema_error(std::string(context) + ": key \"" +
                                                       std::string(key) +
                                                       "\" must be finite and non-negative"));
    }
    return JCResult<double>::ok(value.number_value);
}

JCResult<std::string> json_require_string(const JcJsonValue &object, std::string_view key,
                                          std::string_view context) {
    auto member = json_require_member(object, key, context);
    if (!member) {
        return JCResult<std::string>::err(std::move(member).error());
    }
    if (member.value()->kind != JcJsonValue::Kind::String) {
        return JCResult<std::string>::err(json_schema_error(
            std::string(context) + ": key \"" + std::string(key) + "\" must be a string"));
    }
    return JCResult<std::string>::ok(member.value()->string_value);
}

JCResult<std::uint64_t> json_require_hash(const JcJsonValue &object, std::string_view key,
                                          std::string_view context) {
    auto text = json_require_string(object, key, context);
    if (!text) {
        return JCResult<std::uint64_t>::err(std::move(text).error());
    }
    auto hash = jc_parse_fmv_manifest_hash(text.value());
    if (!hash) {
        return JCResult<std::uint64_t>::err(
            make_error(JCErrorCode::invalid_argument, "fmv_manifest_json", 0,
                       std::string(context) + ": key \"" + std::string(key) +
                           "\" is not a canonical hash: " + hash.error().reason));
    }
    return JCResult<std::uint64_t>::ok(hash.value());
}

// Optional member (W14.24 frames backend): absent is not an error, a
// duplicate is still a schema error. Returns nullptr when absent.
JCResult<const JcJsonValue *> json_optional_member(const JcJsonValue &object, std::string_view key,
                                                   std::string_view context) {
    std::size_t matches = 0;
    const JcJsonValue *member = find_member(object, key, matches);
    if (matches > 1) {
        return JCResult<const JcJsonValue *>::err(json_schema_error(
            std::string(context) + ": duplicate key \"" + std::string(key) + "\""));
    }
    return JCResult<const JcJsonValue *>::ok(member);
}

// --- JSON serialization helpers ----------------------------------------------

void append_json_string(std::string &out, std::string_view text) {
    out.push_back('"');
    for (const char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20U) {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\u00";
                out.push_back(kHex[(static_cast<unsigned char>(c) >> 4) & 0xFU]);
                out.push_back(kHex[static_cast<unsigned char>(c) & 0xFU]);
            } else {
                out.push_back(c);
            }
        }
    }
    out.push_back('"');
}

void append_json_double(std::string &out, double value) {
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    out.append(buffer, result.ptr);
}

void append_json_u64(std::string &out, std::uint64_t value) {
    out += std::to_string(value);
}

} // namespace

// --- public API ----------------------------------------------------------------

JCResult<JCFmvManifest> jc_build_fmv_manifest(JCFmvManifest draft) {
    if (draft.fps_den == 0) {
        return JCResult<JCFmvManifest>::err(
            make_error(JCErrorCode::invalid_argument, "fmv_manifest", 0,
                       "fps_den must be positive to derive duration_seconds"));
    }
    draft.schema_version = kJcFmvManifestSchemaVersion;
    draft.duration_seconds = static_cast<double>(draft.frame_count) *
                             static_cast<double>(draft.fps_den) /
                             static_cast<double>(draft.fps_num);
    return jc_validate_fmv_manifest(draft);
}

JCResult<JCFmvManifest> jc_validate_fmv_manifest(const JCFmvManifest &manifest) {
    auto fail_with = [](std::string reason) {
        return JCResult<JCFmvManifest>::err(
            make_error(JCErrorCode::invalid_argument, "fmv_manifest", 0, std::move(reason)));
    };
    if (manifest.schema_version != kJcFmvManifestSchemaVersion) {
        return fail_with("schema_version must be " + std::to_string(kJcFmvManifestSchemaVersion) +
                         ", got " + std::to_string(manifest.schema_version));
    }
    if (manifest.source_path.empty()) {
        return fail_with("source_path must not be empty");
    }
    if (manifest.source_hash == 0) {
        return fail_with("source_hash must be non-zero");
    }
    if (manifest.frame_width == 0) {
        return fail_with("frame_width must be positive");
    }
    if (manifest.frame_height == 0) {
        return fail_with("frame_height must be positive");
    }
    if (manifest.frame_count == 0) {
        return fail_with("frame_count must be positive");
    }
    if (manifest.fps_num == 0) {
        return fail_with("fps_num must be positive");
    }
    if (manifest.fps_den == 0) {
        return fail_with("fps_den must be positive");
    }
    if (!std::isfinite(manifest.duration_seconds) || manifest.duration_seconds < 0.0) {
        return fail_with("duration_seconds must be finite and non-negative");
    }
    if (manifest.video_output_name.empty()) {
        return fail_with("video_output_name must not be empty");
    }
    if (manifest.video_content_hash == 0) {
        return fail_with("video_content_hash must be non-zero");
    }
    if (manifest.ffmpeg_version.empty()) {
        return fail_with("ffmpeg_version must not be empty");
    }
    // W14.24 frames backend: "" is the video-container backend, "frames" the
    // codec-free JPEG sequence. The frame hashes are the per-frame integrity
    // record, so there must be exactly one non-zero hash per frame.
    if (!manifest.backend.empty() && manifest.backend != "frames") {
        return fail_with("backend must be empty or \"frames\", got \"" + manifest.backend + "\"");
    }
    if (manifest.backend == "frames") {
        if (manifest.video_output_name.find("%05d") == std::string::npos ||
            manifest.video_output_name.size() < 4 ||
            manifest.video_output_name.substr(manifest.video_output_name.size() - 4) != ".jpg") {
            return fail_with("frames backend needs video_output_name "
                             "\"frames/%05d.jpg\" (zero-based JPEG pattern)");
        }
        if (manifest.frame_hashes.size() != manifest.frame_count) {
            return fail_with("frame_hashes must hold one entry per frame (" +
                             std::to_string(manifest.frame_count) + "), got " +
                             std::to_string(manifest.frame_hashes.size()));
        }
        for (std::size_t index = 0; index < manifest.frame_hashes.size(); ++index) {
            if (manifest.frame_hashes[index] == 0) {
                return fail_with("frame_hashes[" + std::to_string(index) + "] must be non-zero");
            }
        }
    } else if (!manifest.frame_hashes.empty()) {
        return fail_with("frame_hashes requires backend \"frames\"");
    }
    for (std::size_t index = 0; index < manifest.audio_tracks.size(); ++index) {
        const JCFmvAudioTrack &track = manifest.audio_tracks[index];
        const std::string where = "audio_tracks[" + std::to_string(index) + "]";
        if (index > 0 && track.source_index <= manifest.audio_tracks[index - 1].source_index) {
            return fail_with(where + ": source_index must be strictly ascending "
                                     "(unique and ordered)");
        }
        if (track.output_name.empty()) {
            return fail_with(where + ": output_name must not be empty");
        }
        if (track.output_name == manifest.video_output_name) {
            return fail_with(where + ": output_name must differ from video_output_name");
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (manifest.audio_tracks[other].output_name == track.output_name) {
                return fail_with(where + ": output_name duplicates audio_tracks[" +
                                 std::to_string(other) + "]");
            }
        }
        if (track.sample_rate == 0) {
            return fail_with(where + ": sample_rate must be positive");
        }
        if (track.channels == 0) {
            return fail_with(where + ": channels must be positive");
        }
        if (track.content_hash == 0) {
            return fail_with(where + ": content_hash must be non-zero");
        }
    }
    return JCResult<JCFmvManifest>::ok(manifest);
}

std::uint64_t jc_fmv_manifest_canonical_hash(const JCFmvManifest &manifest) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_string(hash, kFmvManifestDomain);
    mix_u64(hash, manifest.schema_version);
    mix_string(hash, manifest.source_path);
    mix_u64(hash, manifest.source_hash);
    mix_u64(hash, manifest.frame_width);
    mix_u64(hash, manifest.frame_height);
    mix_u64(hash, manifest.frame_count);
    mix_u64(hash, manifest.fps_num);
    mix_u64(hash, manifest.fps_den);
    mix_u64(hash, std::bit_cast<std::uint64_t>(manifest.duration_seconds));
    mix_string(hash, manifest.video_output_name);
    mix_u64(hash, manifest.video_size);
    mix_u64(hash, manifest.video_content_hash);
    mix_string(hash, manifest.ffmpeg_version);
    mix_string(hash, manifest.backend);
    mix_u64(hash, manifest.frame_hashes.size());
    for (const std::uint64_t frame_hash : manifest.frame_hashes) {
        mix_u64(hash, frame_hash);
    }
    mix_u64(hash, manifest.audio_tracks.size());
    for (const JCFmvAudioTrack &track : manifest.audio_tracks) {
        mix_u64(hash, track.source_index);
        mix_string(hash, track.output_name);
        mix_u64(hash, track.sample_rate);
        mix_u64(hash, track.channels);
        mix_u64(hash, track.size);
        mix_u64(hash, track.content_hash);
    }
    return hash;
}

std::string jc_format_fmv_manifest_hash(std::uint64_t hash) {
    return format_u64_hex(hash);
}

JCResult<std::uint64_t> jc_parse_fmv_manifest_hash(std::string_view text) {
    if (text.size() != 18 || text[0] != '0' || text[1] != 'x') {
        return JCResult<std::uint64_t>::err(
            make_error(JCErrorCode::invalid_argument, "fmv_manifest_hash", 0,
                       "hash must be \"0x\" + 16 lowercase hex digits"));
    }
    std::uint64_t value = 0;
    for (std::size_t index = 2; index < text.size(); ++index) {
        std::uint64_t digit = 0;
        if (!hex_digit_value(text[index], digit)) {
            return JCResult<std::uint64_t>::err(
                make_error(JCErrorCode::invalid_argument, "fmv_manifest_hash", index,
                           "hash must be \"0x\" + 16 lowercase hex digits"));
        }
        value = (value << 4) | digit;
    }
    return JCResult<std::uint64_t>::ok(value);
}

std::string jc_serialize_fmv_manifest_json(const JCFmvManifest &manifest) {
    std::string out;
    out += "{\n";
    out += "  \"schema_version\": ";
    append_json_u64(out, manifest.schema_version);
    out += ",\n  \"source_path\": ";
    append_json_string(out, manifest.source_path);
    out += ",\n  \"source_hash\": ";
    append_json_string(out, jc_format_fmv_manifest_hash(manifest.source_hash));
    out += ",\n  \"frame_width\": ";
    append_json_u64(out, manifest.frame_width);
    out += ",\n  \"frame_height\": ";
    append_json_u64(out, manifest.frame_height);
    out += ",\n  \"frame_count\": ";
    append_json_u64(out, manifest.frame_count);
    out += ",\n  \"fps_num\": ";
    append_json_u64(out, manifest.fps_num);
    out += ",\n  \"fps_den\": ";
    append_json_u64(out, manifest.fps_den);
    out += ",\n  \"duration_seconds\": ";
    append_json_double(out, manifest.duration_seconds);
    out += ",\n  \"video_output_name\": ";
    append_json_string(out, manifest.video_output_name);
    out += ",\n  \"video_size\": ";
    append_json_u64(out, manifest.video_size);
    out += ",\n  \"video_content_hash\": ";
    append_json_string(out, jc_format_fmv_manifest_hash(manifest.video_content_hash));
    out += ",\n  \"ffmpeg_version\": ";
    append_json_string(out, manifest.ffmpeg_version);
    if (!manifest.backend.empty() || !manifest.frame_hashes.empty()) {
        out += ",\n  \"backend\": ";
        append_json_string(out, manifest.backend);
        out += ",\n  \"frame_hashes\": [";
        if (manifest.frame_hashes.empty()) {
            out += "]";
        } else {
            out += "\n";
            for (std::size_t index = 0; index < manifest.frame_hashes.size(); ++index) {
                out += "    ";
                append_json_string(out, jc_format_fmv_manifest_hash(manifest.frame_hashes[index]));
                out += (index + 1 < manifest.frame_hashes.size()) ? ",\n" : "\n";
            }
            out += "  ]";
        }
    }
    out += ",\n  \"audio_tracks\": [";
    if (manifest.audio_tracks.empty()) {
        out += "]\n";
    } else {
        out += "\n";
        for (std::size_t index = 0; index < manifest.audio_tracks.size(); ++index) {
            const JCFmvAudioTrack &track = manifest.audio_tracks[index];
            out += "    {\n";
            out += "      \"source_index\": ";
            append_json_u64(out, track.source_index);
            out += ",\n      \"output_name\": ";
            append_json_string(out, track.output_name);
            out += ",\n      \"sample_rate\": ";
            append_json_u64(out, track.sample_rate);
            out += ",\n      \"channels\": ";
            append_json_u64(out, track.channels);
            out += ",\n      \"size\": ";
            append_json_u64(out, track.size);
            out += ",\n      \"content_hash\": ";
            append_json_string(out, jc_format_fmv_manifest_hash(track.content_hash));
            out += "\n    }";
            out += (index + 1 < manifest.audio_tracks.size()) ? ",\n" : "\n";
        }
        out += "  ]\n";
    }
    out += "}\n";
    return out;
}

JCResult<JCFmvManifest> jc_parse_fmv_manifest_json(std::string_view text) {
    JcJsonValue document;
    try {
        JcJsonReader reader(text);
        document = reader.parse_document();
    } catch (const JcJsonSyntax &syntax) {
        return JCResult<JCFmvManifest>::err(make_error(JCErrorCode::malformed, "fmv_manifest_json",
                                                       syntax.offset, std::move(syntax.reason)));
    }
    if (document.kind != JcJsonValue::Kind::Object) {
        return JCResult<JCFmvManifest>::err(json_schema_error("top-level value must be an object"));
    }

    // Reject unknown top-level keys before extraction (strict schema).
    for (const auto &member : document.object_members) {
        if (!is_expected_top_level_key(member.first)) {
            return JCResult<JCFmvManifest>::err(
                json_schema_error("unknown top-level key \"" + member.first + "\""));
        }
    }

    JCFmvManifest manifest;
    auto schema_version = json_require_u32(document, "schema_version", UINT32_MAX, "$");
    if (!schema_version) {
        return JCResult<JCFmvManifest>::err(std::move(schema_version).error());
    }
    manifest.schema_version = schema_version.value();

    auto source_path = json_require_string(document, "source_path", "$");
    if (!source_path) {
        return JCResult<JCFmvManifest>::err(std::move(source_path).error());
    }
    manifest.source_path = std::move(source_path).value();

    auto source_hash = json_require_hash(document, "source_hash", "$");
    if (!source_hash) {
        return JCResult<JCFmvManifest>::err(std::move(source_hash).error());
    }
    manifest.source_hash = source_hash.value();

    auto frame_width = json_require_u32(document, "frame_width", UINT32_MAX, "$");
    if (!frame_width) {
        return JCResult<JCFmvManifest>::err(std::move(frame_width).error());
    }
    manifest.frame_width = frame_width.value();

    auto frame_height = json_require_u32(document, "frame_height", UINT32_MAX, "$");
    if (!frame_height) {
        return JCResult<JCFmvManifest>::err(std::move(frame_height).error());
    }
    manifest.frame_height = frame_height.value();

    auto frame_count = json_require_u32(document, "frame_count", UINT32_MAX, "$");
    if (!frame_count) {
        return JCResult<JCFmvManifest>::err(std::move(frame_count).error());
    }
    manifest.frame_count = frame_count.value();

    auto fps_num = json_require_u32(document, "fps_num", UINT32_MAX, "$");
    if (!fps_num) {
        return JCResult<JCFmvManifest>::err(std::move(fps_num).error());
    }
    manifest.fps_num = fps_num.value();

    auto fps_den = json_require_u32(document, "fps_den", UINT32_MAX, "$");
    if (!fps_den) {
        return JCResult<JCFmvManifest>::err(std::move(fps_den).error());
    }
    manifest.fps_den = fps_den.value();

    auto duration = json_require_duration(document, "duration_seconds", "$");
    if (!duration) {
        return JCResult<JCFmvManifest>::err(std::move(duration).error());
    }
    manifest.duration_seconds = duration.value();

    auto video_output_name = json_require_string(document, "video_output_name", "$");
    if (!video_output_name) {
        return JCResult<JCFmvManifest>::err(std::move(video_output_name).error());
    }
    manifest.video_output_name = std::move(video_output_name).value();

    auto video_size = json_require_u64(document, "video_size", "$");
    if (!video_size) {
        return JCResult<JCFmvManifest>::err(std::move(video_size).error());
    }
    manifest.video_size = video_size.value();

    auto video_content_hash = json_require_hash(document, "video_content_hash", "$");
    if (!video_content_hash) {
        return JCResult<JCFmvManifest>::err(std::move(video_content_hash).error());
    }
    manifest.video_content_hash = video_content_hash.value();

    auto ffmpeg_version = json_require_string(document, "ffmpeg_version", "$");
    if (!ffmpeg_version) {
        return JCResult<JCFmvManifest>::err(std::move(ffmpeg_version).error());
    }
    manifest.ffmpeg_version = std::move(ffmpeg_version).value();

    // W14.24: optional frames-backend keys. A video-container manifest omits
    // both; a frames manifest carries backend "frames" and one hash per frame.
    auto backend_member = json_optional_member(document, "backend", "$");
    if (!backend_member) {
        return JCResult<JCFmvManifest>::err(std::move(backend_member).error());
    }
    if (backend_member.value() != nullptr) {
        if (backend_member.value()->kind != JcJsonValue::Kind::String) {
            return JCResult<JCFmvManifest>::err(
                json_schema_error("key \"backend\" must be a string"));
        }
        manifest.backend = backend_member.value()->string_value;
    }
    auto frame_hashes_member = json_optional_member(document, "frame_hashes", "$");
    if (!frame_hashes_member) {
        return JCResult<JCFmvManifest>::err(std::move(frame_hashes_member).error());
    }
    if (frame_hashes_member.value() != nullptr) {
        if (frame_hashes_member.value()->kind != JcJsonValue::Kind::Array) {
            return JCResult<JCFmvManifest>::err(
                json_schema_error("key \"frame_hashes\" must be an array"));
        }
        const JcJsonValue &items = *frame_hashes_member.value();
        for (std::size_t index = 0; index < items.array_items.size(); ++index) {
            const JcJsonValue &item = items.array_items[index];
            const std::string context = "frame_hashes[" + std::to_string(index) + "]";
            if (item.kind != JcJsonValue::Kind::String) {
                return JCResult<JCFmvManifest>::err(
                    json_schema_error(context + ": must be a canonical hash string"));
            }
            auto hash = jc_parse_fmv_manifest_hash(item.string_value);
            if (!hash) {
                return JCResult<JCFmvManifest>::err(
                    make_error(JCErrorCode::invalid_argument, "fmv_manifest_json", 0,
                               context + ": not a canonical hash: " + hash.error().reason));
            }
            manifest.frame_hashes.push_back(hash.value());
        }
    }

    auto tracks_member = json_require_member(document, "audio_tracks", "$");
    if (!tracks_member) {
        return JCResult<JCFmvManifest>::err(std::move(tracks_member).error());
    }
    if (tracks_member.value()->kind != JcJsonValue::Kind::Array) {
        return JCResult<JCFmvManifest>::err(
            json_schema_error("key \"audio_tracks\" must be an array"));
    }
    for (std::size_t index = 0; index < tracks_member.value()->array_items.size(); ++index) {
        const JcJsonValue &item = tracks_member.value()->array_items[index];
        const std::string context = "audio_tracks[" + std::to_string(index) + "]";
        if (item.kind != JcJsonValue::Kind::Object) {
            return JCResult<JCFmvManifest>::err(
                json_schema_error(context + ": track entry must be an object"));
        }
        for (const auto &member : item.object_members) {
            if (!is_expected_track_key(member.first)) {
                return JCResult<JCFmvManifest>::err(
                    json_schema_error(context + ": unknown track key \"" + member.first + "\""));
            }
        }
        JCFmvAudioTrack track;
        auto source_index = json_require_u32(item, "source_index", UINT32_MAX, context);
        if (!source_index) {
            return JCResult<JCFmvManifest>::err(std::move(source_index).error());
        }
        track.source_index = source_index.value();
        auto output_name = json_require_string(item, "output_name", context);
        if (!output_name) {
            return JCResult<JCFmvManifest>::err(std::move(output_name).error());
        }
        track.output_name = std::move(output_name).value();
        auto sample_rate = json_require_u32(item, "sample_rate", UINT32_MAX, context);
        if (!sample_rate) {
            return JCResult<JCFmvManifest>::err(std::move(sample_rate).error());
        }
        track.sample_rate = sample_rate.value();
        auto channels = json_require_u32(item, "channels", UINT32_MAX, context);
        if (!channels) {
            return JCResult<JCFmvManifest>::err(std::move(channels).error());
        }
        track.channels = channels.value();
        auto size = json_require_u64(item, "size", context);
        if (!size) {
            return JCResult<JCFmvManifest>::err(std::move(size).error());
        }
        track.size = size.value();
        auto content_hash = json_require_hash(item, "content_hash", context);
        if (!content_hash) {
            return JCResult<JCFmvManifest>::err(std::move(content_hash).error());
        }
        track.content_hash = content_hash.value();
        manifest.audio_tracks.push_back(std::move(track));
    }

    return JCResult<JCFmvManifest>::ok(std::move(manifest));
}

// --- mission-clock timing -------------------------------------------------------

std::uint64_t jc_mission_steps_for_duration(double duration_seconds) noexcept {
    if (!std::isfinite(duration_seconds) || duration_seconds <= 0.0) {
        return 0;
    }
    // round(duration / (1/120)) == round(duration * 120); the multiplication
    // form is used so the result matches the documented invariant exactly.
    const double steps = duration_seconds * 120.0;
    constexpr double kUint64MaxAsDouble = 18446744073709551615.0;
    if (steps >= kUint64MaxAsDouble) {
        return UINT64_MAX; // Saturate instead of overflowing std::llround.
    }
    return static_cast<std::uint64_t>(std::llround(steps));
}

double jc_fmv_frame_due_wall_time(std::uint32_t frame, std::uint32_t fps_num, std::uint32_t fps_den,
                                  double wall_start) noexcept {
    if (fps_num == 0 || fps_den == 0 || !std::isfinite(wall_start)) {
        return wall_start;
    }
    return wall_start +
           static_cast<double>(frame) * static_cast<double>(fps_den) / static_cast<double>(fps_num);
}

void jc_mission_clock_advance(JCFmvMissionClock &clock, std::uint64_t steps) noexcept {
    clock.steps_elapsed += steps;
}

void jc_fmv_playback_decode_next(JCFmvPlaybackCursor &cursor,
                                 std::uint32_t manifest_frame_count) noexcept {
    if (cursor.finished) {
        return;
    }
    if (cursor.frames_decoded < manifest_frame_count) {
        ++cursor.frames_decoded;
    }
    cursor.finished = cursor.frames_decoded >= manifest_frame_count;
}

} // namespace just_godot
