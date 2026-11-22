// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include <cstddef>
namespace sprbedrock::bedrock {
// Native 26.52 StateVector position ABI. Never read an acoustic double Vec3 here.
struct GamePosition { float x{}, y{}, z{}; };
static_assert(sizeof(GamePosition) == 12);
static_assert(offsetof(GamePosition, z) == 8);
}
