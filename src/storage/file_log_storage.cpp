#include "blackbox/storage/file_log_storage.hpp"

#include "block_file.hpp"

#include <algorithm>

namespace blackbox::storage {

std::unique_ptr<FileLogStorage> FileLogStorage::open(const std::filesystem::path& path, std::error_code& ec) {
    auto opened = detail::BlockFile::open(path, /*create_if_missing=*/true, /*error_if_exists=*/false,
                                          DirectIo::disabled, ec);
    if (ec) {
        return nullptr;
    }
    return std::unique_ptr<FileLogStorage>(new FileLogStorage(std::move(opened.file)));
}

FileLogStorage::FileLogStorage(std::unique_ptr<detail::BlockFile> file) : file_(std::move(file)) {}

FileLogStorage::~FileLogStorage() = default;

std::error_code FileLogStorage::read_at(std::uint64_t offset, std::span<std::byte> out, std::size_t& read) {
    read = 0;
    std::uint64_t size = 0;
    if (std::error_code ec = file_->size(size)) {
        return ec;
    }
    if (offset >= size) {
        return {};
    }
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), size - offset));
    if (std::error_code ec = file_->read_at(offset, out.first(count))) {
        return ec;
    }
    read = count;
    return {};
}

std::error_code FileLogStorage::write_at(std::uint64_t offset, std::span<const std::byte> data) {
    return file_->write_at(offset, data);
}

std::error_code FileLogStorage::size(std::uint64_t& out) { return file_->size(out); }

std::error_code FileLogStorage::truncate(std::uint64_t size) { return file_->resize(size); }

std::error_code FileLogStorage::sync() { return file_->sync(); }

}  // namespace blackbox::storage
