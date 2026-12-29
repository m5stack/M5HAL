cmake_minimum_required(VERSION 3.16.0)

if(DEFINED PICO_SDK_PATH)
    include("${PICO_SDK_PATH}/external/pico_sdk_import.cmake")
elseif(DEFINED ENV{PICO_SDK_PATH})
    include("$ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake")
else()
    message(FATAL_ERROR "Set PICO_SDK_PATH via -DPICO_SDK_PATH=... or environment variable")
endif()

project(m5hal_pico_sdk_build C CXX ASM)

set(CMAKE_C_STANDARD 11)

pico_sdk_init()

get_filename_component(M5HAL_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
add_subdirectory("${M5HAL_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/m5_hal")

add_executable(m5hal_build_test
    "${M5HAL_ROOT}/examples/v2/Test/build_test/BuildTest.cpp"
)

target_compile_options(m5_hal PRIVATE -Wall -Wextra)
target_compile_options(m5hal_build_test PRIVATE -Wall -Wextra)
# Fail when the Pico SDK is not detected, instead of skipping its checks.
target_compile_definitions(m5hal_build_test PRIVATE M5HAL_BUILD_TEST_EXPECT_PICOSDK=1)

# Only m5_hal, as an application does: it must bring what its headers need.
target_link_libraries(m5hal_build_test PRIVATE m5_hal)
