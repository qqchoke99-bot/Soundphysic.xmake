// SPDX-License-Identifier: GPL-3.0-only AND MIT
#pragma once

// Runtime diagnostics for the audited 1.26.62 collision-shape provider.
//
// The hook-time "provider enabled" log only proves the install preconditions;
// these counters prove what actually happens per raycast cell: whether a
// provider was bound at all, whether the game collector ran, how it answered
// (real boxes / verified-empty / unknown), and which validation stage rejected
// it when it failed. A device log can then distinguish "never bound" from
// "bound but failing" from "returning shapes but the ray path ignores them".
//
// All counters are relaxed atomics: diagnostics only, never behavior gating.
// They are cumulative for the process lifetime so a single log line tells the
// whole story without needing a baseline.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sprbedrock::bedrock::shapestats {

// Failure stages of copyBlockShape2662, in the order the checks run.
enum class Stage : std::uint8_t {
    Gate = 0,      // disabled / getter / free-stub / bad arguments
    Getter,        // getBlock returned null or an implausible Block
    Legacy,        // Block+0x68 legacy object read or range check failed
    Vtable,        // legacy vtable pointer read or range check failed
    Collector,     // slot 6 is not a plausible code pointer
    Vector,        // collector output is not a valid 24-byte box vector
    Clip,          // clipWorldShapeBoxes rejected the boxes
    Count_
};

inline constexpr const char* kStageNames[] = {
    "gate", "getter", "legacy", "vtable", "collector", "vector", "clip"};

inline constexpr std::size_t kStageCount =
    static_cast<std::size_t>(Stage::Count_);

// copyBlockShape2662 entry/exit.
inline std::atomic<std::uint64_t> calls{0};    // provider invocations
inline std::atomic<std::uint64_t> ok{0};       // returned true (shape known)
inline std::atomic<std::uint64_t> empty{0};    // true with count==0 (air)
inline std::atomic<std::uint64_t> full{0};     // one [0,1]^3 box (solid voxel)
inline std::atomic<std::uint64_t> partial{0};  // true with non-full boxes (doors/slabs)
// Per-stage rejection counts (index = Stage).
inline std::atomic<std::uint64_t> stageFails[kStageCount] = {};
// Bitmask of stages that have already logged their first failure (once each).
inline std::atomic<std::uint32_t> loggedStages{0};

// BedrockBlockWorld::raycast counters.
inline std::atomic<std::uint64_t> noProvider{0};  // cells traversed with no provider bound
inline std::atomic<std::uint64_t> shapeHits{0};  // hits resolved from collector boxes
inline std::atomic<std::uint64_t> solidHits{0};  // hits from the full-cube fallback
// Per-frame shape-box cache hits (fetchShapeBoxes); provider `calls` counts
// only real collector invocations, so calls+cache = cells actually examined.
inline std::atomic<std::uint64_t> cacheHits{0};
// Air short-circuit: cells answered from the type reader + identity memo
// without ever entering the shape collector (the open-field fast path).
inline std::atomic<std::uint64_t> airShortCircuits{0};
// Type-level shape memo: cells answered from the BlockType -> shape-class
// memo without entering the collector. Covers three classes: flat/2d
// decorations the sound model treats as non-blocking (rails, torches,
// wires, carpets - name-gated), empty-collision types (grass/leaves -
// collector-verified), and always-full cubes (stone family - collector-
// confirmed once per type, then shared). Empty answers keep the
// kShapeRevalidateSec staleness window a per-position entry had; flat and
// full are name truths and persist while the provider binding matches.
inline std::atomic<std::uint64_t> typeShapeShortCircuits{0};

} // namespace sprbedrock::bedrock::shapestats
