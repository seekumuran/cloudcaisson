#include "blackbox/version.hpp"

#include <string_view>

namespace blackbox {

std::string_view build_sanitizers() noexcept {
    return BLACKBOX_SANITIZERS;
}

}  // namespace blackbox
