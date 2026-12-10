#pragma once

#include <array>
#include <cstdint>

namespace mrover::wifi {

struct ChannelLimits {
    std::int32_t channel;
    std::int32_t max_bw_mhz;
    std::int32_t max_tx_power_dbm;
};

inline constexpr std::array<ChannelLimits, 11> CHANNELS_2_4{{
    {1, 40, 30},
    {2, 40, 30},
    {3, 40, 30},
    {4, 40, 30},
    {5, 40, 30},
    {6, 40, 30},
    {7, 40, 30},
    {8, 40, 30},
    {9, 40, 30},
    {10, 40, 30},
    {11, 40, 30},
}};

inline constexpr std::array<ChannelLimits, 25> CHANNELS_5{{
    {36, 80, 24},  {40, 80, 24},  {44, 80, 24},  {48, 80, 24},  {52, 80, 24},
    {56, 80, 24},  {60, 80, 24},  {64, 80, 24},  {100, 80, 24}, {104, 80, 24},
    {108, 80, 24}, {112, 80, 24}, {116, 80, 24}, {120, 80, 24}, {124, 80, 24},
    {128, 80, 24}, {132, 80, 24}, {136, 80, 24}, {140, 80, 24}, {144, 80, 24},
    {149, 80, 30}, {153, 80, 30}, {157, 80, 30}, {161, 80, 30}, {165, 20, 30},
}};

} // namespace mrover::wifi
