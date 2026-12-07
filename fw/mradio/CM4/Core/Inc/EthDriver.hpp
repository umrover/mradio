#pragma once

#include "stm32h7xx_hal.h"
#include "PacketInfo.hpp"
#include "cmsis_os2.h"
#include "EthBridge.hpp"
#include <cstdint>

extern ETH_HandleTypeDef heth;

namespace mrover {
    // class for interfacing with ethernet peripherals
    class EthDriver {
    private:
        EthDriver() = default;

        // rtos task and semaphore
        osThreadId_t rx_task = nullptr;
        osSemaphoreId_t rx_semaphore = nullptr;

        // addresses and port state
        MacAddress mac_address{};
        uint32_t phy_address = 0;
        PortState port_state = PortState::down;

        // entry function for rx task
        static void rxTaskEntry(void* argument);

        // resets ethernet phy
        void resetPhy();

        // initialize ethernet mac
        bool initMac();

        // find ethernet phy
        bool findPhy();

        // reads register from ethernet phy
        bool readPhy(uint32_t reg, uint32_t& value);

        // configures ethernet mac to match phy and returns resulting port state
        PortState bringLinkUp();

        // polls ethernet phy to find any link changes
        void syncLinkWithPhy();

        // true when it stopped at the turn limit, so frames may still be waiting
        bool readFrames();

    public:
        // singleton access
        static EthDriver& getInstance() {
            static EthDriver instance;
            return instance;
        }

        EthDriver(const EthDriver&) = delete;
        EthDriver& operator=(const EthDriver&) = delete;
        EthDriver(EthDriver&&) = delete;
        EthDriver& operator=(EthDriver&&) = delete;

        // initialize EthDriver
        void init();

        // transmit an ethernet frame
        bool sendFrame(const uint8_t* frame, uint16_t len);

        // signal incoming packet
        void notifyRxFromISR();

        // checks for active ethernet link
        bool isLinkUp() const;
    };
}
