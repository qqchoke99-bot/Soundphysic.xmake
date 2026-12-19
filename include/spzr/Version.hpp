#pragma once
#if defined(SPZR_TARGET_2670)
#include "Version2670.hpp"
#elif defined(SPZR_NEWER_SUPPORT)
#include "VersionNewerSupport.hpp"
#else
#include <string_view>
namespace spzr::version {
inline constexpr std::string_view Name = "Sound Physic Zero Remastered";
inline constexpr std::string_view Author = "SPZR contributors";
inline constexpr std::string_view Description = "SPZR EFX beta: OpenAL Soft reverb and echo plus per-source occlusion volume and lowpass.";
inline constexpr std::string_view Version = "0.2.0.0";
inline constexpr std::string_view TargetMinecraftVersion = "1.26.52";
}
#endif
