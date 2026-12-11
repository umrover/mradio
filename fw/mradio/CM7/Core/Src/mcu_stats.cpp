#include "mcu_stats.hpp"

#include <cstdio>

#include "FreeRTOS.h"
#include "cmsis_os2.h"
#include "stm32h7xx_hal.h"
#include "stm32h7xx_ll_adc.h"
#include "stm32h7xx_ll_rcc.h"
#include "task.h"

namespace mrover::mcu_stats {
namespace {

constexpr uint32_t ADC_TIMEOUT_MS = 10;
// linearity calibration takes 165010 ADC cycles, about 10.3 ms at the 16 MHz rev V clock
constexpr uint32_t CALIBRATION_TIMEOUT_MS = 50;

bool initialized = false;

template <typename Condition> bool wait_for(Condition done, uint32_t timeout_ms = ADC_TIMEOUT_MS) {
    const uint32_t start_ms = HAL_GetTick();
    while (!done()) {
        if (HAL_GetTick() - start_ms > timeout_ms) {
            return false;
        }
    }
    return true;
}

std::optional<uint16_t> convert(uint32_t channel) {
    LL_ADC_REG_SetSequencerRanks(ADC3, LL_ADC_REG_RANK_1, channel);
    LL_ADC_ClearFlag_EOC(ADC3);
    LL_ADC_REG_StartConversion(ADC3);
    if (!wait_for([] { return LL_ADC_IsActiveFlag_EOC(ADC3) != 0; })) {
        return std::nullopt;
    }
    return LL_ADC_REG_ReadConversionData16(ADC3);
}

} // namespace

bool init() {
    __HAL_RCC_ADC3_CLK_ENABLE();
    // per_ck is HSI at 64 MHz, halved stays under the 36 MHz rev Y limit, rev V halves it again
    LL_RCC_SetADCClockSource(LL_RCC_ADC_CLKSOURCE_CLKP);
    LL_ADC_SetCommonClock(ADC3_COMMON, LL_ADC_CLOCK_ASYNC_DIV2);
    LL_ADC_SetCommonPathInternalCh(ADC3_COMMON,
                                   LL_ADC_PATH_INTERNAL_VREFINT | LL_ADC_PATH_INTERNAL_TEMPSENSOR);

    LL_ADC_DisableDeepPowerDown(ADC3);
    LL_ADC_EnableInternalRegulator(ADC3);
    // covers the regulator and both sensor startup times, all under 30 us
    osDelay(1);

    LL_ADC_SetBoostMode(ADC3, LL_ADC_BOOST_MODE_50MHZ);
    LL_ADC_SetResolution(ADC3, LL_ADC_RESOLUTION_16B);
    LL_ADC_StartCalibration(ADC3, LL_ADC_CALIB_OFFSET_LINEARITY, LL_ADC_SINGLE_ENDED);
    if (!wait_for([] { return LL_ADC_IsCalibrationOnGoing(ADC3) == 0; }, CALIBRATION_TIMEOUT_MS)) {
        std::printf("temp: adc calibration timed out\n");
        return false;
    }
    osDelay(1);

    // the sensor needs at least 9 us of sampling, 810.5 cycles is about 50 us
    for (const uint32_t channel : {LL_ADC_CHANNEL_TEMPSENSOR, LL_ADC_CHANNEL_VREFINT}) {
        LL_ADC_SetChannelPreselection(ADC3, channel);
        LL_ADC_SetChannelSamplingTime(ADC3, channel, LL_ADC_SAMPLINGTIME_810CYCLES_5);
    }
    LL_ADC_ClearFlag_ADRDY(ADC3);
    LL_ADC_Enable(ADC3);
    if (!wait_for([] { return LL_ADC_IsActiveFlag_ADRDY(ADC3) != 0; })) {
        std::printf("temp: adc enable timed out\n");
        return false;
    }
    initialized = true;
    return true;
}

std::optional<int32_t> temp_c() {
    if (!initialized) {
        return std::nullopt;
    }
    // VREF+ is the 1.8 V rail but the factory calibration was taken at 3.3 V, so measure it
    const std::optional<uint16_t> vrefint = convert(LL_ADC_CHANNEL_VREFINT);
    const std::optional<uint16_t> sensor = convert(LL_ADC_CHANNEL_TEMPSENSOR);
    if (!vrefint || !sensor || *vrefint == 0) {
        return std::nullopt;
    }
    const uint32_t vref_mv = __LL_ADC_CALC_VREFANALOG_VOLTAGE(*vrefint, LL_ADC_RESOLUTION_16B);
    return __LL_ADC_CALC_TEMPERATURE(vref_mv, *sensor, LL_ADC_RESOLUTION_16B);
}

std::uint32_t get_cpu_util_pct_since(CpuSample &last) {
    const std::uint64_t idle_us = ulTaskGetIdleRunTimeCounter();
    const std::uint64_t now_us = mradio_uptime_us();
    const std::uint64_t elapsed_us = now_us - last.at_us;
    const std::uint64_t idle_delta_us = idle_us - last.idle_us;
    last = {.idle_us = idle_us, .at_us = now_us};
    if (elapsed_us == 0 || idle_delta_us >= elapsed_us) {
        return 0;
    }
    return static_cast<std::uint32_t>(100 - idle_delta_us * 100 / elapsed_us);
}

} // namespace mrover::mcu_stats
