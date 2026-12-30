#pragma once

#include <cstddef>
#include <vector>

#include "util/types.h"

namespace mixxx::groove {

enum class DrumReleaseMode : int {
    Echo = 0,
    VinylBrake = 1,
    Backspin = 2,
};

/// Per-callback parameters for DrumFXBus::process().
/// Read lock-free from ControlObjects by DrumSwap.
struct DrumFXParams {
    // M3a: Drum Roll
    bool rollEnabled = false;
    double rollSizeBeats = 0.25; // 0.0625, 0.125, 0.25, 0.5, 1.0

    // M3b: Drum Trans
    bool transEnabled = false;
    double transSizeBeats = 0.25; // 0.0625, 0.125, 0.25
    double transDuty = 0.5;       // 0.1 .. 0.9

    // M3c: Drum Release
    bool releaseEnabled = false;
    int releaseMode = 0; // 0 = Echo, 1 = Vinyl Brake, 2 = Backspin

    // Deck timing context
    double beatPosStart = 0.0;
    double dBeatPerFrame = 0.0;
    double localBpm = 128.0;
    double actualSpeed = 1.0;
    double sampleRate = 44100.0;
    bool quantizeEnabled = false;
    bool hasValidBeatGrid = false;
    bool isPaused = false;
};

/// Post-Swap real-time Drum FX processor (Roll -> Trans -> Release).
///
/// Pre-allocated entirely at construction; zero heap allocations, zero mutexes,
/// and zero I/O in process() / reset().
class DrumFXBus {
  public:
    static constexpr double kRollRingDurationSeconds = 4.0;
    static constexpr double kReleaseRingDurationSeconds = 3.0;
    static constexpr double kEchoDelayDurationSeconds = 2.0;

    static constexpr double kRollMicroFadeSeconds = 0.003;     // 3 ms
    static constexpr double kRollExitFadeSeconds = 0.005;      // 5 ms
    static constexpr double kTransEnvSeconds = 0.0025;         // 2.5 ms
    static constexpr double kReleaseDryFadeOutSeconds = 0.005; // 5 ms
    static constexpr double kReleaseDryFadeInSeconds = 0.008;  // 8 ms

    static constexpr double kEchoDelayBeats = 0.5;
    static constexpr float kEchoFeedback = 0.55f;
    static constexpr double kBrakeDurationBeats = 0.75;
    static constexpr double kBackspinDurationBeats = 0.5;
    static constexpr double kBackspinStartSpeed = 1.5;
    static constexpr double kBackspinEndSpeed = 3.5;

    static constexpr int kBeatsPerBar = 4;

    explicit DrumFXBus(double maxSampleRate = 48000.0);

    DrumFXBus(const DrumFXBus&) = delete;
    DrumFXBus& operator=(const DrumFXBus&) = delete;

    /// Audio-thread (lock-free, zero allocations): process stereo Drums in-place.
    void process(CSAMPLE* pStereo,
            std::size_t numFrames,
            const DrumFXParams& params) noexcept;

    /// Audio-thread (lock-free, zero allocations): clear DSP state and tails.
    void reset() noexcept;

    static double sanitizeRollSize(double raw) noexcept;
    static double sanitizeTransSize(double raw) noexcept;
    static double sanitizeTransDuty(double raw) noexcept;
    static int sanitizeReleaseMode(double raw) noexcept;

  private:
    enum class RollState {
        Off,
        Active,
        Exiting,
    };

    enum class ReleaseState {
        Off,
        Active,
        ArmedReturn,
        CrossfadingIn,
    };

    void processRoll(CSAMPLE* pStereo,
            std::size_t numFrames,
            const DrumFXParams& params) noexcept;
    void processTrans(CSAMPLE* pStereo,
            std::size_t numFrames,
            const DrumFXParams& params) noexcept;
    void processRelease(CSAMPLE* pStereo,
            std::size_t numFrames,
            const DrumFXParams& params) noexcept;

    static double computeFramesPerBeat(const DrumFXParams& params) noexcept;
    static bool findDownbeatCrossingFrame(double beatPosStart,
            double dBeatPerFrame,
            std::size_t numFrames,
            std::size_t* pOutTriggerFrame) noexcept;
    static void readRingLinear(const std::vector<CSAMPLE>& ringStereo,
            std::size_t capacityFrames,
            double posFrames,
            CSAMPLE* pOutL,
            CSAMPLE* pOutR) noexcept;
    static CSAMPLE flushDenormal(CSAMPLE x) noexcept;

    // Pre-allocated Roll ring buffer (4 s stereo)
    std::vector<CSAMPLE> m_rollRing;
    std::size_t m_rollCapacityFrames = 0;
    std::size_t m_rollWritePos = 0;
    std::size_t m_rollFilledFrames = 0;
    RollState m_rollState = RollState::Off;
    std::size_t m_rollFrozenEndPos = 0;
    std::size_t m_rollStartPos = 0;
    std::size_t m_rollLengthFrames = 1;
    std::size_t m_rollReadOffset = 0;
    std::size_t m_rollPreAvailable = 0;
    float m_rollMixAlpha = 0.0f;

    // Trans gate envelope state
    float m_transEnv = 1.0f;

    // Pre-allocated Release ring buffer (3 s stereo, Brake & Backspin)
    std::vector<CSAMPLE> m_releaseRing;
    std::size_t m_releaseCapacityFrames = 0;
    std::size_t m_releaseWritePos = 0;

    // Pre-allocated Echo delay line (2 s stereo)
    std::vector<CSAMPLE> m_echoBuf;
    std::size_t m_echoCapacityFrames = 0;
    std::size_t m_echoWritePos = 0;
    std::size_t m_echoDelayFrames = 1;

    // Release state machine
    ReleaseState m_releaseState = ReleaseState::Off;
    int m_activeReleaseMode = 0;
    float m_releaseDryGain = 1.0f;

    // Vinyl Brake state
    double m_brakeReadPos = 0.0;
    double m_brakeDurationFrames = 1.0;
    double m_brakeElapsedFrames = 0.0;

    // Backspin state
    double m_backspinReadPos = 0.0;
    double m_backspinDurationFrames = 1.0;
    double m_backspinElapsedFrames = 0.0;
};

} // namespace mixxx::groove
