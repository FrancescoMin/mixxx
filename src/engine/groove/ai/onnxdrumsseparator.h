#pragma once

#include <QMutex>
#include <QString>
#include <QStringList>
#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "engine/groove/ai/drumsseparator.h"

struct SwrContext;

namespace Ort {
struct Env;
struct Session;
} // namespace Ort

namespace mixxx::groove::ai {

/// Production ONNX Runtime C++ Stem separator supporting both:
/// - 2-Stem fast mode (`htdemucs_ft_drums.onnx` or fallback to 4-stem model)
/// - 4-Stem full mode (`htdemucs_fp16weights.onnx` / `htdemucs.onnx` -> Drums/Bass/Other/Vocals)
///
/// Memory & threading contract (8 GB RAM target):
/// - Designed to be called from the single non-RT worker thread in RamStemManager.
/// - Session creation is lazy (first `separateWindow()` call) so startup is instant.
/// - Enforces a STRICT Single Active `Ort::Session` invariant: switching between
///   distinct 2S and 4S model files always releases the previous session before
///   loading the new one so two ONNX graphs never coexist in RAM.
/// - Includes transparent 0-phase resampling via FFmpeg `libswresample` when track
///   sample rate != 44100 Hz, plus strict anti-NaN / finite sample validation.
class OnnxDrumsSeparator final : public IDrumsSeparator {
  public:
    /// Searches `modelSearchDirs` in order for 2S and 4S models.
    /// If no dedicated 2S specialist model exists, 2S falls back to the 4S model
    /// automatically (sharing a single session with 0 ms reload on 2S <-> 4S).
    explicit OnnxDrumsSeparator(
            const QStringList& modelSearchDirs,
            BackendPreference backendPref = BackendPreference::Auto,
            const QString& preferredModelName = QString(),
            const QString& preferredFourStemModelName = QString(),
            int cpuThreads = 0,
            const QString& knownFailedDmlFingerprint = QString());

    /// Direct 2S model path constructor (useful for tests / explicit configuration).
    explicit OnnxDrumsSeparator(
            const QString& explicitModelPath,
            bool preferDirectML = true);

    /// Direct 2S model path constructor with explicit BackendPreference.
    OnnxDrumsSeparator(
            const QString& explicitModelPath,
            BackendPreference backendPref);

    /// Explicit dual-path constructor (2S model + 4S model) for tests / advanced setup.
    OnnxDrumsSeparator(
            const QString& explicitTwoStemModelPath,
            const QString& explicitFourStemModelPath,
            BackendPreference backendPref);

    ~OnnxDrumsSeparator() override;

    OnnxDrumsSeparator(const OnnxDrumsSeparator&) = delete;
    OnnxDrumsSeparator& operator=(const OnnxDrumsSeparator&) = delete;

    bool isModelAvailable() const override;
    bool supportsFourStem() const override;
    ExecutionBackend activeBackend() const override;

    BackendPreference backendPreference() const override;
    int cpuThreads() const override;
    bool wasDirectMlSkippedByCache() const override;
    QString lastFallbackReason() const override;
    QString detectedGpuFingerprint() const override;

    void setKnownFailedDirectMlFingerprint(const QString& fingerprint) override;
    void setDirectMlFallbackCallback(DirectMlFallbackCallback callback) override;
    void reconfigureBackend(
            BackendPreference pref,
            int cpuThreads,
            bool resetDmlFallback) override;
    void rescanModels(
            const QStringList& modelSearchDirs,
            const QString& preferredModelName = QString(),
            const QString& preferredFourStemModelName = QString()) override;

    QString twoStemModelPath() const override {
        return modelPath();
    }

    QString modelPath() const;
    QString fourStemModelPath() const override;

    /// Currently loaded model path in the single active `Ort::Session` (empty if none).
    QString activeSessionModelPath() const;

    /// True if an `Ort::Session` is currently instantiated in RAM.
    bool hasActiveSession() const override;

    /// Total number of `Ort::Session` creations performed by this separator.
    int sessionInitCount() const noexcept {
        return m_sessionInitCount.load(std::memory_order_acquire);
    }

    /// Release the active `Ort::Session` immediately (e.g. to reclaim RAM).
    void releaseSession() override;

    /// Detect system RAM, logical CPU cores, and DXGI GPU adapter info on Windows
    /// to build a deterministic GPU+driver fingerprint and hardware recommendations.
    static HardwareAiProfile detectHardwareAiProfile();

    /// Compute recommended ONNX CPU intra-op thread count for auto mode (`0`).
    static int computeAutoCpuThreads(int logicalCores, uint64_t totalRamMb) noexcept;

    /// Returns true on integrated GPUs or adapters with < 3.5 GB dedicated VRAM
    /// where disabling DirectML graph fusion & metacommands avoids Windows WDDM
    /// TDR (>2 s GPU command-list hangs). Returns false on discrete GPUs (>= 3.5 GB)
    /// so full DirectML graph optimization & metacommands stay enabled.
    static bool shouldUseConservativeDirectMlOptions(
            const HardwareAiProfile& profile) noexcept;

    /// Clear cached `libswresample` group-delay measurements (for unit tests).
    static void clearResamplerDelayCache();

    /// RAII wrapper around a reusable FFmpeg `SwrContext` keyed by `(srcRate, dstRate)`
    /// so 48/96 kHz tracks do not rebuild the polyphase Kaiser filter bank 4× per chunk.
    class ReusableSwrContext {
      public:
        ReusableSwrContext() = default;
        ~ReusableSwrContext();

        ReusableSwrContext(const ReusableSwrContext&) = delete;
        ReusableSwrContext& operator=(const ReusableSwrContext&) = delete;

        void reset() noexcept;

        SwrContext* getOrInit(int srcSampleRate, int dstSampleRate);

        int allocCount() const noexcept {
            return m_allocCount;
        }

        int srcSampleRate() const noexcept {
            return m_srcSampleRate;
        }

        int dstSampleRate() const noexcept {
            return m_dstSampleRate;
        }

      private:
        SwrContext* m_pCtx = nullptr;
        int m_srcSampleRate = 0;
        int m_dstSampleRate = 0;
        int m_allocCount = 0;
    };

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            const std::atomic<bool>& cancelFlag) override;

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            AiStemMode mode,
            const std::atomic<bool>& cancelFlag) override;

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            AiStemMode mode,
            const std::atomic<bool>& cancelFlag,
            bool includeOtherStem) override;

    /// Zero-phase stereo interleaved resampler using FFmpeg `libswresample`.
    /// Calibrates exact FIR group delay via a tiny impulse probe so the output
    /// has 0-frame phase offset relative to the input (critical for `Mix - Drums`).
    /// Public static helper so it can be directly unit-tested.
    static std::vector<float> resampleStereoZeroPhase(
            const float* pSrcStereo,
            SINT srcFrames,
            int srcSampleRate,
            int dstSampleRate,
            SINT expectedDstFrames);

    /// Returns true iff every sample in `samples` is finite and within `[-maxAbs, maxAbs]`.
    static bool validateFiniteSamples(
            const float* pSamples,
            std::size_t count,
            float maxAbs = 16.0f) noexcept;

    /// Discover the first existing 2-stem Drums model file across `searchDirs`.
    /// If `preferredModelName` is non-empty, checks it as an absolute path or
    /// filename inside `searchDirs` first.
    static QString findModelFile(
            const QStringList& searchDirs,
            const QString& preferredModelName = QString());

    /// Discover the first existing 4-stem ONNX model file across `searchDirs`
    /// (`htdemucs_fp16weights.onnx`, `htdemucs.onnx`, `htdemucs_4s*.onnx`, `htdemucs_ft.onnx`).
    /// Never matches single-stem Drums specialists (`htdemucs_ft_drums*.onnx`).
    static QString findFourStemModelFile(
            const QStringList& searchDirs,
            const QString& preferredFourStemModelName = QString());

    /// Static zero-phase resampler backed by caller-owned scratch vectors and an
    /// optional reusable `SwrContext` to eliminate repeated multi-MB heap allocations
    /// and polyphase filter-bank rebuilds across chunks (S4 / Step 11).
    static bool resampleStereoZeroPhaseInto(
            const float* pSrcStereo,
            SINT srcFrames,
            int srcSampleRate,
            int dstSampleRate,
            SINT expectedDstFrames,
            std::vector<float>* pOutStereo,
            std::vector<float>* pPadScratch,
            std::vector<float>* pRawOutScratch,
            ReusableSwrContext* pReusableSwr = nullptr);

  private:
    bool ensureSessionInitialized(const QString& targetModelPath, bool forceCpu);
    bool runInference44k(
            const float* pMixStereo44k,
            SINT frames44k,
            AiStemMode mode,
            bool includeOtherStem,
            std::vector<float>* pOutDrumsStereo44k,
            std::array<std::vector<float>, 4>* pOutFourStems44k,
            QString* pOutError = nullptr);
    void notifyDirectMlFallbackLocked(const QString& reason);
    void releaseSessionLocked();
    void requestReleaseSessionNonBlocking();

    mutable QMutex m_configMutex;
    QString m_modelPath;
    QString m_fourStemModelPath;
    BackendPreference m_backendPref = BackendPreference::Auto;
    int m_cpuThreads = 0; // 0 = Auto
    bool m_preferDirectML = true;
    bool m_useConservativeDml = true;
    QString m_detectedGpuFingerprint;
    QString m_knownFailedDmlFingerprint;
    QString m_lastFallbackReason;
    DirectMlFallbackCallback m_fallbackCallback;
    std::atomic<bool> m_skippedDmlByCache{false};
    std::atomic<bool> m_modelAvailable{false};
    std::atomic<bool> m_fourStemAvailable{false};
    std::atomic<uint8_t> m_backend{static_cast<uint8_t>(ExecutionBackend::None)};
    std::atomic<int> m_sessionInitCount{0};
    std::atomic<bool> m_pendingSessionRelease{false};

#ifdef __GROOVE_AI_STEMS__
    mutable QMutex m_sessionMutex;
    std::unique_ptr<Ort::Env> m_pEnv;
    std::unique_ptr<Ort::Session> m_pSession;
    QString m_loadedModelPath;
    std::string m_inputName;
    std::string m_outputName;
    SINT m_modelSegmentFrames = kDefaultModelSegmentFrames;
    bool m_outputIs4D = true;
    int m_outputStemCount = 4;
    int m_drumsStemIdx = 0;

    // Reusable worker-thread scratch buffers & SwrContexts (allocated once on first
    // inference and released in releaseSession() to keep idle RAM footprint minimal).
    std::vector<float> m_planarInput;
    std::vector<float> m_resamplePadScratch;
    std::vector<float> m_resampleOutScratch;
    std::vector<float> m_resampledInScratch;
    std::vector<float> m_drums44kScratch;
    std::array<std::vector<float>, 4> m_stems44kScratch;
    ReusableSwrContext m_swrIn;
    ReusableSwrContext m_swrOut;
#endif
};

} // namespace mixxx::groove::ai
