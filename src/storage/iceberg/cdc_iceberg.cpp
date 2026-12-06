#include "blackbox/storage/iceberg/cdc_iceberg.hpp"

#include <array>
#include <charconv>
#include <cstdio>
#include <string>

namespace blackbox::storage::iceberg {

namespace {

/// Appends to a shared buffer, so the bytes outlive the exporter's sink.
class BufferSink final : public parquet::ByteSink {
public:
    explicit BufferSink(std::shared_ptr<std::vector<std::byte>> buffer) noexcept : buffer_(std::move(buffer)) {}
    std::error_code append(std::span<const std::byte> data) override {
        buffer_->insert(buffer_->end(), data.begin(), data.end());
        return {};
    }
    std::error_code sync() override { return {}; }  // durability comes from the object store

private:
    std::shared_ptr<std::vector<std::byte>> buffer_;
};

std::string file_name(const parquet::CdcParquetFile& file) {
    std::array<char, 80> name{};
    const int n = std::snprintf(name.data(), name.size(), "cdc-%020llu-%020llu.parquet",
                                static_cast<unsigned long long>(file.first_commit_lsn),
                                static_cast<unsigned long long>(file.end_lsn));
    return std::string(name.data(), static_cast<std::size_t>(n));
}

}  // namespace

Lsn CdcIcebergWriter::position_of(const TableMetadata& metadata) {
    const Snapshot* snapshot = metadata.current_snapshot();
    while (snapshot != nullptr) {
        if (const auto text = snapshot->summary_value(kPositionKey)) {
            Lsn value = 0;
            const auto [ptr, ec] = std::from_chars(text->data(), text->data() + text->size(), value);
            if (ec == std::errc{} && ptr == text->data() + text->size()) {
                return value;
            }
        }
        snapshot = snapshot->parent_snapshot_id ? metadata.snapshot(*snapshot->parent_snapshot_id) : nullptr;
    }
    return kInvalidLsn;
}

std::error_code CdcIcebergWriter::open(Catalog& catalog, const TableIdentifier& id, const CdcIcebergOptions& options,
                                       std::unique_ptr<CdcIcebergWriter>& out) {
    IcebergSchema schema;
    if (std::error_code ec = schema_from_parquet(parquet::CdcParquetExporter::schema(), schema)) {
        return ec;
    }
    std::unique_ptr<Table> table;
    std::error_code ec = catalog.load_table(id, table);
    if (ec == StorageErrc::not_found) {
        ec = catalog.create_table(id, schema, options.table_properties, table);
        if (ec == StorageErrc::already_exists) {  // created concurrently
            ec = catalog.load_table(id, table);
        }
    }
    if (ec) {
        return ec;
    }
    const IcebergSchema* current = table->metadata().current_schema();
    if (current == nullptr || current->fields != schema.fields) {
        return StorageErrc::schema_mismatch;
    }
    const Lsn position = position_of(table->metadata());
    out.reset(new CdcIcebergWriter(catalog, std::move(table), options, position));
    return {};
}

CdcIcebergWriter::CdcIcebergWriter(Catalog& catalog, std::unique_ptr<Table> table, const CdcIcebergOptions& options,
                                   Lsn position)
    : catalog_(catalog), table_(std::move(table)), commit_options_(options.commit), position_(position) {
    parquet::CdcParquetOptions parquet = options.parquet;
    parquet.resume_lsn = position;
    exporter_ = std::make_unique<parquet::CdcParquetExporter>(
        [this](const parquet::CdcParquetFile&, std::error_code&) -> std::unique_ptr<parquet::ByteSink> {
            buffer_ = std::make_shared<std::vector<std::byte>>();
            return std::make_unique<BufferSink>(buffer_);
        },
        parquet,
        [this](const parquet::CdcParquetFile& file) {
            pending_.push_back(Pending{std::move(*buffer_), file});
            buffer_.reset();
        });
}

CdcIcebergWriter::~CdcIcebergWriter() {
    // Uncommitted rows are simply not in the table; a restart resumes before them. The
    // exporter is destroyed here, while the members its callbacks touch are still alive; the
    // file it closes on the way out lands in pending_ and is dropped, never committed.
    const std::lock_guard lock(mutex_);
    failure_ = StorageErrc::closed;
    exporter_.reset();
}

Lsn CdcIcebergWriter::resume_position() const {
    const std::lock_guard lock(mutex_);
    return position_;
}

std::error_code CdcIcebergWriter::error() const {
    const std::lock_guard lock(mutex_);
    return failure_;
}

CdcIcebergStats CdcIcebergWriter::stats() const {
    const std::lock_guard lock(mutex_);
    return stats_;
}

std::error_code CdcIcebergWriter::commit_pending() {
    while (!pending_.empty()) {
        Pending& next = pending_.front();
        const std::string path = table_->data_location(file_name(next.file));
        if (std::error_code ec = catalog_.store().write(path, next.bytes)) {
            return ec;
        }
        DataFile data;
        if (std::error_code ec = data_file_from_parquet(*table_->metadata().current_schema(), path, next.bytes, data)) {
            return ec;
        }
        CommitOptions options = commit_options_;
        options.summary.emplace_back(kPositionKey, std::to_string(next.file.end_lsn));
        options.summary.emplace_back("blackbox.cdc.first-commit-lsn", std::to_string(next.file.first_commit_lsn));
        options.summary.emplace_back("blackbox.cdc.transactions", std::to_string(next.file.transactions));
        CommitReport report;
        if (std::error_code ec = table_->append(std::span(&data, 1), options, &report)) {
            return ec;
        }
        position_ = next.file.end_lsn;
        ++stats_.files_committed;
        stats_.rows_committed += next.file.rows;
        stats_.commit_attempts += static_cast<std::uint64_t>(report.attempts);
        pending_.erase(pending_.begin());
    }
    return {};
}

std::error_code CdcIcebergWriter::consume(const CommittedTransaction& txn) {
    const std::lock_guard lock(mutex_);
    if (failure_) {
        return failure_;
    }
    if ((failure_ = exporter_->consume(txn))) {
        return failure_;
    }
    failure_ = commit_pending();
    return failure_;
}

CdcSink CdcIcebergWriter::sink() {
    return [this](const CommittedTransaction& txn) { return consume(txn); };
}

std::error_code CdcIcebergWriter::flush() {
    const std::lock_guard lock(mutex_);
    if (failure_) {
        return failure_;
    }
    if ((failure_ = exporter_->roll())) {
        return failure_;
    }
    failure_ = commit_pending();
    return failure_;
}

}  // namespace blackbox::storage::iceberg
