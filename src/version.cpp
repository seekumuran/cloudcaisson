#include "blackbox/version.hpp"

namespace blackbox {

std::string_view build_sanitizers() noexcept {
    return BLACKBOX_SANITIZERS;
}

}  // namespace blackbox
