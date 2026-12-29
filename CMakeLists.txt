cmake_minimum_required(VERSION 3.16.0)

# Hybrid manifest for both ESP-IDF component consumers and standalone builds.
#
# - When read by the ESP-IDF Component Registry / idf.py, this file is
#   evaluated with `idf_component_register` already defined, so it registers
#   M5HAL as a component.
# - When PlatformIO's espidf framework builds the repo standalone,
#   `idf_component_register` is undefined, so it acts as a project bootstrap.
#
# Upstream m5stack/M5HAL supports only the former path. We keep the project
# bootstrap path as well, because local v0/v2 development relies heavily on
# build_check + HIL fixtures via PlatformIO espidf. A non-IDF host CMake build
# is not supported.

if(COMMAND idf_component_register)
    # ESP-IDF component manifest for M5HAL.
    # Under pure ESP-IDF, v0 GPIO and v2 espidf GPIO/SPI drive pins through
    # driver/gpio.h, and v2 espidf I2C/SPI use the ESP-IDF master drivers.
    # The espidf variant public headers expose driver types for attach/native
    # handles, so the driver component dependencies must be public.
    #
    # The esp_driver_* components (gpio / i2c / spi / uart / i2s) were all split out
    # of the monolithic 'driver' component in the IDF v5.3 "driver as
    # components" refactor. On v5.2 and earlier the headers we use
    # (driver/gpio.h, driver/i2c_master.h, driver/spi_master.h, driver/uart.h,
    # driver/i2s_std.h, driver/i2s_pdm.h)
    # all live in 'driver'. Note the new i2c_master API shipped in v5.2 but
    # inside 'driver'; the standalone esp_driver_i2c component only exists from
    # v5.3 — requiring it on v5.2 fails to resolve (verified via the idf-matrix
    # esp32 build). The v5.3 threshold also matches upstream m5stack/M5HAL's
    # esp_driver_gpio fix (commit 67e314f).
    if("${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}" VERSION_GREATER_EQUAL "5.3")
        set(lhal_gpio_req esp_driver_gpio)
        set(lhal_spi_req esp_driver_spi)
        set(lhal_uart_req esp_driver_uart)
        set(lhal_i2s_req esp_driver_i2s)
        set(lhal_i2c_req esp_driver_i2c driver)
    else()
        set(lhal_gpio_req driver)
        set(lhal_i2c_req driver)
        set(lhal_spi_req driver)
        set(lhal_uart_req driver)
        set(lhal_i2s_req driver)
    endif()

    # Arduino as an IDF component: when the arduino-esp32 core is part of the
    # same build, M5HAL must be compiled with ARDUINO visible too. The variant
    # offer headers pick the winner in EVERY including TU, so if user code sees
    # ARDUINO (via its arduino-esp32 dependency) while this component does not,
    # the two disagree on the winning variant and the link fails (undefined
    # reference to Bus_arduino members). Depending on the core component
    # propagates its public ARDUINO defines into M5HAL's own TUs. The core may
    # appear under its registry name (espressif__arduino-esp32) or as a plain
    # local component (arduino / arduino-esp32).
    idf_build_get_property(lhal_component_targets __COMPONENT_TARGETS)
    if("___idf_espressif__arduino-esp32" IN_LIST lhal_component_targets)
        set(lhal_arduino_req espressif__arduino-esp32)
    elseif("___idf_arduino-esp32" IN_LIST lhal_component_targets)
        set(lhal_arduino_req arduino-esp32)
    elseif("___idf_arduino" IN_LIST lhal_component_targets)
        set(lhal_arduino_req arduino)
    else()
        set(lhal_arduino_req "")
    endif()

    # I2C is special on IDF v5.3+: the default backend uses esp_driver_i2c
    # (driver/i2c_master.h), while M5HAL_CONFIG_ESPIDF_I2C_MASTER_LEGACY_DRIVER=1
    # (bridged to LHAL_CONFIG_ESPIDF_I2C_MASTER_LEGACY_DRIVER) switches the
    # C++ headers to driver/i2c.h. That config is usually a compiler definition,
    # not a CMake variable visible while REQUIRES is computed, so the component
    # declares both public dependencies. The C++ feature selection still compiles
    # exactly one backend.
    #
    # v0/v2 coexistence: each generation keeps its own implementation TUs
    # (src/M5HAL_v0.cpp / src/m5_hal/v2/*.cpp), registered separately.
    # See spec/design/v0_v2_coexistence.md for the public design rationale.
    # esp_timer backs the v2 runtime kind (millis/micros) and is included
    # from a public header, so the dependency must be public. It is NOT one of
    # ESP-IDF's implicit common components (unlike esp_rom / freertos, which
    # the runtime kind also uses).
    # USB OTG CDC (TinyUSB): when the esp_tinyusb component is present in the
    # build, add it to REQUIRES so Bus_espidf_usb_cdc can include its headers.
    # Projects without TinyUSB simply compile the class out (header guard).
    if("___idf_espressif__esp_tinyusb" IN_LIST lhal_component_targets)
        set(lhal_tinyusb_req espressif__esp_tinyusb)
    elseif("___idf_esp_tinyusb" IN_LIST lhal_component_targets)
        set(lhal_tinyusb_req esp_tinyusb)
    else()
        set(lhal_tinyusb_req "")
    endif()

    # USB Serial/JTAG: split out of 'driver' in IDF v5.3+ as
    # esp_driver_usb_serial_jtag. Only chips with USB-JTAG have this
    # component; detect its presence to avoid REQUIRES failures on
    # chips without it (ESP32, ESP32-S2, ESP32-C2).
    if("___idf_esp_driver_usb_serial_jtag" IN_LIST lhal_component_targets)
        set(lhal_usb_jtag_req esp_driver_usb_serial_jtag)
    else()
        set(lhal_usb_jtag_req "")
    endif()

    # The LEDC backlight header includes driver/ledc.h, which ESP-IDF v5.3+
    # keeps in its own component.
    if("___idf_esp_driver_ledc" IN_LIST lhal_component_targets)
        set(lhal_ledc_req esp_driver_ledc)
    else()
        set(lhal_ledc_req "")
    endif()

    # The ESP32-P4 display, blitter and board headers include headers of these
    # components. Only on ESP32-P4: exposing esp_lcd also changes the default
    # SPI display implementation.
    set(lhal_display_req "")
    idf_build_get_property(lhal_idf_target IDF_TARGET)
    if(lhal_idf_target STREQUAL "esp32p4")
        foreach(dep esp_lcd esp_driver_ppa esp_mm esp_hw_support)
            if("___idf_${dep}" IN_LIST lhal_component_targets)
                list(APPEND lhal_display_req ${dep})
            endif()
        endforeach()
    endif()

    idf_component_register(
        SRCS
            "src/M5HAL_v0.cpp"
            "src/m5_hal/v2/core.cpp"
            "src/m5_hal/v2/peripherals.cpp"
            "src/m5_hal/v2/bytecode.cpp"
            "src/m5_hal/v2/remote.cpp"
        INCLUDE_DIRS "src"
        # impl/ holds the .inl implementation bodies included only by the
        # TUs above; it is private so consumers never see it on their path.
        PRIV_INCLUDE_DIRS "impl"
        REQUIRES M5Utility esp_timer ${lhal_gpio_req} ${lhal_i2c_req} ${lhal_spi_req} ${lhal_uart_req} ${lhal_i2s_req} ${lhal_arduino_req} ${lhal_tinyusb_req} ${lhal_usb_jtag_req} ${lhal_ledc_req} ${lhal_display_req}
    )
    target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
elseif(TARGET pico_stdlib)
    # Plain Raspberry Pi Pico SDK. v2 only: v0 needs M5Utility.
    if(DEFINED PICO_PLATFORM AND PICO_PLATFORM STREQUAL "host")
        message(FATAL_ERROR "M5HAL does not support Pico SDK host platform (PICO_PLATFORM=host)")
    endif()
    add_library(m5_hal STATIC
        "src/m5_hal/v2/core.cpp"
        "src/m5_hal/v2/peripherals.cpp"
        "src/m5_hal/v2/bytecode.cpp"
        "src/m5_hal/v2/remote.cpp"
    )
    target_include_directories(m5_hal
        PUBLIC "${CMAKE_CURRENT_LIST_DIR}/src"
        PRIVATE "${CMAKE_CURRENT_LIST_DIR}/impl"
    )
    target_compile_features(m5_hal PUBLIC cxx_std_17)
    target_link_libraries(m5_hal PUBLIC
        pico_stdlib
        pico_sync
        hardware_clocks
        hardware_dma
        hardware_gpio
        hardware_spi
        hardware_sync
    )
elseif((DEFINED PICO_SDK_PATH OR DEFINED ENV{PICO_SDK_PATH}) AND NOT DEFINED ENV{IDF_PATH})
    message(FATAL_ERROR "M5HAL: call pico_sdk_init() before add_subdirectory(M5HAL)")
else()
    # PlatformIO espidf standalone build path.
    include($ENV{IDF_PATH}/tools/cmake/project.cmake)
    project(M5HAL)
endif()
