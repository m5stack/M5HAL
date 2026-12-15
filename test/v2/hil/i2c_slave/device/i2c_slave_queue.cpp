// SPDX-License-Identifier: MIT
//
// Two-board HIL device for the queue-driven public I2C slave API.
//
// CoreS3 (this file): SDA=GPIO2, SCL=GPIO1, address 0x42.
// Core2 master:       SDA=GPIO32, SCL=GPIO33.
//
// The companion independent ESP-IDF master performs three phases. In phases 1
// and 2 this device preloads TX before beginAccess(), accepts several distinct
// master writes, stops acceptance with a finite endAccess(), and validates the
// concatenated RX bytes only after Access has ended. Between phases the bus is
// closed and initialized again while the same caller-owned queues and
// SlaveAccessor are reused.
//
// phase3 is the boundary-crossing phase: it streams kStreamLen bytes from the
// master in ONE write transaction -- larger than BOTH the 32-byte hardware FIFO
// and the 64-byte queue storage -- so it is the on-wire counterpart of the native
// "queue capacity bounds the unread backlog, not the transaction" test, and
// exercises what phases 1/2 structurally cannot: ring wrap and draining while the
// transaction is still on the wire. It is RX-only by default; an opt-in mixed
// direction mode also preloads one queue-sized TX read before the long write,
// while a separate opt-in mode streams a 256-byte TX read by refilling the
// queue from the application loop.

#include <M5HAL_v2.hpp>

#include <driver/gpio.h>
#include <esp_log.h>

#include <cstring>

#ifndef LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION
#define LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION 0
#endif
#ifndef LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING
#define LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING 0
#endif
#ifndef LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE
#define LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE 0
#endif
#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION + LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING + \
        LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE >                                              \
    1
#error "queue fixture opt-in modes are mutually exclusive"
#endif

namespace m5hal = m5::hal::v2;

namespace {

constexpr int kPinSda            = 2;
constexpr int kPinScl            = 1;
constexpr uint8_t kAddress       = 0x42;
constexpr uint8_t kFillByte      = 0xE7;
constexpr uint32_t kEndTimeout   = 1000;
constexpr uint32_t kPhaseTimeout = 120000;

constexpr uint8_t kPhase1Tx[] = {
    0x31, 0xA2, 0x13, 0xC4, 0x55, 0xE6, 0x77, 0x08, 0x99, 0x2A, 0xBB, 0x4C, 0xDD, 0x6E, 0xFF, 0x80, 0x11, 0x92,
};
constexpr uint8_t kPhase1Rx[] = {
    0x41, 0x12, 0xE3, 0xB4, 0x85, 0x56, 0x27, 0xF8, 0xC9, 0x9A, 0x6B, 0x3C, 0x0D, 0xDE, 0xAF,
};

constexpr uint8_t kPhase2Tx[] = {
    0xD1, 0x42, 0xB3, 0x24, 0x95, 0x06, 0xF7, 0x68, 0xC9, 0x3A, 0xAB,
};
constexpr uint8_t kPhase2Rx[] = {
    0x72, 0xE3, 0x54, 0xC5, 0x36, 0xA7, 0x18, 0x89, 0xFA,
};

// phase3 (streaming). The two directions cross the boundary differently because
// the backend is not symmetric (measured on this rig; contract =
// spec/design/slave_queue.md §queue容量を超えるstreaming):
//   * RX takes the whole kStreamLen in ONE transaction: 4x the queue storage and
//     8x the hardware FIFO, so the ring wraps three times and a preload-then-drain
//     shape cannot serve it. The consumer drains while it is still on the wire and
//     every byte survives.
//   * Streaming TX past the queue is not part of the default phase. A separate
//     opt-in mode drives one 256-byte read while this application refills the
//     64-byte TX queue. The mixed-direction mode instead preloads exactly one
//     queue and combines its read with the long write in the same Access.
constexpr size_t kQueueBytes = 64;
constexpr size_t kStreamLen  = 256;
// Without a tail reserve, 64 caller bytes plus 128 bridge bytes leave a
// three-byte STOP tail that the old backend dropped. With the reserve, the
// bridge stops normal drains at 96 bytes and holds the next 32 in hardware
// until the paused consumer resumes.
constexpr size_t kRxBackpressureLen = kQueueBytes + 128 + 3;
// Work in FIFO-sized bites so a single loop pass can neither hold the whole
// payload nor line up with the queue capacity.
constexpr size_t kStreamChunk = 32;
// The activity seam's safety timeout. A wake arrives from the RX/TX/STOP ISR, so
// this bounds only the "wake was missed" case -- it must still be at least one
// FreeRTOS tick, or the wait returns immediately and the loop becomes a busy
// spin that starves IDLE0 and triggers periodic task-watchdog diagnostics.
constexpr uint32_t kActivityWaitMs = 10;
// The streaming phase's own budget. The transfer is only a handful of ms of
// wire, so a short budget keeps a stalled run diagnosable instead of making the
// operator wait out the acceptance-phase budget.
constexpr uint32_t kStreamTimeout = 15000;

// The RX permutation covers all 256 byte values once, so a dropped, duplicated
// or reordered byte is caught positionally instead of only by count.
#if !LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING
uint8_t streamRxByte(size_t index)
{
    return static_cast<uint8_t>(index * 11 + 3);
}
#endif

#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION || LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING
uint8_t streamTxByte(size_t index)
{
    // The odd multiplier permutes all 256 byte values exactly once. Exact
    // positional comparison catches any half swap/drop/duplicate; the device
    // underrun counter distinguishes the one legitimate 0xE7 payload byte
    // from configured fill.
    return static_cast<uint8_t>(index * 13 + 7);
}
#endif

m5hal::i2c::SlaveBus_espidf slave_bus;
m5hal::slave::StaticSlaveQueueStorage<kQueueBytes, kQueueBytes, 0, 0> queue_storage;
m5hal::i2c::StaticI2cSegmentStorage<0> segment_storage;
m5hal::i2c::SlaveAccessConfig access_config;
m5hal::i2c::SlaveAccessor slave_accessor{slave_bus, queue_storage.tx(), queue_storage.rx(), segment_storage.storage(),
                                         access_config};

m5hal::i2c::SlaveBusConfig makeBusConfig()
{
    m5hal::i2c::SlaveBusConfig config;
    config.pin_sda     = kPinSda;
    config.pin_scl     = kPinScl;
    config.address     = kAddress;
    config.tx_underrun = m5hal::i2c::TxUnderrunPolicy::fill(kFillByte);
    return config;
}

#if !LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING && !LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE
bool awaitRx(size_t expected, uint32_t timeout_ms)
{
    const uint32_t started = m5hal::runtime::millis();
    while (slave_accessor.readable() < expected) {
        if (m5hal::runtime::millis() - started >= timeout_ms) {
            ESP_LOGE("i2c_queue", "RX timeout: have=%u expected=%u", static_cast<unsigned>(slave_accessor.readable()),
                     static_cast<unsigned>(expected));
            return false;
        }
        m5hal::runtime::delayMs(1);
    }
    return true;
}

bool drainAndVerify(const uint8_t* expected, size_t size)
{
    uint8_t received[64] = {};
    auto read            = slave_accessor.read({received, size});
    if (!read.has_value() || *read != size) {
        ESP_LOGE("i2c_queue", "post-Access drain failed: read=%d err=%d expected=%u",
                 read.has_value() ? static_cast<int>(*read) : -1, read.has_value() ? 0 : static_cast<int>(read.error()),
                 static_cast<unsigned>(size));
        return false;
    }
    if (std::memcmp(received, expected, size) != 0) {
        for (size_t i = 0; i < size; ++i) {
            if (received[i] != expected[i]) {
                ESP_LOGE("i2c_queue", "RX mismatch at %u: got=0x%02X expected=0x%02X", static_cast<unsigned>(i),
                         received[i], expected[i]);
                break;
            }
        }
        return false;
    }
    if (slave_accessor.readable() != 0) {
        ESP_LOGE("i2c_queue", "unexpected RX suffix: %u bytes", static_cast<unsigned>(slave_accessor.readable()));
        return false;
    }
    return true;
}

bool runPhase(unsigned phase, const uint8_t* tx, size_t tx_size, const uint8_t* expected_rx, size_t rx_size)
{
    auto preloaded = slave_accessor.write({tx, tx_size});
    if (!preloaded.has_value() || *preloaded != tx_size) {
        ESP_LOGE("i2c_queue", "phase %u TX preload failed (err=%d count=%d)", phase,
                 preloaded.has_value() ? 0 : static_cast<int>(preloaded.error()),
                 preloaded.has_value() ? static_cast<int>(*preloaded) : -1);
        return false;
    }

    auto begun = slave_accessor.startListening();
    if (!begun.has_value()) {
        ESP_LOGE("i2c_queue", "phase %u beginAccess failed (err=%d)", phase, static_cast<int>(begun.error()));
        return false;
    }
    ESP_LOGI("i2c_queue", "phase %u accepting: tx=%u rx=%u", phase, static_cast<unsigned>(tx_size),
             static_cast<unsigned>(rx_size));

    if (!awaitRx(rx_size, kPhaseTimeout)) {
        (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
        return false;
    }

    // endAccess fences new address matches and waits only up to this explicit
    // finite budget for the final already-accepted write to reach STOP.
    const uint32_t end_started = m5hal::runtime::millis();
    auto ended                 = slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
    const uint32_t end_elapsed = m5hal::runtime::millis() - end_started;
    if (!ended.completed()) {
        ESP_LOGE("i2c_queue", "phase %u endAccess failed after %lu ms (err=%d)", phase,
                 static_cast<unsigned long>(end_elapsed),
                 static_cast<int>(
                     m5::hal::v2::bus::detail::resultError(ended.operation(), ended.ending(), ended.endingError())));
        return false;
    }
    if (end_elapsed > kEndTimeout + 50) {
        ESP_LOGE("i2c_queue", "phase %u endAccess exceeded finite budget: %lu ms", phase,
                 static_cast<unsigned long>(end_elapsed));
        return false;
    }
    if (!drainAndVerify(expected_rx, rx_size)) {
        return false;
    }

    ESP_LOGI("i2c_queue", "phase %u PASS: endAccess=%lu ms", phase, static_cast<unsigned long>(end_elapsed));
    return true;
}
#endif

// Drain and verify RX positionally as it arrives. The payload never fits the
// queue, so verification cannot be deferred to after Access like phases 1/2.
#if !LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING && !LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE
bool drainStreamRx(size_t& verified)
{
    while (verified < kStreamLen) {
        uint8_t chunk[kStreamChunk];
        size_t want = kStreamLen - verified;
        if (want > kStreamChunk) {
            want = kStreamChunk;
        }
        auto read = slave_accessor.read({chunk, want});
        if (!read.has_value()) {
            if (read.error() == m5hal::error::error_t::WOULD_BLOCK) {
                return true;
            }
            ESP_LOGE("i2c_queue", "stream RX drain failed at %u (err=%d)", static_cast<unsigned>(verified),
                     static_cast<int>(read.error()));
            return false;
        }
        for (size_t i = 0; i < *read; ++i) {
            const uint8_t expected = streamRxByte(verified + i);
            if (chunk[i] != expected) {
                ESP_LOGE("i2c_queue", "stream RX mismatch at %u: got=0x%02X expected=0x%02X",
                         static_cast<unsigned>(verified + i), chunk[i], expected);
                return false;
            }
        }
        verified += *read;
        if (*read < want) {
            return true;
        }
    }
    return true;
}
#endif

#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING
bool refillStreamTx(size_t& enqueued)
{
    const size_t remaining = kStreamLen - enqueued;
    const size_t writable  = slave_accessor.writable();
    size_t count           = remaining < writable ? remaining : writable;
    if (count > kStreamChunk) {
        count = kStreamChunk;
    }
    if (count == 0) {
        return true;
    }

    uint8_t chunk[kStreamChunk];
    for (size_t i = 0; i < count; ++i) {
        chunk[i] = streamTxByte(enqueued + i);
    }
    auto written = slave_accessor.write({chunk, count});
    if (!written.has_value()) {
        if (written.error() == m5hal::error::error_t::WOULD_BLOCK) {
            return true;
        }
        ESP_LOGE("i2c_queue", "stream TX refill failed at %u (err=%d)", static_cast<unsigned>(enqueued),
                 static_cast<int>(written.error()));
        return false;
    }
    if (*written == 0 || *written > count) {
        ESP_LOGE("i2c_queue", "stream TX refill returned invalid count=%u requested=%u",
                 static_cast<unsigned>(*written), static_cast<unsigned>(count));
        return false;
    }
    enqueued += *written;
    return true;
}

bool runTxStreamPhase()
{
    ESP_LOGI("i2c_queue", "phase3 TX-stream entry: readable=%u tx_unsent=%u",
             static_cast<unsigned>(slave_accessor.readable()),
             static_cast<unsigned>(kQueueBytes - slave_accessor.writable()));
    if (!slave_accessor.clearTx().has_value() || !slave_accessor.clearRx().has_value()) {
        ESP_LOGE("i2c_queue", "phase3 TX-stream queue clear failed");
        return false;
    }
    (void)slave_accessor.clearTxStatus();
    (void)slave_accessor.clearRxStatus();

    size_t tx_enqueued = 0;
    while (tx_enqueued < kQueueBytes) {
        const size_t before = tx_enqueued;
        if (!refillStreamTx(tx_enqueued)) {
            return false;
        }
        if (tx_enqueued == before) {
            ESP_LOGE("i2c_queue", "phase3 TX-stream initial preload stalled at %u", static_cast<unsigned>(tx_enqueued));
            return false;
        }
    }

    auto begun = slave_accessor.startListening();
    if (!begun.has_value()) {
        ESP_LOGE("i2c_queue", "phase3 TX-stream beginAccess failed (err=%d)", static_cast<int>(begun.error()));
        return false;
    }
    ESP_LOGI("i2c_queue", "phase3 TX streaming: tx=%u in one transaction (queue=%u fifo=32)",
             static_cast<unsigned>(kStreamLen), static_cast<unsigned>(kQueueBytes));

    const uint32_t started   = m5hal::runtime::millis();
    uint32_t first_refill_ms = 0;
    size_t activity_wakes    = 0;
    size_t activity_timeouts = 0;
    while (tx_enqueued < kStreamLen) {
        const size_t before = tx_enqueued;
        if (!refillStreamTx(tx_enqueued)) {
            (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
            return false;
        }
        if (tx_enqueued != before && first_refill_ms == 0) {
            first_refill_ms = m5hal::runtime::millis() - started;
        }
        if (m5hal::runtime::millis() - started >= kStreamTimeout) {
            const auto tx_at_timeout = slave_accessor.txStatus();
            ESP_LOGE("i2c_queue", "phase3 TX-stream timeout: enqueued=%u underrun=%lu residual=%u",
                     static_cast<unsigned>(tx_enqueued), static_cast<unsigned long>(tx_at_timeout.underrun_count),
                     static_cast<unsigned>(kQueueBytes - slave_accessor.writable()));
            (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
            return false;
        }
        if (tx_enqueued == before) {
            auto woken = slave_accessor.waitForActivity(m5::hal::v2::bus::WaitFor::ms(kActivityWaitMs));
            if (woken.has_value() && *woken) {
                ++activity_wakes;
            } else {
                ++activity_timeouts;
            }
        }
    }

    // All payload bytes have entered the caller-owned queue. Wait for the
    // single read transaction to reach STOP before fencing the Access.
    for (int quiet = 0, guard = 0; quiet < 2 && guard < 20; ++guard) {
        auto woken = slave_accessor.waitForActivity(m5::hal::v2::bus::WaitFor::ms(kActivityWaitMs));
        quiet      = (woken.has_value() && *woken) ? 0 : quiet + 1;
    }

    auto ended = slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
    if (!ended.completed()) {
        ESP_LOGE("i2c_queue", "phase3 TX-stream endAccess failed (err=%d)",
                 static_cast<int>(
                     m5::hal::v2::bus::detail::resultError(ended.operation(), ended.ending(), ended.endingError())));
        return false;
    }

    const auto tx_status  = slave_accessor.txStatus();
    const auto rx_status  = slave_accessor.rxStatus();
    const size_t residual = kQueueBytes - slave_accessor.writable();
    ESP_LOGI("i2c_queue",
             "phase3 TX-stream counters: enqueued=%u underrun=%lu residual=%u rx_dropped=%lu first_refill=%lu ms "
             "wakes=%u timeouts=%u",
             static_cast<unsigned>(tx_enqueued), static_cast<unsigned long>(tx_status.underrun_count),
             static_cast<unsigned>(residual), static_cast<unsigned long>(rx_status.dropped_bytes),
             static_cast<unsigned long>(first_refill_ms), static_cast<unsigned>(activity_wakes),
             static_cast<unsigned>(activity_timeouts));

    bool pass = true;
    if (tx_enqueued != kStreamLen) {
        ESP_LOGE("i2c_queue", "phase3 TX-stream incomplete enqueue: %u", static_cast<unsigned>(tx_enqueued));
        pass = false;
    }
    if (tx_status.underrun_count != 0) {
        ESP_LOGE("i2c_queue", "phase3 TX-stream underrun: %lu", static_cast<unsigned long>(tx_status.underrun_count));
        pass = false;
    }
    if (residual > 1) {
        ESP_LOGE("i2c_queue", "phase3 TX-stream left %u queued bytes (maximum is 1)", static_cast<unsigned>(residual));
        pass = false;
    }
    if (rx_status.dropped_bytes != 0 || slave_accessor.readable() != 0) {
        ESP_LOGE("i2c_queue", "phase3 TX-stream unexpected RX: dropped=%lu readable=%u",
                 static_cast<unsigned long>(rx_status.dropped_bytes), static_cast<unsigned>(slave_accessor.readable()));
        pass = false;
    }
    if (pass) {
        ESP_LOGI("i2c_queue", "phase3 TX-stream PASS");
    }
    return pass;
}
#endif

// phase3: receive kStreamLen bytes in one transaction while this loop drains
// and verifies the RX queue before it fills.
#if !LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING && !LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE
bool runStreamPhase()
{
    // Start from a known state so the phase measures itself. Phases 1/2 can leave
    // an unsent TX byte per read transaction behind (the ledger cannot prove the
    // last prefetched byte left the shifter, so it conservatively returns it as
    // unclocked -- see detail/slave_tx_ledger.hpp), and their Fill underruns are
    // deliberate.
    ESP_LOGI("i2c_queue", "phase3 entry state: readable=%u tx_unsent=%u",
             static_cast<unsigned>(slave_accessor.readable()),
             static_cast<unsigned>(kQueueBytes - slave_accessor.writable()));
    if (!slave_accessor.clearTx().has_value() || !slave_accessor.clearRx().has_value()) {
        ESP_LOGE("i2c_queue", "phase3 queue clear failed");
        return false;
    }
    (void)slave_accessor.clearTxStatus();
    (void)slave_accessor.clearRxStatus();

#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION
    uint8_t tx_preload[kQueueBytes];
    for (size_t i = 0; i < kQueueBytes; ++i) {
        tx_preload[i] = streamTxByte(i);
    }
    auto preloaded = slave_accessor.write({tx_preload, sizeof(tx_preload)});
    if (!preloaded.has_value() || *preloaded != sizeof(tx_preload)) {
        ESP_LOGE("i2c_queue", "mixed-direction TX preload failed (err=%d count=%d)",
                 preloaded.has_value() ? 0 : static_cast<int>(preloaded.error()),
                 preloaded.has_value() ? static_cast<int>(*preloaded) : -1);
        return false;
    }
#endif

    size_t rx_verified = 0;
    auto begun         = slave_accessor.startListening();
    if (!begun.has_value()) {
        ESP_LOGE("i2c_queue", "phase3 beginAccess failed (err=%d)", static_cast<int>(begun.error()));
        return false;
    }
#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION
    ESP_LOGI("i2c_queue", "phase3 mixed-direction: tx=%u then rx=%u (queue=%u fifo=32)",
             static_cast<unsigned>(kQueueBytes), static_cast<unsigned>(kStreamLen), static_cast<unsigned>(kQueueBytes));
#else
    ESP_LOGI("i2c_queue", "phase3 streaming: rx=%u in one transaction (queue=%u fifo=32)",
             static_cast<unsigned>(kStreamLen), static_cast<unsigned>(kQueueBytes));
#endif

    const uint32_t started = m5hal::runtime::millis();
    for (;;) {
        if (!drainStreamRx(rx_verified)) {
            (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
            return false;
        }
        if (rx_verified >= kStreamLen) {
            break;
        }
        if (m5hal::runtime::millis() - started >= kStreamTimeout) {
            const auto tx_at_timeout = slave_accessor.txStatus();
            const auto rx_at_timeout = slave_accessor.rxStatus();
            ESP_LOGE(
                "i2c_queue", "phase3 timeout: rx_verified=%u tx_underrun=%lu rx_dropped=%lu writable=%u readable=%u",
                static_cast<unsigned>(rx_verified), static_cast<unsigned long>(tx_at_timeout.underrun_count),
                static_cast<unsigned long>(rx_at_timeout.dropped_bytes),
                static_cast<unsigned>(slave_accessor.writable()), static_cast<unsigned>(slave_accessor.readable()));
            (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
            return false;
        }
        // Park on the backend's activity seam rather than sleeping a fixed poll
        // interval: at 400 kHz a wire byte is ~23 us, so a 1 ms poll would let
        // ~44 bytes pass per pass -- most of the 64-byte queue on one nap.
        (void)slave_accessor.waitForActivity(m5::hal::v2::bus::WaitFor::ms(kActivityWaitMs));
    }

    // The last RX byte reaching the consumer is not the same event as the wire
    // frame that carried it reaching STOP: read() sees the byte as soon as the
    // worker replays it. Let the wire go quiet first -- two consecutive waits
    // that time out with no activity -- so endAccess is not racing the tail of a
    // 256-byte write frame.
    for (int quiet = 0, guard = 0; quiet < 2 && guard < 20; ++guard) {
        auto woken = slave_accessor.waitForActivity(m5::hal::v2::bus::WaitFor::ms(kActivityWaitMs));
        quiet      = (woken.has_value() && *woken) ? 0 : quiet + 1;
    }

    auto ended = slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
    if (!ended.completed()) {
        const auto tx_at_fail = slave_accessor.txStatus();
        const auto rx_at_fail = slave_accessor.rxStatus();
        ESP_LOGE("i2c_queue", "phase3 endAccess failed (err=%d) tx_underrun=%lu rx_dropped=%lu writable=%u readable=%u",
                 static_cast<int>(
                     m5::hal::v2::bus::detail::resultError(ended.operation(), ended.ending(), ended.endingError())),
                 static_cast<unsigned long>(tx_at_fail.underrun_count),
                 static_cast<unsigned long>(rx_at_fail.dropped_bytes), static_cast<unsigned>(slave_accessor.writable()),
                 static_cast<unsigned>(slave_accessor.readable()));
        return false;
    }

    const auto tx_status = slave_accessor.txStatus();
    const auto rx_status = slave_accessor.rxStatus();
    ESP_LOGI("i2c_queue", "phase3 counters: tx_underrun=%lu rx_dropped=%lu writable=%u residual_readable=%u",
             static_cast<unsigned long>(tx_status.underrun_count), static_cast<unsigned long>(rx_status.dropped_bytes),
             static_cast<unsigned>(slave_accessor.writable()), static_cast<unsigned>(slave_accessor.readable()));
    bool pass = true;
#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_MIXED_DIRECTION
    if (tx_status.underrun_count != 0) {
        ESP_LOGE("i2c_queue", "phase3 mixed read underrun: %lu", static_cast<unsigned long>(tx_status.underrun_count));
        pass = false;
    }
    if (slave_accessor.writable() != kQueueBytes) {
        ESP_LOGE("i2c_queue", "phase3 mixed read left %u queued TX bytes",
                 static_cast<unsigned>(kQueueBytes - slave_accessor.writable()));
        pass = false;
    }
#endif
    if (rx_status.dropped_bytes != 0) {
        // LL holds the wire mid-transaction (SlaveRxBackPressure) and this loop
        // drains on every wake, so nothing may be dropped here.
        ESP_LOGE("i2c_queue", "phase3 RX dropped %lu bytes despite back-pressure",
                 static_cast<unsigned long>(rx_status.dropped_bytes));
        pass = false;
    }
    if (slave_accessor.readable() != 0) {
        ESP_LOGE("i2c_queue", "phase3 unexpected RX suffix: %u bytes",
                 static_cast<unsigned>(slave_accessor.readable()));
        pass = false;
    }
    if (pass) {
        ESP_LOGI("i2c_queue", "phase3 PASS");
    }
    return pass;
}
#endif

#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE
bool awaitSclHeldLow(uint32_t timeout_us)
{
    const uint32_t started = m5hal::runtime::micros();
    uint32_t low_started   = 0;
    unsigned low_samples   = 0;
    while (m5hal::runtime::micros() - started < timeout_us) {
        const uint32_t now = m5hal::runtime::micros();
        if (::gpio_get_level(static_cast<gpio_num_t>(kPinScl)) == 0) {
            if (low_samples++ == 0) low_started = now;
            // Sample off the 400 kHz period. Normal SCL toggling resets this
            // sequence; a genuine stretch remains low across every sample.
            if (low_samples >= 32 && now - low_started >= 100) return true;
        } else {
            low_samples = 0;
        }
        m5hal::runtime::delayUs(3);
    }
    return false;
}

bool awaitRxBackpressureHold(uint32_t timeout_us)
{
    const uint32_t started = m5hal::runtime::micros();
    while (m5hal::runtime::micros() - started < timeout_us) {
        if (slave_bus.testRxBackpressureHeld()) {
            // Attribute the pause to the backend state first, then correlate it
            // with the physical wire. SCL-low alone could be a master pause.
            return awaitSclHeldLow(1000);
        }
        m5hal::runtime::delayUs(10);
    }
    return false;
}

bool runRxBackpressurePhase()
{
    if (!slave_accessor.clearTx().has_value() || !slave_accessor.clearRx().has_value()) {
        ESP_LOGE("i2c_queue", "RX-backpressure queue clear failed");
        return false;
    }
    (void)slave_accessor.clearTxStatus();
    (void)slave_accessor.clearRxStatus();

    auto begun = slave_accessor.startListening();
    if (!begun.has_value()) {
        ESP_LOGE("i2c_queue", "RX-backpressure beginAccess failed (err=%d)", static_cast<int>(begun.error()));
        return false;
    }
    ESP_LOGI("i2c_queue", "RX-backpressure accepting: rx=%u queue=%u bridge=128 fifo=32",
             static_cast<unsigned>(kRxBackpressureLen), static_cast<unsigned>(kQueueBytes));

    // Keep the caller queue full until the backend physically holds SCL at the
    // tail reserve. This handshake proves the intended saturation point rather
    // than inferring it from a fixed delay.
    const uint32_t started = m5hal::runtime::millis();
    while (slave_accessor.readable() < kQueueBytes) {
        if (m5hal::runtime::millis() - started >= kStreamTimeout) {
            ESP_LOGE("i2c_queue", "RX-backpressure caller queue did not fill: readable=%u",
                     static_cast<unsigned>(slave_accessor.readable()));
            (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
            return false;
        }
        (void)slave_accessor.waitForActivity(m5::hal::v2::bus::WaitFor::ms(kActivityWaitMs));
    }
    if (!awaitRxBackpressureHold(10000)) {
        ESP_LOGE("i2c_queue", "RX-backpressure backend/SCL hold was not observed");
        (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
        return false;
    }
    ESP_LOGI("i2c_queue", "RX-backpressure hold observed");

    size_t verified = 0;
    while (verified < kRxBackpressureLen) {
        uint8_t chunk[kStreamChunk];
        const size_t remaining = kRxBackpressureLen - verified;
        const size_t want      = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
        auto read              = slave_accessor.read({chunk, want});
        if (!read.has_value()) {
            if (read.error() != m5hal::error::error_t::WOULD_BLOCK) {
                ESP_LOGE("i2c_queue", "RX-backpressure drain failed at %u (err=%d)", static_cast<unsigned>(verified),
                         static_cast<int>(read.error()));
                (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
                return false;
            }
        } else {
            for (size_t i = 0; i < *read; ++i) {
                const uint8_t expected = streamRxByte(verified + i);
                if (chunk[i] != expected) {
                    ESP_LOGE("i2c_queue", "RX-backpressure mismatch at %u: got=0x%02X expected=0x%02X",
                             static_cast<unsigned>(verified + i), chunk[i], expected);
                    (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
                    return false;
                }
            }
            verified += *read;
        }
        if (m5hal::runtime::millis() - started >= kStreamTimeout) {
            const auto status = slave_accessor.rxStatus();
            ESP_LOGE("i2c_queue", "RX-backpressure timeout: verified=%u readable=%u dropped=%lu",
                     static_cast<unsigned>(verified), static_cast<unsigned>(slave_accessor.readable()),
                     static_cast<unsigned long>(status.dropped_bytes));
            (void)slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
            return false;
        }
        if (!read.has_value() || *read == 0) {
            (void)slave_accessor.waitForActivity(m5::hal::v2::bus::WaitFor::ms(kActivityWaitMs));
        }
    }

    for (int quiet = 0, guard = 0; quiet < 2 && guard < 20; ++guard) {
        auto woken = slave_accessor.waitForActivity(m5::hal::v2::bus::WaitFor::ms(kActivityWaitMs));
        quiet      = (woken.has_value() && *woken) ? 0 : quiet + 1;
    }

    auto ended = slave_accessor.stopListening(m5::hal::v2::bus::WaitFor::ms(kEndTimeout));
    if (!ended.completed()) {
        ESP_LOGE("i2c_queue", "RX-backpressure endAccess failed (err=%d)",
                 static_cast<int>(
                     m5::hal::v2::bus::detail::resultError(ended.operation(), ended.ending(), ended.endingError())));
        return false;
    }
    const auto status = slave_accessor.rxStatus();
    if (verified != kRxBackpressureLen || status.dropped_bytes != 0 || slave_accessor.readable() != 0) {
        ESP_LOGE("i2c_queue", "RX-backpressure counters: verified=%u dropped=%lu residual=%u",
                 static_cast<unsigned>(verified), static_cast<unsigned long>(status.dropped_bytes),
                 static_cast<unsigned>(slave_accessor.readable()));
        return false;
    }
    ESP_LOGI("i2c_queue", "RX-backpressure PASS: verified=%u dropped=0", static_cast<unsigned>(verified));
    return true;
}
#endif

[[noreturn]] void finish(bool pass)
{
    for (;;) {
        ESP_LOGI("i2c_queue", "RESULT: %s", pass ? "PASS" : "FAIL");
        m5hal::runtime::delayMs(5000);
    }
}

}  // namespace

extern "C" void app_main(void)
{
    ESP_LOGI("i2c_queue", "queued slave fixture: addr=0x%02X SDA=%d SCL=%d fill=0x%02X", kAddress, kPinSda, kPinScl,
             kFillByte);

    // The directly built slave bus resolves its pins through M5_Hal.
    auto hal_begun = m5hal::M5_Hal.begin();
    if (!hal_begun.has_value()) {
        ESP_LOGE("i2c_queue", "M5_Hal.begin failed error=%d", static_cast<int>(hal_begun.error()));
        return;
    }

    const auto bus_config = makeBusConfig();
#if LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_RX_BACKPRESSURE
    auto initialized = slave_bus.init(bus_config);
    if (!initialized.has_value()) {
        ESP_LOGE("i2c_queue", "RX-backpressure init failed (err=%d)", static_cast<int>(initialized.error()));
        finish(false);
    }
    if (!runRxBackpressurePhase()) {
        (void)slave_bus.close();
        finish(false);
    }
    auto closed = slave_bus.close();
    if (!closed.has_value()) {
        ESP_LOGE("i2c_queue", "RX-backpressure close failed (err=%d)", static_cast<int>(closed.error()));
        finish(false);
    }
    finish(true);
#elif LHAL_TEST_ESPIDF_I2C_SLAVE_QUEUE_TX_STREAMING
    auto stream_config        = bus_config;
    stream_config.tx_underrun = m5hal::i2c::TxUnderrunPolicy::stretchThenFill(m5::hal::v2::bus::WaitFor::ms(1000));
    auto initialized          = slave_bus.init(stream_config);
    if (!initialized.has_value()) {
        ESP_LOGE("i2c_queue", "TX-stream init failed (err=%d)", static_cast<int>(initialized.error()));
        finish(false);
    }
    if (!runTxStreamPhase()) {
        (void)slave_bus.close();
        finish(false);
    }
    auto closed = slave_bus.close();
    if (!closed.has_value()) {
        ESP_LOGE("i2c_queue", "TX-stream close failed (err=%d)", static_cast<int>(closed.error()));
        finish(false);
    }
    finish(true);
#else
    auto initialized = slave_bus.init(bus_config);
    if (!initialized.has_value()) {
        ESP_LOGE("i2c_queue", "initial init failed (err=%d)", static_cast<int>(initialized.error()));
        finish(false);
    }
    if (!runPhase(1, kPhase1Tx, sizeof(kPhase1Tx), kPhase1Rx, sizeof(kPhase1Rx))) {
        (void)slave_bus.close();
        finish(false);
    }

    auto closed = slave_bus.close();
    if (!closed.has_value()) {
        ESP_LOGE("i2c_queue", "close between phases failed (err=%d)", static_cast<int>(closed.error()));
        finish(false);
    }

    // Make the inactive interval observable to the master. This is also a
    // positive proof that beginAccess does not leave the address accepted.
    m5hal::runtime::delayMs(500);

    initialized = slave_bus.init(bus_config);
    if (!initialized.has_value()) {
        ESP_LOGE("i2c_queue", "reinit failed (err=%d)", static_cast<int>(initialized.error()));
        finish(false);
    }
    if (!runPhase(2, kPhase2Tx, sizeof(kPhase2Tx), kPhase2Rx, sizeof(kPhase2Rx))) {
        (void)slave_bus.close();
        finish(false);
    }

    closed = slave_bus.close();
    if (!closed.has_value()) {
        ESP_LOGE("i2c_queue", "close before phase3 failed (err=%d)", static_cast<int>(closed.error()));
        finish(false);
    }

    // Same visible inactive interval as between phases 1 and 2, so the master
    // can synchronize on the address disappearing and coming back.
    m5hal::runtime::delayMs(500);

    initialized = slave_bus.init(bus_config);
    if (!initialized.has_value()) {
        ESP_LOGE("i2c_queue", "phase3 init failed (err=%d)", static_cast<int>(initialized.error()));
        finish(false);
    }
    if (!runStreamPhase()) {
        (void)slave_bus.close();
        finish(false);
    }

    closed = slave_bus.close();
    if (!closed.has_value()) {
        ESP_LOGE("i2c_queue", "final close failed (err=%d)", static_cast<int>(closed.error()));
        finish(false);
    }
    finish(true);
#endif
}
