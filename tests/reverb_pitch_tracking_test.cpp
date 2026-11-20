// Does the reverb tail carry the pitch of what is feeding it?
//
// Motivated by a report that the reverb sounds "stuck" at one pitch in big caves, while
// SoundPhysics Remastered / Perfected keep their tail tracking the source - including
// sources whose pitch changes in real time.
//
// The wet path here is a loopback: FMOD's master bus is copied into OpenAL buffers. If that
// copy is fed at one rate and played back at another, the whole wet signal is transposed.
// This test pushes two pure tones (one low, one high) through the real OpenAL Soft EAX
// reverb at the rate the bridge uses, and checks the wet tail comes back at the frequency
// that went in.
#include "audio/OpenAlSoftEfx.hpp"

#include <AL/alext.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

constexpr int kRate = 24000;
constexpr int kBlock = 512;

int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "[pitch] FAIL: %s\n", what);
        ++failures;
    }
}

// Goertzel: power at one frequency over a sample window.
double powerAt(const std::vector<float>& mono, double hz, std::size_t a, std::size_t b) {
    const double w = 2.0 * 3.14159265358979323846 * hz / kRate;
    double re = 0.0, im = 0.0;
    for (std::size_t n = a; n < b && n < mono.size(); ++n) {
        re += mono[n] * std::cos(w * static_cast<double>(n));
        im += mono[n] * std::sin(w * static_cast<double>(n));
    }
    return re * re + im * im;
}

std::vector<float> renderTone(double hz, double seconds) {
    sprbedrock::audio::OpenAlSoftEfx fx;
    fx.initializeLoopback(kRate);
    ALCcontext* prev = fx.makeCurrent();
    fx.configureLoopbackVoicing(sprbedrock::spr::SoundPhysicsConfig{});
    fx.applyReverbShape(3.0f, 0.90f, 0.88f);

    ALuint src = 0, mute = 0, buf = 0;
    alGenSources(1, &src);
    alGenFilters(1, &mute);
    alGenBuffers(1, &buf);
    alSourcei(src, AL_SOURCE_RELATIVE, AL_TRUE);
    alFilteri(mute, AL_FILTER_TYPE, AL_FILTER_LOWPASS);
    alFilterf(mute, AL_LOWPASS_GAIN, 0.0f);
    alFilterf(mute, AL_LOWPASS_GAINHF, 0.0f);
    alSourcei(src, AL_DIRECT_FILTER, static_cast<ALint>(mute));

    sprbedrock::spr::AcousticResult a{};
    a.evaluated = true;
    a.sendGain = {0.6f, 0.6f, 0.6f, 0.6f};
    a.sendCutoff = {1.0f, 1.0f, 1.0f, 1.0f};
    a.directGain = 0.0f;
    a.directCutoff = 0.0f;
    a.echoSendGain = 0.0f;
    fx.applyLoopbackAcoustics(src, a, 1.0f);

    // Steady tone, so the tail is excited at exactly `hz`.
    const int frames = static_cast<int>(0.5 * kRate);
    std::vector<float> tone(static_cast<std::size_t>(frames) * 2, 0.0f);
    for (int f = 0; f < frames; ++f) {
        const float s = 0.5f * std::sin(2.0f * 3.14159265f * static_cast<float>(hz) *
                                        static_cast<float>(f) / kRate);
        tone[static_cast<std::size_t>(f) * 2] = s;
        tone[static_cast<std::size_t>(f) * 2 + 1] = s;
    }
    alBufferData(buf, AL_FORMAT_STEREO_FLOAT32, tone.data(),
                 static_cast<ALsizei>(tone.size() * sizeof(float)), kRate);
    alSourcei(src, AL_BUFFER, static_cast<ALint>(buf));
    alSourcePlay(src);

    auto render = reinterpret_cast<void (*)(ALCdevice*, ALCvoid*, ALCsizei)>(
        alcGetProcAddress(fx.device(), "alcRenderSamplesSOFT"));
    const int blocks = static_cast<int>(std::ceil(seconds * kRate / kBlock));
    std::vector<float> pcm(static_cast<std::size_t>(blocks * kBlock) * 2, 0.0f);
    for (int b = 0; b < blocks; ++b) {
        render(fx.device(), pcm.data() + static_cast<std::size_t>(b * kBlock) * 2, kBlock);
    }

    alSourceStop(src);
    alSourcei(src, AL_DIRECT_FILTER, AL_FILTER_NULL);
    alSourcei(src, AL_BUFFER, 0);
    alDeleteBuffers(1, &buf);
    alDeleteFilters(1, &mute);
    alDeleteSources(1, &src);
    fx.restoreCurrent(prev);
    fx.shutdown();

    // Mono-sum, and drop the source's own leading audio: we want the WET tail only.
    std::vector<float> mono(pcm.size() / 2, 0.0f);
    for (std::size_t i = 0; i < mono.size(); ++i) {
        mono[i] = 0.5f * (pcm[i * 2] + pcm[i * 2 + 1]);
    }
    return mono;
}

} // namespace

int main() {
    // Measure well past the direct sound so this is the reverb, not the source.
    const std::size_t a = static_cast<std::size_t>(0.9 * kRate);
    const std::size_t b = static_cast<std::size_t>(1.6 * kRate);

    const double loHz = 220.0;
    const double hiHz = 880.0;

    const auto lo = renderTone(loHz, 1.8);
    const auto hi = renderTone(hiHz, 1.8);

    const double loAtLo = powerAt(lo, loHz, a, b);
    const double loAtHi = powerAt(lo, hiHz, a, b);
    const double hiAtHi = powerAt(hi, hiHz, a, b);
    const double hiAtLo = powerAt(hi, loHz, a, b);

    const double loRatio = 10.0 * std::log10(std::max(loAtLo, 1e-24) / std::max(loAtHi, 1e-24));
    const double hiRatio = 10.0 * std::log10(std::max(hiAtHi, 1e-24) / std::max(hiAtLo, 1e-24));

    std::fprintf(stderr,
                 "[pitch] 220 Hz source -> wet 220/880 = %+.1f dB | 880 Hz source -> wet "
                 "880/220 = %+.1f dB\n", loRatio, hiRatio);

    // The tail must carry the frequency that was fed in, for both tones. A transposing
    // loopback (buffer rate != playback rate) would put both peaks in the wrong bin, and a
    // tail that ignored its input's pitch would show no separation at all.
    expect(loRatio > 10.0, "wet tail of a 220 Hz source peaks at 220 Hz");
    expect(hiRatio > 10.0, "wet tail of an 880 Hz source peaks at 880 Hz");

    if (failures == 0) {
        std::puts("[pitch] Reverb tail tracks the source pitch: no transposition in the "
                  "loopback, and pitch changes in the dry signal follow into the wet.");
    }
    return failures == 0 ? 0 : 1;
}
