#include "archive/archive_reader.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#else
#    include <fcntl.h>
#    include <unistd.h>
#endif

namespace just_godot {

namespace {

#if defined(_WIN32)
using ArchiveHandle = HANDLE;
constexpr ArchiveHandle kInvalidHandle = INVALID_HANDLE_VALUE;
#else
using ArchiveHandle = int;
constexpr ArchiveHandle kInvalidHandle = -1;
#endif

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// Parses "pc<digits>.arc"; returns false for any other file name.
bool parse_arc_index(std::string_view file_name, std::uint32_t &index) noexcept {
    if (file_name.size() < 5 || file_name.substr(0, 2) != "pc" ||
        file_name.substr(file_name.size() - 4) != ".arc") {
        return false;
    }
    const std::string_view digits = file_name.substr(2, file_name.size() - 6);
    if (digits.empty()) {
        return false;
    }
    std::uint64_t value = 0;
    for (const char character : digits) {
        if (character < '0' || character > '9') {
            return false;
        }
        value = value * 10U + static_cast<std::uint64_t>(character - '0');
        if (value > 0xFFFFFFFFU) {
            return false;
        }
    }
    index = static_cast<std::uint32_t>(value);
    return true;
}

std::string arc_name(std::uint32_t index) {
    return "pc" + std::to_string(index) + ".arc";
}

// Positional read of `size` bytes at `offset`; loops over short reads and
// EINTR. Never advances a shared file cursor, so callers may share the handle
// across threads.
JCResult<std::size_t> read_at(ArchiveHandle handle, JCOffset offset, std::size_t size,
                              std::uint8_t *out, std::string_view source) {
    std::size_t done = 0;
    while (done < size) {
#if defined(_WIN32)
        OVERLAPPED overlapped = {};
        overlapped.Offset =
            static_cast<DWORD>(static_cast<std::uint64_t>(offset + done) & 0xFFFFFFFFULL);
        overlapped.OffsetHigh =
            static_cast<DWORD>((static_cast<std::uint64_t>(offset + done)) >> 32);
        DWORD read_bytes = 0;
        const BOOL ok =
            ReadFile(handle, out + done, static_cast<DWORD>(size - done), &read_bytes, &overlapped);
        if (!ok) {
            const DWORD error_code = GetLastError();
            if (error_code != ERROR_HANDLE_EOF) {
                return JCResult<std::size_t>::err(make_error(
                    JCErrorCode::io, source, offset + done,
                    std::string("read failed (Win32 error ") + std::to_string(error_code) + ")"));
            }
            break;
        }
        if (read_bytes == 0) {
            break;
        }
        done += read_bytes;
#else
        const ssize_t got =
            ::pread(handle, out + done, size - done, static_cast<off_t>(offset + done));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return JCResult<std::size_t>::err(
                make_error(JCErrorCode::io, source, offset + done,
                           std::string("pread failed: ") + std::strerror(errno)));
        }
        if (got == 0) {
            break; // unexpected EOF; reported by the caller's size check
        }
        done += static_cast<std::size_t>(got);
#endif
    }
    if (done != size) {
        return JCResult<std::size_t>::err(make_error(JCErrorCode::io, source, offset,
                                                     "short read: got " + std::to_string(done) +
                                                         " of " + std::to_string(size) + " bytes"));
    }
    return JCResult<std::size_t>::ok(done);
}

} // namespace

struct ArchiveReader::Impl {
    PcTab table;
    std::vector<std::uint64_t> archive_sizes;
    std::vector<std::string> archive_names;
    std::vector<ArchiveHandle> handles;            // kInvalidHandle in memory mode
    std::vector<std::vector<std::uint8_t>> memory; // empty in file mode
    std::vector<std::string> sources;              // labels for structured errors

    Impl() = default;
    ~Impl() {
        for (ArchiveHandle handle : handles) {
            if (handle == kInvalidHandle) {
                continue;
            }
#if defined(_WIN32)
            CloseHandle(handle);
#else
            ::close(handle);
#endif
        }
    }

    // Reads `size` bytes of one archive at `file_offset` into `out`.
    JCResult<std::size_t> read_range(std::uint32_t archive_index, JCOffset file_offset,
                                     std::size_t size, std::uint8_t *out) const {
        if (archive_index >= archive_sizes.size()) {
            return JCResult<std::size_t>::err(
                make_error(JCErrorCode::out_of_range, "pc.tab", 0,
                           "archive index " + std::to_string(archive_index) + " does not exist"));
        }
        const std::string &source = sources[archive_index];
        if (!memory.empty()) {
            const auto &bytes = memory[archive_index];
            if (file_offset > bytes.size() || size > bytes.size() - file_offset) {
                return JCResult<std::size_t>::err(
                    make_error(JCErrorCode::out_of_range, source, file_offset,
                               "read range [" + std::to_string(file_offset) + "," +
                                   std::to_string(file_offset + size) + ") exceeds the " +
                                   std::to_string(bytes.size()) + "-byte archive image"));
            }
            std::memcpy(out, bytes.data() + file_offset, size);
            return JCResult<std::size_t>::ok(size);
        }
        return read_at(handles[archive_index], file_offset, size, out, source);
    }

    // Byte offset of record `record_index` inside the pc.tab image, used to
    // label map errors with their exact source location.
    JCOffset record_source_offset(std::size_t record_index) const noexcept {
        return kPcTabHeaderSize + record_index * kPcTabRecordSize;
    }
};

ArchiveReader::ArchiveReader(ArchiveReader &&other) noexcept = default;
ArchiveReader &ArchiveReader::operator=(ArchiveReader &&other) noexcept = default;
ArchiveReader::~ArchiveReader() = default;

const PcTab &ArchiveReader::table() const noexcept {
    return impl_->table;
}

std::span<const std::uint64_t> ArchiveReader::archive_sizes() const noexcept {
    return impl_->archive_sizes;
}

std::span<const std::string> ArchiveReader::archive_names() const noexcept {
    return impl_->archive_names;
}

JCResult<ArchiveReader>
ArchiveReader::open_from_memory(std::span<const std::uint8_t> pc_tab_bytes,
                                std::vector<std::vector<std::uint8_t>> archives) {
    auto parsed = PcTab::parse(pc_tab_bytes, "pc.tab");
    if (!parsed) {
        return JCResult<ArchiveReader>::err(std::move(parsed.error()));
    }
    if (archives.size() != parsed.value().header().archive_count) {
        return JCResult<ArchiveReader>::err(
            make_error(JCErrorCode::invalid_argument, "pc.tab", 0,
                       "expected " + std::to_string(parsed.value().header().archive_count) +
                           " archive images, got " + std::to_string(archives.size())));
    }

    std::unique_ptr<Impl> impl = std::make_unique<Impl>();
    impl->table = std::move(parsed.value());
    impl->memory = std::move(archives);
    impl->archive_sizes.reserve(impl->memory.size());
    impl->archive_names.reserve(impl->memory.size());
    impl->handles.assign(impl->memory.size(), kInvalidHandle);
    for (std::size_t i = 0; i < impl->memory.size(); ++i) {
        impl->archive_sizes.push_back(impl->memory[i].size());
        impl->archive_names.push_back(arc_name(static_cast<std::uint32_t>(i)));
        impl->sources.push_back(impl->archive_names.back());
    }

    ArchiveReader reader;
    reader.impl_ = std::move(impl);
    return JCResult<ArchiveReader>::ok(std::move(reader));
}

JCResult<ArchiveReader> ArchiveReader::open_directory(const std::filesystem::path &directory) {
    const std::filesystem::path tab_path = directory / "pc.tab";
    std::error_code ec;
    const std::uintmax_t tab_size = std::filesystem::file_size(tab_path, ec);
    if (ec) {
        return JCResult<ArchiveReader>::err(make_error(JCErrorCode::io, tab_path.string(), 0,
                                                       "cannot stat pc.tab: " + ec.message()));
    }
    std::vector<std::uint8_t> tab_bytes(static_cast<std::size_t>(tab_size));
    {
        std::FILE *file = std::fopen(tab_path.c_str(), "rb");
        if (!file) {
            return JCResult<ArchiveReader>::err(
                make_error(JCErrorCode::io, tab_path.string(), 0,
                           std::string("cannot open pc.tab: ") + std::strerror(errno)));
        }
        const std::size_t read_bytes = std::fread(tab_bytes.data(), 1, tab_bytes.size(), file);
        const bool closed = std::fclose(file) == 0;
        if (read_bytes != tab_bytes.size() || !closed) {
            return JCResult<ArchiveReader>::err(make_error(
                JCErrorCode::io, tab_path.string(), 0, "short read or close failure on pc.tab"));
        }
    }

    // Discover pc*.arc deterministically: sort by numeric index, require the
    // exact set pc0.arc .. pc<archive_count-1>.arc with no gaps.
    std::vector<std::pair<std::uint32_t, std::filesystem::path>> found;
    for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        std::uint32_t index = 0;
        if (parse_arc_index(entry.path().filename().string(), index)) {
            found.emplace_back(index, entry.path());
        }
    }
    if (ec) {
        return JCResult<ArchiveReader>::err(make_error(JCErrorCode::io, directory.string(), 0,
                                                       "cannot list directory: " + ec.message()));
    }
    std::sort(found.begin(), found.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });

    // Parse pc.tab first to learn the expected archive count.
    auto parsed = PcTab::parse(tab_bytes, tab_path.string());
    if (!parsed) {
        return JCResult<ArchiveReader>::err(std::move(parsed.error()));
    }
    const std::size_t expected = parsed.value().header().archive_count;
    if (found.size() != expected) {
        return JCResult<ArchiveReader>::err(make_error(JCErrorCode::malformed, tab_path.string(), 0,
                                                       "expected " + std::to_string(expected) +
                                                           " pc*.arc archives, found " +
                                                           std::to_string(found.size())));
    }
    for (std::size_t i = 0; i < found.size(); ++i) {
        if (found[i].first != i) {
            return JCResult<ArchiveReader>::err(
                make_error(JCErrorCode::malformed, tab_path.string(), 0,
                           "pc*.arc indices must be 0.." + std::to_string(expected - 1) +
                               " in order; found index " + std::to_string(found[i].first) +
                               " at slot " + std::to_string(i)));
        }
    }

    std::unique_ptr<Impl> impl = std::make_unique<Impl>();
    impl->table = std::move(parsed.value());
    impl->archive_sizes.reserve(found.size());
    for (std::size_t i = 0; i < found.size(); ++i) {
        const std::string name = arc_name(static_cast<std::uint32_t>(i));
        const std::filesystem::path &path = found[i].second;
        std::uintmax_t size = 0;
        const std::uintmax_t stat_size = std::filesystem::file_size(path, ec);
        if (ec) {
            return JCResult<ArchiveReader>::err(make_error(JCErrorCode::io, path.string(), 0,
                                                           "cannot stat archive: " + ec.message()));
        }
        size = stat_size;
#if defined(_WIN32)
        ArchiveHandle handle = CreateFileA(path.string().c_str(), GENERIC_READ, FILE_SHARE_READ,
                                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return JCResult<ArchiveReader>::err(make_error(
                JCErrorCode::io, path.string(), 0,
                "cannot open archive (Win32 error " + std::to_string(GetLastError()) + ")"));
        }
#else
        const ArchiveHandle handle = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (handle < 0) {
            return JCResult<ArchiveReader>::err(
                make_error(JCErrorCode::io, path.string(), 0,
                           std::string("cannot open archive: ") + std::strerror(errno)));
        }
#endif
        impl->archive_sizes.push_back(size);
        impl->archive_names.push_back(name);
        impl->sources.push_back(path.string());
        impl->handles.push_back(handle);
    }

    ArchiveReader reader;
    reader.impl_ = std::move(impl);
    return JCResult<ArchiveReader>::ok(std::move(reader));
}

std::optional<PcTabRecord> ArchiveReader::find_record(std::uint32_t id) const noexcept {
    return impl_->table.find_record(id);
}

JCResult<ArchiveSourceRange> ArchiveReader::map_record(const PcTabRecord &record) const {
    for (std::size_t i = 0; i < impl_->table.records().size(); ++i) {
        if (impl_->table.records()[i].id == record.id) {
            return impl_->table.map_record(record, impl_->archive_sizes, "pc.tab",
                                           impl_->record_source_offset(i));
        }
    }
    return impl_->table.map_record(record, impl_->archive_sizes, "pc.tab", 0);
}

JCResult<std::vector<std::uint8_t>> ArchiveReader::read_payload(const PcTabRecord &record) const {
    auto mapped = map_record(record);
    if (!mapped) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(mapped.error()));
    }
    const ArchiveSourceRange &range = mapped.value();
    std::vector<std::uint8_t> out(range.size);
    auto read = impl_->read_range(range.archive_index, range.file_offset, out.size(), out.data());
    if (!read) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(read.error()));
    }
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(out));
}

JCResult<Sarc> ArchiveReader::read_sarc(const PcTabRecord &record) const {
    auto mapped = map_record(record);
    if (!mapped) {
        return JCResult<Sarc>::err(std::move(mapped.error()));
    }
    const std::string source = mapped.value().describe();
    auto payload = read_payload(record);
    if (!payload) {
        return JCResult<Sarc>::err(std::move(payload.error()));
    }
    auto parsed = Sarc::parse(payload.value(), source);
    if (!parsed) {
        return JCResult<Sarc>::err(std::move(parsed.error()));
    }
    return JCResult<Sarc>::ok(std::move(parsed.value()));
}

static std::uint32_t read_le32(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8U) |
           (static_cast<std::uint32_t>(bytes[2]) << 16U) |
           (static_cast<std::uint32_t>(bytes[3]) << 24U);
}

JCResult<Sarc> ArchiveReader::read_sarc_table(const PcTabRecord &record) const {
    auto mapped = map_record(record);
    if (!mapped) {
        return JCResult<Sarc>::err(std::move(mapped.error()));
    }
    const ArchiveSourceRange &range = mapped.value();
    std::array<std::uint8_t, kSarcHeaderSize> header{};
    auto head =
        impl_->read_range(range.archive_index, range.file_offset, header.size(), header.data());
    if (!head) {
        return JCResult<Sarc>::err(std::move(head.error()));
    }
    if (!Sarc::has_sarc_prefix(header)) {
        return JCResult<Sarc>::err(make_error(JCErrorCode::malformed, range.describe(), 0,
                                              "record is not a SARC v4 container"));
    }
    const std::uint32_t table_size = read_le32(header.data() + 12);
    std::vector<std::uint8_t> prefix(kSarcHeaderSize + table_size);
    std::memcpy(prefix.data(), header.data(), header.size());
    auto table = impl_->read_range(range.archive_index, range.file_offset + kSarcHeaderSize,
                                   table_size, prefix.data() + kSarcHeaderSize);
    if (!table) {
        return JCResult<Sarc>::err(std::move(table.error()));
    }
    return Sarc::parse_table(prefix, record.size, range.describe());
}

JCResult<std::vector<SarcEntry>> ArchiveReader::list_sarc(const PcTabRecord &record) const {
    auto sarc = read_sarc_table(record);
    if (!sarc) {
        return JCResult<std::vector<SarcEntry>>::err(std::move(sarc.error()));
    }
    std::vector<SarcEntry> entries(sarc.value().entries().begin(), sarc.value().entries().end());
    return JCResult<std::vector<SarcEntry>>::ok(std::move(entries));
}

JCResult<bool> ArchiveReader::is_sarc_record(const PcTabRecord &record) const {
    auto mapped = map_record(record);
    if (!mapped) {
        return JCResult<bool>::err(std::move(mapped.error()));
    }
    const ArchiveSourceRange &range = mapped.value();
    std::array<std::uint8_t, kSarcHeaderSize> header{};
    auto read =
        impl_->read_range(range.archive_index, range.file_offset, header.size(), header.data());
    if (!read) {
        return JCResult<bool>::err(std::move(read.error()));
    }
    return JCResult<bool>::ok(Sarc::has_sarc_prefix(header));
}

std::vector<SarcMatch> ArchiveReader::find_entries(std::string_view name) const {
    std::vector<SarcMatch> matches;
    for (std::size_t record_index = 0; record_index < impl_->table.records().size();
         ++record_index) {
        const PcTabRecord &record = impl_->table.records()[record_index];
        // Header + entry table only: lookups never pull record payloads.
        auto sarc = read_sarc_table(record);
        if (!sarc) {
            continue; // non-SARC or unreadable records are skipped by lookup
        }
        // Sarc::find applies the case/slash/basename rules and keeps entry
        // order, so duplicates appear once per hit in (record, entry) order.
        for (const std::size_t entry_index : sarc.value().find(name)) {
            const SarcEntry &entry = sarc.value().entries()[entry_index];
            SarcMatch match;
            match.record_index = record_index;
            match.record = record;
            match.entry_index = entry.index;
            match.name = entry.name;
            match.offset = entry.offset;
            match.size = entry.size;
            matches.push_back(std::move(match));
        }
    }
    return matches;
}

JCResult<std::vector<std::uint8_t>> ArchiveReader::read_entry(const PcTabRecord &record,
                                                              std::string_view name) const {
    auto mapped = map_record(record);
    if (!mapped) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(mapped.error()));
    }
    const ArchiveSourceRange &range = mapped.value();
    auto payload = read_payload(record);
    if (!payload) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(payload.error()));
    }
    auto sarc = Sarc::parse(payload.value(), range.describe());
    if (!sarc) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(sarc.error()));
    }
    const std::vector<std::size_t> found = sarc.value().find(name);
    if (found.empty()) {
        return JCResult<std::vector<std::uint8_t>>::err(
            make_error(JCErrorCode::out_of_range, range.describe(), 0,
                       "no SARC entry matches \"" + std::string(name) + "\""));
    }
    const SarcEntry &entry = sarc.value().entries()[found.front()];
    std::vector<std::uint8_t> out(entry.size);
    auto read = impl_->read_range(range.archive_index, range.file_offset + entry.offset, out.size(),
                                  out.data());
    if (!read) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(read.error()));
    }
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(out));
}

JCResult<std::vector<std::uint8_t>> ArchiveReader::read_entry_bounded(const PcTabRecord &record,
                                                                      std::string_view name) const {
    auto mapped = map_record(record);
    if (!mapped) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(mapped.error()));
    }
    const ArchiveSourceRange &range = mapped.value();
    // Entry table only (header + table): the record payload is never read.
    auto sarc = read_sarc_table(record);
    if (!sarc) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(sarc.error()));
    }
    const std::vector<std::size_t> found = sarc.value().find(name);
    if (found.empty()) {
        return JCResult<std::vector<std::uint8_t>>::err(
            make_error(JCErrorCode::out_of_range, range.describe(), 0,
                       "no SARC entry matches \"" + std::string(name) + "\""));
    }
    const SarcEntry &entry = sarc.value().entries()[found.front()];
    std::vector<std::uint8_t> out(entry.size);
    auto read = impl_->read_range(range.archive_index, range.file_offset + entry.offset, out.size(),
                                  out.data());
    if (!read) {
        return JCResult<std::vector<std::uint8_t>>::err(std::move(read.error()));
    }
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(out));
}

} // namespace just_godot
