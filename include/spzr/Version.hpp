#pragma once
#if defined(SPZR_NEWER_SUPPORT)
#include "VersionNewerSupport.hpp"
#else
#include <string_view>
namespace spzr::version {
inline constexpr std::string_view Name = "Sound Physic Zero Remastered";
inline constexpr std::string_view Author = "SPZR contributors";
inline constexpr std::string_view Description = "SPZR EFX beta: OpenAL Soft pitch-faithful reverb and echo, per-source occlusion, Doppler, and Water Drowning Effect.";
inline constexpr std::string_view Version = "0.1.9.7-spp-stage1";
inline constexpr std::string_view TargetMinecraftVersion = "1.26.52";
}
#endif
