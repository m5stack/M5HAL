// SPDX-License-Identifier: MIT
// Compile-only fixture: each kind can select an exact participating provider.
// The choices deliberately bypass earlier offers where the host matrix has one.
#define LHAL_CONFIG_REMOTE_VARIANT        1
#define LHAL_CONFIG_VARIANT_RUNTIME       LHAL_V2_VARIANT_ID_FRAMEWORK_STUB
#define LHAL_CONFIG_VARIANT_RUNTIME_MUTEX LHAL_V2_VARIANT_ID_FRAMEWORK_STUB
#define LHAL_CONFIG_VARIANT_RUNTIME_TASK  LHAL_V2_VARIANT_ID_FRAMEWORK_STUB
#define LHAL_CONFIG_VARIANT_RUNTIME_EVENT LHAL_V2_VARIANT_ID_FRAMEWORK_STUB
#define LHAL_CONFIG_VARIANT_GPIO          LHAL_V2_VARIANT_ID_FRAMEWORK_STUB
#define LHAL_CONFIG_VARIANT_I2C           LHAL_V2_VARIANT_ID_FRAMEWORK_SOFTWARE
#define LHAL_CONFIG_VARIANT_SPI           LHAL_V2_VARIANT_ID_FRAMEWORK_SOFTWARE
#define LHAL_CONFIG_VARIANT_I2S           LHAL_V2_VARIANT_ID_FRAMEWORK_REMOTE
#define LHAL_CONFIG_VARIANT_PDM           LHAL_V2_VARIANT_ID_FRAMEWORK_REMOTE
#define LHAL_CONFIG_VARIANT_UART          LHAL_V2_VARIANT_ID_FRAMEWORK_REMOTE
#include <M5HAL_v2.hpp>

#include <type_traits>

static_assert(LHAL_V2_SELECTED_VARIANT_RUNTIME == LHAL_V2_VARIANT_ID_FRAMEWORK_STUB);
static_assert(LHAL_V2_SELECTED_VARIANT_RUNTIME_MUTEX == LHAL_V2_VARIANT_ID_FRAMEWORK_STUB);
static_assert(LHAL_V2_SELECTED_VARIANT_RUNTIME_TASK == LHAL_V2_VARIANT_ID_FRAMEWORK_STUB);
static_assert(LHAL_V2_SELECTED_VARIANT_RUNTIME_EVENT == LHAL_V2_VARIANT_ID_FRAMEWORK_STUB);
static_assert(LHAL_V2_SELECTED_VARIANT_GPIO == LHAL_V2_VARIANT_ID_FRAMEWORK_STUB);
static_assert(LHAL_V2_SELECTED_VARIANT_I2C == LHAL_V2_VARIANT_ID_FRAMEWORK_SOFTWARE);
static_assert(LHAL_V2_SELECTED_VARIANT_SPI == LHAL_V2_VARIANT_ID_FRAMEWORK_SOFTWARE);
static_assert(LHAL_V2_SELECTED_VARIANT_I2S == LHAL_V2_VARIANT_ID_FRAMEWORK_REMOTE);
static_assert(LHAL_V2_SELECTED_VARIANT_PDM == LHAL_V2_VARIANT_ID_FRAMEWORK_REMOTE);
static_assert(LHAL_V2_SELECTED_VARIANT_UART == LHAL_V2_VARIANT_ID_FRAMEWORK_REMOTE);

static_assert(
    std::is_same<::m5::hal::v2::runtime::Mutex, ::m5::variants::v2::frameworks::stub::hal::runtime::Mutex>::value);
static_assert(
    std::is_same<::m5::hal::v2::runtime::Task, ::m5::variants::v2::frameworks::stub::hal::runtime::Task>::value);
static_assert(
    std::is_same<::m5::hal::v2::runtime::Event, ::m5::variants::v2::frameworks::stub::hal::runtime::Event>::value);
static_assert(std::is_same<::m5::hal::v2::gpio::Port, ::m5::hal::v2::gpio::Port_stub>::value);
static_assert(std::is_same<::m5::hal::v2::gpio::GPIO, ::m5::hal::v2::gpio::GPIO_stub>::value);
static_assert(std::is_same<::m5::hal::v2::i2c::BusConfig, ::m5::hal::v2::i2c::IBusConfig>::value);
static_assert(std::is_same<::m5::hal::v2::spi::BusConfig, ::m5::hal::v2::spi::IBusConfig>::value);
static_assert(std::is_same<::m5::hal::v2::i2s::BusConfig, ::m5::hal::v2::i2s::IBusConfig>::value);
static_assert(std::is_same<::m5::hal::v2::pdm::BusConfig, ::m5::hal::v2::pdm::IBusConfig>::value);
static_assert(std::is_same<::m5::hal::v2::uart::BusConfig, ::m5::hal::v2::uart::IBusConfig>::value);
