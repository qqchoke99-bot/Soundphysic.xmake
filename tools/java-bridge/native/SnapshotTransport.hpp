// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include <chrono>
#include <cstdint>
#include <vector>

namespace spzr::java_bridge {
// Worker thread only. fd must already be a connected, authenticated stream
// controlled by the caller. This function does not create or authenticate it.
// The caller MUST close the connection on any failure: a partial frame cannot
// be retried or resynchronized safely on the same stream.
bool sendSnapshotFrame(int fd, const std::vector<std::uint8_t>& frame,
                       std::chrono::milliseconds timeout) noexcept;
}
