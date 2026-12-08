#include "codec.hpp"

#include <set>
#include <utility>

namespace blackbox::control::detail {

void ByteWriter::entry(const LogEntry& e) {
    u64(e.term);
    u64(e.index);
    u8(static_cast<std::uint8_t>(e.type));
    bytes(e.data);
}

void ByteWriter::members(std::span<const Member> members) {
    u32(static_cast<std::uint32_t>(members.size()));
    for (const Member& m : members) {
        u64(m.id);
        bytes(std::as_bytes(std::span(m.address.data(), m.address.size())));
    }
}

void ByteWriter::snapshot(const Snapshot& s) {
    u64(s.meta.last_index);
    u64(s.meta.last_term);
    members(s.meta.members);
    bytes(s.data);
}

std::uint64_t ByteReader::get(int width) {
    if (!ok_ || in_.size() - pos_ < static_cast<std::size_t>(width)) {
        ok_ = false;
        return 0;
    }
    std::uint64_t v = 0;
    for (int i = 0; i < width; ++i) {
        v |= static_cast<std::uint64_t>(in_[pos_++]) << (8 * i);
    }
    return v;
}

std::vector<std::byte> ByteReader::bytes() {
    const std::uint32_t length = u32();
    if (!ok_ || length > in_.size() - pos_) {
        ok_ = false;
        return {};
    }
    const auto first = in_.begin() + static_cast<std::ptrdiff_t>(pos_);
    std::vector<std::byte> out(first, first + static_cast<std::ptrdiff_t>(length));
    pos_ += length;
    return out;
}

bool ByteReader::entry(LogEntry& out) {
    out.term = u64();
    out.index = u64();
    const std::uint8_t type = u8();
    if (type > static_cast<std::uint8_t>(EntryType::config)) {
        ok_ = false;
    }
    out.type = static_cast<EntryType>(type);
    out.data = bytes();
    return ok_;
}

bool ByteReader::members(std::vector<Member>& out) {
    const std::uint32_t count = u32();
    if (!ok_ || count > remaining()) {
        ok_ = false;
        return false;
    }
    out.clear();
    std::set<NodeId> ids;
    for (std::uint32_t i = 0; i < count && ok_; ++i) {
        Member m;
        m.id = u64();
        const std::vector<std::byte> address = bytes();
        m.address.assign(reinterpret_cast<const char*>(address.data()), address.size());
        if (m.id == kNoNode || !ids.insert(m.id).second) {
            ok_ = false;
        }
        out.push_back(std::move(m));
    }
    return ok_;
}

bool ByteReader::snapshot(Snapshot& out) {
    out.meta.last_index = u64();
    out.meta.last_term = u64();
    members(out.meta.members);
    out.data = bytes();
    return ok_;
}

}  // namespace blackbox::control::detail
