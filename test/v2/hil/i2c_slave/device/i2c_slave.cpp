// SPDX-License-Identifier: MIT
//
// HIL device firmware — I2C slave register file via the M5HAL v2 public API.
//
// Runs on a CoreS3SE (ESP32-S3) as an I2C slave at address 0x42 on SDA=2/SCL=1,
// using m5::hal::v2::i2c::SlaveBus_espidf (the LL clock-stretch backend) plus a
// SlaveRegMapAccessor. The accessor owns a 256-byte register file
// (reg_file[i] == i) with an auto-incrementing pointer and composes each read
// reply from the register file under clock stretch -- exactly the workload the
// raw-LL bench recipe validated, but driven entirely through the public M5HAL
// register-map accessor. This is the on-hardware consumer of SlaveBus_espidf +
// SlaveRegMapAccessor, so it doubles as the HIL acceptance fixture, and as the
// minimal "write an I2C slave register device with M5HAL" example: hand the
// accessor a backing array, open an Access, and let the backend's ISR
// register-map engine serve the wire (this task never touches a transaction).
//
// ESP-IDF app (NOT Arduino): the LL stretch backend needs IDF 5.x for the
// stretch-cause SoC caps and i2c_ll_* helpers, which the project's Arduino
// platform (espressif32@6.12.0 = IDF 4.4) does not ship. Built framework=espidf,
// like the raw-LL bench firmware whose recipe this backend distilled.
//
// Pair with a public verification master under this fixture, flashed onto a
// Core2 (classic ESP32, SDA=32/SCL=33). The master sweeps the
// register file in three modes -- WTR (write-then-read, repeated-START, one
// transaction), SPLIT (register write, STOP, then a separate read) and WTEST
// (multi-byte write then read-back) -- at 100/400/800 kHz, n=1..64, and prints
// OK/BAD per transaction. Acceptance = BAD=0 across the whole matrix.
//
// An optional onRead hook turns register 0xFF into a read-counter (incremented
// each time the master reads it) so the master can prove live-value semantics:
// two reads of 0xFF return different values though the backing store never
// changed. The rest of the register file keeps its static reg_file[i] == i.
//
// Wiring (2-board HIL): Core2 SDA(32) <-> CoreS3SE SDA(2); Core2 SCL(33) <->
// CoreS3SE SCL(1); common GND. Pull-ups: the master enables internal pull-ups;
// add ~2.2-4.7k externals for reliable 800 kHz.
//
// Build / flash:
//   export M5HAL_PIO_EXTRA_CONFIG=pio_envs/v2/hil.ini.cli
//   pio run -e v2_hil_i2c_slave_device_esp32s3 -t upload

#include <M5HAL_v2.hpp>

#include <esp_log.h>

namespace m5hal = m5::hal::v2;

namespace {

// Pins default to the CoreS3SE wiring; other boards override via build_flags
// (e.g. the esp32c61 env sets SDA=5/SCL=6).
#ifndef M5HAL_HIL_I2C_PIN_SDA
#define M5HAL_HIL_I2C_PIN_SDA 2
#endif
#ifndef M5HAL_HIL_I2C_PIN_SCL
#define M5HAL_HIL_I2C_PIN_SCL 1
#endif
constexpr int PIN_SDA = M5HAL_HIL_I2C_PIN_SDA;
constexpr int PIN_SCL = M5HAL_HIL_I2C_PIN_SCL;
// Slave address defaults to 0x42 (the single-slave rigs); a multi-slave shared
// bus gives each board its own address via build_flags
// (e.g. -DM5HAL_HIL_I2C_SLAVE_ADDR=0x43).
#ifndef M5HAL_HIL_I2C_SLAVE_ADDR
#define M5HAL_HIL_I2C_SLAVE_ADDR 0x42
#endif
constexpr uint8_t SLAVE_ADDR  = M5HAL_HIL_I2C_SLAVE_ADDR;  // matches the verification master
constexpr uint8_t COUNTER_REG = 0xFF;                      // reads return a live, incrementing value

m5hal::i2c::SlaveBus_espidf slave_bus;

// 256-byte register file: reg_file[i] == i, so reading register R for n bytes
// returns {R, R+1, ..., R+n-1} via the accessor's auto-incrementing pointer.
// The pointer persists across transactions so a SPLIT read (register write,
// STOP, then a pure read) resolves against the pointer set by the preceding
// write. The accessor stores write data straight into this array.
uint8_t reg_file[256];

// Live read-counter for COUNTER_REG: the accessor calls this for every byte of
// the read window; we only special-case the counter register and fall back to
// the backing store for everything else. Returning a fresh value each read is
// the differentiating point of a stretch-capable slave -- the value is produced
// just-in-time while the master is held under clock stretch.
// IRAM_ATTR: the accessor binds this hook into the backend's ISR regmap engine
// on every flavor, so it runs in interrupt context with the flash cache possibly
// disabled -- ISR-callable hooks must live in IRAM (see
// spec/design/i2c_slave.md).
uint8_t read_counter = 0;

uint8_t IRAM_ATTR onReadRegister(uint8_t reg, void* ctx)
{
    (void)ctx;
    if (reg == COUNTER_REG) {
        return read_counter++;
    }
    return reg_file[reg];
}

void initRegFile()
{
    for (int i = 0; i < 256; ++i) {
        reg_file[i] = static_cast<uint8_t>(i);
    }
    read_counter = 0;
}

}  // namespace

extern "C" void app_main(void)
{
    // Boot banner: a healthy fixture is otherwise silent, so a rig with several
    // build-flag-addressed slaves has no way to tell which address a given
    // board serves without this line (a repurposed board left an
    // address unserved and the sweep's all-NACK run read as a master bug).
    ESP_LOGI("i2c_slave", "regmap slave fixture: addr=0x%02X SDA=%d SCL=%d", SLAVE_ADDR, PIN_SDA, PIN_SCL);
    // The directly built slave bus resolves its pins through M5_Hal.
    auto hal_begun = m5hal::M5_Hal.begin();
    if (!hal_begun.has_value()) {
        ESP_LOGE("i2c_slave", "M5_Hal.begin failed error=%d", static_cast<int>(hal_begun.error()));
        return;
    }
    initRegFile();

    m5hal::i2c::SlaveBusConfig cfg;
    cfg.pin_sda = PIN_SDA;
    cfg.pin_scl = PIN_SCL;
    cfg.address = SLAVE_ADDR;
// The ISR register-map engine serves the wire on every flavor; stretch is what
// makes it lossless on the TX side, by holding the master at the read's address
// match while the ISR composes. Chips without stretch-cause support (classic
// ESP32) reject TxUnderrun::Stretch at init(), so those fall back to Fill and
// serve best-effort -- no hardware hold if the ISR is delayed, but correct data
// whenever the ISR wins the race, which the reference sweeps show it does
// through 400 kHz.
#if defined(SOC_I2C_SLAVE_CAN_GET_STRETCH_CAUSE) && SOC_I2C_SLAVE_CAN_GET_STRETCH_CAUSE
    cfg.tx_underrun = m5hal::i2c::TxUnderrunPolicy::stretchThenFill(m5::hal::v2::bus::WaitFor::ms(100), 0xFF);
#else
    cfg.tx_underrun = m5hal::i2c::TxUnderrunPolicy::fill(0xFF);
#endif

    auto init_result = slave_bus.init(cfg);
    if (!init_result.has_value()) {
        // Do not serve on a dead bus: a HIL fixture that silently never answers
        // is hard to diagnose. Surface the init error on the serial console
        // instead (also a reminder for the example's readers to check result_t).
        for (;;) {
            ESP_LOGE("i2c_slave", "SlaveBus_espidf::init failed (err=%d)", static_cast<int>(init_result.error()));
            m5hal::runtime::delayMs(1000);
        }
    }

    // The register-map accessor binds reg_file (and the onRead hook) into the
    // backend's ISR engine, which reads the register pointer, composes each read
    // reply from reg_file / onRead under stretch, and stores write data back into
    // reg_file. beginAccess() arms the address comparator and is the whole of the
    // app's per-wire work: no transaction ever passes through this task.
    m5hal::i2c::SlaveRegMapAccessor acc{slave_bus, m5hal::data::DataSpan{reg_file, sizeof(reg_file)}};
    if (!acc.setOnRead(&onReadRegister, nullptr).has_value()) {
        ESP_LOGE("i2c_slave", "setOnRead refused -- fixture would serve raw bytes, not the onRead oracle");
    }
    auto begun = acc.startListening();
    if (!begun.has_value()) {
        for (;;) {
            ESP_LOGE("i2c_slave", "beginAccess failed (err=%d) -- the address is parked, nothing will ACK",
                     static_cast<int>(begun.error()));
            m5hal::runtime::delayMs(1000);
        }
    }

#if defined(LHAL_TEST_SLAVE_REINIT_AT_MS)
    bool reinit_done = false;
#endif
    for (;;) {
#if defined(LHAL_TEST_SLAVE_REINIT_AT_MS)
        // Diag knob (opt-in): once uptime crosses LHAL_TEST_SLAVE_REINIT_AT_MS,
        // end the Access and close() + init() the slave bus exactly once, then
        // re-arm, without touching reg_file / read_counter / acc. close()
        // includes the backend's symmetric controller/bus clock teardown; init()
        // re-enables and resets the peripheral (and parks the comparator, which
        // is why the Access has to be reopened afterwards).
        // Never define this for ordinary acceptance runs.
        if (!reinit_done && m5hal::runtime::millis() > LHAL_TEST_SLAVE_REINIT_AT_MS) {
            reinit_done = true;
            ESP_LOGI("i2c_slave", "diag reinit: begin (t=%lu ms)",
                     static_cast<unsigned long>(m5hal::runtime::millis()));
            auto end_result = acc.endAccess(m5::hal::v2::bus::WaitFor::ms(1000));
            if (!end_result.has_value()) {
                ESP_LOGE("i2c_slave", "diag reinit: endAccess failed (err=%d)", static_cast<int>(end_result.error()));
            }
            auto close_result = slave_bus.close();
            if (close_result.has_value()) {
                ESP_LOGI("i2c_slave", "diag reinit: close() ok");
            } else {
                ESP_LOGE("i2c_slave", "diag reinit: close() failed (err=%d)", static_cast<int>(close_result.error()));
            }
            auto reinit_result = slave_bus.init(cfg);
            if (reinit_result.has_value()) {
                ESP_LOGI("i2c_slave", "diag reinit: init() ok");
            } else {
                ESP_LOGE("i2c_slave", "diag reinit: init() failed (err=%d)", static_cast<int>(reinit_result.error()));
            }
            // Magic byte: proof the reinit sequence actually fired, readable by
            // the master at 400 kHz (a speed that still reads cleanly even while
            // wedged) without depending on reg_file's original content. This
            // deliberately corrupts one byte of reg_file, sacrificing the
            // "register file survived reinit intact" evidence (path B) for that
            // one register -- an acceptable trade because confirming the reinit
            // fired outweighs the single-byte content-preservation check.
            reg_file[0xF0] = 0xA5;
            auto rearmed   = acc.startListening();
            if (!rearmed.has_value()) {
                ESP_LOGE("i2c_slave", "diag reinit: beginAccess failed (err=%d) -- nothing will ACK from here",
                         static_cast<int>(rearmed.error()));
            }
            ESP_LOGI("i2c_slave", "diag reinit: done");
        }
#endif
        // Nothing to drive: the ISR engine owns the wire for as long as the
        // Access is open. The delay is what keeps this task off the CPU (and the
        // idle task, hence the watchdog, fed).
        m5hal::runtime::delayMs(100);
    }
}
