#pragma once

#include <cstring>
#include <iterator>
#include <string_view>

namespace mrover {

template <typename Buffer>
[[nodiscard]] bool copy_c_string(Buffer &destination, std::string_view text) {
    if (text.empty() || text.size() >= std::size(destination)) {
        return false;
    }
    std::memcpy(std::data(destination), text.data(), text.size());
    std::data(destination)[text.size()] = 0;
    return true;
}

} // namespace mrover
