// SPDX-License-Identifier: MIT
// =============================================================================
// M5HAL — HowToUseUARTEcho
//
// UART echo through the Stream adapters: everything received on RX is sent
// straight back out of TX. The whole echo path is one call —
//
//   StreamSink echo{uart_tx, DataSpan{scratch, sizeof(scratch)}};
//   uart_rx.read(echo, sizeof(scratch));
//
// `read(Sink&, len)` pushes received bytes into any Sink; `StreamSink`
// is the adapter that turns the TX accessor into such a Sink, so each
// received chunk is transmitted as soon as it is committed. The same
// adapters work for any byte transport that implements the small
// `data::StreamReader` / `data::StreamWriter` interfaces (see
// spec/design/data_io.md, "Stream adapters").
//
// Wiring: connect an external UART peer (USB-serial adapter, another
// board, ...) — peer TX -> RX=16, peer RX <- TX=17, GND shared. Type
// into the peer's terminal and the characters come back.
// Do NOT jumper TX to RX on this board: the echo would feed itself and
// loop forever.
//
// On Arduino, USB Serial is used for logs only.
// =============================================================================

#if defined(ARDUINO)
#include <Arduino.h>
#elif defined(ESP_PLATFORM)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif
#include <M5HAL_v2.hpp>

namespace m5hal = m5::hal::v2;

constexpr int PIN_UART_TX = 17;
constexpr int PIN_UART_RX = 16;

#ifndef M5HAL_EXAMPLE_UART_DEVICE
#define M5HAL_EXAMPLE_UART_DEVICE "/dev/ttyUSB0"
#endif

#ifndef M5HAL_EXAMPLE_UART_ECHO_BAUD_RATE
#define M5HAL_EXAMPLE_UART_ECHO_BAUD_RATE 115200
#endif

// An acquired bus is owned by M5_Hal; the accessors bind to it by handle.
// For ownership model details, see HowToUse/I2C and README.
m5hal::uart::AccessConfig acc_cfg{};

// Accessors constructed once, reused (preferred for frequent I/O).
m5hal::uart::TxAccessor uart_tx;
m5hal::uart::RxAccessor uart_rx;

bool uart_ready     = false;
uint32_t echo_total = 0;

static void printError(const char* label, m5hal::error::error_t error)
{
    LHAL_LOGE("app", "%s failed: %s (%d)", label, m5hal::error::toString(error), static_cast<int>(error));
}

void setup()
{
    (void)m5hal::console::begin();
    // Bind M5_Hal to this device; buses and pins are refused before this.
    auto hal_begun = m5hal::M5_Hal.begin();
    if (!hal_begun.has_value()) {
        printError("M5_Hal.begin", hal_begun.error());
        return;
    }
    m5hal::runtime::delayMs(300);
    m5hal::console::print("\n");
    m5hal::console::print("M5HAL HowToUseUARTEcho\n");
#if LHAL_FRAMEWORK_HAS_POSIX
    m5hal::console::printf("device=%s baud=%u\n", M5HAL_EXAMPLE_UART_DEVICE,
                           static_cast<unsigned>(M5HAL_EXAMPLE_UART_ECHO_BAUD_RATE));
#else
    m5hal::console::printf("TX=%d RX=%d baud=%u\n", PIN_UART_TX, PIN_UART_RX,
                           static_cast<unsigned>(M5HAL_EXAMPLE_UART_ECHO_BAUD_RATE));
#endif
    m5hal::console::print("Connect an external UART peer; its bytes are echoed back.\n");

    m5hal::uart::BusConfig bus_cfg;
#if !LHAL_FRAMEWORK_HAS_POSIX
    bus_cfg.setPinTx(PIN_UART_TX).setPinRx(PIN_UART_RX);
#endif

#if defined(ARDUINO)
    // The lending code configures the native UART before sharing it.
#if defined(ARDUINO_ARCH_ESP32)
    Serial1.begin(M5HAL_EXAMPLE_UART_ECHO_BAUD_RATE, SERIAL_8N1, PIN_UART_RX, PIN_UART_TX);
#else
    Serial1.begin(M5HAL_EXAMPLE_UART_ECHO_BAUD_RATE, SERIAL_8N1);
#endif
    auto acquired = m5hal::M5_Hal.UART.acquire(bus_cfg, m5hal::native::borrowed(Serial1));
#elif LHAL_FRAMEWORK_HAS_POSIX
    auto acquired =
        m5hal::M5_Hal.UART.acquire(bus_cfg, m5hal::native::managed(m5hal::uart::NativePath{M5HAL_EXAMPLE_UART_DEVICE}));
#else
    // Name the controller: the portable acquire(bus_cfg) uses UART0, which
    // stays with the ESP-IDF console here.
    auto acquired = m5hal::M5_Hal.UART.acquire(bus_cfg, m5hal::native::managed(m5hal::uart::NativePort{UART_NUM_1}));
#endif
    if (!acquired.has_value()) {
        printError("uart bus acquire", acquired.error());
        return;
    }
    const auto& uart_bus = acquired.value();

    acc_cfg.setBaudRate(M5HAL_EXAMPLE_UART_ECHO_BAUD_RATE)
        .setFirstByteTimeout(m5hal::bus::WaitFor::ms(20))
        .setInterByteTimeout(m5hal::bus::WaitFor::ms(5))
        .setWriteTimeout(m5hal::bus::WaitFor::ms(100));

    // Bind the reused accessors to the acquired bus once, reporting the exact
    // setup stage if the bus or configuration is rejected.
    auto tx_bind = uart_tx.bind(uart_bus);
    if (!tx_bind.has_value()) {
        printError("uart TX bind", tx_bind.error());
        return;
    }
    auto tx_config = uart_tx.setConfig(acc_cfg);
    if (!tx_config.has_value()) {
        printError("uart TX config", tx_config.error());
        return;
    }
    auto rx_bind = uart_rx.bind(uart_bus);
    if (!rx_bind.has_value()) {
        printError("uart RX bind", rx_bind.error());
        return;
    }
    auto rx_config = uart_rx.setConfig(acc_cfg);
    if (!rx_config.has_value()) {
        printError("uart RX config", rx_config.error());
        return;
    }

    uart_ready = true;
}

void loop()
{
    if (!uart_ready) {
        m5hal::runtime::delayMs(1000);
        return;
    }

    // The TX accessor implements data::StreamWriter, so StreamSink can
    // lift it into a Sink. scratch is the staging buffer the Sink lends
    // out to the receiver; each committed chunk goes out immediately.
    uint8_t scratch[64];
    m5hal::data::StreamSink echo{uart_tx, m5hal::data::DataSpan{scratch, sizeof(scratch)}};

    // RX -> TX in one call. Returns after up to sizeof(scratch) bytes,
    // or earlier when the first byte is late (first_byte_timeout) or the
    // line goes idle after receiving data (inter_byte_timeout).
    auto n = uart_rx.read(echo, sizeof(scratch));
    if (!n.has_value()) {
        printError("uart echo", n.error());
        m5hal::runtime::delayMs(100);
        return;
    }
    if (n.value() > 0) {
        echo_total += n.value();
        m5hal::console::printf("echoed %u bytes (total %lu)\n", static_cast<unsigned>(n.value()),
                               static_cast<unsigned long>(echo_total));
    }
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
        printError("xTaskCreatePinnedToCore", m5hal::error::error_t::OUT_OF_RESOURCE);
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
