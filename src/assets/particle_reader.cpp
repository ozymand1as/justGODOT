#include "assets/particle_reader.hpp"

#include "archive/raw_property_reader.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace just_godot {
namespace {

// --- small helpers ---------------------------------------------------------

std::uint64_t fnv1a(std::uint64_t hash, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

std::uint64_t hash_u32(std::uint64_t hash, std::uint32_t value) noexcept {
    const std::array<std::uint8_t, 4> bytes{static_cast<std::uint8_t>(value & 0xffu),
                                            static_cast<std::uint8_t>((value >> 8) & 0xffu),
                                            static_cast<std::uint8_t>((value >> 16) & 0xffu),
                                            static_cast<std::uint8_t>((value >> 24) & 0xffu)};
    return fnv1a(hash, bytes.data(), bytes.size());
}

std::uint64_t hash_i32(std::uint64_t hash, std::int32_t value) noexcept {
    return hash_u32(hash, static_cast<std::uint32_t>(value));
}

std::uint64_t hash_string(std::uint64_t hash, std::string_view text) noexcept {
    hash = hash_u32(hash, static_cast<std::uint32_t>(text.size()));
    return fnv1a(hash, text.data(), text.size());
}

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Locale-independent signed decimal parse. Returns false on any trailing junk.
bool parse_i32(std::string_view text, std::int32_t &out) noexcept {
    if (text.empty())
        return false;
    std::size_t i = 0;
    bool negative = false;
    if (text[i] == '+' || text[i] == '-') {
        negative = text[i] == '-';
        ++i;
    }
    if (i >= text.size())
        return false;
    std::int64_t value = 0;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c < '0' || c > '9')
            return false;
        value = value * 10 + (c - '0');
        if (value > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) + 1)
            return false;
    }
    if (negative)
        value = -value;
    if (value < std::numeric_limits<std::int32_t>::min() ||
        value > std::numeric_limits<std::int32_t>::max())
        return false;
    out = static_cast<std::int32_t>(value);
    return true;
}

// Locale-independent decimal float parse (sign, digits, '.', digits, exponent).
bool parse_f64(std::string_view text, double &out) noexcept {
    if (text.empty())
        return false;
    std::size_t i = 0;
    bool negative = false;
    if (text[i] == '+' || text[i] == '-') {
        negative = text[i] == '-';
        ++i;
    }
    double value = 0.0;
    bool any_digit = false;
    for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
        value = value * 10.0 + static_cast<double>(text[i] - '0');
        any_digit = true;
    }
    double fraction = 0.1;
    if (i < text.size() && text[i] == '.') {
        ++i;
        for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
            value += static_cast<double>(text[i] - '0') * fraction;
            fraction *= 0.1;
            any_digit = true;
        }
    }
    if (!any_digit)
        return false;
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        bool exp_negative = false;
        if (i < text.size() && (text[i] == '+' || text[i] == '-')) {
            exp_negative = text[i] == '-';
            ++i;
        }
        int exponent = 0;
        bool any_exp = false;
        for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
            exponent = exponent * 10 + (text[i] - '0');
            if (exponent > 308)
                return false;
            any_exp = true;
        }
        if (!any_exp)
            return false;
        double scale = 1.0;
        for (int e = 0; e < exponent; ++e)
            scale *= 10.0;
        if (exp_negative)
            value /= scale;
        else
            value *= scale;
    }
    if (i != text.size())
        return false;
    out = negative ? -value : value;
    return true;
}

std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                             text.back() == '\n'))
        text.remove_suffix(1);
    return text;
}

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// numeric_name: signed decimal, the shipped object-name family.
bool numeric_name(std::string_view name) noexcept {
    if (name.empty())
        return false;
    std::size_t i = (name.front() == '-') ? 1 : 0;
    if (i >= name.size())
        return false;
    for (; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9')
            return false;
    }
    return true;
}

// --- particles.bl catalog walk ---------------------------------------------

struct CatalogWalk {
    std::vector<JcParticleResource> resources;
    std::size_t node_count = 0;
    std::size_t variant_count = 0;
};

std::string catalog_text(const RawPropertyVariant *variant) {
    if (variant == nullptr || variant->type != RawPropertyVariantType::Bytes)
        return {};
    return std::string(variant->byte_data.begin(), variant->byte_data.end());
}

void walk_catalog(const RawPropertyNode &node, CatalogWalk &walk) {
    ++walk.node_count;
    std::string name;
    std::string editor_class;
    std::string resource_class;
    std::int32_t index = 0;
    for (const RawPropertySection &section : node.sections) {
        walk.variant_count += section.named_variants.size() + section.hashed_variants.size();
        for (const RawPropertyHashedVariant &variant : section.hashed_variants) {
            switch (variant.id) {
            case kJcParticleCatalogNameId:
                name = catalog_text(&variant.variant);
                break;
            case kJcParticleCatalogEditorClassId:
                editor_class = catalog_text(&variant.variant);
                break;
            case kJcParticleCatalogResourceClassId:
                resource_class = catalog_text(&variant.variant);
                break;
            case kJcParticleCatalogIndexId:
                if (variant.variant.type == RawPropertyVariantType::Int32)
                    index = variant.variant.int32_value;
                break;
            default:
                break;
            }
        }
    }
    if (!name.empty()) {
        // The shipped file holds two roots per effect (the resource and its
        // `inst` term); de-duplicate by case-insensitive name, keep order.
        const std::string key = lower_ascii(name);
        const bool duplicate = std::any_of(
            walk.resources.begin(), walk.resources.end(),
            [&key](const JcParticleResource &other) { return lower_ascii(other.name) == key; });
        if (!duplicate) {
            JcParticleResource resource;
            resource.name = std::move(name);
            resource.editor_class = std::move(editor_class);
            resource.resource_class = std::move(resource_class);
            resource.index = index;
            walk.resources.push_back(std::move(resource));
        }
    }
    for (const RawPropertySection &section : node.sections) {
        for (const RawPropertyNamedChild &child : section.named_children)
            walk_catalog(*child.node, walk);
        for (const RawPropertyHashedChild &child : section.hashed_children)
            walk_catalog(*child.node, walk);
    }
}

// --- XML-style property document parser ------------------------------------

struct XmlElement {
    std::string tag;
    std::vector<std::pair<std::string, std::string>> attributes;
    std::string text;
    std::vector<XmlElement> children;

    std::string_view attribute(std::string_view name) const noexcept {
        for (const auto &[key, value] : attributes) {
            if (key == name)
                return value;
        }
        return {};
    }
};

bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void decode_entities(std::string_view in, std::string &out) {
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '&') {
            out.push_back(in[i]);
            continue;
        }
        const std::size_t end = in.find(';', i + 1);
        if (end == std::string_view::npos) {
            out.push_back(in[i]);
            continue;
        }
        const std::string_view entity = in.substr(i + 1, end - i - 1);
        if (entity == "amp") {
            out.push_back('&');
        } else if (entity == "lt") {
            out.push_back('<');
        } else if (entity == "gt") {
            out.push_back('>');
        } else if (entity == "quot") {
            out.push_back('"');
        } else if (entity == "apos") {
            out.push_back('\'');
        } else {
            out.append(in.substr(i, end - i + 1));
        }
        i = end;
    }
}

struct XmlParser {
    std::string_view text;
    std::string_view source;
    std::size_t pos = 0;
    std::size_t elements = 0;

    [[nodiscard]] bool at_end() const noexcept { return pos >= text.size(); }

    void skip_space() noexcept {
        while (!at_end() && is_space(text[pos]))
            ++pos;
    }

    bool starts_with(std::string_view prefix) const noexcept {
        return text.substr(pos, prefix.size()) == prefix;
    }

    JCResult<bool> parse(std::vector<XmlElement> &roots) {
        std::vector<XmlElement *> stack;
        while (!at_end()) {
            skip_space();
            if (at_end())
                break;
            if (starts_with("<!--")) {
                const std::size_t end = text.find("-->", pos + 4);
                if (end == std::string_view::npos)
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                          "unterminated XML comment"));
                pos = end + 3;
                continue;
            }
            if (text[pos] != '<') {
                // Character data outside any element: keep it on the current
                // element (or reject a document that starts with text).
                const std::size_t end = text.find('<', pos);
                const std::size_t stop = end == std::string_view::npos ? text.size() : end;
                if (stack.empty()) {
                    const std::string_view chunk = trim(text.substr(pos, stop - pos));
                    if (!chunk.empty())
                        return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                              "text outside any element"));
                } else {
                    decode_entities(text.substr(pos, stop - pos), stack.back()->text);
                }
                pos = stop;
                continue;
            }
            if (starts_with("</")) {
                const std::size_t name_start = pos + 2;
                std::size_t name_end = name_start;
                while (name_end < text.size() && !is_space(text[name_end]) && text[name_end] != '>')
                    ++name_end;
                const std::string_view closing = text.substr(name_start, name_end - name_start);
                pos = name_end;
                skip_space();
                if (at_end() || text[pos] != '>')
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                          "unterminated closing tag"));
                if (stack.empty())
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                          "closing tag without an open element"));
                if (stack.back()->tag != closing)
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                          "closing tag '" + std::string(closing) +
                                                              "' does not match '" +
                                                              stack.back()->tag + "'"));
                stack.pop_back();
                ++pos;
                continue;
            }
            XmlElement element;
            ++pos; // '<'
            const std::size_t name_start = pos;
            while (!at_end() && !is_space(text[pos]) && text[pos] != '>' && text[pos] != '/')
                ++pos;
            element.tag = std::string(text.substr(name_start, pos - name_start));
            if (element.tag.empty())
                return JCResult<bool>::err(
                    make_error(JCErrorCode::malformed, source, name_start, "empty element name"));
            bool self_closing = false;
            while (true) {
                skip_space();
                if (at_end())
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                          "unterminated opening tag"));
                if (text[pos] == '>') {
                    ++pos;
                    break;
                }
                if (text[pos] == '/') {
                    if (pos + 1 >= text.size() || text[pos + 1] != '>')
                        return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                              "'/' outside a self-closing tag"));
                    pos += 2;
                    self_closing = true;
                    break;
                }
                const std::size_t attr_start = pos;
                while (!at_end() && !is_space(text[pos]) && text[pos] != '=' && text[pos] != '>')
                    ++pos;
                const std::string_view attr_name = text.substr(attr_start, pos - attr_start);
                skip_space();
                if (at_end() || text[pos] != '=')
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source,
                                                          attr_start, "attribute without '='"));
                ++pos;
                skip_space();
                if (at_end() || text[pos] != '"')
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                          "attribute value is not quoted"));
                const std::size_t value_start = ++pos;
                while (!at_end() && text[pos] != '"')
                    ++pos;
                if (at_end())
                    return JCResult<bool>::err(make_error(JCErrorCode::malformed, source,
                                                          value_start,
                                                          "unterminated attribute value"));
                std::string value;
                decode_entities(text.substr(value_start, pos - value_start), value);
                element.attributes.emplace_back(std::string(attr_name), std::move(value));
                ++pos; // closing quote
            }
            if (++elements > kJcParticleMaxElements)
                return JCResult<bool>::err(make_error(JCErrorCode::malformed, source, pos,
                                                      "document has more than " +
                                                          std::to_string(kJcParticleMaxElements) +
                                                          " elements"));
            if (stack.empty())
                roots.push_back(std::move(element));
            else
                stack.back()->children.push_back(std::move(element));
            if (!self_closing) {
                XmlElement &opened = stack.empty() ? roots.back() : stack.back()->children.back();
                stack.push_back(&opened);
            }
        }
        if (!stack.empty())
            return JCResult<bool>::err(
                make_error(JCErrorCode::malformed, source, text.size(),
                           "unterminated element '" + stack.back()->tag + "'"));
        return JCResult<bool>::ok(true);
    }
};

JcParticleField make_field(const XmlElement &element) {
    JcParticleField field;
    std::int32_t id = 0;
    if (parse_i32(element.attribute("name"), id))
        field.id = id;
    std::string type;
    const std::string_view authored = element.attribute("type");
    if (authored == "int") {
        field.type = JcParticleFieldType::integer;
        if (!parse_i32(trim(element.text), id))
            field.type = JcParticleFieldType::other;
        else
            field.number = static_cast<double>(id);
    } else if (authored == "float") {
        field.type = JcParticleFieldType::floating;
        if (!parse_f64(trim(element.text), field.number))
            field.type = JcParticleFieldType::other;
    } else if (authored == "string") {
        field.type = JcParticleFieldType::string;
        field.text = element.text;
    } else {
        field.type = JcParticleFieldType::other;
    }
    if (field.type == JcParticleFieldType::other)
        field.text = element.text;
    return field;
}

void hash_field(std::uint64_t &hash, const JcParticleField &field) noexcept {
    hash = hash_i32(hash, field.id);
    hash = hash_u32(hash, static_cast<std::uint32_t>(field.type));
    switch (field.type) {
    case JcParticleFieldType::integer:
    case JcParticleFieldType::floating: {
        std::uint64_t bits = 0;
        static_assert(sizeof(bits) == sizeof(field.number));
        std::memcpy(&bits, &field.number, sizeof(bits));
        hash = hash_u32(hash, static_cast<std::uint32_t>(bits & 0xffffffffu));
        hash = hash_u32(hash, static_cast<std::uint32_t>(bits >> 32));
        break;
    }
    default:
        hash = hash_string(hash, field.text);
        break;
    }
}

} // namespace

// --- public reader API -----------------------------------------------------

const JcParticleField *JcParticleModule::find(std::int32_t id) const noexcept {
    for (const JcParticleField &field : fields) {
        if (field.id == id)
            return &field;
    }
    return nullptr;
}

const JcParticleField *JcParticleDocument::find(std::int32_t id) const noexcept {
    for (const JcParticleField &field : fields) {
        if (field.id == id)
            return &field;
    }
    return nullptr;
}

const JcParticleModule *JcParticleDocument::module(std::string_view class_name) const noexcept {
    for (const JcParticleModule &module : modules) {
        if (module.class_name == class_name)
            return &module;
    }
    return nullptr;
}

std::size_t JcParticleDocument::string_count() const noexcept {
    std::size_t count = 0;
    for (const JcParticleField &field : fields) {
        if (field.type == JcParticleFieldType::string && !field.text.empty())
            ++count;
    }
    for (const JcParticleModule &module : modules) {
        for (const JcParticleField &field : module.fields) {
            if (field.type == JcParticleFieldType::string && !field.text.empty())
                ++count;
        }
    }
    return count;
}

const JcParticleResource *JcParticleCatalog::find(std::string_view name) const noexcept {
    const std::string key = lower_ascii(name);
    if (key.empty())
        return nullptr;
    for (const JcParticleResource &resource : resources) {
        if (lower_ascii(resource.name) == key)
            return &resource;
    }
    return nullptr;
}

JCResult<JcParticleCatalog> jc_parse_particle_catalog(std::span<const std::uint8_t> bytes,
                                                      std::string_view source) {
    auto roots = raw_property_parse_root_list(bytes, source);
    if (!roots)
        return JCResult<JcParticleCatalog>::err(roots.error());
    CatalogWalk walk;
    for (const RawPropertyNode &root : roots.value())
        walk_catalog(root, walk);
    if (walk.resources.size() > kJcParticleMaxResources)
        return JCResult<JcParticleCatalog>::err(make_error(
            JCErrorCode::malformed, source, 0,
            "catalog has more than " + std::to_string(kJcParticleMaxResources) + " resources"));
    JcParticleCatalog catalog;
    catalog.resources = std::move(walk.resources);
    catalog.node_count = walk.node_count;
    catalog.variant_count = walk.variant_count;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const JcParticleResource &resource : catalog.resources) {
        hash = hash_string(hash, resource.name);
        hash = hash_string(hash, resource.editor_class);
        hash = hash_string(hash, resource.resource_class);
        hash = hash_i32(hash, resource.index);
    }
    catalog.hash = hash;
    return JCResult<JcParticleCatalog>::ok(std::move(catalog));
}

JCResult<JcParticleCatalog> jc_load_particle_catalog(const ArchiveReader &reader,
                                                     std::string_view source) {
    const std::vector<SarcMatch> matches = reader.find_entries("particles.bl");
    if (matches.empty())
        return JCResult<JcParticleCatalog>::err(
            make_error(JCErrorCode::out_of_range, source, 0, "no SARC entry named 'particles.bl'"));
    auto bytes = reader.read_entry(matches.front().record, matches.front().name);
    if (!bytes)
        return JCResult<JcParticleCatalog>::err(bytes.error());
    return jc_parse_particle_catalog(bytes.value(), "particles.bl");
}

JCResult<JcParticleDocument> jc_parse_particle_document(std::span<const std::uint8_t> bytes,
                                                        std::uint32_t record_id,
                                                        std::string_view source) {
    if (bytes.size() > kJcParticleMaxDocumentBytes)
        return JCResult<JcParticleDocument>::err(make_error(
            JCErrorCode::malformed, source, 0,
            "document exceeds the " + std::to_string(kJcParticleMaxDocumentBytes) + " byte cap"));
    XmlParser parser;
    parser.text = std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    parser.source = source;
    std::vector<XmlElement> roots;
    auto parsed = parser.parse(roots);
    if (!parsed)
        return JCResult<JcParticleDocument>::err(parsed.error());
    JcParticleDocument document;
    document.record_id = record_id;
    for (const XmlElement &element : roots) {
        if (element.tag == "value") {
            document.fields.push_back(make_field(element));
        } else if (element.tag == "object") {
            JcParticleModule module;
            std::int32_t object_id = 0;
            if (parse_i32(element.attribute("name"), object_id))
                module.object_id = object_id;
            for (const XmlElement &child : element.children) {
                if (child.tag == "value")
                    module.fields.push_back(make_field(child));
            }
            if (const JcParticleField *class_field = module.find(kJcParticleFieldClass);
                class_field != nullptr && class_field->type == JcParticleFieldType::string)
                module.class_name = class_field->text;
            document.modules.push_back(std::move(module));
        }
    }
    if (const JcParticleField *name = document.find(kJcParticleFieldDisplayName);
        name != nullptr && name->type == JcParticleFieldType::string)
        document.name = name->text;
    if (const JcParticleField *texture = document.find(kJcParticleFieldTexture);
        texture != nullptr && texture->type == JcParticleFieldType::string)
        document.texture = texture->text;
    return JCResult<JcParticleDocument>::ok(std::move(document));
}

bool jc_looks_like_particle_document(std::span<const std::uint8_t> head) noexcept {
    if (head.size() >= 3 && head[0] == 0xef && head[1] == 0xbb && head[2] == 0xbf)
        head = head.subspan(3); // UTF-8 BOM
    while (!head.empty() && is_space(static_cast<char>(head.front())))
        head = head.subspan(1);
    const std::string_view text(reinterpret_cast<const char *>(head.data()), head.size());
    if (text.rfind("<value", 0) == 0)
        return true;
    if (text.rfind("<object", 0) != 0)
        return false;
    const std::size_t name_pos = text.find("name=\"");
    if (name_pos == std::string_view::npos)
        return false;
    const std::size_t start = name_pos + 6;
    const std::size_t end = text.find('"', start);
    if (end == std::string_view::npos)
        return false;
    return numeric_name(text.substr(start, end - start));
}

JCResult<JcParticleDocumentSet> jc_load_particle_documents(const ArchiveReader &reader,
                                                           const JcParticleDocumentScan &scan,
                                                           std::string_view source) {
    JcParticleDocumentSet set;
    if (scan.min_record_bytes > scan.max_record_bytes)
        return JCResult<JcParticleDocumentSet>::err(
            make_error(JCErrorCode::invalid_argument, source, 0,
                       "document scan size band is inverted (min > max)"));
    for (const PcTabRecord &record : reader.table().records()) {
        if (record.size < scan.min_record_bytes || record.size > scan.max_record_bytes)
            continue;
        auto is_sarc = reader.is_sarc_record(record);
        if (!is_sarc)
            return JCResult<JcParticleDocumentSet>::err(is_sarc.error());
        if (is_sarc.value())
            continue;
        ++set.scanned_records;
        auto payload = reader.read_payload(record);
        if (!payload)
            return JCResult<JcParticleDocumentSet>::err(payload.error());
        const std::span<const std::uint8_t> bytes(
            payload.value().data(), std::min<std::size_t>(payload.value().size(), 64));
        if (!jc_looks_like_particle_document(bytes))
            continue;
        ++set.candidates;
        auto document = jc_parse_particle_document(payload.value(), record.id, source);
        if (!document) {
            ++set.rejected;
            continue;
        }
        if (set.documents.size() >= scan.max_documents)
            break;
        set.documents.push_back(std::move(document.value()));
    }
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const JcParticleDocument &document : set.documents) {
        hash = hash_u32(hash, document.record_id);
        hash = hash_string(hash, document.name);
        hash = hash_string(hash, document.texture);
        for (const JcParticleField &field : document.fields)
            hash_field(hash, field);
        for (const JcParticleModule &module : document.modules) {
            hash = hash_i32(hash, module.object_id);
            hash = hash_string(hash, module.class_name);
            for (const JcParticleField &field : module.fields)
                hash_field(hash, field);
        }
    }
    set.hash = hash;
    return JCResult<JcParticleDocumentSet>::ok(std::move(set));
}

int jc_join_particle_document(const JcParticleCatalog &catalog,
                              const JcParticleDocument &document) noexcept {
    if (document.name.empty())
        return -1;
    std::string key = lower_ascii(document.name);
    while (!key.empty() && is_space(key.back()))
        key.pop_back();
    for (std::size_t i = 0; i < catalog.resources.size(); ++i) {
        std::string stem = lower_ascii(catalog.resources[i].name);
        const std::size_t dot = stem.find_last_of('.');
        if (dot != std::string::npos)
            stem.erase(dot);
        if (stem == key)
            return static_cast<int>(i);
    }
    return -1;
}

// --- atlas table -----------------------------------------------------------

namespace {

// Decoded atlas identities (docs/decoding-reference.md section 5.9 table, in
// table order). Sizes and frame grids are the shipped DDS payload layouts;
// blend is the row's documented state with its evidence string.
constexpr std::array<JcParticleAtlas, 13> kAtlases{{
    {"360_exp_1_fire.dds", 2316394093u, 2048, 2048, 8, 8, true, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"360_exp_1_smoke.dds", 2367320012u, 2048, 2048, 8, 8, false, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"muzzleflash.dds", 800229024u, 128, 128, 1, 1, true, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"bullethits.dds", 3916760559u, 512, 128, 4, 1, false, JCProvenance::decoded,
     JCProvenance::decoded, "shipped document field 264868527=0 (2/2 alpha)"},
    {"fire_smoke.dds", 77218057u, 512, 128, 4, 1, false, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"metalflake.dds", 4285126006u, 256, 256, 4, 4, false, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"water_ring.dds", 2679611970u, 512, 128, 4, 1, false, JCProvenance::decoded,
     JCProvenance::decoded, "shipped document field 264868527=0 (8/9 alpha)"},
    {"particle_water.dds", 662255893u, 128, 128, 1, 1, false, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"bubble.dds", 4190819503u, 256, 256, 1, 1, false, JCProvenance::decoded, JCProvenance::native,
     "native atlas default; blend not runtime-sampled"},
    {"particles.dds", 3219316633u, 512, 128, 4, 1, false, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"bulletsshells.dds", 1315712553u, 128, 128, 4, 4, false, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"explosion.dds", 739804280u, 1024, 512, 4, 2, true, JCProvenance::decoded,
     JCProvenance::native, "native atlas default; blend not runtime-sampled"},
    {"360_fire_1.dds", 4271741128u, 1024, 512, 8, 2, true, JCProvenance::decoded,
     JCProvenance::decoded, "shipped document field 264868527=1 (13/13 additive)"},
}};

std::string normalized_texture_key(std::string_view name) {
    std::string key = lower_ascii(name);
    for (char &c : key) {
        if (c == '/')
            c = '\\';
    }
    return key;
}

std::string_view base_name(std::string_view key) noexcept {
    const std::size_t slash = key.find_last_of('\\');
    return slash == std::string_view::npos ? key : key.substr(slash + 1);
}

} // namespace

std::span<const JcParticleAtlas> jc_particle_atlas_table() noexcept {
    return kAtlases;
}

const JcParticleAtlas *jc_find_particle_atlas(std::string_view texture_path) noexcept {
    const std::string key = normalized_texture_key(texture_path);
    if (key.empty())
        return nullptr;
    const std::string_view base = base_name(key);
    for (const JcParticleAtlas &atlas : kAtlases) {
        if (atlas.name == base)
            return &atlas;
    }
    return nullptr;
}

std::uint32_t jc_particle_atlas_frame_count(const JcParticleAtlas &atlas) noexcept {
    return std::max<std::uint32_t>(1u, atlas.columns * atlas.rows);
}

} // namespace just_godot
