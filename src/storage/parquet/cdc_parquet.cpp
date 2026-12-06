#include "blackbox/storage/parquet/cdc_parquet.hpp"

#include "blackbox/storage/parquet/parquet_reader.hpp"

#include <array>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string_view>

namespace blackbox::storage::parquet {

namespace {

enum CdcColumn : std::size_t {
    kColCommitLsn,
    kColEndLsn,
    kColTxn,
    kColChangeIndex,
    kColLsn,
    kColOp,
    kColPage,
    kColSlot,
    kColBefore,
    kColAfter,
    kColCount,
};

constexpr std::string_view kKeyFirst = "blackbox.cdc.first_commit_lsn";
constexpr std::string_view kKeyEnd = "blackbox.cdc.end_lsn";
constexpr std::string_view kKeyTransactions = "blackbox.cdc.transactions";
constexpr std::string_view kKeyFormat = "blackbox.cdc.format";
constexpr std::string_view kFormatVersion = "1";

bool parse_u64(const std::optional<std::string>& text, std::uint64_t& out) {
    if (!text || text->empty()) {
        return false;
    }
    const char* end = text->data() + text->size();
    const auto [ptr, ec] = std::from_chars(text->data(), end, out);
    return ec == std::errc{} && ptr == end;
}

std::optional<RowChangeKind> kind_of(const std::vector<std::byte>& text) {
    const std::string_view view(reinterpret_cast<const char*>(text.data()), text.size());
    for (const RowChangeKind kind : {RowChangeKind::insert, RowChangeKind::update, RowChangeKind::erase}) {
        if (view == to_string(kind)) {
            return kind;
        }
    }
    return std::nullopt;
}

}  // namespace

const Schema& CdcParquetExporter::schema() {
    static const Schema kSchema{{
        {"commit_lsn", PhysicalType::int64, Repetition::required, false, 1},
        {"end_lsn", PhysicalType::int64, Repetition::required, false, 2},
        {"txn", PhysicalType::int64, Repetition::required, false, 3},
        {"change_index", PhysicalType::int32, Repetition::required, false, 4},
        {"lsn", PhysicalType::int64, Repetition::required, false, 5},
        {"op", PhysicalType::byte_array, Repetition::required, true, 6},
        {"page", PhysicalType::int64, Repetition::required, false, 7},
        {"slot", PhysicalType::int32, Repetition::required, false, 8},
        {"before", PhysicalType::byte_array, Repetition::optional, false, 9},
        {"after", PhysicalType::byte_array, Repetition::optional, false, 10},
    }};
    return kSchema;
}

CdcParquetExporter::CdcParquetExporter(CdcFileFactory factory, CdcParquetOptions options, CdcFileClosed on_closed)
    : factory_(std::move(factory)), options_(std::move(options)), on_closed_(std::move(on_closed)),
      durable_(options_.resume_lsn) {}

CdcParquetExporter::~CdcParquetExporter() {
    const std::lock_guard lock(mutex_);
    if (!failure_ && writer_) {
        static_cast<void>(close_file());
    }
}

std::error_code CdcParquetExporter::open_file(Lsn first_commit_lsn) {
    current_ = CdcParquetFile{};
    current_.index = next_index_;
    current_.first_commit_lsn = first_commit_lsn;
    if (!factory_) {
        return StorageErrc::invalid_argument;
    }
    std::error_code ec;
    std::unique_ptr<ByteSink> sink = factory_(current_, ec);
    if (!ec && !sink) {
        ec = StorageErrc::invalid_argument;
    }
    if (ec) {
        return ec;
    }
    std::unique_ptr<ParquetWriter> writer = ParquetWriter::open(*sink, schema(), options_.writer, ec);
    if (ec) {
        return ec;
    }
    sink_ = std::move(sink);
    writer_ = std::move(writer);
    ++next_index_;
    return {};
}

std::error_code CdcParquetExporter::close_file() {
    writer_->set_metadata(std::string(kKeyFormat), std::string(kFormatVersion));
    writer_->set_metadata(std::string(kKeyFirst), std::to_string(current_.first_commit_lsn));
    writer_->set_metadata(std::string(kKeyEnd), std::to_string(current_.end_lsn));
    writer_->set_metadata(std::string(kKeyTransactions), std::to_string(current_.transactions));
    if (std::error_code ec = writer_->close()) {
        return ec;
    }
    current_.bytes = writer_->stats().bytes_written;
    durable_ = current_.end_lsn;
    ++stats_.files_closed;
    stats_.bytes += current_.bytes;
    writer_.reset();
    sink_.reset();
    if (on_closed_) {
        on_closed_(current_);
    }
    return {};
}

std::error_code CdcParquetExporter::consume(const CommittedTransaction& txn) {
    const std::lock_guard lock(mutex_);
    if (failure_) {
        return failure_;
    }
    if (txn.end_lsn <= durable_) {
        return {};  // already in a closed file (a redelivery after a sink retry)
    }
    if (!writer_) {
        if (txn.changes.empty()) {
            durable_ = txn.end_lsn;  // nothing to persist; resuming earlier would only re-skip it
            ++stats_.transactions;
            return {};
        }
        if ((failure_ = open_file(txn.commit_lsn))) {
            return failure_;
        }
    }
    for (std::size_t i = 0; i < txn.changes.size(); ++i) {
        const RowChange& change = txn.changes[i];
        std::array<Value, kColCount> row;
        row[kColCommitLsn] = static_cast<std::int64_t>(txn.commit_lsn);
        row[kColEndLsn] = static_cast<std::int64_t>(txn.end_lsn);
        row[kColTxn] = static_cast<std::int64_t>(txn.txn);
        row[kColChangeIndex] = static_cast<std::int32_t>(i);
        row[kColLsn] = static_cast<std::int64_t>(change.lsn);
        row[kColOp] = text_value(to_string(change.kind));
        row[kColPage] = static_cast<std::int64_t>(change.page);
        row[kColSlot] = static_cast<std::int32_t>(change.slot);
        if (change.kind != RowChangeKind::insert) {
            row[kColBefore] = std::span<const std::byte>(change.before);
        }
        if (change.kind != RowChangeKind::erase) {
            row[kColAfter] = std::span<const std::byte>(change.after);
        }
        if ((failure_ = writer_->append_row(row))) {
            return failure_;
        }
    }
    current_.end_lsn = txn.end_lsn;
    ++current_.transactions;
    current_.rows += txn.changes.size();
    ++stats_.transactions;
    stats_.rows += txn.changes.size();
    const std::uint64_t size = writer_->stats().bytes_written + writer_->buffered_bytes();
    if (current_.rows >= options_.max_file_rows || size >= options_.max_file_bytes) {
        failure_ = close_file();
    }
    return failure_;
}

CdcSink CdcParquetExporter::sink() {
    return [this](const CommittedTransaction& txn) { return consume(txn); };
}

std::error_code CdcParquetExporter::roll() {
    const std::lock_guard lock(mutex_);
    if (failure_) {
        return failure_;
    }
    if (writer_) {
        failure_ = close_file();
    }
    return failure_;
}

Lsn CdcParquetExporter::durable_position() const {
    const std::lock_guard lock(mutex_);
    return durable_;
}

std::error_code CdcParquetExporter::error() const {
    const std::lock_guard lock(mutex_);
    return failure_;
}

CdcParquetStats CdcParquetExporter::stats() const {
    const std::lock_guard lock(mutex_);
    return stats_;
}

// ----------------------------------------------------------------------------------------------
// Reading exported files
// ----------------------------------------------------------------------------------------------

std::error_code decode_cdc_parquet(std::span<const std::byte> file, std::vector<CommittedTransaction>& out,
                                   CdcParquetFile* info) {
    std::error_code ec;
    auto reader = ParquetReader::open(file, ec);
    if (ec) {
        return ec;
    }
    const FileMetadata& meta = reader->metadata();
    CdcParquetFile footer;
    if (meta.schema != CdcParquetExporter::schema() || meta.value(kKeyFormat) != std::string(kFormatVersion) ||
        !parse_u64(meta.value(kKeyFirst), footer.first_commit_lsn) || !parse_u64(meta.value(kKeyEnd), footer.end_lsn) ||
        !parse_u64(meta.value(kKeyTransactions), footer.transactions)) {
        return StorageErrc::schema_mismatch;
    }
    std::vector<std::vector<OwnedValue>> rows;
    if ((ec = reader->read_rows(rows))) {
        return ec;
    }
    footer.rows = rows.size();
    footer.bytes = file.size();

    std::vector<CommittedTransaction> decoded;
    for (const auto& row : rows) {
        const auto commit_lsn = static_cast<Lsn>(std::get<std::int64_t>(row[kColCommitLsn]));
        const auto txn = static_cast<TxnId>(std::get<std::int64_t>(row[kColTxn]));
        const auto index = std::get<std::int32_t>(row[kColChangeIndex]);
        if (decoded.empty() || decoded.back().commit_lsn != commit_lsn) {
            if ((!decoded.empty() && commit_lsn < decoded.back().commit_lsn) || index != 0) {
                return StorageErrc::parquet_corrupt;  // commits out of order, or a transaction split
            }
            CommittedTransaction next;
            next.txn = txn;
            next.commit_lsn = commit_lsn;
            next.end_lsn = static_cast<Lsn>(std::get<std::int64_t>(row[kColEndLsn]));
            if (next.end_lsn <= commit_lsn) {
                return StorageErrc::parquet_corrupt;
            }
            decoded.push_back(std::move(next));
        }
        CommittedTransaction& current = decoded.back();
        if (current.txn != txn || static_cast<std::size_t>(index) != current.changes.size() ||
            current.end_lsn != static_cast<Lsn>(std::get<std::int64_t>(row[kColEndLsn]))) {
            return StorageErrc::parquet_corrupt;
        }
        const auto kind = kind_of(std::get<std::vector<std::byte>>(row[kColOp]));
        const auto* before = std::get_if<std::vector<std::byte>>(&row[kColBefore]);
        const auto* after = std::get_if<std::vector<std::byte>>(&row[kColAfter]);
        if (!kind || (before == nullptr) != (*kind == RowChangeKind::insert) ||
            (after == nullptr) != (*kind == RowChangeKind::erase)) {
            return StorageErrc::parquet_corrupt;
        }
        const auto slot = std::get<std::int32_t>(row[kColSlot]);
        if (slot < 0 || slot > 0xFFFF) {
            return StorageErrc::parquet_corrupt;
        }
        RowChange change;
        change.kind = *kind;
        change.lsn = static_cast<Lsn>(std::get<std::int64_t>(row[kColLsn]));
        change.page = static_cast<PageId>(std::get<std::int64_t>(row[kColPage]));
        change.slot = static_cast<SlotId>(slot);
        if (before != nullptr) {
            change.before = *before;
        }
        if (after != nullptr) {
            change.after = *after;
        }
        current.changes.push_back(std::move(change));
    }
    // Trailing transactions without changes can push the file's end past its last row's.
    if (!decoded.empty() &&
        (decoded.front().commit_lsn != footer.first_commit_lsn || decoded.back().end_lsn > footer.end_lsn)) {
        return StorageErrc::parquet_corrupt;
    }
    out.insert(out.end(), std::make_move_iterator(decoded.begin()), std::make_move_iterator(decoded.end()));
    if (info != nullptr) {
        *info = footer;
    }
    return {};
}

std::string cdc_parquet_file_name(Lsn first_commit_lsn) {
    std::array<char, 48> buffer{};
    const int n = std::snprintf(buffer.data(), buffer.size(), "cdc-%020llu.parquet",
                                static_cast<unsigned long long>(first_commit_lsn));
    return std::string(buffer.data(), static_cast<std::size_t>(n));
}

std::error_code latest_cdc_parquet_position(const std::filesystem::path& directory, Lsn& out) {
    out = kInvalidLsn;
    std::error_code ec;
    std::filesystem::directory_iterator it(directory, ec);
    if (ec) {
        return ec;
    }
    for (const auto& entry : it) {
        if (!entry.is_regular_file() || entry.path().extension() != ".parquet" ||
            entry.path().filename().string().rfind("cdc-", 0) != 0) {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto bytes = std::as_bytes(std::span(raw.data(), raw.size()));
        auto reader = ParquetReader::open(bytes, ec);
        if (ec) {
            ec.clear();
            continue;  // torn (no footer yet) or foreign
        }
        std::uint64_t end = 0;
        if (reader->metadata().schema == CdcParquetExporter::schema() &&
            parse_u64(reader->metadata().value(kKeyEnd), end) && end > out) {
            out = end;
        }
    }
    return {};
}

}  // namespace blackbox::storage::parquet
