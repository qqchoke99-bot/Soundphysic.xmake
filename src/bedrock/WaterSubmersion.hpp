#pragma once

// Fault-safe, host-testable Bedrock 1.26.52 underwater verification helpers for the
// OG "Water Drowning Effect" module.
//
// Primary `BlockSource` vtable layout (Itanium AArch64 ABI, `IConstBlockSource` +
// `IBlockSource`, 67 slots total):
//   slot  2 (+0x010): Block const&    getBlock(BlockPos const&) const
//   slot  8 (+0x040): bool            containsAnyLiquid(AABB const&) const
//   slot  9 (+0x048): bool            containsMaterial(AABB const&, MaterialType) const
//   slot 12 (+0x060): Material const& getMaterial(BlockPos const&) const
//   slot 13 (+0x068): Material const& getMaterial(int x, int y, int z) const
//   slot 54 (+0x1B0): bool            isSolidBlockingBlock(BlockPos const&) const
//   slot 55 (+0x1B8): bool            isSolidBlockingBlock(int x, int y, int z) const
//
// Safety architecture (fail-closed at every single boundary):
//   1. Never invokes `getMaterial` or `containsMaterial` unless `vtable[54]` matches
//      the signature-resolved `BlockSource::isSolidBlockingBlock` entry AND passes
//      read-only AArch64 thunk inspection referencing slot 55 (`+0x1B8`), AND slots
//      12 & 13 pass read-only AArch64 vtable/callee cross-verification.
//   2. Every returned `Material const&` is read via kernel-safe `safeRead` and checked
//      against all 7 byte invariants of Bedrock's `Material` singleton layout; a single
//      violation trips a permanent circuit breaker and falls back to dry air.
//   3. `containsMaterial` (for kelp, seagrass, underwater coral, waterlogged blocks,
//      open-door air pockets, and partial flowing-water height) is used ONLY after
//      passing a live ground-truth calibration in verified dry Air (both Water=5 and
//      Lava=6 returning exact 0u), never runs in Air, Lava, or full solid blocks, and
//      self-disables if its raw return register ever exceeds 1u.
//   4. 2-frame enter / 2-frame exit hysteresis + teleport/region/menu/toggle instant
//      reset prevents single-frame flicker and eliminates any stuck-muffled state.

#include "spr/AcousticEvaluator.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace sprbedrock::bedrock::water52 {

inline constexpr std::size_t kSlotGetBlockPos = 2;             // +0x010
inline constexpr std::size_t kSlotContainsAnyLiquid = 8;       // +0x040
inline constexpr std::size_t kSlotContainsMaterial = 9;        // +0x048
inline constexpr std::size_t kSlotGetMaterialPos = 12;         // +0x060
inline constexpr std::size_t kSlotGetMaterialXyz = 13;         // +0x068
inline constexpr std::size_t kSlotIsSolidBlockingPos = 54;     // +0x1B0
inline constexpr std::size_t kSlotIsSolidBlockingXyz = 55;     // +0x1B8

// Bedrock `SharedTypes::v1_26_20::MaterialType : uint8_t`.
inline constexpr std::uint8_t kMaterialAir = 0u;
inline constexpr std::uint8_t kMaterialWater = 5u;
inline constexpr std::uint8_t kMaterialLava = 6u;
inline constexpr std::uint8_t kMaterialPowderSnow = 14u;
inline constexpr std::uint8_t kMaterialPortal = 16u;
inline constexpr std::uint8_t kMaterialBubble = 18u;
inline constexpr std::uint8_t kMaterialCount = 26u;

// Exact Minecraft source-water block top fraction: `1.0 - 1.0/9.0 = 0.8888889`.
inline constexpr double kSourceWaterSurfaceFraction = 8.0 / 9.0;

// Native Bedrock `AABB` ABI (two contiguous float3 vectors, zero vtable, 24 bytes).
struct alignas(4) NativeAABB {
    float minX = 0.0f;
    float minY = 0.0f;
    float minZ = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;
    float maxZ = 0.0f;
};
static_assert(sizeof(NativeAABB) == 24, "Bedrock AABB must be exactly 24 bytes");
static_assert(offsetof(NativeAABB, maxX) == 12, "Bedrock AABB::max must be at +12");

inline NativeAABB makeEarProbeBox(spr::Vec3 ear) noexcept {
    constexpr float kHalfExtent = 0.01f; // 2 cm probe stays inside the single ear block
    const float x = static_cast<float>(ear.x);
    const float y = static_cast<float>(ear.y);
    const float z = static_cast<float>(ear.z);
    return {x - kHalfExtent, y - kHalfExtent, z - kHalfExtent,
            x + kHalfExtent, y + kHalfExtent, z + kHalfExtent};
}

// Native Bedrock `Material` ABI (7 contiguous 1-byte fields, no virtual table):
//   [0] mType (MaterialType : uint8_t, 0..25)
//   [1] mNeverBuildable (bool)
//   [2] mLiquid (bool)
//   [3] mBlocksMotion (bool)
//   [4] mBlocksPrecipitation (bool)
//   [5] mSolid (bool)
//   [6] mSuperHot (bool)
inline constexpr std::size_t kMaterialByteSize = 7;

inline bool isValidMaterialBytes(const std::uint8_t (&b)[kMaterialByteSize]) noexcept {
    const std::uint8_t type = b[0];
    if (type >= kMaterialCount) return false;
    for (std::size_t i = 1; i < kMaterialByteSize; ++i) {
        if (b[i] > 1u) return false; // valid C++ bool byte is strictly 0 or 1
    }
    const bool neverBuildable = (b[1] == 1u);
    const bool liquid = (b[2] == 1u);
    const bool blocksMotion = (b[3] == 1u);
    const bool solid = (b[5] == 1u);
    const bool superHot = (b[6] == 1u);

    // Universal physical invariants across `Material::_setupMaterials()`:
    // Liquid materials never block motion and are never solid.
    if (liquid && (solid || blocksMotion)) return false;

    if (type == kMaterialAir) {
        // Air is non-liquid, non-blocking, non-solid, non-superhot.
        if (liquid || blocksMotion || solid || superHot) return false;
    } else if (type == kMaterialWater) {
        // Water uses Material::Settings::Liquid (neverBuildable=1, liquid=1,
        // blocksMotion=0, solid=0) and is NEVER superHot (superHot=1 is Lava).
        if (!neverBuildable || !liquid || blocksMotion || solid || superHot) return false;
    } else if (type == kMaterialLava) {
        // Lava is liquid, non-solid, non-blocking, and superHot.
        if (!liquid || blocksMotion || solid || !superHot) return false;
    } else if (type == kMaterialBubble) {
        // Underwater bubble columns are liquid/non-solid and never superHot.
        if (solid || blocksMotion || superHot) return false;
    }
    return true;
}

inline bool isPureWaterMaterial(const std::uint8_t (&b)[kMaterialByteSize]) noexcept {
    return isValidMaterialBytes(b) && b[0] == kMaterialWater && b[2] == 1u && b[6] == 0u;
}

inline bool isBubbleColumnMaterial(const std::uint8_t (&b)[kMaterialByteSize]) noexcept {
    return isValidMaterialBytes(b) && b[0] == kMaterialBubble && b[6] == 0u;
}

inline bool isDryNonWaterloggableMaterial(const std::uint8_t (&b)[kMaterialByteSize]) noexcept {
    if (!isValidMaterialBytes(b)) return true;
    const std::uint8_t t = b[0];
    return t == kMaterialAir || t == kMaterialLava ||
           t == kMaterialPowderSnow || t == kMaterialPortal || b[6] == 1u;
}

// --- Read-only AArch64 instruction decoding for BlockSource vtable verification ---

namespace a64 {

inline constexpr bool isNopPacOrBti(std::uint32_t w) noexcept {
    return w == 0xD503201Fu || w == 0xD503233Fu || w == 0xD503237Fu ||
           ((w & 0xFFFFFF3Fu) == 0xD503241Fu);
}

inline constexpr bool isTrivialStubWord(std::uint32_t w0, std::uint32_t w1) noexcept {
    // Reject bare RET, UDF/BRK, or 2-instruction `MOV W0/X0, #imm; RET` stubs.
    if (w0 == 0xD65F03C0u || w0 == 0xD65F0FFFu || w0 == 0u) return true;
    if ((w0 & 0xFFE00000u) == 0xD4200000u) return true; // BRK
    if ((w0 & 0xFFFF0000u) == 0x00000000u) return true; // UDF
    const bool movImmTo0 =
        ((w0 & 0x7F80001Fu) == 0x52800000u) ||
        (w0 == 0xAA1F03E0u) || (w0 == 0x2A1F03E0u);
    if (movImmTo0 && (w1 == 0xD65F03C0u || w1 == 0xD65F0FFFu)) return true;
    return false;
}

// Unsigned-offset 64-bit load `LDR Xt, [Xn, #pimm]`.
inline constexpr bool decodeLdrXImm(std::uint32_t w, unsigned& rt, unsigned& rn,
                                    std::uint32_t& byteOff) noexcept {
    if ((w & 0xFFC00000u) != 0xF9400000u) return false;
    rt = w & 0x1Fu;
    rn = (w >> 5u) & 0x1Fu;
    byteOff = ((w >> 10u) & 0xFFFu) * 8u;
    return true;
}

// Register move `MOV Xd, Xm` (`ORR Xd, XZR, Xm`).
inline constexpr bool decodeMovX(std::uint32_t w, unsigned& rd, unsigned& rm) noexcept {
    if ((w & 0xFFE0FFE0u) != 0xAA0003E0u) return false;
    rd = w & 0x1Fu;
    rm = (w >> 16u) & 0x1Fu;
    return true;
}

// Indirect branch/call `BR Xn` or `BLR Xn`.
inline constexpr bool decodeBrOrBlr(std::uint32_t w, unsigned& rn) noexcept {
    if ((w & 0xFFFFFC1Fu) != 0xD61F0000u && (w & 0xFFFFFC1Fu) != 0xD63F0000u) return false;
    rn = (w >> 5u) & 0x1Fu;
    return true;
}

// Direct branch/call `B imm26` or `BL imm26`.
inline constexpr bool decodeDirectBranch(std::uintptr_t pc, std::uint32_t w,
                                         std::uintptr_t& target) noexcept {
    const std::uint32_t op = w & 0xFC000000u;
    if (op != 0x14000000u && op != 0x94000000u) return false;
    std::int64_t imm26 = static_cast<std::int64_t>(w & 0x03FFFFFFu);
    if ((imm26 & (1LL << 25)) != 0) imm26 -= (1LL << 26);
    target = static_cast<std::uintptr_t>(static_cast<std::int64_t>(pc) + imm26 * 4);
    return true;
}

struct FunctionScanSummary {
    bool readable = false;
    bool nonStub = false;
    bool callsVtableSlot = false;
    std::uint32_t vtableByteOffset = 0;
    std::uintptr_t firstDirectCallee = 0;
    // Matches post-call `ldr xT, [x0, #off1]; ldr x0, [xT, #off2]; ...; ret`
    // (exact Clang AArch64 codegen for `return getBlock(...).getMaterial()`).
    bool hasPostCallDoubleDeref = false;
    std::uint32_t derefOff1 = 0;
    std::uint32_t derefOff2 = 0;
};

template <typename ReadWordFn>
FunctionScanSummary scanMethodPrologue(std::uintptr_t entry, std::size_t maxWords,
                                       ReadWordFn&& readWord) noexcept {
    FunctionScanSummary out{};
    if (entry == 0 || (entry & 3u) != 0u) return out;
    std::uint32_t w0 = 0, w1 = 0;
    if (!readWord(entry, w0) || !readWord(entry + 4u, w1)) return out;
    out.readable = true;
    std::size_t startIdx = 0;
    if (isNopPacOrBti(w0)) {
        std::uint32_t w2 = 0;
        if (!readWord(entry + 8u, w2)) return out;
        if (isTrivialStubWord(w1, w2)) return out;
        startIdx = 1;
    } else if (isTrivialStubWord(w0, w1)) {
        return out;
    }
    out.nonStub = true;

    // Bitmask of general-purpose registers holding `this` (starts with X0) and
    // registers holding `*this` (the object's primary vtable pointer).
    std::uint32_t thisMask = (1u << 0u);
    std::uint32_t vtblMask = 0u;
    int loadedSlotReg = -1;
    std::uint32_t loadedSlotOff = 0;
    bool seenCall = false;
    int postCallReg = -1;
    std::uint32_t postCallOff1 = 0;

    for (std::size_t i = startIdx; i < maxWords; ++i) {
        const std::uintptr_t pc = entry + i * 4u;
        std::uint32_t w = 0;
        if (!readWord(pc, w)) break;
        if (w == 0xD65F03C0u || w == 0xD65F0FFFu) break; // RET

        unsigned rd = 0, rm = 0;
        if (decodeMovX(w, rd, rm) && rd < 31u) {
            if ((thisMask & (1u << rm)) != 0u) thisMask |= (1u << rd);
            else thisMask &= ~(1u << rd);
            if ((vtblMask & (1u << rm)) != 0u) vtblMask |= (1u << rd);
            else vtblMask &= ~(1u << rd);
            continue;
        }

        unsigned rt = 0, rn = 0;
        std::uint32_t off = 0;
        if (decodeLdrXImm(w, rt, rn, off) && rt < 31u) {
            if (seenCall) {
                if (rn == 0u && postCallReg < 0 && off > 0u) {
                    postCallReg = static_cast<int>(rt);
                    postCallOff1 = off;
                } else if (postCallReg >= 0 && static_cast<int>(rn) == postCallReg &&
                           rt == 0u && off > 0u) {
                    out.hasPostCallDoubleDeref = true;
                    out.derefOff1 = postCallOff1;
                    out.derefOff2 = off;
                }
            }
            if (off == 0u && (thisMask & (1u << rn)) != 0u) {
                vtblMask |= (1u << rt);
                thisMask &= ~(1u << rt);
                if (loadedSlotReg == static_cast<int>(rt)) loadedSlotReg = -1;
                continue;
            }
            if ((vtblMask & (1u << rn)) != 0u) {
                loadedSlotReg = static_cast<int>(rt);
                loadedSlotOff = off;
                thisMask &= ~(1u << rt);
                vtblMask &= ~(1u << rt);
                continue;
            }
            thisMask &= ~(1u << rt);
            vtblMask &= ~(1u << rt);
            if (loadedSlotReg == static_cast<int>(rt)) loadedSlotReg = -1;
            continue;
        }

        unsigned brReg = 0;
        if (decodeBrOrBlr(w, brReg)) {
            const bool isTailBr = ((w & 0xFFFFFC1Fu) == 0xD61F0000u);
            if (!out.callsVtableSlot && static_cast<int>(brReg) == loadedSlotReg) {
                out.callsVtableSlot = true;
                out.vtableByteOffset = loadedSlotOff;
            }
            if (isTailBr) break;
            seenCall = true;
            postCallReg = -1;
            thisMask &= ~0x0003FFFFu;
            vtblMask &= ~0x0003FFFFu;
            loadedSlotReg = -1;
            continue;
        }

        std::uintptr_t target = 0;
        if (decodeDirectBranch(pc, w, target)) {
            if (out.firstDirectCallee == 0) out.firstDirectCallee = target;
            if ((w & 0xFC000000u) == 0x14000000u) break; // unconditional tail `B`
            // `BL` clobbers caller-saved X0..X17 and leaves return value in X0.
            seenCall = true;
            postCallReg = -1;
            thisMask &= ~0x0003FFFFu;
            vtblMask &= ~0x0003FFFFu;
            loadedSlotReg = -1;
        }
    }
    return out;
}

} // namespace a64

struct VerifiedWaterSlots {
    bool getMaterialVerified = false;
    bool containsMaterialCandidate = false;
    std::uintptr_t getMaterialPosFn = 0;
    std::uintptr_t containsMaterialFn = 0;
    const char* reason = "unverified";
};

// Strictly read-only verifier for `BlockSource`'s water-query vtable slots.
template <typename ReadSlotFn, typename ReadWordFn, typename CodeOkFn>
VerifiedWaterSlots verifyBlockSourceWaterSlots(std::uintptr_t expectedBlockSolidFn,
                                               ReadSlotFn&& readSlot,
                                               ReadWordFn&& readWord,
                                               CodeOkFn&& codeOk) noexcept {
    VerifiedWaterSlots out{};
    if (expectedBlockSolidFn == 0 || !codeOk(expectedBlockSolidFn)) {
        out.reason = "missing-solid-anchor";
        return out;
    }

    // 1. Anchor proof: vtable[54] MUST equal our resolved BlockSource::isSolidBlockingBlock
    //    AND dispatch through vtable[55] (+0x1B8), proving this is BlockSource's exact
    //    primary 67-slot vtable without any slot shift or type confusion.
    std::uintptr_t fn54 = 0, fn55 = 0, fn2 = 0;
    if (!readSlot(kSlotIsSolidBlockingPos, fn54) ||
        !readSlot(kSlotIsSolidBlockingXyz, fn55) ||
        !readSlot(kSlotGetBlockPos, fn2)) {
        out.reason = "vtable-unreadable";
        return out;
    }
    if (fn54 != expectedBlockSolidFn) {
        out.reason = "solid-slot-mismatch";
        return out;
    }
    if (!codeOk(fn55) || !codeOk(fn2) || fn55 == fn54 || fn2 == fn54) {
        out.reason = "companion-slot-invalid";
        return out;
    }
    const auto solidScan = a64::scanMethodPrologue(fn54, 10, readWord);
    if (!solidScan.nonStub || !solidScan.callsVtableSlot ||
        solidScan.vtableByteOffset != kSlotIsSolidBlockingXyz * 8u) {
        out.reason = "solid-thunk-mismatch";
        return out;
    }

    // 2. Verify vtable[12] (`getMaterial(BlockPos const&)`) and vtable[13]
    //    (`getMaterial(int, int, int)`): distinct, non-stub code pointers in the same
    //    library image with exact mutual delegation (#0x68 <-> #0x60) or shared
    //    `getBlock` (#0x10 / direct helper) dispatch.
    std::uintptr_t fn12 = 0, fn13 = 0;
    if (!readSlot(kSlotGetMaterialPos, fn12) || !readSlot(kSlotGetMaterialXyz, fn13)) {
        out.reason = "material-slots-unreadable";
        return out;
    }
    if (!codeOk(fn12) || !codeOk(fn13) || fn12 == fn13 || fn12 == fn54 || fn13 == fn54) {
        out.reason = "material-slots-invalid";
        return out;
    }
    const auto scan12 = a64::scanMethodPrologue(fn12, 24, readWord);
    const auto scan13 = a64::scanMethodPrologue(fn13, 48, readWord);
    if (!scan12.nonStub || !scan13.nonStub) {
        out.reason = "material-prologue-stub";
        return out;
    }

    constexpr std::uint32_t kOffGetBlock = static_cast<std::uint32_t>(kSlotGetBlockPos * 8u);
    constexpr std::uint32_t kOffMatPos = static_cast<std::uint32_t>(kSlotGetMaterialPos * 8u);
    constexpr std::uint32_t kOffMatXyz = static_cast<std::uint32_t>(kSlotGetMaterialXyz * 8u);

    const bool posCallsXyz =
        scan12.callsVtableSlot && scan12.vtableByteOffset == kOffMatXyz;
    const bool xyzCallsPos =
        scan13.callsVtableSlot && scan13.vtableByteOffset == kOffMatPos;
    const bool bothCallGetBlock =
        scan12.callsVtableSlot && scan12.vtableByteOffset == kOffGetBlock &&
        scan13.callsVtableSlot && scan13.vtableByteOffset == kOffGetBlock;
    const bool bothCallSameHelper =
        scan12.firstDirectCallee != 0 &&
        scan12.firstDirectCallee == scan13.firstDirectCallee &&
        codeOk(scan12.firstDirectCallee);
    const bool posCallsGetBlockDirect =
        scan12.callsVtableSlot && scan12.vtableByteOffset == kOffGetBlock &&
        scan13.firstDirectCallee == fn12;
    const bool xyzDirectFromPos = scan12.firstDirectCallee == fn13;
    // Also matches when slot 12 calls vtable[2] (`getBlock(BlockPos const&)`) while
    // slot 13 calls non-virtual `BlockSource::getBlock(int,int,int)` and both return
    // `*(*(block + mBlockType) + mMaterial)` with identical field offsets.
    const bool bothReturnBlockMaterial =
        scan12.hasPostCallDoubleDeref && scan13.hasPostCallDoubleDeref &&
        scan12.derefOff1 == scan13.derefOff1 && scan12.derefOff2 == scan13.derefOff2 &&
        ((scan12.callsVtableSlot && scan12.vtableByteOffset == kOffGetBlock) ||
         scan12.firstDirectCallee != 0);

    // Also matches when slot 12 is the canonical 8-instruction wrapper calling
    // vtable[2] (`getBlock(BlockPos const&)`) and immediately returning the 64-bit
    // `Material const&` pointer `*(*(block + mBlockType) + mMaterial)` (with slot 13
    // optionally inlining chunk lookup).
    const bool posCallsGetBlockLoadsMatRef =
        scan12.callsVtableSlot && scan12.vtableByteOffset == kOffGetBlock &&
        scan12.hasPostCallDoubleDeref &&
        scan12.derefOff1 >= 0x48u && scan12.derefOff1 <= 0x98u &&
        scan12.derefOff2 >= 0x80u && scan12.derefOff2 <= 0x500u;

    if (!(posCallsXyz || xyzCallsPos || bothCallGetBlock || bothCallSameHelper ||
          posCallsGetBlockDirect || xyzDirectFromPos || bothReturnBlockMaterial ||
          posCallsGetBlockLoadsMatRef)) {
        out.reason = "material-dispatch-unconfirmed";
        return out;
    }

    out.getMaterialVerified = true;
    out.getMaterialPosFn = fn12;
    out.reason = posCallsXyz ? "verified-pos->xyz"
               : xyzCallsPos ? "verified-xyz->pos"
               : bothCallGetBlock ? "verified-both->getBlock"
               : bothReturnBlockMaterial ? "verified-block-material-epilogue"
                                         : "verified-shared-callee";

    // 3. Optional candidate `containsMaterial(AABB const&, MaterialType)` at slot 9
    //    (still requires live dry-air ground-truth calibration before ever being trusted).
    std::uintptr_t fn8 = 0, fn9 = 0;
    if (readSlot(kSlotContainsAnyLiquid, fn8) &&
        readSlot(kSlotContainsMaterial, fn9) &&
        codeOk(fn8) && codeOk(fn9) &&
        fn8 != fn9 && fn9 != fn12 && fn9 != fn13 && fn9 != fn54) {
        const auto scan8 = a64::scanMethodPrologue(fn8, 8, readWord);
        const auto scan9 = a64::scanMethodPrologue(fn9, 8, readWord);
        if (scan8.nonStub && scan9.nonStub) {
            out.containsMaterialCandidate = true;
            out.containsMaterialFn = fn9;
        }
    }
    return out;
}

// Frame-level hysteresis + teleport/world-change guard so single-frame surface bobbing
// never chatters and death/respawn/teleport/menu/toggle-off resets immediately to dry.
class SubmersionDebouncer final {
public:
    static constexpr std::uint32_t kEnterFrames = 2u;
    static constexpr std::uint32_t kExitFrames = 2u;
    static constexpr double kTeleportResetMetres = 12.0;

    void reset() noexcept {
        submerged_ = false;
        hasLastPos_ = false;
        enterStreak_ = 0u;
        exitStreak_ = 0u;
        lastPos_ = {};
    }

    bool observe(bool active, bool rawSubmerged, spr::Vec3 earPos) noexcept {
        if (!active || !std::isfinite(earPos.x) || !std::isfinite(earPos.y) ||
            !std::isfinite(earPos.z)) {
            reset();
            return false;
        }
        if (hasLastPos_) {
            const double movedSq = (earPos - lastPos_).lengthSquared();
            if (!std::isfinite(movedSq) ||
                movedSq >= kTeleportResetMetres * kTeleportResetMetres) {
                // Teleport or respawn: immediately clear prior state and re-verify at
                // the destination across kEnterFrames before engaging muffling.
                submerged_ = false;
                enterStreak_ = 0u;
                exitStreak_ = 0u;
            }
        }
        lastPos_ = earPos;
        hasLastPos_ = true;

        if (rawSubmerged) {
            exitStreak_ = 0u;
            if (!submerged_) {
                if (++enterStreak_ >= kEnterFrames) {
                    submerged_ = true;
                }
            }
        } else {
            enterStreak_ = 0u;
            if (submerged_) {
                if (++exitStreak_ >= kExitFrames) {
                    submerged_ = false;
                }
            }
        }
        return submerged_;
    }

    bool submerged() const noexcept { return submerged_; }

private:
    bool submerged_ = false;
    bool hasLastPos_ = false;
    std::uint32_t enterStreak_ = 0u;
    std::uint32_t exitStreak_ = 0u;
    spr::Vec3 lastPos_{};
};

} // namespace sprbedrock::bedrock::water52
