#include "blackbox/adapters/source.hpp"

#include <sstream>

namespace blackbox::adapters {

std::string to_string(const FieldValue& value) {
    struct Visitor {
        std::string operator()(std::monostate) const { return ""; }
        std::string operator()(std::int64_t v) const { return std::to_string(v); }
        std::string operator()(double v) const {
            std::ostringstream out;
            out.precision(17);
            out << v;
            return out.str();
        }
        std::string operator()(const std::string& v) const { return v; }
    };
    return std::visit(Visitor{}, value);
}

}  // namespace blackbox::adapters
