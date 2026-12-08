// The safetensors parser and tensor descriptors: the format's reference vector, zero-copy
// aliasing, escaped names, every validation rule (one error code each, with the offset it is
// reported at), typed access, and writer round trips.

#include "blackbox/runtime/safetensors.hpp"

#include "runtime_test_util.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>

namespace {

using namespace blackbox::runtime;
using bbrt_test::keep;
using bbrt_test::le_bytes;
using bbrt_test::raw_image;
using bbrt_test::zeros;

/// Parses and returns the error code (fails the test if parsing succeeds).
SafetensorsErrc parse_error(const std::vector<std::byte>& image, const ParseOptions& options = {}) {
    try {
        (void)SafetensorsView::parse(image, options);
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.code(), make_error_code(e.errc()));
        return e.errc();
    }
    ADD_FAILURE() << "parse unexpectedly succeeded";
    return SafetensorsErrc::invalid_argument;
}

SafetensorsError parse_exception(const std::vector<std::byte>& image, const ParseOptions& options = {}) {
    try {
        (void)SafetensorsView::parse(image, options);
    } catch (const SafetensorsError& e) {
        return e;
    }
    ADD_FAILURE() << "parse unexpectedly succeeded";
    return SafetensorsError(SafetensorsErrc::invalid_argument, "none");
}

std::string tensor(std::string_view name, std::string_view dtype, std::string_view shape, std::uint64_t b,
                   std::uint64_t e) {
    return "\"" + std::string(name) + "\":{\"dtype\":\"" + std::string(dtype) + "\",\"shape\":" + std::string(shape) +
           ",\"data_offsets\":[" + std::to_string(b) + "," + std::to_string(e) + "]}";
}

// ------------------------------------------------------------------------------- happy paths

TEST(RuntimeSafetensors, ParsesTheFormatReferenceVector) {
    // The example from the safetensors specification / reference test suite.
    const std::string header =
        R"({"test":{"dtype":"I32","shape":[2,2],"data_offsets":[0,16]},"__metadata__":{"foo":"bar"}})";
    const auto image = raw_image(header, le_bytes<std::int32_t>({0, 1, 2, 3}));
    const SafetensorsView view = SafetensorsView::parse(image);

    EXPECT_EQ(view.header_size(), header.size());
    EXPECT_EQ(view.data_offset(), 8 + header.size());
    ASSERT_EQ(view.size(), 1u);
    const TensorDescriptor& t = view.at("test");
    EXPECT_EQ(t.name, "test");
    EXPECT_EQ(t.dtype, DType::I32);
    EXPECT_EQ(t.shape, (std::vector<std::uint64_t>{2, 2}));
    EXPECT_EQ(t.rank(), 2u);
    EXPECT_EQ(t.numel(), 4u);
    EXPECT_EQ(t.nbytes(), 16u);
    EXPECT_EQ(t.data_begin, 0u);
    EXPECT_EQ(t.data_end, 16u);
    EXPECT_EQ(t.file_offset, 8 + header.size());
    EXPECT_EQ(t.at<std::int32_t>({0, 0}), 0);
    EXPECT_EQ(t.at<std::int32_t>({0, 1}), 1);
    EXPECT_EQ(t.at<std::int32_t>({1, 0}), 2);
    EXPECT_EQ(t.at<std::int32_t>({1, 1}), 3);
    EXPECT_TRUE(view.has_metadata());
    ASSERT_EQ(view.metadata().size(), 1u);
    EXPECT_EQ(view.metadata_value("foo"), "bar");
    EXPECT_EQ(view.metadata_value("missing"), std::nullopt);
    EXPECT_EQ(view.total_tensor_bytes(), 16u);
}

TEST(RuntimeSafetensors, DescriptorsAliasTheInputBytesWithoutCopying) {
    const std::string header = "{" + tensor("a", "U8", "[3]", 0, 3) + "," + tensor("b", "U8", "[2]", 3, 5) + "}";
    auto image = raw_image(header, zeros(5));
    const SafetensorsView view = SafetensorsView::parse(image);
    const std::byte* base = image.data();

    const TensorDescriptor& a = view.at("a");
    const TensorDescriptor& b = view.at("b");
    EXPECT_EQ(a.bytes.data(), base + 8 + header.size());
    EXPECT_EQ(b.bytes.data(), base + 8 + header.size() + 3);
    EXPECT_EQ(view.data().data(), base + 8 + header.size());
    // Names are views into the header bytes, not copies.
    const auto* header_begin = static_cast<const void*>(base + 8);
    EXPECT_EQ(static_cast<const void*>(view.header_json().data()), header_begin);
    EXPECT_GE(static_cast<const void*>(a.name.data()), header_begin);
    EXPECT_LT(static_cast<const void*>(a.name.data()), static_cast<const void*>(base + 8 + header.size()));

    // Writes through the underlying buffer are visible through the descriptor: same memory.
    image[8 + header.size() + 4] = std::byte{0x7F};
    EXPECT_EQ(b.at<std::uint8_t>({1}), 0x7F);
}

TEST(RuntimeSafetensors, TensorsAreOrderedByOffsetAndFoundByName) {
    const std::string header = "{" + tensor("z", "U8", "[1]", 0, 1) + "," + tensor("m", "U8", "[2]", 3, 5) + "," +
                               tensor("a", "U8", "[2]", 1, 3) + "}";
    const auto view_image = raw_image(header, zeros(5));
    const SafetensorsView view = SafetensorsView::parse(view_image);
    ASSERT_EQ(view.size(), 3u);
    EXPECT_EQ(view.tensors()[0].name, "z");
    EXPECT_EQ(view.tensors()[1].name, "a");
    EXPECT_EQ(view.tensors()[2].name, "m");
    for (const std::string_view name : {"a", "m", "z"}) {
        ASSERT_NE(view.find(name), nullptr) << name;
        EXPECT_EQ(view.find(name)->name, name);
    }
    EXPECT_EQ(view.find("q"), nullptr);
    EXPECT_FALSE(view.contains(""));
    try {
        (void)view.at("nope");
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::tensor_not_found);
    }
}

TEST(RuntimeSafetensors, EscapedNamesAreDecodedOnce) {
    // "a\"b\\c/é😀\n" -> a"b\c/é😀<LF>
    const std::string header =
        R"({"a\"b\\c\/é😀\n":{"dtype":"U8","shape":[1],"data_offsets":[0,1]},)"
        R"("__metadata__":{"k\tey":"vAl"}})";
    const auto view_image = raw_image(header, zeros(1));
    const SafetensorsView view = SafetensorsView::parse(view_image);
    const std::string expected = "a\"b\\c/\xC3\xA9\xF0\x9F\x98\x80\n";
    ASSERT_NE(view.find(expected), nullptr);
    EXPECT_EQ(view.tensors()[0].name, expected);
    EXPECT_EQ(view.metadata_value("k\tey"), "vAl");
}

TEST(RuntimeSafetensors, RawUtf8NamesAndWhitespaceAndPaddingAreAccepted) {
    const std::string header = " \t{ \"\xE6\x9D\x83\xE9\x87\x8D\" : { \"shape\" : [ ] , \"data_offsets\" : [ 0 , 4 ] ,"
                               " \"dtype\" : \"F32\" } }\r\n     ";
    // Leading whitespace is not allowed: the header must start with '{'.
    EXPECT_EQ(parse_error(raw_image(header, zeros(4))), SafetensorsErrc::header_malformed);
    const auto view_image = raw_image(header.substr(2), zeros(4));
    const SafetensorsView view = SafetensorsView::parse(view_image);
    const TensorDescriptor& t = view.at("\xE6\x9D\x83\xE9\x87\x8D");
    EXPECT_TRUE(t.is_scalar());
    EXPECT_EQ(t.numel(), 1u);
    EXPECT_EQ(t.flat_index({}), 0u);
}

TEST(RuntimeSafetensors, EmptyFilesAndZeroSizedTensors) {
    const auto empty_image = raw_image("{}");
    const SafetensorsView empty = SafetensorsView::parse(empty_image);
    EXPECT_TRUE(empty.empty());
    EXPECT_FALSE(empty.has_metadata());
    EXPECT_EQ(parse_error(raw_image("{}", zeros(1))), SafetensorsErrc::trailing_bytes);

    const std::string header = "{" + tensor("e1", "F32", "[0,7]", 0, 0) + "," + tensor("x", "U8", "[2]", 0, 2) + "," +
                               tensor("e2", "F64", "[3,0]", 2, 2) + ",\"__metadata__\":null}";
    const auto view_image = raw_image(header, zeros(2));
    const SafetensorsView view = SafetensorsView::parse(view_image);
    EXPECT_TRUE(view.has_metadata());
    EXPECT_TRUE(view.metadata().empty());
    EXPECT_EQ(view.at("e1").numel(), 0u);
    EXPECT_TRUE(view.at("e1").bytes.empty());
    EXPECT_TRUE(view.at("e1").as<float>().empty());
    EXPECT_EQ(view.tensors()[0].name, "e1");  // Ties at offset 0: shorter first.
    EXPECT_EQ(view.at("e2").strides(), (std::vector<std::uint64_t>{0, 1}));
}

TEST(RuntimeSafetensors, SubByteDTypesNeedWholeBytes) {
    // F4: 6 elements = 24 bits = 3 bytes. F6: 4 elements = 24 bits = 3 bytes.
    const std::string ok = "{" + tensor("q", "F4", "[2,3]", 0, 3) + "," + tensor("r", "F6_E2M3", "[4]", 3, 6) + "}";
    const auto view_image = raw_image(ok, zeros(6));
    const SafetensorsView view = SafetensorsView::parse(view_image);
    EXPECT_EQ(view.at("q").nbytes(), 3u);
    EXPECT_EQ(view.at("r").nbytes(), 3u);
    // Outer slicing of F4 [2,3]: each row is 12 bits, so a single row is not byte-addressable.
    EXPECT_EQ(view.at("q").outer_slice(0, 2).size(), 3u);
    try {
        (void)view.at("q").outer_slice(1, 1);
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::partial_byte);
    }
    EXPECT_EQ(parse_error(raw_image("{" + tensor("q", "F4", "[3]", 0, 2) + "}", zeros(2))),
              SafetensorsErrc::partial_byte);
    EXPECT_EQ(parse_error(raw_image("{" + tensor("q", "F6_E3M2", "[3]", 0, 3) + "}", zeros(3))),
              SafetensorsErrc::partial_byte);
}

// ----------------------------------------------------------------------- validation, one by one

struct BadCase {
    const char* label;
    std::string header;
    std::size_t data_size;
    SafetensorsErrc expected;
};

TEST(RuntimeSafetensors, EveryMalformedHeaderIsRejectedWithItsOwnErrorCode) {
    const std::string ok = tensor("t", "F32", "[2]", 0, 8);
    const std::vector<BadCase> cases = {
        // JSON syntax.
        {"empty header", "", 0, SafetensorsErrc::header_malformed},
        {"not an object", "[]", 0, SafetensorsErrc::header_malformed},
        {"garbage after object", "{}x", 0, SafetensorsErrc::header_malformed},
        {"two objects", "{}{}", 0, SafetensorsErrc::header_malformed},
        {"missing colon", R"({"t" {}})", 0, SafetensorsErrc::header_malformed},
        {"trailing comma", "{" + ok + ",}", 8, SafetensorsErrc::header_malformed},
        {"unterminated object", "{" + ok, 8, SafetensorsErrc::header_malformed},
        {"unterminated string", R"({"t)", 0, SafetensorsErrc::header_malformed},
        {"bad escape", R"({"\q":{}})", 0, SafetensorsErrc::header_malformed},
        {"lone high surrogate", R"({"\ud800":{}})", 0, SafetensorsErrc::header_malformed},
        {"lone low surrogate", R"({"\udc00":{}})", 0, SafetensorsErrc::header_malformed},
        {"bad hex", R"({"\u00g0":{}})", 0, SafetensorsErrc::header_malformed},
        {"raw control char", "{\"a\nb\":{}}", 0, SafetensorsErrc::header_malformed},
        {"unquoted key", "{t:{}}", 0, SafetensorsErrc::header_malformed},
        {"tensor not an object", R"({"t":[1]})", 0, SafetensorsErrc::header_malformed},
        // UTF-8.
        {"overlong NUL", "{\"\xC0\x80\":{}}", 0, SafetensorsErrc::header_not_utf8},
        {"encoded surrogate", "{\"\xED\xA0\x80\":{}}", 0, SafetensorsErrc::header_not_utf8},
        {"above U+10FFFF", "{\"\xF4\x90\x80\x80\":{}}", 0, SafetensorsErrc::header_not_utf8},
        {"stray continuation", "{\"\x80\":{}}", 0, SafetensorsErrc::header_not_utf8},
        {"truncated sequence", "{\"\xE6\x9D\":{}}", 0, SafetensorsErrc::header_not_utf8},
        {"invalid utf8 in padding", "{}  \xFF", 0, SafetensorsErrc::header_not_utf8},
        // Keys and fields.
        {"duplicate tensor", "{" + ok + "," + ok + "}", 8, SafetensorsErrc::duplicate_key},
        {"duplicate field", R"({"t":{"dtype":"F32","dtype":"F32","shape":[2],"data_offsets":[0,8]}})", 8,
         SafetensorsErrc::duplicate_key},
        {"duplicate metadata", R"({"__metadata__":{},"__metadata__":{}})", 0, SafetensorsErrc::duplicate_key},
        {"duplicate metadata key", R"({"__metadata__":{"a":"1","b":"2","a":"3"}})", 0, SafetensorsErrc::duplicate_key},
        {"unknown field", R"({"t":{"dtype":"F32","shape":[2],"data_offsets":[0,8],"extra":1}})", 8,
         SafetensorsErrc::unknown_field},
        {"missing dtype", R"({"t":{"shape":[2],"data_offsets":[0,8]}})", 8, SafetensorsErrc::missing_field},
        {"missing shape", R"({"t":{"dtype":"F32","data_offsets":[0,8]}})", 8, SafetensorsErrc::missing_field},
        {"missing offsets", R"({"t":{"dtype":"F32","shape":[2]}})", 8, SafetensorsErrc::missing_field},
        {"empty tensor object", R"({"t":{}})", 0, SafetensorsErrc::missing_field},
        // dtype.
        {"unknown dtype", "{" + tensor("t", "F128", "[2]", 0, 8) + "}", 8, SafetensorsErrc::invalid_dtype},
        {"lowercase dtype", "{" + tensor("t", "f32", "[2]", 0, 8) + "}", 8, SafetensorsErrc::invalid_dtype},
        {"numeric dtype", R"({"t":{"dtype":32,"shape":[2],"data_offsets":[0,8]}})", 8, SafetensorsErrc::invalid_dtype},
        // shape.
        {"negative dim", "{" + tensor("t", "F32", "[-2]", 0, 8) + "}", 8, SafetensorsErrc::invalid_shape},
        {"fractional dim", "{" + tensor("t", "F32", "[2.0]", 0, 8) + "}", 8, SafetensorsErrc::invalid_shape},
        {"exponent dim", "{" + tensor("t", "F32", "[2e0]", 0, 8) + "}", 8, SafetensorsErrc::invalid_shape},
        {"leading zero dim", "{" + tensor("t", "F32", "[02]", 0, 8) + "}", 8, SafetensorsErrc::invalid_shape},
        {"dim overflows u64", "{" + tensor("t", "F32", "[18446744073709551616]", 0, 8) + "}", 8,
         SafetensorsErrc::invalid_shape},
        {"numel overflows", "{" + tensor("t", "U8", "[4294967296,4294967296]", 0, 0) + "}", 0,
         SafetensorsErrc::invalid_shape},
        {"bits overflow", "{" + tensor("t", "F64", "[4611686018427387904]", 0, 0) + "}", 0,
         SafetensorsErrc::invalid_shape},
        {"shape not array", "{" + tensor("t", "F32", "2", 0, 8) + "}", 8, SafetensorsErrc::invalid_shape},
        {"shape null entry", "{" + tensor("t", "F32", "[null]", 0, 8) + "}", 8, SafetensorsErrc::invalid_shape},
        // offsets.
        {"three offsets", R"({"t":{"dtype":"F32","shape":[2],"data_offsets":[0,8,8]}})", 8,
         SafetensorsErrc::invalid_offsets},
        {"one offset", R"({"t":{"dtype":"F32","shape":[2],"data_offsets":[8]}})", 8, SafetensorsErrc::invalid_offsets},
        {"end before begin", "{" + tensor("t", "U8", "[0]", 8, 0) + "}", 8, SafetensorsErrc::invalid_offsets},
        {"negative offset", R"({"t":{"dtype":"F32","shape":[2],"data_offsets":[-1,7]}})", 8,
         SafetensorsErrc::invalid_offsets},
        {"past data section", "{" + tensor("t", "F32", "[2]", 0, 8) + "}", 4, SafetensorsErrc::invalid_offsets},
        // sizes and layout.
        {"too few bytes", "{" + tensor("t", "F32", "[2]", 0, 7) + "}", 7, SafetensorsErrc::size_mismatch},
        {"too many bytes", "{" + tensor("t", "F32", "[2]", 0, 9) + "}", 9, SafetensorsErrc::size_mismatch},
        {"overlap", "{" + tensor("a", "U8", "[4]", 0, 4) + "," + tensor("b", "U8", "[4]", 2, 6) + "}", 6,
         SafetensorsErrc::overlapping_tensors},
        {"exact alias", "{" + tensor("a", "U8", "[4]", 0, 4) + "," + tensor("b", "U8", "[4]", 0, 4) + "}", 4,
         SafetensorsErrc::overlapping_tensors},
        {"empty tensor inside another", "{" + tensor("a", "U8", "[4]", 0, 4) + "," + tensor("b", "U8", "[0]", 2, 2) + "}",
         4, SafetensorsErrc::overlapping_tensors},
        {"gap between", "{" + tensor("a", "U8", "[2]", 0, 2) + "," + tensor("b", "U8", "[2]", 3, 5) + "}", 5,
         SafetensorsErrc::data_gap},
        {"first not at zero", "{" + tensor("a", "U8", "[2]", 1, 3) + "}", 3, SafetensorsErrc::data_gap},
        {"trailing data", "{" + ok + "}", 9, SafetensorsErrc::trailing_bytes},
        // metadata.
        {"metadata number value", R"({"__metadata__":{"a":1}})", 0, SafetensorsErrc::invalid_metadata},
        {"metadata nested object", R"({"__metadata__":{"a":{}}})", 0, SafetensorsErrc::invalid_metadata},
        {"metadata array", R"({"__metadata__":["a"]})", 0, SafetensorsErrc::invalid_metadata},
        {"metadata string", R"({"__metadata__":"a"})", 0, SafetensorsErrc::invalid_metadata},
    };
    for (const BadCase& c : cases) {
        SCOPED_TRACE(c.label);
        EXPECT_EQ(parse_error(raw_image(c.header, zeros(c.data_size))), c.expected) << c.header;
    }
}

TEST(RuntimeSafetensors, LengthPrefixIsCheckedBeforeTheHeaderIsRead) {
    EXPECT_EQ(parse_error({}), SafetensorsErrc::truncated);
    EXPECT_EQ(parse_error(zeros(7)), SafetensorsErrc::truncated);

    // N claims one byte more than the file has.
    auto image = raw_image("{}");
    image[0] = std::byte{3};
    EXPECT_EQ(parse_error(image), SafetensorsErrc::truncated);

    // A u64 near 2^64 must not wrap when added to 8.
    std::vector<std::byte> huge(16, std::byte{0xFF});
    ParseOptions unlimited;
    unlimited.max_header_bytes = std::numeric_limits<std::uint64_t>::max();
    EXPECT_EQ(parse_error(huge, unlimited), SafetensorsErrc::truncated);
    EXPECT_EQ(parse_error(huge), SafetensorsErrc::header_too_large);

    ParseOptions tight;
    tight.max_header_bytes = 1;
    const SafetensorsError e = parse_exception(raw_image("{}"), tight);
    EXPECT_EQ(e.errc(), SafetensorsErrc::header_too_large);
    EXPECT_EQ(e.offset(), 0u);
    tight.max_header_bytes = 2;
    const auto braces = raw_image("{}");
    EXPECT_NO_THROW((void)SafetensorsView::parse(braces, tight));
}

TEST(RuntimeSafetensors, ErrorsReportTheAbsoluteOffsetOfTheProblem) {
    const std::string unknown = R"({"t":{"dtype":"F32","shape":[2],"data_offsets":[0,8],"extra":1}})";
    SafetensorsError e = parse_exception(raw_image(unknown, zeros(8)));
    EXPECT_EQ(e.offset(), 8 + unknown.find("\"extra\""));
    EXPECT_NE(std::string(e.what()).find("extra"), std::string::npos);

    const std::string bad_dtype = "{" + tensor("t", "Q8", "[2]", 0, 8) + "}";
    e = parse_exception(raw_image(bad_dtype, zeros(8)));
    EXPECT_EQ(e.offset(), 8 + bad_dtype.find("\"Q8\""));

    const std::string dup = "{" + tensor("a", "U8", "[1]", 0, 1) + "," + tensor("a", "U8", "[1]", 1, 2) + "}";
    e = parse_exception(raw_image(dup, zeros(2)));
    EXPECT_EQ(e.errc(), SafetensorsErrc::duplicate_key);
    EXPECT_EQ(e.offset(), 8 + dup.rfind("\"a\""));  // The second occurrence.

    const std::string bad_utf8 = "{\"ok\xFF\":{}}";
    e = parse_exception(raw_image(bad_utf8));
    EXPECT_EQ(e.offset(), 8 + bad_utf8.find('\xFF'));

    const std::string trailing = "{" + tensor("t", "U8", "[2]", 0, 2) + "}";
    e = parse_exception(raw_image(trailing, zeros(5)));
    EXPECT_EQ(e.errc(), SafetensorsErrc::trailing_bytes);
    EXPECT_EQ(e.offset(), 8 + trailing.size() + 2);  // First unowned byte.
}

TEST(RuntimeSafetensors, NonContiguousModeAllowsHolesButNeverOverlap) {
    ParseOptions loose;
    loose.require_contiguous = false;
    const std::string holes = "{" + tensor("a", "U8", "[2]", 4, 6) + "," + tensor("b", "U8", "[2]", 8, 10) + "}";
    const auto view_image = raw_image(holes, zeros(16));
    const SafetensorsView view = SafetensorsView::parse(view_image, loose);
    EXPECT_EQ(view.at("b").bytes.data(), view.data().data() + 8);
    EXPECT_EQ(parse_error(raw_image(holes, zeros(16))), SafetensorsErrc::data_gap);

    const std::string overlap = "{" + tensor("a", "U8", "[4]", 0, 4) + "," + tensor("b", "U8", "[4]", 3, 7) + "}";
    EXPECT_EQ(parse_error(raw_image(overlap, zeros(7)), loose), SafetensorsErrc::overlapping_tensors);
    // Bounds still apply.
    EXPECT_EQ(parse_error(raw_image(holes, zeros(9)), loose), SafetensorsErrc::invalid_offsets);
}

// ---------------------------------------------------------------------------- typed access

TEST(RuntimeSafetensors, TypedSpansCheckDTypeAndAlignment) {
    const std::vector<float> values = {1.5F, -2.25F, 3.0F, 4.75F, 5.0F, 6.5F};
    const std::vector<TensorSource> sources = {{"w", DType::F32, {2, 3}, keep(le_bytes(values))}};
    const std::vector<std::byte> image = serialize_safetensors(sources);
    // A std::vector<std::byte> buffer is only guaranteed max_align_t-aligned, which covers F32.
    const SafetensorsView view = SafetensorsView::parse(image);
    const TensorDescriptor& w = view.at("w");

    const std::span<const float> span = w.as<float>();
    ASSERT_EQ(span.size(), 6u);
    EXPECT_EQ(static_cast<const void*>(span.data()), static_cast<const void*>(w.bytes.data()));
    for (std::size_t i = 0; i < values.size(); ++i) {
        EXPECT_EQ(span[i], values[i]);
    }
    EXPECT_EQ(w.at<float>({1, 2}), 6.5F);
    EXPECT_EQ(w.flat_index({1, 0}), 3u);
    EXPECT_EQ(w.strides(), (std::vector<std::uint64_t>{3, 1}));

    try {
        (void)w.as<double>();
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::dtype_mismatch);
    }
    EXPECT_FALSE(w.try_as<std::int32_t>().has_value());
    EXPECT_TRUE(w.try_as<float>().has_value());
    try {
        (void)w.at<std::uint32_t>({0, 0});
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::dtype_mismatch);
    }
}

TEST(RuntimeSafetensors, MisalignedDataRefusesSpansButElementReadsStillWork) {
    // Third-party writers need not pad the header: pick a header length that leaves the data
    // section at an address that is not 4-byte aligned (the vector's buffer itself is aligned).
    std::string header = "{" + tensor("w", "F32", "[2]", 0, 8) + "}";
    if ((8 + header.size()) % 4 == 0) {
        header += " ";
    }
    const std::vector<float> values = {3.5F, -1.0F};
    auto image = raw_image(header, le_bytes(values));
    const SafetensorsView view = SafetensorsView::parse(image);
    const TensorDescriptor& w = view.at("w");
    ASSERT_NE(reinterpret_cast<std::uintptr_t>(w.bytes.data()) % alignof(float), 0u);
    try {
        (void)w.as<float>();
        FAIL();
    } catch (const SafetensorsError& e) {
        EXPECT_EQ(e.errc(), SafetensorsErrc::misaligned);
        EXPECT_EQ(e.offset(), w.file_offset);
    }
    EXPECT_FALSE(w.try_as<float>().has_value());
    EXPECT_EQ(w.at<float>({0}), 3.5F);
    EXPECT_EQ(w.at<float>({1}), -1.0F);
}

TEST(RuntimeSafetensors, IndexingIsBoundsChecked) {
    const std::vector<TensorSource> sources = {
        {"m", DType::I16, {3, 4}, keep(le_bytes<std::int16_t>({0, 1, 2, 3, 10, 11, 12, 13, 20, 21, 22, 23}))},
        {"s", DType::F64, {}, keep(le_bytes<double>({2.5}))},
        {"flags", DType::BOOL, {3}, keep(le_bytes<std::uint8_t>({0, 1, 2}))},
    };
    const auto image = serialize_safetensors(sources);
    const SafetensorsView view = SafetensorsView::parse(image);
    const TensorDescriptor& m = view.at("m");
    EXPECT_EQ(m.at<std::int16_t>({2, 3}), 23);
    for (const auto& bad : {std::vector<std::uint64_t>{3, 0}, std::vector<std::uint64_t>{0, 4},
                            std::vector<std::uint64_t>{0}, std::vector<std::uint64_t>{0, 0, 0}}) {
        try {
            (void)m.flat_index(bad);
            FAIL();
        } catch (const SafetensorsError& e) {
            EXPECT_EQ(e.errc(), SafetensorsErrc::index_out_of_range);
        }
    }
    // Outer slices: rows of the matrix, zero-copy.
    const std::span<const std::byte> rows = m.outer_slice(1, 2);
    EXPECT_EQ(rows.size(), 16u);
    EXPECT_EQ(rows.data(), m.bytes.data() + 8);
    EXPECT_EQ(m.outer_slice(3, 0).size(), 0u);
    EXPECT_THROW((void)m.outer_slice(2, 2), SafetensorsError);
    EXPECT_THROW((void)m.outer_slice(4, 0), SafetensorsError);
    EXPECT_THROW((void)view.at("s").outer_slice(0, 0), SafetensorsError);

    EXPECT_EQ(view.at("s").at<double>({}), 2.5);
    EXPECT_FALSE(view.at("flags").at<bool>({0}));
    EXPECT_TRUE(view.at("flags").at<bool>({1}));
    EXPECT_TRUE(view.at("flags").at<bool>({2}));  // Any non-zero byte reads as true.
}

// ---------------------------------------------------------------------------------- writer

TEST(RuntimeSafetensors, WriterRoundTripsAndAlignsEveryTensor) {
    std::vector<std::byte> bf16 = {std::byte{0x80}, std::byte{0x3F}, std::byte{0x00}, std::byte{0x40}};
    const std::vector<std::pair<std::string, std::string>> metadata = {{"format", "pt"}, {"author", "bb"}};
    const std::vector<TensorSource> sources = {
        {"u8", DType::U8, {3}, keep(le_bytes<std::uint8_t>({7, 8, 9}))},
        {"f64", DType::F64, {2}, keep(le_bytes<double>({1.0, -2.0}))},
        {"bf16", DType::BF16, {2}, bf16},
        {"i64", DType::I64, {1, 1}, keep(le_bytes<std::int64_t>({-42}))},
        {"f4", DType::F4, {4}, keep(le_bytes<std::uint8_t>({0x21, 0x43}))},
        {"f32", DType::F32, {3}, keep(le_bytes<float>({0.5F, 0.25F, 0.125F}))},
        {"empty", DType::F32, {0}, {}},
        {"quote\"d", DType::U8, {1}, keep(le_bytes<std::uint8_t>({1}))},
    };
    const std::vector<std::byte> image = serialize_safetensors(sources, metadata);
    const SafetensorsView view = SafetensorsView::parse(image);

    EXPECT_EQ(view.data_offset() % 8, 0u);
    EXPECT_EQ(view.size(), sources.size());
    EXPECT_EQ(view.metadata_value("format"), "pt");
    EXPECT_EQ(view.metadata_value("author"), "bb");
    for (const TensorSource& s : sources) {
        SCOPED_TRACE(s.name);
        const TensorDescriptor& t = view.at(s.name);
        EXPECT_EQ(t.dtype, s.dtype);
        EXPECT_EQ(t.shape, s.shape);
        ASSERT_EQ(t.bytes.size(), s.data.size());
        EXPECT_TRUE(std::equal(t.bytes.begin(), t.bytes.end(), s.data.begin()));
        if (const auto size = dtype_size(t.dtype)) {
            EXPECT_EQ(t.data_begin % *size, 0u) << "naturally aligned within the data section";
        }
    }
    // Widest first, then by name.
    EXPECT_EQ(view.tensors()[0].name, "f64");
    EXPECT_EQ(view.tensors()[1].name, "i64");
    EXPECT_EQ(view.at("f64").as<double>()[1], -2.0);
    EXPECT_EQ(view.at("i64").as<std::int64_t>()[0], -42);
    EXPECT_EQ(view.at("f32").as<float>()[2], 0.125F);
    // BF16 has no C++ type: read it as raw bits, and typed spans of a different dtype refuse.
    EXPECT_FALSE(view.at("bf16").try_as<std::uint16_t>().has_value());
    EXPECT_EQ(view.at("bf16").outer_slice(1, 1)[1], std::byte{0x40});

    // Deterministic: input order does not matter.
    std::vector<TensorSource> reversed(sources.rbegin(), sources.rend());
    std::vector<std::pair<std::string, std::string>> meta_reversed(metadata.rbegin(), metadata.rend());
    EXPECT_EQ(serialize_safetensors(reversed, meta_reversed), image);
}

TEST(RuntimeSafetensors, WriterRejectsInvalidInput) {
    const auto one = le_bytes<std::uint8_t>({1});
    const auto expect_invalid = [](const std::vector<TensorSource>& sources,
                                   const std::vector<std::pair<std::string, std::string>>& metadata = {}) {
        try {
            (void)serialize_safetensors(sources, metadata);
            ADD_FAILURE() << "serialize unexpectedly succeeded";
        } catch (const SafetensorsError& e) {
            EXPECT_EQ(e.errc(), SafetensorsErrc::invalid_argument);
        }
    };
    expect_invalid({{"", DType::U8, {1}, one}});
    expect_invalid({{"__metadata__", DType::U8, {1}, one}});
    expect_invalid({{"a", DType::U8, {1}, one}, {"a", DType::U8, {1}, one}});
    expect_invalid({{"bad\xFF", DType::U8, {1}, one}});
    expect_invalid({{"a", DType::U8, {2}, one}});
    expect_invalid({{"a", DType::F32, {1}, one}});
    expect_invalid({{"a", DType::F4, {1}, one}});
    expect_invalid({{"a", DType::U8, {1u << 31, 1u << 31, 1u << 31}, one}});
    expect_invalid({}, {{"k", "v"}, {"k", "w"}});
    expect_invalid({}, {{"k", "\xC0\x80"}});
}

}  // namespace
