#pragma once
#include <driver/gpio.h>

namespace picoLink {
constexpr int uartRx = 16, uartTx = 17;
constexpr unsigned long uartBaud = 460800;
constexpr int spiCs = 5, spiSclk = 18, spiMosi = 11, spiMiso = 14;
constexpr int spiMode = 1;
constexpr unsigned long spiMasterStartHz = 1000000; // Set on the Luckfox master, not the ESP32 slave.
constexpr gpio_num_t ready = GPIO_NUM_4;
}
