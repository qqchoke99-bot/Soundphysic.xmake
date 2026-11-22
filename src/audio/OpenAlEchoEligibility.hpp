// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace sprbedrock::audio {

// FMOD is used only as a source-identification tap. It does not process Echo.
// These mode bits match the FMOD channel mode flags observed for the target.
inline constexpr std::uint32_t kFmodMode2D = 0x08u;
inline constexpr std::uint32_t kFmodMode3D = 0x10u;
inline constexpr std::uint64_t kUiTailGuardNs = 600'000'000ULL;

inline bool isMenuOrUiSoundId(std::string_view id) noexcept {
    auto equalsAsciiInsensitive = [](std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) return false;
        }
        return true;
    };
    auto isUiSegment = [&](std::string_view segment) noexcept {
        return equalsAsciiInsensitive(segment, "ui") ||
               equalsAsciiInsensitive(segment, "menu") ||
               equalsAsciiInsensitive(segment, "gui") ||
               equalsAsciiInsensitive(segment, "screen") ||
               equalsAsciiInsensitive(segment, "title") ||
               equalsAsciiInsensitive(segment, "loading") ||
               equalsAsciiInsensitive(segment, "popup") ||
               equalsAsciiInsensitive(segment, "dialog") ||
               equalsAsciiInsensitive(segment, "toast") ||
               equalsAsciiInsensitive(segment, "achievement") ||
               equalsAsciiInsensitive(segment, "button") ||
               equalsAsciiInsensitive(segment, "select") ||
               equalsAsciiInsensitive(segment, "click");
    };
    std::size_t begin = 0;
    while (begin < id.size()) {
        const auto end = id.find('.', begin);
        const auto segment = id.substr(begin, end == std::string_view::npos
                                                ? id.size() - begin : end - begin);
        if (isUiSegment(segment)) return true;
        // Whole segment matching avoids false positives such as the embedded
        // substring "button" in block.wooden_button.click_on.
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return false;
}

struct OpenAlEchoEligibilityInput {
    bool enabled = false;
    bool screenKnown = false;
    bool hudVisible = false;
    bool openArea = true;
    bool acousticTargetActive = false;
    std::uint32_t channelMode = 0;
    std::string_view soundId{};
    std::uint64_t nsSinceLastUiSound = kUiTailGuardNs;
    float reflectionAmount = 0.0f;
    float echoEnergy = 0.0f;
    float echoWetDb = -80.0f;
};

// Conservative source policy learned from Resound's menu-bleed fix. It only
// decides whether a source may feed OpenAL Soft EFX Echo; it never invokes FMOD
// DSP processing. Unknown screen/mode and known UI sources fail closed.
inline bool shouldApplyOpenAlEcho(const OpenAlEchoEligibilityInput& in) noexcept {
    const bool explicit3D = (in.channelMode & kFmodMode3D) != 0 &&
                            (in.channelMode & kFmodMode2D) == 0;
    return in.enabled && in.screenKnown && in.hudVisible && !in.openArea &&
           in.acousticTargetActive && explicit3D &&
           !isMenuOrUiSoundId(in.soundId) &&
           in.nsSinceLastUiSound >= kUiTailGuardNs &&
           in.reflectionAmount > 0.001f && in.echoEnergy > 0.0005f &&
           in.echoWetDb > -78.0f;
}

// If parked, the caller must set OpenAL Echo send to zero and feedback to zero;
// the guard interval also gives the bounded delay line time to drain.
inline bool shouldParkOpenAlEcho(const OpenAlEchoEligibilityInput& in) noexcept {
    return !shouldApplyOpenAlEcho(in);
}

} // namespace sprbedrock::audio
