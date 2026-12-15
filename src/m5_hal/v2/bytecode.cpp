// SPDX-License-Identifier: MIT

// Arduino builds every .cpp of a library, also for sketches that only use
// <M5HAL.hpp> (v0). Below C++17 this file is therefore empty instead of an
// error; including <M5HAL_v2.hpp> still reports the missing C++17.
#if __cplusplus >= 201703L

#include "../../M5HAL_v2.hpp"
#include "../../../impl/lhal/v2/hal/bytecode/bytecode.inl"

// Per-TU strong provider anchor to prevent silent cross-provider partial extraction.
extern "C" const uint32_t lhal_if_v2_bytecode_anchor = 0x4D354841u;  // "M5HA"

#endif  // __cplusplus >= 201703L
