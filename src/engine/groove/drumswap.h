#pragma once

#include <QMetaObject>
#include <QMutex>
#include <QString>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "audio/frame.h"
#include "engine/groove/drumfxbus.h"
#include "engine/groove/groovebank.h"
#include "engine/groove/grooveloopplayer.h"
#include "track/beats.h"
#include "util/samplebuffer.h"
#include "util/types.h"

class ControlObject;
class ControlPotmeter;
class ControlPushButton;

namespace mixxx::groove {

/// Per-callback deck timing context passed from EngineDeck::processStem().
struct GrooveProcessContext {
    double playPosStartFrames = 0.0;
    double playPosEndFrames = 0.0;
    double actualSpeed = 0.0;
    double localBpm = 128.0;
    double engineSampleRate = 44100.0;
    bool quantizeEnabled = false;
    bool didSeek = false;
    bool isPaused = false;
};

/// Immutable beatgrid snapshot published lock-free to the audio thread.
struct BeatGridSnapshot {
    bool isConstantTempo = false;
    double firstBeatFrame = 0.0;
    double beatLengthFrames = 0.0;
    mixxx::BeatsPointer pBeats; // only used when !isConstantTempo

    bool frameToBeatPos(double framePos, double* pOutBeatPos) const noexcept;
};

/// Per-deck Drum Swap controller and real-time Drum Capture / Drum Swap /
/// DrumFXBus processor. Exposes [ChannelN_groove] ControlObjects and executes
/// 100% lock-free in EngineDeck::processStem().
class DrumSwap {
  public:
    static constexpr double kCrossfadeDurationSeconds = 0.008; // 8 ms (5-10 ms spec)
    static constexpr double kMaxCaptureDurationSeconds = 16.0; // 4 bars down to 60 BPM
    static constexpr int kBeatsPerBar = 4;

    explicit DrumSwap(const QString& grooveGroup, double initialSampleRate = 48000.0);
    ~DrumSwap();

    DrumSwap(const DrumSwap&) = delete;
    DrumSwap& operator=(const DrumSwap&) = delete;

    void setGrooveBank(GrooveBank* pBank) noexcept {
        m_pBank.store(pBank, std::memory_order_release);
    }

    /// Non-RT: publish a new beatgrid snapshot (called on track load / beatgrid edit).
    void updateBeatGrid(mixxx::BeatsPointer pBeats);

    /// Non-RT: drain completed SPSC drum capture staging buffers and publish them
    /// as immutable GrooveSlots into GrooveBank. Returns number of published captures.
    int publishPendingCaptures();

    /// Lock-free / non-RT accessors for UI helper indicators.
    bool isSwapEnabled() const noexcept;
    bool isSwapArmed() const noexcept;

    /// Audio-thread (lock-free): process the stereo Drums stem buffer in-place:
    /// 1) Drum Capture (pre-Swap dry), 2) Drum Swap crossfade, 3) DrumFXBus (post-Swap).
    void processDrums(CSAMPLE* pDrumsStereo,
            std::size_t numFrames,
            const GrooveProcessContext& ctx) noexcept;

    /// Audio-thread (lock-free): called when the loaded track has no stems yet.
    /// Keeps drum_swap_armed synchronized and cleanly resets capture / FX state.
    void processNoStems() noexcept;

    /// Audio-thread / test helper: snap arbitrary control value to {0.5, 1.0, 2.0}.
    static double sanitizeRateMultiplier(double raw) noexcept;

    /// Audio-thread / test helper: snap arbitrary control value to {1, 2, 4} bars.
    static int sanitizeCaptureBars(double raw) noexcept;

    /// Helper: detect downbeat (beat % kBeatsPerBar == 0) crossing within a block.
    /// Returns true and writes the frame offset in [0, numFrames) if crossed.
    static bool findDownbeatCrossingFrame(double beatPosStart,
            double dBeatPerFrame,
            std::size_t numFrames,
            std::size_t* pOutTriggerFrame) noexcept;

  private:
    enum class SwapState {
        Off,
        Armed,
        Active,
        CrossfadingOut,
    };

    enum class CaptureState {
        Idle,
        Armed,
        Capturing,
    };

    enum class CaptureBufferState : uint8_t {
        Free = 0,
        Ready = 1,
    };

    /// Pre-allocated SPSC staging buffer for lock-free RT -> non-RT capture handoff.
    struct CaptureStagingBuffer {
        std::vector<CSAMPLE> pcmStereo;
        std::size_t frameCount = 0;
        double sampleRate = 44100.0;
        double bpm = 128.0;
        double numBeats = 16.0;
        int targetSlot = 0;
        int bars = 4;
        std::atomic<uint8_t> state{static_cast<uint8_t>(CaptureBufferState::Free)};
    };

    struct RetiredBeatGrid {
        const BeatGridSnapshot* ptr;
        uint64_t retiredAtEpoch;
    };

    void processCapture(const CSAMPLE* pDryDrumsStereo,
            std::size_t numFrames,
            double beatPosStart,
            double dBeatPerFrame,
            bool hasValidBeatGrid,
            const GrooveProcessContext& ctx) noexcept;

    void finalizeCaptureBuffer(double sr, double effectiveBpm) noexcept;

    void updateArmedControl(bool armed) noexcept;
    void updateSlotLoadedControl(bool loaded) noexcept;
    void updateCaptureActiveControl(bool active) noexcept;

    std::atomic<GrooveBank*> m_pBank{nullptr};

    // Declared before ControlObjects so signal lambdas remain valid until controls disconnect.
    std::atomic<bool> m_captureTriggerPending{false};

    // [ChannelN_groove] ControlObjects — Drum Swap (Step 1)
    std::unique_ptr<ControlPushButton> m_pDrumSwapEnabled;
    std::unique_ptr<ControlObject> m_pDrumSwapSlot;
    std::unique_ptr<ControlPotmeter> m_pDrumSwapGain;
    std::unique_ptr<ControlObject> m_pDrumSwapRateMult;
    std::unique_ptr<ControlObject> m_pDrumSwapArmed;
    std::unique_ptr<ControlObject> m_pDrumSwapSlotLoaded;

    // [ChannelN_groove] ControlObjects — Drum Capture (Step 2)
    std::unique_ptr<ControlObject> m_pDrumCaptureBars;
    std::unique_ptr<ControlPushButton> m_pDrumCaptureTrigger;
    std::unique_ptr<ControlObject> m_pDrumCaptureTargetDisplay;
    std::unique_ptr<ControlObject> m_pDrumCaptureTargetSlot;
    QMetaObject::Connection m_captureTargetDisplayConn;
    std::unique_ptr<ControlObject> m_pDrumCaptureActive;

    // [ChannelN_groove] ControlObjects — DrumFXBus (Step 2)
    std::unique_ptr<ControlPushButton> m_pDrumRollEnabled;
    std::unique_ptr<ControlObject> m_pDrumRollSize;
    std::unique_ptr<ControlPushButton> m_pDrumTransEnabled;
    std::unique_ptr<ControlObject> m_pDrumTransSize;
    std::unique_ptr<ControlPotmeter> m_pDrumTransDuty;
    std::unique_ptr<ControlPushButton> m_pDrumReleaseEnabled;
    std::unique_ptr<ControlObject> m_pDrumReleaseMode;

    // Lock-free BeatGridSnapshot publication + non-RT reclamation
    std::atomic<const BeatGridSnapshot*> m_pBeatGrid{nullptr};
    std::atomic<uint64_t> m_beatEpoch{0};
    QMutex m_beatNonRtMutex;
    std::vector<RetiredBeatGrid> m_retiredBeatGrids;

    // Lock-free SPSC double-buffer for Drum Capture (pre-allocated in ctor)
    std::array<CaptureStagingBuffer, 2> m_captureBuffers;
    std::size_t m_captureCapacityFrames = 0;
    std::atomic<bool> m_hasPendingCapture{false};

    // Audio-thread-only Capture state
    CaptureState m_captureState = CaptureState::Idle;
    int m_captureWriteBufIdx = 0;
    std::size_t m_captureWriteFrame = 0;
    double m_capturedBeats = 0.0;
    double m_captureTargetBeats = 16.0;
    int m_captureTargetSlot = 0;
    int m_captureBars = 4;

    // Pre-allocated RT working buffer for GrooveLoopPlayer output
    mixxx::SampleBuffer m_wetBuffer;

    // Post-Swap DrumFXBus (pre-allocated in ctor)
    DrumFXBus m_drumFxBus;

    // Audio-thread-only Swap DSP state
    SwapState m_state = SwapState::Off;
    int m_activeSlotIndex = 0;
    CSAMPLE_GAIN m_xfadeAlpha = 0.0f;
    CSAMPLE_GAIN m_lastSwapGain = 1.0f;
    double m_fallbackBeatPos = 0.0;
    bool m_lastArmedReported = false;
    bool m_lastSlotLoadedReported = false;
    bool m_lastCaptureActiveReported = false;
};

} // namespace mixxx::groove
