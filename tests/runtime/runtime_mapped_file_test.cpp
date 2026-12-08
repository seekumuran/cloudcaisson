// MappedFile and SafetensorsFile: real files mapped read-only; descriptors alias the mapping
// (zero copy) and stay valid across moves; errors from the OS and from the parser surface.

#include "blackbox/runtime/mapped_file.hpp"
#include "blackbox/runtime/safetensors.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <numeric>

namespace {

using namespace blackbox::runtime;
using bbrt_test::keep;
using bbrt_test::le_bytes;
using bbrt_test::ScratchDir;

void write_file(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(static_cast<const char*>(static_cast<const void*>(bytes.data())), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(out.good());
}

bool inside(const MappedFile& map, const void* p) {
    const auto* b = static_cast<const std::byte*>(p);
    return b >= map.data() && b < map.data() + map.size();
}

TEST(RuntimeMappedFile, MapsTheWholeFileReadOnlyAtAPageBoundary) {
    const ScratchDir dir("map");
    std::vector<std::byte> bytes(10'000);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::byte>(i * 31 % 251);
    }
    write_file(dir / "f.bin", bytes);

    const MappedFile map = MappedFile::open(dir / "f.bin");
    ASSERT_TRUE(map.is_open());
    ASSERT_EQ(map.size(), bytes.size());
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(map.data()) % 4096, 0u);
    EXPECT_TRUE(std::equal(map.bytes().begin(), map.bytes().end(), bytes.begin()));
    EXPECT_EQ(map.path(), dir / "f.bin");
    // Advice is best-effort and must tolerate any range.
    map.advise(MappedFile::Advice::sequential);
    map.advise(MappedFile::Advice::random, 5000, 1);
    map.advise(MappedFile::Advice::will_need, 4097, 100'000);
    map.advise(MappedFile::Advice::normal, 1'000'000, 10);
}

TEST(RuntimeMappedFile, MovesKeepTheViewAddress) {
    const ScratchDir dir("move");
    write_file(dir / "f.bin", std::vector<std::byte>(100, std::byte{0x5A}));
    MappedFile a = MappedFile::open(dir / "f.bin");
    const std::byte* address = a.data();

    MappedFile b = std::move(a);
    EXPECT_EQ(b.data(), address);
    EXPECT_FALSE(a.is_open());  // NOLINT(bugprone-use-after-move): moved-from state is specified.
    EXPECT_EQ(a.size(), 0u);    // NOLINT(bugprone-use-after-move)

    MappedFile c;
    c = std::move(b);
    EXPECT_EQ(c.data(), address);
    EXPECT_EQ(c.bytes()[99], std::byte{0x5A});
    c.close();
    c.close();
    EXPECT_FALSE(c.is_open());
    EXPECT_EQ(c.data(), nullptr);
}

TEST(RuntimeMappedFile, EmptyAndMissingFiles) {
    const ScratchDir dir("empty");
    write_file(dir / "empty.bin", {});
    const MappedFile empty = MappedFile::open(dir / "empty.bin");
    EXPECT_TRUE(empty.is_open());
    EXPECT_EQ(empty.size(), 0u);
    EXPECT_TRUE(empty.bytes().empty());

    EXPECT_THROW((void)MappedFile::open(dir / "missing.bin"), std::system_error);
    EXPECT_THROW((void)MappedFile::open(dir.path()), std::system_error);  // A directory.

    // An empty file is a truncated safetensors file, reported by the parser.
    try {
        (void)SafetensorsFile::open(dir / "empty.bin");
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::truncated);
    }
}

TEST(RuntimeSafetensorsFile, DescriptorsAliasTheMappingAndSurviveMoves) {
    const ScratchDir dir("st");
    std::vector<float> embedding(64 * 32);
    std::iota(embedding.begin(), embedding.end(), 0.0F);
    std::vector<std::int64_t> ids = {5, 9, -1};
    const std::vector<TensorSource> sources = {
        {"model.embed.weight", DType::F32, {64, 32}, keep(le_bytes(embedding))},
        {"model.ids", DType::I64, {3}, keep(le_bytes(ids))},
        {"model.norm", DType::F16, {32}, keep(std::vector<std::byte>(64, std::byte{0x3C}))},
    };
    const std::vector<std::pair<std::string, std::string>> metadata = {{"format", "pt"}};
    save_safetensors(dir / "model.safetensors", sources, metadata);

    SafetensorsFile file = SafetensorsFile::open(dir / "model.safetensors");
    const MappedFile& map = file.mapping();
    EXPECT_EQ(map.size(), std::filesystem::file_size(dir / "model.safetensors"));
    EXPECT_EQ(file->size(), 3u);
    EXPECT_EQ(file->metadata_value("format"), "pt");

    const TensorDescriptor& emb = file->at("model.embed.weight");
    EXPECT_TRUE(inside(map, emb.bytes.data()));
    EXPECT_TRUE(inside(map, emb.name.data()));
    EXPECT_EQ(emb.bytes.data(), map.data() + emb.file_offset);

    const std::span<const float> weights = emb.as<float>();
    EXPECT_EQ(static_cast<const void*>(weights.data()), static_cast<const void*>(map.data() + emb.file_offset));
    EXPECT_EQ(weights[33], 33.0F);
    const std::span<const std::byte> row7 = emb.outer_slice(7, 1);
    float first_of_row7 = 0;
    std::memcpy(&first_of_row7, row7.data(), sizeof(float));
    EXPECT_EQ(first_of_row7, 7.0F * 32);
    file.prefetch(emb);

    // Moving the file object moves neither the mapping nor the parsed views.
    const std::byte* before = emb.bytes.data();
    SafetensorsFile moved = std::move(file);
    const TensorDescriptor& emb2 = moved->at("model.embed.weight");
    EXPECT_EQ(emb2.bytes.data(), before);
    EXPECT_EQ(moved->at("model.ids").as<std::int64_t>()[2], -1);
    EXPECT_EQ(moved->at("model.norm").bytes[63], std::byte{0x3C});
}

TEST(RuntimeSafetensorsFile, CorruptFilesOnDiskAreRejected) {
    const ScratchDir dir("bad");
    const std::vector<TensorSource> sources = {{"w", DType::F32, {4}, keep(le_bytes<float>({1, 2, 3, 4}))}};
    std::vector<std::byte> image = serialize_safetensors(sources);

    // Cut off the last weight byte.
    std::vector<std::byte> cut(image.begin(), image.end() - 1);
    write_file(dir / "cut.safetensors", cut);
    try {
        (void)SafetensorsFile::open(dir / "cut.safetensors");
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::invalid_offsets);
    }

    // Append a stray byte.
    image.push_back(std::byte{0});
    write_file(dir / "long.safetensors", image);
    try {
        (void)SafetensorsFile::open(dir / "long.safetensors");
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::trailing_bytes);
    }
    // The same file is accepted when the caller opts out of the tiling rule.
    ParseOptions loose;
    loose.require_contiguous = false;
    const SafetensorsFile ok = SafetensorsFile::open(dir / "long.safetensors", loose);
    EXPECT_EQ(ok->at("w").as<float>()[3], 4.0F);
}

}  // namespace
