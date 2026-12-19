// SPDX-License-Identifier: GPL-3.0-only AND MIT
// Standalone JNI teaching/probe implementation; not part of the Android mod.
// Java invokes C++ in the *same process and VM*. It is not IPC or a JVM launcher.
#include <jni.h>
#include <array>
#include <cstddef>

extern "C" JNIEXPORT jbyteArray JNICALL
Java_spzr_bridge_NativeLink_copyNative(JNIEnv* env, jclass, jbyteArray input) {
    constexpr jsize kMaxBytes = 4096;
    if (input == nullptr) return nullptr;
    const jsize size = env->GetArrayLength(input);
    if (size < 0 || size > kMaxBytes || env->ExceptionCheck()) return nullptr;
    std::array<jbyte, static_cast<std::size_t>(kMaxBytes)> buffer{};
    if (size != 0) {
        env->GetByteArrayRegion(input, 0, size, buffer.data());
        if (env->ExceptionCheck()) return nullptr;
    }
    jbyteArray result = env->NewByteArray(size);
    if (result == nullptr || env->ExceptionCheck()) return nullptr;
    if (size != 0) env->SetByteArrayRegion(result, 0, size, buffer.data());
    if (env->ExceptionCheck()) return nullptr;
    return result;
}
