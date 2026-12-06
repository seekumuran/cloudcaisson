#pragma once

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string_view>
#include <vector>

namespace blackbox::cli {

/// Streaming, pretty-printing (2-space indent) JSON writer. Value methods have distinct
/// names so string literals can never silently bind to the boolean overload.
class JsonWriter {
public:
    explicit JsonWriter(std::ostream& out) : out_(out) {}

    JsonWriter& begin_object();
    JsonWriter& end_object();
    JsonWriter& begin_array();
    JsonWriter& end_array();
    JsonWriter& key(std::string_view name);
    JsonWriter& string(std::string_view value);
    JsonWriter& number(std::uint64_t value);
    JsonWriter& real(double value);
    JsonWriter& boolean(bool value);
    JsonWriter& null();

    /// Ends the document with a newline.
    void finish();

private:
    struct Frame {
        bool object;
        std::size_t count;
    };

    void prepare_value();
    void open(char bracket, bool object);
    void close(char bracket);
    void indent();
    void write_escaped(std::string_view text);

    std::ostream& out_;
    std::vector<Frame> frames_;
    bool after_key_{false};
};

}  // namespace blackbox::cli
