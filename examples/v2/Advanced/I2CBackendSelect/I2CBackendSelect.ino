// SPDX-License-Identifier: MIT
// Choose one acquisition path for an ESP32 wired with SDA=21 and SCL=22.
// Each option uses the same pins, so run only one at a time.

#if !defined(ARDUINO) && defined(ESP_PLATFORM)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#include <M5HAL_v2.hpp>

#include <memory>

#if defined(ARDUINO_ARCH_ESP32) && LHAL_V2_SELECTED_VARIANT_I2C == LHAL_V2_VARIANT_ID_FRAMEWORK_ARDUINO
#include <Wire.h>
#endif

namespace m5hal = m5::hal::v2;

enum class Selection { Portable, LogicalSoftware, LogicalHardware, BorrowedWire, DirectEspIdf, DirectSoftware };

constexpr Selection SELECTION = Selection::Portable;
constexpr int PIN_SDA         = 21;
constexpr int PIN_SCL         = 22;
// An acquired bus is owned by M5_Hal and named by a handle. A directly
// constructed bus is owned by the sketch.
static m5hal::i2c::BusHandle acquired_bus;
static std::unique_ptr<m5hal::i2c::IBus> direct_bus;

static void reportFailure(m5hal::error::error_t error)
{
    m5hal::console::printf("I2C setup failed: %s\n", m5hal::error::toString(error));
}

static void reportBus(const m5hal::i2c::IBus& bus)
{
    const bool hardware = bus.backendKind() == m5hal::types::BackendKind::Hardware;
    m5hal::console::printf("I2C backend=%s controller=%d\n", hardware ? "hardware" : "software",
                           static_cast<int>(bus.controllerId()));
}

static void reportAcquired(const m5hal::i2c::BusHandle& handle)
{
    acquired_bus = handle;
    // The bus behind a handle is reachable only inside an Access.
    m5hal::i2c::MasterAccessor dev{acquired_bus, m5hal::i2c::MasterAccessConfig{}};
    auto begun = dev.beginAccess();
    if (!begun.has_value()) {
        reportFailure(begun.error());
        return;
    }
    reportBus(dev.getBus());
    (void)dev.endAccess();
}

static void reportDirect(std::unique_ptr<m5hal::i2c::IBus> bus, const m5hal::result_t<void>& initialized)
{
    if (!initialized.has_value()) {
        reportFailure(initialized.error());
        return;
    }
    direct_bus = std::move(bus);
    reportBus(*direct_bus);
}

void setup()
{
    (void)m5hal::console::begin();
    // Bind M5_Hal to this device; buses and pins are refused before this.
    auto hal_begun = m5hal::M5_Hal.begin();
    if (!hal_begun.has_value()) {
        m5hal::console::printf("M5_Hal.begin failed: %s\n", m5hal::error::toString(hal_begun.error()));
        return;
    }
    auto& hal = m5hal::M5_Hal;
    auto cfg  = m5hal::i2c::BusConfig{}.setPinSda(PIN_SDA).setPinScl(PIN_SCL);

    switch (SELECTION) {
        case Selection::Portable: {
            // Use the provider selected when compiling M5HAL (normally Arduino on Arduino-ESP32).
            // -DM5HAL_CONFIG_VARIANT_I2C=LHAL_V2_VARIANT_ID_FRAMEWORK_SOFTWARE
            // selects software for portable acquisition and changes which native
            // policies are offered. Logical allocation and direct construction
            // can still use the ESP-IDF controller.
            auto bus = hal.I2C.acquire(cfg);
            if (!bus.has_value()) {
                reportFailure(bus.error());
                return;
            }
            reportAcquired(bus.value());
            return;
        }
        case Selection::LogicalSoftware:
        case Selection::LogicalHardware: {
            // Select per bus. software() keeps bit-bang. requireHardware()
            // needs an ESP-IDF controller and can fail at commit.
            auto intent =
                SELECTION == Selection::LogicalSoftware ? m5hal::i2c::software() : m5hal::i2c::requireHardware();
            auto logical = m5hal::i2c::LogicalBusConfig{}.setPinSda(PIN_SDA).setPinScl(PIN_SCL).setIntent(intent);
            auto bus     = hal.I2C.acquire(logical);
            if (!bus.has_value()) {
                reportFailure(bus.error());
                return;
            }
            auto committed = hal.I2C.commitBuses(m5hal::bus::WaitFor::ms(1000));
            if (!committed.has_value()) {
                reportFailure(committed.error());
                return;
            }
            reportAcquired(bus.value());
            return;
        }
        case Selection::BorrowedWire: {
#if defined(ARDUINO_ARCH_ESP32) && LHAL_V2_SELECTED_VARIANT_I2C == LHAL_V2_VARIANT_ID_FRAMEWORK_ARDUINO
            // The Arduino provider uses this Wire object. The sketch starts and owns it.
            if (!Wire.begin(PIN_SDA, PIN_SCL)) {
                reportFailure(m5hal::error::error_t::IO_ERROR);
                return;
            }
            auto bus = hal.I2C.acquire(cfg, m5hal::native::borrowed(Wire));
            if (!bus.has_value()) {
                reportFailure(bus.error());
                return;
            }
            reportAcquired(bus.value());
#else
            reportFailure(m5hal::error::error_t::UNSUPPORTED);
#endif
            return;
        }
        case Selection::DirectEspIdf: {
#if defined(ESP_PLATFORM) && LHAL_ESPIDF_I2C_HAS_MASTER
            // Create the ESP-IDF hardware implementation directly.
            std::unique_ptr<m5hal::i2c::Bus_espidf> bus{new m5hal::i2c::Bus_espidf()};
            auto initialized = bus->init(cfg);
            reportDirect(std::move(bus), initialized);
#else
            reportFailure(m5hal::error::error_t::UNSUPPORTED);
#endif
            return;
        }
        case Selection::DirectSoftware: {
            // Create the bit-bang implementation directly and supply its GPIO/runtime resources.
            std::unique_ptr<m5hal::i2c::Bus_software> bus{new m5hal::i2c::Bus_software()};
            bus->bindLocalResources(hal.resourceDomain().localResources());
            auto initialized = bus->init(cfg);
            reportDirect(std::move(bus), initialized);
            return;
        }
    }
}

void loop()
{
    m5hal::runtime::delayMs(1000);
}

#if !defined(ARDUINO) && defined(ESP_PLATFORM)
extern "C" {
void loopTask(void*)
{
    setup();
    for (;;) {
        loop();
    }
}

void app_main()
{
    constexpr auto loop_core = portNUM_PROCESSORS > 1 ? 1 : 0;
    if (xTaskCreatePinnedToCore(loopTask, "loopTask", 8192, nullptr, 1, nullptr, loop_core) != pdPASS) {
        (void)m5hal::console::begin();
        reportFailure(m5hal::error::error_t::OUT_OF_RESOURCE);
    }
}
}
#elif LHAL_FRAMEWORK_HAS_POSIX
int main()
{
    setup();
    for (;;) {
        loop();
    }
}
#endif
