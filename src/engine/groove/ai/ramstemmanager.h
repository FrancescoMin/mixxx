#pragma once

#include <QString>
#include <QStringList>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "engine/groove/ai/drumsseparator.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/ai/stemmp4writer.h"
#include "track/track_decl.h"
#include "util/types.h"

namespace mixxx::groove::ai {

class PermanentStemStore;

/// Per-track permanent `.stem.mp4` disk persistence state for
/// `[ChannelN_groove],ai_stem_disk_cached`.
enum class DiskStemState : int {
    None = 0,   // RAM-only / not saved on disk
    Saving = 1, // Background 4S preparation or FFmpeg .stem.mp4 export active
    Saved = 2,  // Valid .stem.mp4 saved on disk (or shadow-loaded from disk)
};

/// ControlObject status codes for `[ChannelN_groove],ai_stem_status`.
enum class AiStemStatus : int {
    IdleOrNativeStem = 0,
    Separating = 1,
    Ready = 2,
    FallbackCpu = 3,
    ErrorOrMissingModel = 4,
    Disabled = 5,
};

/// Optional custom stereo window decoder callback (used by unit tests so tests
/// can feed synthetic PCM without hitting disk).
/// Must write `(winEndFrame - winStartFrame) * 2` interleaved float32 samples
/// into `pOutStereo` and return true on success.
using AudioWindowReaderFn = std::function<bool(
        SINT winStartFrame, SINT winEndFrame, float* pOutStereo)>;

/// Lightweight descriptor for a Library batch pre-analysis `.stem.mp4` job.
/// Held in a small FIFO queue and materialized into RAM one track at a time
/// (strictly lower priority than pinned decks) to prevent RAM spikes on 8 GB hosts.
struct BatchPreAnalyzeItem {
    QString trackKey;
    QString fileLocation;
    TrackPointer pTrack;
    int sampleRate = 0;        // Optional (probed automatically from audio file if <= 0)
    SINT totalFrames = 0;      // Optional (probed automatically from audio file if <= 0)
    AudioWindowReaderFn customReader;
};

/// Live observability snapshot of the Library batch pre-analysis queue.
struct BatchPreAnalysisStats {
    bool active = false;
    bool paused = false;
    int queuedRemaining = 0; // Pending + currently active track
    int completedCount = 0;
    int failedCount = 0;
    int totalCount = 0;
    int currentTrackProgressPct = 0;
    int estimatedRemainingSec = -1; // -1 when not yet estimable
    QString currentTrackLocation;
};

/// Session-scoped RAM LRU cache and single background worker for on-load AI
/// Drums separation (`htdemucs_ft_drums.onnx` via ONNX Runtime DirectML / CPU).
///
/// Key guarantees:
/// - Single low-priority background worker thread (avoids GPU contention with
///   Mixxx's OpenGL waveform UI on shared Intel Iris Xe iGPU).
/// - Dynamic playhead-first scheduling across all active pinned decks.
/// - Immediate cooperative cancellation on track unload/change while keeping
///   already-ready chunks warm in the LRU cache for the session.
/// - Epoch-based lock-free reclamation so the audio thread never takes a mutex
///   and never reads a freed RamStemTrackBuffer.
class RamStemManager {
  public:
    static constexpr std::size_t kDefaultMaxCacheBytes =
            static_cast<std::size_t>(1024) * 1024 * 1024; // 1024 MiB
    static constexpr int kDefaultIdleSessionReleaseSec = 300;

    /// Production constructor: creates an OnnxDrumsSeparator searching `modelSearchDirs`.
    explicit RamStemManager(
            const QStringList& modelSearchDirs,
            std::size_t maxCacheBytes = kDefaultMaxCacheBytes,
            BackendPreference backendPref = BackendPreference::Auto,
            const QString& preferredModelName = QString(),
            const QString& preferredFourStemModelName = QString(),
            int cpuThreads = 0,
            const QString& knownFailedDmlFingerprint = QString());

    /// Dependency-injection constructor (for tests with deterministic mock separators).
    explicit RamStemManager(
            std::unique_ptr<IDrumsSeparator> pSeparator,
            std::size_t maxCacheBytes = kDefaultMaxCacheBytes);

    ~RamStemManager();

    RamStemManager(const RamStemManager&) = delete;
    RamStemManager& operator=(const RamStemManager&) = delete;

    /// Returns true if an AI separator backend/model is available.
    bool isAvailable() const noexcept {
        return m_pSeparator && m_pSeparator->isModelAvailable();
    }

    /// Returns true if native 4-stem AI separation is available (Step 6+).
    bool isFourStemAvailable() const noexcept {
        return m_pSeparator && m_pSeparator->supportsFourStem();
    }

    ExecutionBackend activeBackend() const noexcept {
        return m_pSeparator ? m_pSeparator->activeBackend() : ExecutionBackend::None;
    }

    QString twoStemModelPath() const {
        return m_pSeparator ? m_pSeparator->twoStemModelPath() : QString();
    }

    QString fourStemModelPath() const {
        return m_pSeparator ? m_pSeparator->fourStemModelPath() : QString();
    }

    BackendPreference backendPreference() const {
        return m_pSeparator ? m_pSeparator->backendPreference() : BackendPreference::Auto;
    }

    int cpuThreads() const {
        return m_pSeparator ? m_pSeparator->cpuThreads() : 0;
    }

    bool wasDirectMlSkippedByCache() const {
        return m_pSeparator && m_pSeparator->wasDirectMlSkippedByCache();
    }

    QString lastFallbackReason() const {
        return m_pSeparator ? m_pSeparator->lastFallbackReason() : QString();
    }

    QString detectedGpuFingerprint() const {
        return m_pSeparator ? m_pSeparator->detectedGpuFingerprint() : QString();
    }

    void setKnownFailedDirectMlFingerprint(const QString& fingerprint) {
        if (m_pSeparator) {
            m_pSeparator->setKnownFailedDirectMlFingerprint(fingerprint);
        }
    }

    void setDirectMlFallbackCallback(DirectMlFallbackCallback callback) {
        if (m_pSeparator) {
            m_pSeparator->setDirectMlFallbackCallback(std::move(callback));
        }
    }

    void reconfigureBackend(
            BackendPreference pref,
            int cpuThreads,
            bool resetDmlFallback);

    void rescanModels(
            const QStringList& modelSearchDirs,
            const QString& preferredModelName = QString(),
            const QString& preferredFourStemModelName = QString());

    void releaseSeparatorSession() {
        if (m_pSeparator) {
            m_pSeparator->releaseSession();
        }
    }

    bool hasActiveSeparatorSession() const {
        return m_pSeparator && m_pSeparator->hasActiveSession();
    }

    /// Configure automatic idle ONNX session release timeout in seconds
    /// (`0` disables auto-release; default `300` s to keep sessions warm during
    /// typical DJ set transitions while reclaiming ~350-500 MB RAM when idle).
    void setIdleSessionReleaseSeconds(int seconds) {
        const int clamped = std::max(0, seconds);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_idleReleaseMs.store(clamped * 1000, std::memory_order_release);
            m_idleConfigRevision.fetch_add(1, std::memory_order_release);
        }
        m_cv.notify_one();
    }

    int idleSessionReleaseSeconds() const noexcept {
        return m_idleReleaseMs.load(std::memory_order_acquire) / 1000;
    }

    /// Sub-second idle timeout setter for fast deterministic unit tests.
    void setIdleSessionReleaseMsForTest(int milliseconds) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_idleReleaseMs.store(std::max(0, milliseconds), std::memory_order_release);
            m_idleConfigRevision.fetch_add(1, std::memory_order_release);
        }
        m_cv.notify_one();
    }

    /// Configure preferred AI stem mode (`2S` vs `4S`). Safe fallback to `2S`
    /// when `isFourStemAvailable()` is false.
    void setPreferredMode(AiStemMode mode) noexcept {
        m_preferredMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
    }

    AiStemMode preferredMode() const noexcept {
        return static_cast<AiStemMode>(m_preferredMode.load(std::memory_order_acquire));
    }

    AiStemMode effectiveMode(AiStemMode requested) const noexcept {
        if (requested == AiStemMode::FourStem && isFourStemAvailable()) {
            return AiStemMode::FourStem;
        }
        return AiStemMode::TwoStem;
    }

    /// Configure whether unloaded tracks should keep separating remaining chunks
    /// in background at lower priority than pinned decks (`false` by default).
    void setFinishUnloaded(bool finishUnloaded) noexcept {
        m_finishUnloaded.store(finishUnloaded, std::memory_order_release);
        m_cv.notify_one();
    }

    bool finishUnloaded() const noexcept {
        return m_finishUnloaded.load(std::memory_order_acquire);
    }

    /// Attach or detach the permanent `.stem.mp4` disk store used by the
    /// background export worker (Step 7). Passing `nullptr` cooperatively
    /// cancels any in-flight export and joins the export thread safely.
    void setPermanentStemStore(PermanentStemStore* pStore);

    PermanentStemStore* permanentStemStore() const noexcept {
        return m_pPermanentStore;
    }

    /// Configure whether completed 4-stem buffers automatically export to
    /// `.stem.mp4` (`[DrumSwap],ai_stem_storage == 1`).
    void setAutoSavePermanent(bool enabled) noexcept;

    bool autoSavePermanent() const noexcept {
        return m_autoSavePermanent.load(std::memory_order_acquire);
    }

    /// Enqueue automatic export for any already-completed 4-stem entries in RAM
    /// (called when the user toggles `RAM -> .STEM` live).
    void triggerExportForCompletedFourStemEntries();

    /// On-demand permanent `.stem.mp4` save for a track (works even when global
    /// storage mode is `RAM`, and automatically prepares a 4S separation if the
    /// track was only separated in `2S`).
    bool requestPermanentSave(
            const QString& trackKey,
            const QString& fileLocation,
            TrackPointer pTrack,
            int trackSampleRate,
            SINT totalFrames,
            AudioWindowReaderFn customReader = {});

    /// Non-blocking in-memory query of a track's disk export state (safe to call
    /// from the 20 ms GUI timer without touching the filesystem).
    DiskStemState diskStateForTrack(const QString& trackKey) const;

    /// Non-blocking export progress `[0, 100]` while FFmpeg `.stem.mp4` writing
    /// is actively running for `trackKey`, or `-1` if not currently exporting.
    int exportProgressPctForTrack(const QString& trackKey) const;

    /// Invalidate cached in-memory `Saved` disk state after deleting `.stem.mp4`
    /// files from disk so deck badges and re-save requests stay accurate.
    void invalidateDiskStateForTrack(const QString& trackKey);
    void invalidateAllDiskStates();

    /// Enqueue one or more tracks for low-priority sequential batch `.stem.mp4`
    /// pre-generation (materializes 1 track at a time, below pinned decks).
    /// Returns the number of newly enqueued tracks.
    int enqueueBatchPreAnalysis(const std::vector<BatchPreAnalyzeItem>& items);

    /// Pause or resume the low-priority Library batch pre-analysis queue without
    /// discarding pending tracks (never affects pinned decks).
    void setBatchPaused(bool paused);

    bool isBatchPaused() const noexcept {
        return m_batchPaused.load(std::memory_order_acquire);
    }

    /// Cancel all pending batch pre-analysis items and cooperatively abort the
    /// currently running batch item (never disturbs pinned decks).
    void cancelBatchPreAnalysis();

    /// Snapshot of batch pre-analysis queue progress.
    BatchPreAnalysisStats batchStats() const;

    /// Wait until all currently queued/active `.stem.mp4` exports AND batch jobs
    /// complete (primarily for deterministic behavioral tests).
    bool waitForExportsIdle(int timeoutMs = 15000);

    /// Live-update the session RAM LRU cache budget (clamped to >= 1 MiB) and
    /// immediately evict unpinned entries exceeding the new limit.
    void setMaxCacheBytes(std::size_t maxCacheBytes);

    std::size_t maxCacheBytes() const noexcept {
        return m_maxCacheBytes.load(std::memory_order_acquire);
    }

    /// Audio-thread epoch guard (lock-free, identical pattern to GrooveBank).
    void enterAudioRead() noexcept {
        m_audioEpoch.fetch_add(1, std::memory_order_acq_rel);
    }

    void leaveAudioRead() noexcept {
        m_audioEpoch.fetch_add(1, std::memory_order_release);
    }

    /// Build a stable session cache key for a track.
    static QString makeTrackKey(const TrackPointer& pTrack);

    /// Build a composite session cache key `(trackKey, AiStemMode)`.
    static std::string makeCacheKey(const QString& trackKey, AiStemMode mode);

    /// Non-RT: attach (or retrieve from LRU cache) a RamStemTrackBuffer for a
    /// deck and schedule background separation if chunks remain `Empty`.
    /// Pins the entry so LRU eviction cannot reclaim it while loaded on a deck.
    /// Supports free `4S -> 2S` reuse: if a `FourStem` entry for `trackKey` is
    /// already warm in RAM, a `TwoStem` request reuses it at 0 ms / 0 extra bytes.
    RamStemTrackBuffer* attachTrack(
            const QString& trackKey,
            const QString& fileLocation,
            TrackPointer pTrack,
            int trackSampleRate,
            SINT totalFrames,
            AudioWindowReaderFn customReader = {},
            AiStemMode requestedMode = AiStemMode::TwoStem);

    /// Non-RT: unpin a previously attached buffer when a deck unloads or changes
    /// tracks. Keeps already-ready chunks warm in RAM until Mixxx exits (or LRU
    /// eviction) so reloading the track is instant (0 ms).
    void detachTrack(const RamStemTrackBuffer* pBuffer);

    /// Non-RT: evict all unpinned session cache entries immediately (safe while
    /// decks are playing; pinned tracks remain untouched). Returns the number of
    /// entries evicted or scheduled for immediate eviction upon worker completion.
    std::size_t clearUnpinnedCache();

    /// Non-RT: wake the worker thread (e.g. after toggling `ai_stem_enabled`).
    void wakeWorker();

    /// Non-RT: destroy retired buffers that are guaranteed unreachable by all
    /// audio callbacks (called periodically from PlayerManager's 20 ms timer).
    void reclaimRetired();

    /// Compute the user-facing `[ChannelN_groove],ai_stem_status` value for a buffer.
    AiStemStatus computeStatusForBuffer(
            const RamStemTrackBuffer* pBuffer,
            bool aiEnabled) const noexcept;

    /// Non-RT thread-safe snapshot of chunk readiness for GUI overview rendering.
    /// Returns false if `trackKey` is not currently present in the session cache.
    bool copyChunkStatesSnapshot(
            const QString& trackKey,
            std::vector<uint8_t>* pOutStates,
            SINT* pOutTotalFrames = nullptr,
            SINT* pOutChunkFrames = nullptr) const;

    /// Lock-free observability helpers (0 mutexes on 20 ms GUI polling timer).
    std::size_t cachedTrackCount() const noexcept {
        return m_atomicCachedTrackCount.load(std::memory_order_acquire);
    }
    std::size_t totalCachedBytes() const noexcept {
        return m_atomicTotalCachedBytes.load(std::memory_order_acquire);
    }
    int batchQueuedFast() const noexcept {
        return m_atomicBatchQueued.load(std::memory_order_acquire);
    }
    bool isBatchActiveFast() const noexcept {
        return m_atomicBatchActive.load(std::memory_order_acquire);
    }
    uint64_t diskStateRevision() const noexcept {
        return m_diskStateRevision.load(std::memory_order_acquire);
    }
    std::size_t retiredBufferCount() const;
    bool isTrackCached(const QString& trackKey) const;
    bool isTrackCached(const QString& trackKey, AiStemMode mode) const;

  private:
    struct CacheEntry {
        std::string keyUtf8;
        QString trackKey;
        QString fileLocation;
        TrackPointer pPinnedTrack;
        AudioWindowReaderFn customReader;
        std::unique_ptr<RamStemTrackBuffer> pBuffer;
        AiStemMode mode = AiStemMode::TwoStem;
        std::size_t accountedBytes = 0;
        int pinnedCount = 0;
        bool workerActive = false;
        bool evictOnWorkerFinish = false;
        bool saveOnComplete = false;
        bool saveIncludedSeparation = false;
        bool exportQueuedOrRunning = false;
        bool isBatchEntry = false;
        int exportProgressPct = -1;
        DiskStemState diskState = DiskStemState::None;
        std::list<std::string>::iterator lruIt;
    };

    struct RetiredBuffer {
        std::unique_ptr<RamStemTrackBuffer> pBuffer;
        uint64_t retiredAtEpoch = 0;
    };

    struct WorkerJob {
        std::string keyUtf8;
        QString fileLocation;
        TrackPointer pTrack;
        AudioWindowReaderFn customReader;
        RamStemTrackBuffer* pBuffer = nullptr;
        SINT chunkIdx = -1;
    };

    struct ExportJob {
        std::string keyUtf8;
        QString trackKey;
        QString fileLocation;
        TrackPointer pTrack;
        AudioWindowReaderFn customReader;
        RamStemTrackBuffer* pBuffer = nullptr;
        QString targetStemPath;
        int sampleRate = 44100;
        SINT totalFrames = 0;
        StemAudioCodec codec = StemAudioCodec::Aac;
        int bitrateKbps = StemMp4Writer::kDefaultBitrateKbps;
        bool isBatchJob = false;
    };

    void startWorker();
    void stopWorker();
    void startExportWorkerLocked();
    void stopExportWorker();
    void workerLoop();
    void exportLoop();
    bool enqueueExportLocked(CacheEntry& entry);
    bool pickNextJobLocked(WorkerJob* pOutJob);
    bool popPendingBatchItemForMaterializationLocked(BatchPreAnalyzeItem* pOutItem);
    bool materializeBatchItem(BatchPreAnalyzeItem item);
    void evictLruLocked();
    void reclaimRetiredLocked();
    void syncEntryBytesLocked(CacheEntry& entry);
    void syncAtomicsLocked() noexcept;
    void bumpDiskStateRevision() noexcept {
        m_diskStateRevision.fetch_add(1, std::memory_order_release);
    }

    std::unique_ptr<IDrumsSeparator> m_pSeparator;
    std::atomic<std::size_t> m_maxCacheBytes;
    std::atomic<uint8_t> m_preferredMode{static_cast<uint8_t>(AiStemMode::TwoStem)};
    std::atomic<bool> m_finishUnloaded{false};
    std::atomic<bool> m_autoSavePermanent{false};
    std::atomic<int> m_idleReleaseMs{kDefaultIdleSessionReleaseSec * 1000};
    std::atomic<uint64_t> m_idleConfigRevision{0};
    std::atomic<bool> m_hasRetired{false};

    // Lock-free telemetry mirrors updated under m_mutex via syncAtomicsLocked().
    std::atomic<std::size_t> m_atomicCachedTrackCount{0};
    std::atomic<std::size_t> m_atomicTotalCachedBytes{0};
    std::atomic<int> m_atomicBatchQueued{0};
    std::atomic<bool> m_atomicBatchActive{false};
    std::atomic<uint64_t> m_diskStateRevision{1};

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_shuttingDown = false;

    std::list<std::string> m_lruOrder; // MRU at front, LRU at back
    std::unordered_map<std::string, CacheEntry> m_cache;
    std::size_t m_totalCachedBytes = 0;
    std::vector<RetiredBuffer> m_retired;

    // Background permanent `.stem.mp4` export state (protected by m_mutex).
    PermanentStemStore* m_pPermanentStore = nullptr;
    std::condition_variable m_exportCv;
    std::condition_variable m_exportIdleCv;
    std::deque<ExportJob> m_exportQueue;
    std::unordered_set<std::string> m_savedTrackKeys;
    bool m_exportShuttingDown = false;
    bool m_exportActive = false;
    bool m_exportActiveIsBatch = false;
    std::atomic<bool> m_exportCancelFlag{false};
    std::atomic<bool> m_batchExportCancelFlag{false};
    std::atomic<bool> m_batchPaused{false};
    std::thread m_exportThread;

    // Low-priority Library batch pre-analysis queue (protected by m_mutex).
    std::deque<BatchPreAnalyzeItem> m_batchQueue;
    std::string m_activeBatchKeyUtf8;
    QString m_activeBatchLocation;
    bool m_batchMaterializing = false;
    int m_batchCompletedCount = 0;
    int m_batchFailedCount = 0;
    int m_batchSessionTotal = 0;
    bool m_hasBatchStartTime = false;
    std::chrono::steady_clock::time_point m_batchStartTime{};

    std::atomic<uint64_t> m_audioEpoch{0};
    std::thread m_workerThread;
};

} // namespace mixxx::groove::ai
