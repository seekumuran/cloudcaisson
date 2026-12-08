// Windows backend for BlockFile: CreateFileW with exclusive sharing, positional
// ReadFile/WriteFile through OVERLAPPED offsets on a synchronous handle, and
// FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH for direct I/O.

#include "block_file.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <limits>

namespace blackbox::storage::detail {

namespace {

std::error_code last_error() noexcept {
    const DWORD error = GetLastError();
    switch (error) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            return StorageErrc::not_found;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:
            return StorageErrc::already_exists;
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            return StorageErrc::file_locked;
        default:
            return {static_cast<int>(error), std::system_category()};
    }
}

HANDLE as_handle(std::intptr_t handle) noexcept { return reinterpret_cast<HANDLE>(handle); }

OVERLAPPED overlapped_at(std::uint64_t offset) noexcept {
    OVERLAPPED overlapped{};
    overlapped.Offset = static_cast<DWORD>(offset & 0xFFFF'FFFFu);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return overlapped;
}

/// True when unbuffered I/O on this handle works with kPageSize transfers and
/// kPageAlignment buffers.
bool supports_page_direct_io(HANDLE handle) noexcept {
    FILE_ALIGNMENT_INFO alignment{};
    if (GetFileInformationByHandleEx(handle, FileAlignmentInfo, &alignment, sizeof(alignment)) &&
        std::uint64_t{alignment.AlignmentRequirement} + 1 > kPageAlignment) {
        return false;
    }
    FILE_STORAGE_INFO storage{};
    if (GetFileInformationByHandleEx(handle, FileStorageInfo, &storage, sizeof(storage))) {
        const std::uint64_t sector = storage.LogicalBytesPerSector;
        if (sector == 0 || sector > kPageSize || kPageSize % sector != 0) {
            return false;
        }
    }
    return true;
}

HANDLE create(const std::filesystem::path& path, DWORD disposition, bool direct) noexcept {
    DWORD flags = FILE_ATTRIBUTE_NORMAL;
    if (direct) {
        flags |= FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH;
    }
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, /*share=*/0, nullptr, disposition, flags,
                       nullptr);
}

}  // namespace

BlockFile::OpenResult BlockFile::open(const std::filesystem::path& path, bool create_if_missing,
                                      bool error_if_exists, DirectIo direct_io, std::error_code& ec) {
    ec.clear();
    DWORD disposition = OPEN_EXISTING;
    if (create_if_missing) {
        disposition = error_if_exists ? CREATE_NEW : OPEN_ALWAYS;
    } else if (error_if_exists) {
        // The file must exist (no create) and must not exist (error_if_exists): only
        // "already exists" or "not found" can come out of this, so report the right one.
        const DWORD attributes = GetFileAttributesW(path.c_str());
        ec = attributes == INVALID_FILE_ATTRIBUTES ? make_error_code(StorageErrc::not_found)
                                                   : make_error_code(StorageErrc::already_exists);
        return {};
    }

    // Must run straight after a successful CreateFileW: OPEN_ALWAYS reports an existing file
    // through ERROR_ALREADY_EXISTS.
    const auto was_created = [disposition] {
        return disposition == CREATE_NEW || (disposition == OPEN_ALWAYS && GetLastError() != ERROR_ALREADY_EXISTS);
    };

    bool direct = direct_io != DirectIo::disabled;
    HANDLE handle = create(path, disposition, direct);
    if (handle == INVALID_HANDLE_VALUE && direct && direct_io == DirectIo::preferred &&
        GetLastError() == ERROR_INVALID_PARAMETER) {
        direct = false;
        handle = create(path, disposition, direct);
    }
    const bool created = handle != INVALID_HANDLE_VALUE && was_created();
    if (handle == INVALID_HANDLE_VALUE) {
        ec = GetLastError() == ERROR_INVALID_PARAMETER && direct ? make_error_code(StorageErrc::direct_io_unavailable)
                                                                 : last_error();
        return {};
    }

    if (direct && !supports_page_direct_io(handle)) {
        CloseHandle(handle);
        if (direct_io == DirectIo::required) {
            if (created) {
                DeleteFileW(path.c_str());
            }
            ec = StorageErrc::direct_io_unavailable;
            return {};
        }
        direct = false;
        handle = create(path, OPEN_EXISTING, direct);
        if (handle == INVALID_HANDLE_VALUE) {
            ec = last_error();
            return {};
        }
    }

    OpenResult result;
    result.file.reset(new BlockFile(reinterpret_cast<std::intptr_t>(handle), direct));
    result.created = created;
    return result;
}

BlockFile::~BlockFile() { CloseHandle(as_handle(handle_)); }

std::error_code BlockFile::read_at(std::uint64_t offset, std::span<std::byte> buffer) const {
    std::size_t done = 0;
    while (done < buffer.size()) {
        const std::size_t chunk = std::min<std::size_t>(buffer.size() - done, std::numeric_limits<DWORD>::max());
        OVERLAPPED overlapped = overlapped_at(offset + done);
        DWORD transferred = 0;
        if (!ReadFile(as_handle(handle_), buffer.data() + done, static_cast<DWORD>(chunk), &transferred, &overlapped)) {
            if (GetLastError() == ERROR_HANDLE_EOF) {
                return StorageErrc::short_read;
            }
            return last_error();
        }
        if (transferred == 0) {
            return StorageErrc::short_read;
        }
        done += transferred;
    }
    return {};
}

std::error_code BlockFile::write_at(std::uint64_t offset, std::span<const std::byte> buffer) const {
    std::size_t done = 0;
    while (done < buffer.size()) {
        const std::size_t chunk = std::min<std::size_t>(buffer.size() - done, std::numeric_limits<DWORD>::max());
        OVERLAPPED overlapped = overlapped_at(offset + done);
        DWORD transferred = 0;
        if (!WriteFile(as_handle(handle_), buffer.data() + done, static_cast<DWORD>(chunk), &transferred,
                       &overlapped)) {
            return last_error();
        }
        if (transferred == 0) {
            return std::make_error_code(std::errc::io_error);
        }
        done += transferred;
    }
    return {};
}

std::error_code BlockFile::size(std::uint64_t& out) const {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(as_handle(handle_), &size)) {
        return last_error();
    }
    out = static_cast<std::uint64_t>(size.QuadPart);
    return {};
}

std::error_code BlockFile::resize(std::uint64_t bytes) const {
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(bytes);
    if (!SetFileInformationByHandle(as_handle(handle_), FileEndOfFileInfo, &info, sizeof(info))) {
        return last_error();
    }
    return {};
}

std::error_code BlockFile::sync() const {
    if (!FlushFileBuffers(as_handle(handle_))) {
        return last_error();
    }
    return {};
}

}  // namespace blackbox::storage::detail
