// SPDX-License-Identifier: MIT
#include "../../build_check/build_check.hpp"

#include <gtest/gtest.h>
#include "support/default_hal.hpp"
#include "support/gtest_watchdog.hpp"

TEST(BuildCheck, CommonApiSurfaceRunsOnDummyBuses)
{
    m5hal_build_check::v2::compileApiSurface();
    SUCCEED();
}

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    lhal_test_support::installGtestWatchdog();
    lhal_test_support::beginDefaultHal();
    return RUN_ALL_TESTS();
}
