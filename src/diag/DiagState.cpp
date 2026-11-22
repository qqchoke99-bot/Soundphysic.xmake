// SPDX-License-Identifier: GPL-3.0-only AND MIT
#include "spzr/DiagLog.hpp"

#include <link.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include "audio/FmodMasterEfxBridge.hpp"
#include "audio/FmodSourceOcclusion.hpp"
#include "audio/FmodSourceTap.hpp"
#include "bedrock/FeatureState.hpp"
#include "bedrock/BedrockRuntime.hpp"

namespace spzr::diag {
namespace {

std::string yesNo(bool value) { return value ? "on" : "off"; }

// "libfmod.so +0x1a2b3c": an address alone means nothing in a report, and a module
// offset is exactly what disassembling the shipped library needs.
std::string describeAddress(std::uintptr_t address) {
    if (address == 0) return "(unresolved)";
    std::pair<std::uintptr_t, std::string> pair{address, std::string()};
    dl_iterate_phdr(
        [](dl_phdr_info* entry, size_t, void* data) -> int {
            auto* pair = static_cast<std::pair<std::uintptr_t, std::string>*>(data);
            std::uintptr_t lowest = ~static_cast<std::uintptr_t>(0);
            std::uintptr_t highest = 0;
            for (int i = 0; i < entry->dlpi_phnum; ++i) {
                const auto& header = entry->dlpi_phdr[i];
                if (header.p_type != PT_LOAD) continue;
                const std::uintptr_t start = entry->dlpi_addr + header.p_vaddr;
                const std::uintptr_t end = start + header.p_memsz;
                if (start < lowest) lowest = start;
                if (end > highest) highest = end;
            }
            if (lowest == ~static_cast<std::uintptr_t>(0)) return 0;
            if (pair->first < lowest || pair->first >= highest) return 0;
            char buffer[192]{};
            std::snprintf(buffer, sizeof(buffer), "%s +0x%zx",
                          entry->dlpi_name != nullptr && entry->dlpi_name[0] != '\0'
                              ? entry->dlpi_name
                              : "(main)",
                          static_cast<std::size_t>(pair->first - lowest));
            pair->second = buffer;
            return 1;
        },
        &pair);
    return pair.second.empty() ? std::string("(not in any loaded module)") : pair.second;
}

// One "key = value" line per fact. Deliberately plain text: it has to be readable
// on a phone screen, and pasted into a message without any tooling.
std::string line(const char* key, const char* value) {
    std::string out = "    ";
    out += key;
    out += " = ";
    out += value;
    return out;
}

std::string line(const char* key, const std::string& value) { return line(key, value.c_str()); }

std::string line(const char* key, long long value) {
    char buffer[64]{};
    std::snprintf(buffer, sizeof(buffer), "%lld", value);
    return line(key, buffer);
}

} // namespace

void dumpState(const char* reason) {
    const auto features = sprbedrock::bedrock::FeatureState::instance().get();
    const auto runtime = sprbedrock::bedrock::BedrockRuntime::instance().state();
    const auto tap = sprbedrock::audio::FmodSourceTap::snapshot();
    const auto efx = sprbedrock::audio::FmodMasterEfxBridge::status();
    const auto occlusion = sprbedrock::audio::FmodSourceOcclusion::status();

    // The liveness flags below are read AFTER teardown, so a dump written on unload
    // always shows them false while the counters prove the component ran. Say so in
    // the dump itself: reading `installed = off` next to `playSoundCalls = 275` sent
    // two device investigations down the wrong path.
    logPrint("I", "NOTE: this dump is taken after teardown; liveness flags are expected");
    logPrint("I", "      to read off/false. The counters and addresses are the record");
    logPrint("I", "      of what actually happened during the session.");
    logPrint("I", "---- state dump ----");
    if (reason != nullptr) logPrint("I", (std::string("    reason: ") + reason).c_str());

    logPrint("I", "[features]");
    logPrint("I", line("reverb", yesNo(features.reverb).c_str()).c_str());
    logPrint("I", line("echo", yesNo(features.echo).c_str()).c_str());
    logPrint("I", line("occlusion", yesNo(features.occlusion).c_str()).c_str());
    logPrint("I", line("soundOcclusion", yesNo(features.soundOcclusion).c_str()).c_str());
    logPrint("I", line("occlusionVolume", yesNo(features.occlusionVolume).c_str()).c_str());
    logPrint("I", line("occlusionLowpass", yesNo(features.occlusionLowpass).c_str()).c_str());
    logPrint("I", line("doppler", yesNo(features.doppler).c_str()).c_str());
    logPrint("I", line("rtAudio", yesNo(features.rtAudio).c_str()).c_str());
    logPrint("I", line("hrtf", yesNo(features.hrtf).c_str()).c_str());

    logPrint("I", "[game-thread acoustic driver]");
    logPrint("I", line("hookInstalledAtDump", yesNo(runtime.hookInstalled).c_str()).c_str());
    logPrint("I", line("gameUpdateFrames", static_cast<long long>(runtime.frames)).c_str());
    logPrint("I", line("haveListenerAtDump", yesNo(runtime.haveListener).c_str()).c_str());
    logPrint("I", line("worldAvailableAtDump", yesNo(runtime.worldAvailable).c_str()).c_str());

    logPrint("I", "[fmod source tap]");
    logPrint("I", line("installed", yesNo(sprbedrock::audio::FmodSourceTap::installed()).c_str()).c_str());
    logPrint("I", line("system", sprbedrock::audio::FmodSourceTap::latestSystem() != nullptr).c_str());
    logPrint("I", line("playSoundCalls", static_cast<long long>(tap.playSoundCalls)).c_str());
    logPrint("I", line("positionedSources", static_cast<long long>(tap.positionedSources)).c_str());
    logPrint("I", line("listenerUpdates", static_cast<long long>(tap.listenerUpdates)).c_str());
    logPrint("I", line("uiSoundCalls", static_cast<long long>(tap.uiSoundCalls)).c_str());
    logPrint("I", line("world3DCandidates", static_cast<long long>(tap.explicit3DWorldCandidates)).c_str());
    logPrint("I", line("unknownModeCalls", static_cast<long long>(tap.unknownModeCalls)).c_str());
    logPrint("I", line("modeQueryAvailable", yesNo(tap.modeQueryAvailable).c_str()).c_str());
    logPrint("I", line("soundNameQueryAvailable", yesNo(tap.soundNameQueryAvailable).c_str()).c_str());
    // When the tap is not installed, say why and show what the refusing function
    // actually looks like. This turns "wrappers could not be resolved" into a
    // concrete, copy-pasteable prologue to reason about.
    if (!sprbedrock::audio::FmodSourceTap::installed()) {
        logPrint("W", "    [why the tap is off]");
        logPrint("W", line("reason",
                           tap.installFailure[0] != '\0'
                               ? tap.installFailure
                               : "(tap was attached earlier, then detached by this "
                                 "session's teardown - see the counters above)")
                     .c_str());
        char buffer[192]{};
        std::snprintf(buffer, sizeof(buffer),
                      "%08X %08X %08X %08X %08X %08X %08X %08X", tap.playSoundWords[0],
                      tap.playSoundWords[1], tap.playSoundWords[2], tap.playSoundWords[3],
                      tap.playSoundWords[4], tap.playSoundWords[5], tap.playSoundWords[6],
                      tap.playSoundWords[7]);
        logPrint("W", line("playSound words", buffer).c_str());
        logPrint("W", line("playSound at", describeAddress(tap.playSoundAddress)).c_str());
        std::snprintf(buffer, sizeof(buffer),
                      "%08X %08X %08X %08X %08X %08X %08X %08X", tap.set3DAttributesWords[0],
                      tap.set3DAttributesWords[1], tap.set3DAttributesWords[2],
                      tap.set3DAttributesWords[3], tap.set3DAttributesWords[4],
                      tap.set3DAttributesWords[5], tap.set3DAttributesWords[6],
                      tap.set3DAttributesWords[7]);
        logPrint("W", line("set3DAttributes words", buffer).c_str());
        logPrint("W", line("set3DAttributes at",
                           describeAddress(tap.set3DAttributesAddress)).c_str());
        logPrint("W", line("set3DListenerAttributes at",
                           describeAddress(tap.listenerAddress)).c_str());
    }

    logPrint("I", "[efx master bridge]");
    logPrint("I", line("workerReady", yesNo(efx.workerReady).c_str()).c_str());
    logPrint("I", line("dspAttached", yesNo(efx.dspAttached).c_str()).c_str());
    logPrint("I", line("sampleRate", static_cast<long long>(efx.sampleRate)).c_str());
    logPrint("I", line("auxiliarySends", static_cast<long long>(efx.auxiliarySends)).c_str());
    logPrint("I", line("processedBlocks", static_cast<long long>(efx.processedBlocks)).c_str());
    logPrint("I", line("dryOnlyBlocks", static_cast<long long>(efx.dryOnlyBlocks)).c_str());
    logPrint("I", line("queueOverruns", static_cast<long long>(efx.queueOverruns)).c_str());
    logPrint("I", line("reverbSendWired", efx.reverbWired ? 1 : 0).c_str());
    logPrint("I", line("echoSendWired", efx.echoWired ? 1 : 0).c_str());
    logPrint("I", line("wiredSends", static_cast<long long>(efx.wiredSends)).c_str());
    // RT Audio (Beta) diagnostics. portChamberWired tells you whether the device granted
    // all six auxiliary sends; if it did not, the port chamber cannot be heard at all and
    // portChamberActive will stay 0 no matter where you stand.
    logPrint("I", line("rtAudioEnabled", efx.rtAudioEnabled ? 1 : 0).c_str());
    logPrint("I", line("portChamberWired", efx.portChamberWired ? 1 : 0).c_str());
    logPrint("I", line("portChamberActive", efx.portChamberActive ? 1 : 0).c_str());
    logPrint("I", line("acousticUpdates", static_cast<long long>(efx.acousticUpdates)).c_str());
    logPrint("I", line("acousticsAgeMs", static_cast<long long>(efx.acousticsAgeMs)).c_str());
    logPrint("I", line("failClosedBlocks", static_cast<long long>(efx.failClosedBlocks)).c_str());
    logPrint("I", line("inputPermitted", yesNo(efx.inputPermitted).c_str()).c_str());
    logPrint("I", line("tailActive", yesNo(efx.tailActive).c_str()).c_str());
    logPrint("I", line("uiGateBlocks", static_cast<long long>(efx.uiGateBlocks)).c_str());
    logPrint("I", line("uiCallbackBypassBlocks", static_cast<long long>(efx.uiCallbackBypassBlocks)).c_str());
    logPrint("I", line("perSourceRendered", static_cast<long long>(efx.perSourceRendered)).c_str());
    logPrint("I", line("perSourceSuppressed", static_cast<long long>(efx.perSourceSuppressed)).c_str());
    logPrint("I", line("perSourceDropped", static_cast<long long>(efx.perSourceDropped)).c_str());
    char bridgeSummary[160]{};
    std::snprintf(bridgeSummary, sizeof(bridgeSummary),
                  "[efx master bridge] outPerm=%.3f wet=%.3f reverbSend=%.3f echoSend=%.3f "
                  "roomDecay=%.2fs roomDensity=%.3f",
                  static_cast<double>(efx.outputPermission),
                  static_cast<double>(efx.commandedWet),
                  static_cast<double>(efx.lastReverbSend),
                  static_cast<double>(efx.lastEchoSend),
                  static_cast<double>(efx.appliedRoomDecay),
                  static_cast<double>(efx.appliedRoomDensity));
    logPrint("I", bridgeSummary);

    logPrint("I", "[source occlusion & doppler]");
    logPrint("I", line("attachedSources", static_cast<long long>(occlusion.attachedSources)).c_str());
    logPrint("I", line("processedBlocks", static_cast<long long>(occlusion.processedBlocks)).c_str());
    logPrint("I", line("evaluatedSources", static_cast<long long>(occlusion.evaluatedSources)).c_str());
    logPrint("I", line("dopplerUpdates", static_cast<long long>(occlusion.dopplerUpdates)).c_str());
    logPrint("I", line("pitchControlAvailable", yesNo(occlusion.pitchControlAvailable).c_str()).c_str());
    char occSummary[160]{};
    std::snprintf(occSummary, sizeof(occSummary),
                  "[source occlusion & doppler] lastGain=%.3f lastCutoff=%.3f lastDoppler=%.3f",
                  static_cast<double>(occlusion.lastGain),
                  static_cast<double>(occlusion.lastCutoff),
                  static_cast<double>(occlusion.lastDopplerPitch));
    logPrint("I", occSummary);

    logPrint("I", "[RT Audio reflected direction]");
    logPrint("I", line("tracked3DSources", static_cast<long long>(occlusion.rtTrackedSources)).c_str());
    logPrint("I", line("activeReflectedSources", static_cast<long long>(occlusion.rtRedirectedSources)).c_str());
    logPrint("I", line("raycasts", static_cast<long long>(occlusion.rtRaycasts)).c_str());
    logPrint("I", line("reflectedEvaluations", static_cast<long long>(occlusion.rtReflectedEvaluations)).c_str());
    logPrint("I", line("FMOD position writes", static_cast<long long>(occlusion.rtPositionWrites)).c_str());
    logPrint("I", line("FMOD set3D redirected calls", static_cast<long long>(occlusion.rtSet3DRedirects)).c_str());
    char rtSummary[256]{};
    std::snprintf(rtSummary, sizeof(rtSummary),
                  "lastOffset=%.2fm source=(%.2f,%.2f,%.2f) reflected=(%.2f,%.2f,%.2f)",
                  static_cast<double>(occlusion.rtLastOffsetMeters),
                  static_cast<double>(occlusion.rtLastSourceX),
                  static_cast<double>(occlusion.rtLastSourceY),
                  static_cast<double>(occlusion.rtLastSourceZ),
                  static_cast<double>(occlusion.rtLastReflectedX),
                  static_cast<double>(occlusion.rtLastReflectedY),
                  static_cast<double>(occlusion.rtLastReflectedZ));
    logPrint("I", rtSummary);
    logPrint("I", line("listenerOrientationAvailable",
                       yesNo(tap.listenerPose.hasOrientation).c_str()).c_str());
    char orientation[160]{};
    std::snprintf(orientation, sizeof(orientation), "listenerForward=(%.3f,%.3f,%.3f)",
                  static_cast<double>(tap.listenerPose.forwardX),
                  static_cast<double>(tap.listenerPose.forwardY),
                  static_cast<double>(tap.listenerPose.forwardZ));
    logPrint("I", orientation);

    logPrint("I", "--------------------");
}

} // namespace spzr::diag
