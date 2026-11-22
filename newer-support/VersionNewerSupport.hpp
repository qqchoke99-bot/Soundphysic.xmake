#pragma once
#include <string_view>

// Separate "SPZR Newer Support" edition metadata (Minecraft Bedrock 1.26.60 / 1.26.62+).
// Does NOT replace the original 1.26.52 "Sound Physic Zero Remastered" package.
namespace spzr::version {
inline constexpr std::string_view Name = "SPZR Newer Support";
inline constexpr std::string_view Author = "SPZR contributors";
inline constexpr std::string_view Description = "Sound Physic Zero Remastered - Newer Support (Minecraft 26.60 / 26.62+): OpenAL Soft reverb and echo, per-source occlusion volume/lowpass, and 3D Doppler.";
inline constexpr std::string_view Version = "0.2.0.0-mc26.60+";
inline constexpr std::string_view TargetMinecraftVersion = "1.26.60+";
} // namespace spzr::version
