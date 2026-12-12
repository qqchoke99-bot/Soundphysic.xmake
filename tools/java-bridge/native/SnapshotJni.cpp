// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "SnapshotJni.hpp"
#include <limits>

namespace spzr::java_bridge {
bool deliverSnapshotFrame(JNIEnv* env, jobject session,
                          const std::vector<std::uint8_t>& frame,
                          std::int64_t currentTick, std::int64_t maxAgeTicks) noexcept {
    constexpr std::size_t kMaxFrame = 4 + 52 + 262144;
    if (!env || !session || frame.size() < 4 + 52 || frame.size() > kMaxFrame ||
        currentTick < 0 || maxAgeTicks < 0 || env->ExceptionCheck()) return false;
    // Resolve from the actual object rather than FindClass on a native worker.
    jclass cls = env->GetObjectClass(session);
    if (!cls) return false;
    jmethodID method = env->GetMethodID(cls, "receiveFrame", "([BJJ)V");
    if (!method || env->ExceptionCheck()) { env->DeleteLocalRef(cls); return false; }
    auto data = env->NewByteArray(static_cast<jsize>(frame.size()));
    if (!data || env->ExceptionCheck()) { env->DeleteLocalRef(cls); return false; }
    env->SetByteArrayRegion(data, 0, static_cast<jsize>(frame.size()),
                            reinterpret_cast<const jbyte*>(frame.data()));
    if (!env->ExceptionCheck())
        env->CallVoidMethod(session, method, data, static_cast<jlong>(currentTick),
                            static_cast<jlong>(maxAgeTicks));
    const bool ok = !env->ExceptionCheck();
    // DeleteLocalRef is allowed with a pending exception.
    env->DeleteLocalRef(data);
    env->DeleteLocalRef(cls);
    return ok;
}
}
