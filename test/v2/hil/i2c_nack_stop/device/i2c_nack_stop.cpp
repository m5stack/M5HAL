// SPDX-License-Identifier: MIT
// I2C NACK -> STOP observation fixture (M5Stack Core BASIC, classic ESP32).
//
// Repeatedly addresses an absent 7-bit address so the target NACKs the
// address byte, then samples SDA / SCL from firmware right after the failed
// transfer returns. A logic analyzer on SDA=G21 / SCL=G22 shows whether the
// backend emitted a STOP after the NACK. The backend is chosen at build time
// (see pio_envs/v2/hil.ini.cli, v2_hil_i2c_nack_stop_*).
//
// Each cycle (period 200 ms):
//   A: write(1 byte) to the absent address          (temporary Access)
//   B: readRegister() on the absent address         (temporary Access)
//   C: ScopedAccess { write(1 byte) } + finish()    (explicit Access)
// Scenarios are separated by 20 ms of idle bus. The fixture runs kCycles
// cycles (about 10 s), prints "NACK_STOP done" and stops driving the bus, so
// it never keeps stimulating the board after the measurement window.
#include <M5HAL_v2.hpp>

#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <memory>

#if defined(ARDUINO)
#include <Arduino.h>
#endif

namespace m5hal = m5::hal::v2;

namespace {

constexpr int kPinSda          = 21;
constexpr int kPinScl          = 22;
constexpr uint16_t kAbsentAddr = 0x45;
constexpr uint32_t kFreqHz     = 100000;
constexpr uint32_t kCycles     = 50;
// A device that ACKs on Core BASIC's internal bus: the IP5306 power IC. Its
// register 0x70 is only read (same register as the HowToUse Bytecode example).
constexpr uint16_t kPresentAddr = 0x75;
constexpr uint8_t kPresentReg   = 0x70;
#if defined(ARDUINO)
constexpr uint32_t kTaskStackBytes = CONFIG_ARDUINO_LOOP_STACK_SIZE;  // setup() runs on loopTask
#else
// The ESP-IDF default main task (3584 bytes) overflowed on the first NACK
// with the gen5 backend, so the fixture runs on its own, larger task.
constexpr uint32_t kTaskStackBytes = 8192;
#endif

#ifndef M5HAL_HIL_NACK_STOP_LABEL
#define M5HAL_HIL_NACK_STOP_LABEL "unknown"
#endif

m5hal::i2c::BusHandle g_bus;
uint32_t g_cycle = 0;

void sleepMs(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

void report(const char* scenario, m5hal::error::error_t error)
{
    // Sample the lines immediately: this is what a firmware-side idle check
    // would see right after the backend returned.
    const int sda = gpio_get_level(static_cast<gpio_num_t>(kPinSda));
    const int scl = gpio_get_level(static_cast<gpio_num_t>(kPinScl));
    std::printf("cycle=%lu backend=%s scenario=%s error=%s(%d) sda=%d scl=%d\n", static_cast<unsigned long>(g_cycle),
                M5HAL_HIL_NACK_STOP_LABEL, scenario, m5hal::error::toString(error), static_cast<int>(error), sda, scl);
}

void reportEnd(const char* scenario, const m5hal::result_t<void>& ended)
{
    const int sda = gpio_get_level(static_cast<gpio_num_t>(kPinSda));
    const int scl = gpio_get_level(static_cast<gpio_num_t>(kPinScl));
    std::printf("cycle=%lu backend=%s scenario=%s end=%s sda=%d scl=%d\n", static_cast<unsigned long>(g_cycle),
                M5HAL_HIL_NACK_STOP_LABEL, scenario, (ended.has_value() ? "OK" : m5hal::error::toString(ended.error())),
                sda, scl);
}

bool setupBus()
{
    auto hal_begun = m5hal::M5_Hal.begin();
    if (!hal_begun.has_value()) {
        std::printf("M5_Hal.begin failed: %s\n", m5hal::error::toString(hal_begun.error()));
        return false;
    }
    m5hal::i2c::BusConfig bus_cfg = m5hal::i2c::BusConfig{}.setPinScl(kPinScl).setPinSda(kPinSda);
    auto acquired                 = m5hal::M5_Hal.I2C.acquire(bus_cfg);
    if (!acquired.has_value()) {
        std::printf("acquire failed: %s\n", m5hal::error::toString(acquired.error()));
        return false;
    }
    g_bus = acquired.value();
    // The bus is reachable only inside an Access; open a short one to report
    // which backend the acquire selected.
    const char* kind = "unknown";
    {
        m5hal::i2c::MasterAccessor dev{g_bus, m5hal::i2c::MasterAccessConfig{}};
        if (dev.beginAccess().has_value()) {
            kind = dev.getBus().backendKind() == m5hal::types::backend_kind_t::Hardware ? "Hardware" : "Software";
            (void)dev.endAccess();
        }
    }
    std::printf("backend=%s kind=%s\n", M5HAL_HIL_NACK_STOP_LABEL, kind);
    return true;
}

void runCycle(m5hal::i2c::MasterAccessor& dev)
{
    const uint8_t byte = 0x00;

    auto a = dev.write(&byte, 1);
    report("A_write", a.has_value() ? m5hal::error::error_t::OK : a.error());
    sleepMs(20);

    auto b = dev.readRegister8(0x00);
    report("B_readRegister", b.has_value() ? m5hal::error::error_t::OK : b.error());
    sleepMs(20);

    {
        m5hal::bus::ScopedAccess scope{dev};
        if (!scope.has_value()) {
            report("C_begin", scope.error());
        } else {
            auto c = dev.write(&byte, 1);
            report("C_write", c.has_value() ? m5hal::error::error_t::OK : c.error());
            reportEnd("C_finish", scope.finish());
        }
    }
    sleepMs(20);
}

// Stack depth of one operation, measured on a fresh task that prints nothing
// until the operation is done (printf is deep itself and would mask the
// transfer path). depth = task stack size - smallest unused amount.
constexpr uint32_t kProbeStackBytes = 8192;
struct DepthProbe {
    void (*op)();
    volatile uint32_t unused = 0;
    volatile bool done       = false;
};

void depthTask(void* arg)
{
    auto* probe = static_cast<DepthProbe*>(arg);
    probe->op();
    probe->unused = uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t);
    probe->done   = true;
    vTaskDelete(nullptr);
}

void measureDepth(const char* name, void (*op)())
{
    DepthProbe probe{op};
    xTaskCreate(depthTask, "depth", kProbeStackBytes, &probe, 5, nullptr);
    while (!probe.done) sleepMs(5);
    std::printf("STACK backend=%s log=%s op=%s depth=%lu (stack=%lu unused=%lu)\n", M5HAL_HIL_NACK_STOP_LABEL,
#if defined(M5HAL_HIL_NACK_STOP_LOG_OFF)
                "off",
#else
                "on",
#endif
                name, static_cast<unsigned long>(kProbeStackBytes - probe.unused),
                static_cast<unsigned long>(kProbeStackBytes), static_cast<unsigned long>(probe.unused));
}

m5hal::i2c::MasterAccessConfig makeConfig(uint16_t addr)
{
    m5hal::i2c::MasterAccessConfig cfg{};
    cfg.address = addr;
    cfg.freq    = kFreqHz;
    return cfg;
}

void measureAll()
{
    measureDepth("empty_task", [] {});
    measureDepth("printf", [] { std::printf("depth probe line %d %s\n", 42, "x"); });
    measureDepth("present_readRegister", [] {
        m5hal::i2c::MasterAccessor dev{g_bus, makeConfig(kPresentAddr)};
        (void)dev.readRegister8(kPresentReg);
    });
    measureDepth("absent_write", [] {
        m5hal::i2c::MasterAccessor dev{g_bus, makeConfig(kAbsentAddr)};
        const uint8_t byte = 0x00;
        (void)dev.write(&byte, 1);
    });
    measureDepth("absent_readRegister", [] {
        m5hal::i2c::MasterAccessor dev{g_bus, makeConfig(kAbsentAddr)};
        (void)dev.readRegister8(0x00);
    });
    measureDepth("absent_scoped_write_finish", [] {
        m5hal::i2c::MasterAccessor dev{g_bus, makeConfig(kAbsentAddr)};
        m5hal::bus::ScopedAccess scope{dev};
        const uint8_t byte = 0x00;
        (void)dev.write(&byte, 1);
        (void)scope.finish();
    });
}

void runForever()
{
#if defined(M5HAL_HIL_NACK_STOP_LOG_OFF)
    // Runtime level NONE: ESP_LOGx returns before formatting, so the driver's
    // error logging no longer adds its depth to the NACK path.
    esp_log_level_set("*", ESP_LOG_NONE);
#endif
    if (!setupBus()) {
        for (;;) sleepMs(1000);
    }
    m5hal::i2c::MasterAccessConfig cfg{};
    cfg.address = kAbsentAddr;
    cfg.freq    = kFreqHz;
    measureAll();
    m5hal::i2c::MasterAccessor dev{g_bus, cfg};

    {
        m5hal::i2c::MasterAccessConfig present_cfg{};
        present_cfg.address = kPresentAddr;
        present_cfg.freq    = kFreqHz;
        m5hal::i2c::MasterAccessor present{g_bus, present_cfg};
        auto value = present.readRegister8(kPresentReg);
        report("P_readRegister_present", value.has_value() ? m5hal::error::error_t::OK : value.error());
    }

    while (g_cycle < kCycles) {
        ++g_cycle;
        runCycle(dev);
        sleepMs(140);  // 200 ms period in total
    }
    // Bytes of this task's stack never touched, so the depth the transfer
    // path needs is (task stack size - this value).
    std::printf("NACK_STOP done backend=%s cycles=%lu stack_size=%lu stack_unused_min=%lu\n", M5HAL_HIL_NACK_STOP_LABEL,
                static_cast<unsigned long>(g_cycle), static_cast<unsigned long>(kTaskStackBytes),
                static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
    for (;;) sleepMs(1000);
}

}  // namespace

#if defined(ARDUINO)
void setup()
{
    Serial.begin(115200);
    delay(500);
    runForever();
}
void loop()
{
}
#else
extern "C" void app_main(void)
{
    sleepMs(500);
    xTaskCreate([](void*) { runForever(); }, "nack_stop", kTaskStackBytes, nullptr, 5, nullptr);
}
#endif
