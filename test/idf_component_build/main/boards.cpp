// SPDX-License-Identifier: MIT
// The board headers include SDK headers that M5HAL's other headers do not.
// Building and linking them from a component that requires only M5HAL checks
// that CMakeLists.txt passes the needed ESP-IDF components on.
#include <M5HAL_v2.hpp>
#include <lhal/v2/boards/m5stack/candidates.hpp>

void m5halBoardsCheck()
{
    static lhal::v2::boards::m5stack::AutoBoard board;
    (void)board.begin(m5::hal::v2::getDefaultHal());
}
