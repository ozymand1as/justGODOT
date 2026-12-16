#include "archive/asset_store.hpp"

#include <utility>

namespace just_godot {

AssetStore::AssetStore(std::shared_ptr<const ArchiveReader> reader) : reader_(std::move(reader)) {}

JCResult<ArchiveSourceRange> AssetStore::locate(const AssetHandle &handle) const {
    const std::optional<PcTabRecord> record = reader_->find_record(handle.record_id);
    if (!record) {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "pc.tab";
        error.offset = 0;
        error.reason = "no pc.tab record with id " + std::to_string(handle.record_id);
        return JCResult<ArchiveSourceRange>::err(std::move(error));
    }
    return reader_->map_record(*record);
}

JCResult<std::vector<std::uint8_t>> AssetStore::load(const AssetHandle &handle) const {
    const std::optional<PcTabRecord> record = reader_->find_record(handle.record_id);
    if (!record) {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "pc.tab";
        error.offset = 0;
        error.reason = "no pc.tab record with id " + std::to_string(handle.record_id);
        return JCResult<std::vector<std::uint8_t>>::err(std::move(error));
    }
    if (handle.is_record()) {
        return reader_->read_payload(*record);
    }
    return reader_->read_entry(*record, handle.entry_name);
}

} // namespace just_godot
