// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once
#include <jni.h>
#include <cstdint>
#include <vector>

namespace spzr::java_bridge {
// Caller must be attached to the VM, pass an instance from that same VM and
// serialize access to it. The Java class must already be loaded in the right
// class loader. This function copies data; it never stores a JNI reference.
// Exceptions from Java remain pending for the caller to inspect/clear. No JNI
// calls are permitted while an exception is pending. Never call on audio thread.
bool deliverSnapshotFrame(JNIEnv* env, jobject session,
                          const std::vector<std::uint8_t>& frame,
                          std::int64_t currentTick, std::int64_t maxAgeTicks) noexcept;
}
