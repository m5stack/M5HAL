// SPDX-License-Identifier: MIT
// =============================================================================
// M5HAL — HowToUse / I2C
//
// Minimal I2C example: acquires the bus, scans for the first responding device,
// and reads register 0x00 with readRegister8().
// For burst reads, ScopedAccess, and multi-step transactions, see
// examples/v2/Advanced/I2CScopedAccess/.
// =============================================================================

#if !defined(ARDUINO) && defined(ESP_PLATFORM)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#include <M5HAL_v2.hpp>

namespace m5hal = m5::hal::v2;

#if defined(CONFIG_IDF_TARGET_ESP32S3)
constexpr int PIN_SDA = 8;
constexpr int PIN_SCL = 9;
#else
constexpr int PIN_SDA = 21;
constexpr int PIN_SCL = 22;
#endif

m5hal::i2c::BusHandle i2c_bus;

void setup()
{
    (void)m5hal::console::begin();
    if (!m5hal::M5_Hal.begin().has_value()) {
        LHAL_LOGE("app", "M5_Hal.begin failed");
        return;
    }

    auto bus = m5hal::M5_Hal.I2C.acquire(m5hal::i2c::BusConfig{}.setPinSda(PIN_SDA).setPinScl(PIN_SCL));
    if (!bus.has_value()) {
        LHAL_LOGE("app", "I2C.acquire failed: %s", m5hal::error::toString(bus.error()));
        return;
    }
    i2c_bus = *bus;

    uint16_t found = 0xFFFF;
    for (uint16_t addr = 0x08; addr < 0x78; ++addr) {
        if (i2c_bus.probe(addr).has_value()) {
            m5hal::console::printf("I2C found: 0x%02X\n", addr);
            if (found == 0xFFFF) {
                found = addr;
            }
        }
    }
    if (found == 0xFFFF) {
        m5hal::console::print("I2C: no device found\n");
        return;
    }

    auto cfg = m5hal::i2c::MasterAccessConfig{}.setAddress(found).setFreq(100000);
    m5hal::i2c::MasterAccessor dev{i2c_bus, cfg};
    auto reg = dev.readRegister8(uint8_t{0x00});
    if (reg.has_value()) {
        m5hal::console::printf("0x%02X reg[0x00] = 0x%02X\n", found, reg.value());
    } else {
        LHAL_LOGE("app", "readRegister8 failed: %s", m5hal::error::toString(reg.error()));
    }
}

void loop()
{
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
    return 0;
}
#endif
