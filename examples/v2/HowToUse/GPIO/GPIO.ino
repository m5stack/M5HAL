// SPDX-License-Identifier: MIT
// =============================================================================
// M5HAL — HowToUse / GPIO
//
// Minimal GPIO input/output example: toggles an output pin and reads an input
// pin through M5_Hal.Gpio.
// =============================================================================

#if !defined(ARDUINO) && defined(ESP_PLATFORM)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#include <M5HAL_v2.hpp>

namespace m5hal = m5::hal::v2;

#if defined(CONFIG_IDF_TARGET_ESP32S3)
constexpr m5hal::types::gpio_number_t PIN_OUT = 2;
constexpr m5hal::types::gpio_number_t PIN_IN  = 0;
#else
constexpr m5hal::types::gpio_number_t PIN_OUT = 32;  // e.g. Core BASIC backlight
constexpr m5hal::types::gpio_number_t PIN_IN  = 39;  // e.g. Core BASIC Button A
#endif

m5hal::gpio::Pin out_pin;
m5hal::gpio::Pin in_pin;
bool gpio_ready = false;
bool out_level  = false;

void setup()
{
    (void)m5hal::console::begin();
    if (!m5hal::M5_Hal.begin().has_value()) {
        LHAL_LOGE("app", "M5_Hal.begin failed");
        return;
    }

    auto resolved_out = m5hal::M5_Hal.Gpio.tryGetPin(PIN_OUT);
    auto resolved_in  = m5hal::M5_Hal.Gpio.tryGetPin(PIN_IN);
    if (!resolved_out.has_value() || !resolved_in.has_value()) {
        LHAL_LOGE("app", "tryGetPin failed");
        return;
    }
    out_pin = *resolved_out;
    in_pin  = *resolved_in;

    if (!out_pin.setMode(m5hal::types::gpio_mode_t::Output).has_value() ||
        !in_pin.setMode(m5hal::types::gpio_mode_t::Input).has_value()) {
        LHAL_LOGE("app", "setMode failed");
        return;
    }

    gpio_ready = true;
    m5hal::console::printf("GPIO ready: OUT=%d IN=%d\n", static_cast<int>(PIN_OUT), static_cast<int>(PIN_IN));
}

void loop()
{
    if (!gpio_ready) {
        m5hal::runtime::delayMs(1000);
        return;
    }

    out_level = !out_level;
    (void)out_pin.write(out_level);
    const bool in_level = in_pin.read();
    m5hal::console::printf("OUT=%d IN=%d\n", out_level ? 1 : 0, in_level ? 1 : 0);
    m5hal::runtime::delayMs(500);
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
    loop();
    return 0;
}
#endif
