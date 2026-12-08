// Win32: DirectoryObjectStore. Objects are files; publication is a temp-file write, a flush,
// then a MoveFileEx rename that either replaces the target or refuses to (put_if_absent).

#include "blackbox/storage/iceberg/object_store.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <utility>

namespace blackbox::storage::iceberg {

namespace {

std::error_code last_error() { return {static_cast<int>(::GetLastError()), std::system_category()}; }

class Handle {
public:
    explicit Handle(HANDLE handle) noexcept : handle_(handle) {}
    ~Handle() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_;
};

}  // namespace

DirectoryObjectStore::DirectoryObjectStore(std::string root_location, std::filesystem::path root_directory)
    : root_location_(std::move(root_location)), root_directory_(std::move(root_directory)) {
    if (!root_location_.empty() && root_location_.back() == '/') {
        root_location_.pop_back();
    }
}

std::error_code DirectoryObjectStore::path_of(const std::string& location, std::filesystem::path& out) const {
    if (!location.starts_with(root_location_) || location.size() <= root_location_.size() + 1 ||
        location[root_location_.size()] != '/') {
        return StorageErrc::invalid_argument;
    }
    out = root_directory_;
    std::size_t at = root_location_.size() + 1;
    while (at <= location.size()) {
        const std::size_t slash = std::min(location.find('/', at), location.size());
        const std::string part = location.substr(at, slash - at);
        if (part.empty() || part == "." || part == "..") {
            return StorageErrc::invalid_argument;  // keep every location inside the root
        }
        out /= std::filesystem::path(std::u8string(part.begin(), part.end()));
        at = slash + 1;
    }
    return {};
}

std::error_code DirectoryObjectStore::read(const std::string& location, std::vector<std::byte>& out) {
    std::filesystem::path path;
    if (std::error_code ec = path_of(location, path)) {
        return ec;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return StorageErrc::not_found;
    }
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return StorageErrc::short_read;
    }
    out.resize(raw.size());
    std::transform(raw.begin(), raw.end(), out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return {};
}

std::error_code DirectoryObjectStore::publish(const std::string& location, std::span<const std::byte> data,
                                              bool replace) {
    std::filesystem::path path;
    if (std::error_code ec = path_of(location, path)) {
        return ec;
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return ec;
    }
    std::filesystem::path temp = path;
    temp += ".tmp-" + std::to_string(::GetCurrentProcessId()) + "-" + std::to_string(temp_counter_.fetch_add(1));
    {
        Handle file(::CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file.valid()) {
            return last_error();
        }
        std::size_t written = 0;
        while (written < data.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - written, 1u << 30));
            DWORD done = 0;
            if (::WriteFile(file.get(), data.data() + written, chunk, &done, nullptr) == 0) {
                ec = last_error();
                break;
            }
            written += done;
        }
        if (!ec && ::FlushFileBuffers(file.get()) == 0) {
            ec = last_error();
        }
    }
    if (!ec) {
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
        if (::MoveFileExW(temp.c_str(), path.c_str(), flags) == 0) {
            const DWORD error = ::GetLastError();
            ec = (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
                     ? make_error_code(StorageErrc::already_exists)
                     : std::error_code(static_cast<int>(error), std::system_category());
        }
    }
    if (ec) {
        ::DeleteFileW(temp.c_str());
    }
    return ec;
}

std::error_code DirectoryObjectStore::write(const std::string& location, std::span<const std::byte> data) {
    return publish(location, data, /*replace=*/true);
}

std::error_code DirectoryObjectStore::put_if_absent(const std::string& location, std::span<const std::byte> data) {
    return publish(location, data, /*replace=*/false);
}

std::error_code DirectoryObjectStore::remove(const std::string& location) {
    std::filesystem::path path;
    if (std::error_code ec = path_of(location, path)) {
        return ec;
    }
    std::error_code ec;
    if (!std::filesystem::remove(path, ec)) {
        return ec ? ec : make_error_code(StorageErrc::not_found);
    }
    return {};
}

std::error_code DirectoryObjectStore::list(const std::string& prefix, std::vector<std::string>& out) {
    out.clear();
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(root_directory_, ec);
    if (ec) {
        return ec == std::errc::no_such_file_or_directory ? std::error_code{} : ec;
    }
    for (const auto& entry : it) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::u8string utf8 = std::filesystem::relative(entry.path(), root_directory_).generic_u8string();
        const std::string relative(utf8.begin(), utf8.end());
        if (relative.find(".tmp-") != std::string::npos) {
            continue;  // an unpublished write
        }
        std::string location = root_location_ + "/" + relative;
        if (location.starts_with(prefix)) {
            out.push_back(std::move(location));
        }
    }
    std::sort(out.begin(), out.end());
    return {};
}

bool DirectoryObjectStore::exists(const std::string& location) {
    std::filesystem::path path;
    if (path_of(location, path)) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

}  // namespace blackbox::storage::iceberg
