// DirectoryFileSystem on FileLogStorage (BlockFile: Win32 or POSIX backend).

#include "blackbox/storage/file_log_storage.hpp"
#include "blackbox/storage/lsm/file_system.hpp"

#include <utility>

namespace blackbox::storage::lsm {

DirectoryFileSystem::DirectoryFileSystem(std::filesystem::path directory) : directory_(std::move(directory)) {
    std::error_code ignored;
    std::filesystem::create_directories(directory_, ignored);
}

std::error_code DirectoryFileSystem::open(const std::string& name, bool create, std::shared_ptr<LogStorage>& out) {
    const auto path = directory_ / name;
    if (!create && !std::filesystem::exists(path)) {
        return StorageErrc::not_found;
    }
    std::error_code ec;
    std::unique_ptr<FileLogStorage> file = FileLogStorage::open(path, ec);
    if (ec) {
        return ec;
    }
    out = std::move(file);
    return {};
}

std::error_code DirectoryFileSystem::remove(const std::string& name) {
    std::error_code ec;
    if (!std::filesystem::remove(directory_ / name, ec) && !ec) {
        return StorageErrc::not_found;
    }
    return ec;
}

std::error_code DirectoryFileSystem::rename(const std::string& from, const std::string& to) {
    std::error_code ec;
    std::filesystem::rename(directory_ / from, directory_ / to, ec);  // replaces `to`
    return ec;
}

std::error_code DirectoryFileSystem::list(std::vector<std::string>& names) {
    names.clear();
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory_, ec)) {
        if (entry.is_regular_file()) {
            names.push_back(entry.path().filename().string());
        }
    }
    return ec;
}

bool DirectoryFileSystem::exists(const std::string& name) { return std::filesystem::exists(directory_ / name); }

}  // namespace blackbox::storage::lsm
