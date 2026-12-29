// SPDX-License-Identifier: MIT
// =============================================================================
// M5HAL — HowToUse / UART
//
// Minimal UART example: acquires the bus, writes a line, and reads back any
// available bytes (jumper TX=17 to RX=16 for loopback).
// For peer echo and streaming adapters, see examples/v2/Advanced/UARTEcho/.
// =============================================================================

#if defined(ARDUINO)
#include <Arduino.h>
#elif defined(ESP_PLATFORM)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#include <M5HAL_v2.hpp>
#include <string.h>

namespace m5hal = m5::hal::v2;

constexpr int PIN_UART_TX = 17;
constexpr int PIN_UART_RX = 16;

#ifndef M5HAL_EXAMPLE_UART_DEVICE
#define M5HAL_EXAMPLE_UART_DEVICE "/dev/ttyUSB0"
#endif

m5hal::uart::Accessor uart;
bool uart_ready = false;

void setup()
{
    (void)m5hal::console::begin();
    if (!m5hal::M5_Hal.begin().has_value()) {
        LHAL_LOGE("app", "M5_Hal.begin failed");
        return;
    }

    m5hal::uart::BusConfig bus_cfg;
#if defined(ARDUINO) || defined(ESP_PLATFORM)
    bus_cfg.setPinTx(PIN_UART_TX).setPinRx(PIN_UART_RX);
#endif  // A POSIX device path has no pins to configure.
#if defined(ARDUINO)
#if defined(ARDUINO_ARCH_ESP32)
    Serial1.begin(115200, SERIAL_8N1, PIN_UART_RX, PIN_UART_TX);
#else
    Serial1.begin(115200, SERIAL_8N1);
#endif
    auto bus = m5hal::M5_Hal.UART.acquire(bus_cfg, m5hal::native::borrowed(Serial1));
#elif LHAL_FRAMEWORK_HAS_POSIX
    auto bus =
        m5hal::M5_Hal.UART.acquire(bus_cfg, m5hal::native::managed(m5hal::uart::NativePath{M5HAL_EXAMPLE_UART_DEVICE}));
#else
    auto bus = m5hal::M5_Hal.UART.acquire(bus_cfg, m5hal::native::managed(m5hal::uart::NativePort{UART_NUM_1}));
#endif
    if (!bus.has_value()) {
        LHAL_LOGE("app", "UART.acquire failed: %s", m5hal::error::toString(bus.error()));
        return;
    }

    auto acc_cfg = m5hal::uart::AccessConfig{}.setBaudRate(115200);
    uart.setConfig(acc_cfg);
    if (auto bound = uart.bind(*bus); !bound.has_value()) {
        LHAL_LOGE("app", "uart.bind failed: %s", m5hal::error::toString(bound.error()));
        return;
    }
    uart_ready = true;
    m5hal::console::print("UART ready\n");
}

void loop()
{
    if (!uart_ready) {
        m5hal::runtime::delayMs(1000);
        return;
    }

    static constexpr char kMsg[] = "hello from M5HAL\n";
    if (auto sent = uart.write(reinterpret_cast<const uint8_t*>(kMsg), strlen(kMsg)); !sent.has_value()) {
        LHAL_LOGE("app", "uart.write failed: %s", m5hal::error::toString(sent.error()));
    } else if (sent.value() != strlen(kMsg)) {
        LHAL_LOGE("app", "uart.write: only %u B accepted", static_cast<unsigned>(sent.value()));
    }
    m5hal::runtime::delayMs(50);

    uint8_t rx[64] = {};
    if (auto avail = uart.readableBytes(); avail.has_value() && avail.value() > 0) {
        const size_t want = avail.value() < sizeof(rx) ? avail.value() : sizeof(rx);
        if (auto r = uart.read(rx, want); r.has_value()) {
            m5hal::console::printf("UART rx (%u B): ", static_cast<unsigned>(r.value()));
            m5hal::console::write(rx, r.value());
        }
    }
    m5hal::runtime::delayMs(1000);
}

#if !defined(ARDUINO) && defined(ESP_PLATFORM)
static void example_task(void*)
{
    setup();
    for (;;) {
        loop();
    }
}

extern "C" void app_main(void)
{
#if defined(CONFIG_FREERTOS_UNICORE) && CONFIG_FREERTOS_UNICORE
    xTaskCreate(example_task, "example", 4096, nullptr, 1, nullptr);
#else
    xTaskCreatePinnedToCore(example_task, "example", 4096, nullptr, 1, nullptr, 1);
#endif
}
#elif !defined(ARDUINO)
int main(void)
{
    setup();
    if (!uart_ready) {
        return 1;
    }
    loop();
    return 0;
}
#endif
