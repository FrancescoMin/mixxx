#pragma once

#include <QString>
#include <QStringList>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

#include "util/types.h"

namespace mixxx::groove::ai {

/// User-selectable AI stem separation mode (`[DrumSwap],ai_stem_mode`).
enum class AiStemMode : uint8_t {
    TwoStem = 0,  // 2S Rapida: Drums + Residual (~52 MB / 5 min in int16)
    FourStem = 1, // 4S Completa: Drums + Bass + Other + Vocals (~208 MB / 5 min)
};

/// User-selectable AI stem persistence mode (`[DrumSwap],ai_stem_storage`).
enum class AiStemStorageMode : uint8_t {
    SessionRam = 0,      // Volatile session RAM LRU cache
    PermanentStemMp4 = 1 // Native .stem.mp4 export & shadow-load (Step 7)
};

constexpr int aiStemPairCount(AiStemMode mode) noexcept {
    return (mode == AiStemMode::FourStem) ? 4 : 2;
}

constexpr int aiStemChannelCount(AiStemMode mode) noexcept {
    return aiStemPairCount(mode) * 2;
}

/// User-configurable backend selection for `[DrumSwap] ai_stem_backend`.
enum class BackendPreference : uint8_t {
    Auto = 0,     // Try DirectML first, fall back to CPU automatically
    DirectML = 1, // Force DirectML only (no silent CPU fallback)
    Cpu = 2,      // Force CPUExecutionProvider immediately (skips DirectML init/TDR)
};

inline BackendPreference parseBackendPreference(const QString& raw) {
    const QString norm = raw.trimmed().toLower();
    if (norm == QStringLiteral("cpu")) {
        return BackendPreference::Cpu;
    }
    if (norm == QStringLiteral("directml") || norm == QStringLiteral("dml") ||
            norm == QStringLiteral("gpu")) {
        return BackendPreference::DirectML;
    }
    return BackendPreference::Auto;
}

inline QString backendPreferenceToString(BackendPreference pref) {
    switch (pref) {
    case BackendPreference::DirectML:
        return QStringLiteral("directml");
    case BackendPreference::Cpu:
        return QStringLiteral("cpu");
    case BackendPreference::Auto:
    default:
        return QStringLiteral("auto");
    }
}

/// Active inference backend reported by a drums separator.
enum class ExecutionBackend : uint8_t {
    None = 0,
    DirectML = 1,
    CpuFallback = 2,
    Mock = 3,
};

/// Detected system hardware profile and recommended Groove AI configuration
/// (targets 8 GB RAM / Intel Iris Xe laptops as well as 16 GB+ / dGPU rigs).
struct HardwareAiProfile {
    uint64_t totalRamMb = 0;
    uint64_t availableRamMb = 0;
    int logicalCpuCores = 1;
    QString gpuName;
    uint64_t gpuDedicatedVramMb = 0;
    bool isIntegratedGpu = true;
    QString gpuDriverVersion;
    QString gpuFingerprint;

    int recommendedCacheMb = 1024;
    AiStemMode recommendedMode = AiStemMode::TwoStem;
    AiStemStorageMode recommendedStorage = AiStemStorageMode::PermanentStemMp4;
    BackendPreference recommendedBackend = BackendPreference::Cpu;
    bool recommendedFinishUnloaded = false;
    int recommendedCpuThreads = 2;
};

/// Callback invoked when DirectML fails at runtime in `Auto` mode so the host
/// can persist the GPU+driver fingerprint and skip future ~14 s TDR stalls.
using DirectMlFallbackCallback = std::function<void(
        const QString& gpuFingerprint,
        const QString& reason)>;

/// Result of separating a single stereo context window into 1 stem (TwoStem)
/// or 4 stems (FourStem: Drums / Bass / Other / Vocals).
struct SeparatorChunkResult {
    bool ok = false;
    bool usedCpuFallback = false;
    AiStemMode mode = AiStemMode::TwoStem;
    /// TwoStem: interleaved stereo float32 PCM (`numFrames * 2` samples) at the
    /// caller's `inputSampleRate`, time-aligned with 0-frame phase offset.
    std::vector<float> drumsStereo;
    /// FourStem: interleaved stereo float32 PCM (`numFrames * 2` samples each)
    /// at the caller's `inputSampleRate`. Fixed stem order:
    /// `[0]=Drums, [1]=Bass, [2]=Other, [3]=Vocals`.
    std::array<std::vector<float>, 4> stemsStereo;
};

/// Abstract non-RT Drums stem separator interface.
/// Allows RamStemManager to be unit-tested with deterministic mock separators
/// while running ONNX Runtime DirectML / CPU in production.
class IDrumsSeparator {
  public:
    static constexpr int kDefaultModelSampleRate = 44100;
    static constexpr SINT kDefaultModelSegmentFrames = 343980; // ~7.80 s @ 44.1 kHz
    static constexpr SINT kDefaultModelOverlapFrames = 85994;  // 25% total context overlap

    virtual ~IDrumsSeparator() = default;

    /// Returns true if a model/backend is ready to separate audio.
    virtual bool isModelAvailable() const = 0;

    /// Returns true if native 4-stem (Drums/Bass/Other/Vocals) separation is
    /// supported and its model is available (Step 6+).
    virtual bool supportsFourStem() const {
        return false;
    }

    /// Returns the currently active execution backend.
    virtual ExecutionBackend activeBackend() const = 0;

    /// Diagnostics & live reconfiguration hooks (default no-ops for mocks).
    virtual QString twoStemModelPath() const {
        return {};
    }
    virtual QString fourStemModelPath() const {
        return {};
    }
    virtual BackendPreference backendPreference() const {
        return BackendPreference::Auto;
    }
    virtual int cpuThreads() const {
        return 0;
    }
    virtual bool wasDirectMlSkippedByCache() const {
        return false;
    }
    virtual QString lastFallbackReason() const {
        return {};
    }
    virtual QString detectedGpuFingerprint() const {
        return {};
    }
    virtual void setKnownFailedDirectMlFingerprint(const QString& /*fingerprint*/) {
    }
    virtual void setDirectMlFallbackCallback(DirectMlFallbackCallback /*callback*/) {
    }
    virtual void reconfigureBackend(
            BackendPreference /*pref*/,
            int /*cpuThreads*/,
            bool /*resetDmlFallback*/) {
    }
    virtual void rescanModels(
            const QStringList& /*modelSearchDirs*/,
            const QString& /*preferredModelName*/ = QString(),
            const QString& /*preferredFourStemModelName*/ = QString()) {
    }
    virtual void releaseSession() {
    }
    virtual bool hasActiveSession() const {
        return false;
    }

    /// Native sample rate expected by the model.
    virtual int modelSampleRate() const {
        return kDefaultModelSampleRate;
    }

    /// Fixed segment length (in model-rate frames) expected by the model.
    virtual SINT modelSegmentFrames() const {
        return kDefaultModelSegmentFrames;
    }

    /// Total overlap (left guard + right guard) in model-rate frames.
    virtual SINT modelOverlapFrames() const {
        return kDefaultModelOverlapFrames;
    }

    /// Separate a stereo interleaved context window (`numFrames` frames at
    /// `inputSampleRate`) and return the time-aligned Drums stem at
    /// `inputSampleRate`. Non-RT only (called from RamStemManager worker).
    virtual SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            const std::atomic<bool>& cancelFlag) = 0;

    /// Mode-aware separation overload supporting both TwoStem (Drums) and
    /// FourStem (Drums / Bass / Other / Vocals). Default implementation keeps
    /// existing 2-stem mock separators source-compatible.
    virtual SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            AiStemMode mode,
            const std::atomic<bool>& cancelFlag) {
        if (mode == AiStemMode::FourStem) {
            return SeparatorChunkResult{};
        }
        return separateWindow(pMixStereo, numFrames, inputSampleRate, cancelFlag);
    }

    /// Optional hint overload allowing RamStemManager to skip unpacking and
    /// resampling the `Other` stem in FourStem mode (since Other is reconstructed
    /// coherently as `Mix - (Drums + Bass + Vocals)`).
    virtual SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            AiStemMode mode,
            const std::atomic<bool>& cancelFlag,
            bool /*includeOtherStem*/) {
        return separateWindow(pMixStereo, numFrames, inputSampleRate, mode, cancelFlag);
    }
};

} // namespace mixxx::groove::ai
