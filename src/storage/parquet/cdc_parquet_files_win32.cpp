// Win32 only (built with the FileLogStorage backend): CDC files in a directory.

#include "blackbox/storage/file_log_storage.hpp"
#include "blackbox/storage/parquet/cdc_parquet.hpp"

#include <utility>

namespace blackbox::storage::parquet {

namespace {

/// A ByteSink that owns the file it writes to.
class OwningFileSink final : public ByteSink {
public:
    OwningFileSink(std::unique_ptr<FileLogStorage> file, std::unique_ptr<StorageByteSink> sink) noexcept
        : file_(std::move(file)), sink_(std::move(sink)) {}

    std::error_code append(std::span<const std::byte> data) override { return sink_->append(data); }
    std::error_code sync() override { return sink_->sync(); }

private:
    std::unique_ptr<FileLogStorage> file_;  // outlives sink_, which refers to it
    std::unique_ptr<StorageByteSink> sink_;
};

}  // namespace

CdcFileFactory directory_file_factory(std::filesystem::path directory) {
    return [directory = std::move(directory)](const CdcParquetFile& file,
                                              std::error_code& ec) -> std::unique_ptr<ByteSink> {
        auto storage = FileLogStorage::open(directory / cdc_parquet_file_name(file.first_commit_lsn), ec);
        if (ec) {
            return nullptr;
        }
        auto sink = StorageByteSink::open(*storage, ec);  // truncates a torn file from before a crash
        if (ec) {
            return nullptr;
        }
        return std::make_unique<OwningFileSink>(std::move(storage), std::move(sink));
    };
}

}  // namespace blackbox::storage::parquet
