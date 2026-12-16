#include "archive/pc_tab_reader.hpp"

#include <array>
#include <limits>
#include <string>
#include <utility>

namespace just_godot {

namespace {

std::uint32_t read_le32(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8U) |
           (static_cast<std::uint32_t>(bytes[2]) << 16U) |
           (static_cast<std::uint32_t>(bytes[3]) << 24U);
}

std::string format_hex(JCOffset value) {
    std::array<char, 16> digits{};
    std::size_t index = digits.size();
    do {
        const auto nibble = static_cast<unsigned>(value & 0xFU);
        digits[--index] = static_cast<char>(nibble < 10 ? ('0' + nibble) : ('a' + (nibble - 10)));
        value >>= 4U;
    } while (value != 0);
    return "0x" + std::string(digits.data() + index, digits.size() - index);
}

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

} // namespace

JCOffset PcTabRecord::virtual_offset(std::uint32_t page_size) const noexcept {
    return static_cast<JCOffset>(page) * static_cast<JCOffset>(page_size);
}

std::string ArchiveSourceRange::describe() const {
    return archive_name + "@" + format_hex(file_offset) + "+" + format_hex(size);
}

JCResult<PcTab> PcTab::parse(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kPcTabHeaderSize) {
        return JCResult<PcTab>::err(make_error(JCErrorCode::malformed, source, 0,
                                               "truncated pc.tab header (" +
                                                   std::to_string(bytes.size()) + " bytes < " +
                                                   std::to_string(kPcTabHeaderSize) + ")"));
    }

    PcTabHeader header;
    header.version = read_le32(bytes.data());
    header.page_size = read_le32(bytes.data() + 4);
    header.archive_count = read_le32(bytes.data() + 8);

    if (header.version != kPcTabVersion) {
        return JCResult<PcTab>::err(make_error(JCErrorCode::malformed, source, 0,
                                               "pc.tab version " + std::to_string(header.version) +
                                                   " is not " + std::to_string(kPcTabVersion)));
    }
    if (header.page_size != kPcTabPageSize) {
        return JCResult<PcTab>::err(make_error(JCErrorCode::malformed, source, 4,
                                               "pc.tab page size " + format_hex(header.page_size) +
                                                   " is not " + format_hex(kPcTabPageSize)));
    }
    if (header.archive_count != kPcTabArchiveCount) {
        return JCResult<PcTab>::err(
            make_error(JCErrorCode::malformed, source, 8,
                       "pc.tab archive count " + std::to_string(header.archive_count) + " is not " +
                           std::to_string(kPcTabArchiveCount)));
    }

    const std::size_t record_area_size = bytes.size() - kPcTabHeaderSize;
    if (record_area_size % kPcTabRecordSize != 0) {
        const std::size_t partial_offset =
            kPcTabHeaderSize + (record_area_size / kPcTabRecordSize) * kPcTabRecordSize;
        return JCResult<PcTab>::err(
            make_error(JCErrorCode::malformed, source, partial_offset,
                       "pc.tab record area is truncated or has trailing bytes (" +
                           std::to_string(record_area_size % kPcTabRecordSize) + " extra bytes)"));
    }

    PcTab table;
    table.header_ = header;
    const std::size_t record_count = record_area_size / kPcTabRecordSize;
    table.records_.reserve(record_count);

    for (std::size_t i = 0; i < record_count; ++i) {
        const JCOffset record_offset = kPcTabHeaderSize + i * kPcTabRecordSize;
        const std::uint8_t *data = bytes.data() + record_offset;
        PcTabRecord record;
        record.id = read_le32(data);
        record.page = read_le32(data + 4);
        record.size = read_le32(data + 8);

        if (i > 0) {
            const PcTabRecord &previous = table.records_.back();
            if (record.id == previous.id) {
                return JCResult<PcTab>::err(
                    make_error(JCErrorCode::malformed, source, record_offset,
                               "duplicate pc.tab record id " + std::to_string(record.id)));
            }
            if (record.id < previous.id) {
                return JCResult<PcTab>::err(make_error(
                    JCErrorCode::malformed, source, record_offset,
                    "pc.tab record ids are not sorted ascending (" + std::to_string(record.id) +
                        " after " + std::to_string(previous.id) + ")"));
            }
        }
        if (record.size == 0) {
            return JCResult<PcTab>::err(
                make_error(JCErrorCode::malformed, source, record_offset,
                           "pc.tab record id " + std::to_string(record.id) + " has zero size"));
        }
        table.records_.push_back(record);
    }

    return JCResult<PcTab>::ok(std::move(table));
}

std::optional<PcTabRecord> PcTab::find_record(std::uint32_t id) const noexcept {
    std::size_t begin = 0;
    std::size_t end = records_.size();
    while (begin < end) {
        const std::size_t middle = begin + (end - begin) / 2;
        if (records_[middle].id < id) {
            begin = middle + 1;
        } else {
            end = middle;
        }
    }
    if (begin < records_.size() && records_[begin].id == id) {
        return records_[begin];
    }
    return std::nullopt;
}

JCResult<ArchiveSourceRange> PcTab::map_record(const PcTabRecord &record,
                                               std::span<const std::uint64_t> archive_sizes,
                                               std::string_view source,
                                               JCOffset source_offset) const {
    return map_pc_tab_record(record, header_.page_size, archive_sizes, source, source_offset);
}

JCResult<ArchiveSourceRange> map_pc_tab_record(const PcTabRecord &record, std::uint32_t page_size,
                                               std::span<const std::uint64_t> archive_sizes,
                                               std::string_view source, JCOffset source_offset) {
    if (record.size == 0) {
        return JCResult<ArchiveSourceRange>::err(
            make_error(JCErrorCode::malformed, source, source_offset,
                       "pc.tab record id " + std::to_string(record.id) + " has zero size"));
    }
    if (archive_sizes.empty()) {
        return JCResult<ArchiveSourceRange>::err(
            make_error(JCErrorCode::invalid_argument, source, source_offset,
                       "cannot map record without any pc*.arc archive sizes"));
    }

    JCOffset total_size = 0;
    for (const std::uint64_t archive_size : archive_sizes) {
        if (total_size > std::numeric_limits<JCOffset>::max() - archive_size) {
            return JCResult<ArchiveSourceRange>::err(
                make_error(JCErrorCode::out_of_range, source, source_offset,
                           "concatenated pc*.arc stream size overflows 64 bits"));
        }
        total_size += archive_size;
    }

    const JCOffset start = record.virtual_offset(page_size);
    const JCOffset size = record.size;
    if (start > std::numeric_limits<JCOffset>::max() - size) {
        return JCResult<ArchiveSourceRange>::err(
            make_error(JCErrorCode::out_of_range, source, source_offset,
                       "pc.tab record virtual range overflows 64 bits"));
    }
    const JCOffset end = start + size;

    if (start >= total_size) {
        return JCResult<ArchiveSourceRange>::err(
            make_error(JCErrorCode::out_of_range, source, source_offset,
                       "pc.tab record range [" + format_hex(start) + "," + format_hex(end) +
                           ") lies outside concatenated pc*.arc stream (total " +
                           format_hex(total_size) + ")"));
    }

    JCOffset archive_start = 0;
    for (std::size_t index = 0; index < archive_sizes.size(); ++index) {
        const JCOffset archive_size = archive_sizes[index];
        const JCOffset archive_end = archive_start + archive_size;
        if (start >= archive_start && start < archive_end) {
            if (end > archive_end) {
                if (index + 1 == archive_sizes.size()) {
                    return JCResult<ArchiveSourceRange>::err(make_error(
                        JCErrorCode::out_of_range, source, source_offset,
                        "pc.tab record range [" + format_hex(start) + "," + format_hex(end) +
                            ") extends past concatenated pc*.arc stream (total " +
                            format_hex(total_size) + ")"));
                }
                return JCResult<ArchiveSourceRange>::err(
                    make_error(JCErrorCode::malformed, source, source_offset,
                               "pc.tab record range [" + format_hex(start) + "," + format_hex(end) +
                                   ") crosses pc" + std::to_string(index) + ".arc boundary at " +
                                   format_hex(archive_end)));
            }

            ArchiveSourceRange range;
            range.archive_index = static_cast<std::uint32_t>(index);
            range.archive_name = "pc" + std::to_string(index) + ".arc";
            range.file_offset = start - archive_start;
            range.size = size;
            range.virtual_offset = start;
            return JCResult<ArchiveSourceRange>::ok(std::move(range));
        }
        archive_start = archive_end;
    }

    return JCResult<ArchiveSourceRange>::err(make_error(
        JCErrorCode::out_of_range, source, source_offset,
        "pc.tab record range [" + format_hex(start) + "," + format_hex(end) +
            ") lies outside concatenated pc*.arc stream (total " + format_hex(total_size) + ")"));
}

} // namespace just_godot
