#pragma once

#include <QMutex>
#include <QString>
#include <QStringList>
#include <QWaitCondition>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "engine/groove/grooveslot.h"

class ControlObject;

namespace mixxx::groove {

/// Slot occupancy state exposed on `[GrooveBank],slot_0_state..slot_7_state`.
enum class GrooveSlotState : int {
    Empty = 0,
    Preset = 1,
    Captured = 2,
};

/// Non-RT thread-safe metadata snapshot for a single GrooveBank slot
/// (used by GUI slot labels and Preferences overview without locking audio).
struct GrooveSlotInfo {
    int index = 0;
    GrooveSlotState state = GrooveSlotState::Empty;
    QString name;
    QString sourceFilePath;
    double bpm = 0.0;
    double numBeats = 0.0;
};

/// Optional per-slot metadata override persisted in `slots_meta.json` (Option A).
struct GrooveSlotMetaOverride {
    QString filePath;
    QString name;
    double bpm = 0.0;
    double numBeats = 0.0;
};

/// Shared lock-free bank of drum loop slots (0..kNumGrooveSlots-1) held in RAM.
///
/// Audio thread contract:
/// - Calls enterAudioRead() / leaveAudioRead() around reading slots via
///   getSlotForAudio(index).
/// - Zero mutexes, zero allocations, zero deallocations on the audio thread.
///
/// Non-RT thread contract:
/// - Publishes immutable GrooveSlot instances via setSlot() / clearSlot() /
///   loadPresetsFromDirectoriesAsync().
/// - Replaced slots are placed in a retired list and deleted only after the
///   audio epoch has advanced past the publication epoch.
class GrooveBank {
  public:
    explicit GrooveBank(const QString& controlGroup = QStringLiteral("[GrooveBank]"));
    ~GrooveBank();

    GrooveBank(const GrooveBank&) = delete;
    GrooveBank& operator=(const GrooveBank&) = delete;

    /// Audio-thread epoch guard (lock-free).
    void enterAudioRead() noexcept {
        m_audioEpoch.fetch_add(1, std::memory_order_acq_rel);
    }

    void leaveAudioRead() noexcept {
        m_audioEpoch.fetch_add(1, std::memory_order_release);
    }

    /// Audio-thread lock-free slot accessor. Must be called between
    /// enterAudioRead() and leaveAudioRead(). Returns nullptr if slot is empty.
    const GrooveSlot* getSlotForAudio(int index) const noexcept {
        if (index < 0 || index >= kNumGrooveSlots) {
            return nullptr;
        }
        return m_slots[static_cast<std::size_t>(index)].load(std::memory_order_acquire);
    }

    /// Lock-free check if a slot currently contains valid audio.
    bool isSlotLoaded(int index) const noexcept {
        if (index < 0 || index >= kNumGrooveSlots) {
            return false;
        }
        return m_slots[static_cast<std::size_t>(index)].load(std::memory_order_acquire) != nullptr;
    }

    /// Non-RT: atomically publish a new GrooveSlot at `index` (0..kNumGrooveSlots-1).
    /// Old slot is retired and safely freed once no audio callback can see it.
    void setSlot(int index, std::unique_ptr<GrooveSlot> slot);

    /// Non-RT: clear slot at `index`.
    void clearSlot(int index);

    /// Non-RT: free any retired GrooveSlots that are no longer visible to the audio thread.
    void reclaimRetired();

    /// Non-RT: load a single audio file (WAV/FLAC/OGG/MP3) + optional sidecar JSON
    /// into `slotIndex`, resampling once to `targetSampleRate`.
    /// Sets `*pOutTruncated = true` if the source file exceeded `kMaxPresetFrames` (30 s).
    bool loadSlotFromFile(int slotIndex,
            const QString& filePath,
            double targetSampleRate,
            const GrooveSlotMetaOverride* pMetaOverride = nullptr,
            bool* pOutTruncated = nullptr);

    /// Non-RT: decode and load a single audio file into `slotIndex` asynchronously
    /// on `QThreadPool` so GUI drag-and-drop never stalls the waveform/UI thread.
    /// `onFinished(ok, wasTruncated)` is invoked on the worker thread once complete
    /// (skipped if GrooveBank is shutting down).
    void loadSlotFromFileAsync(int slotIndex,
            const QString& filePath,
            double targetSampleRate,
            std::function<void(bool ok, bool wasTruncated)> onFinished = {});

    /// Non-RT: update name/BPM/beats of an occupied slot atomically (lock-free
    /// for audio thread) and persist to `metaJsonPath` (or captured sidecar JSON).
    bool updateSlotMetadata(int index,
            const QString& name,
            double bpm,
            double numBeats,
            const QString& metaJsonPath = QString());

    static std::array<GrooveSlotMetaOverride, kNumGrooveSlots> readSlotsMetaJson(
            const QString& metaJsonPath);
    static bool writeSlotMetaJson(
            const QString& metaJsonPath,
            int slotIndex,
            const GrooveSlotMetaOverride* pOverrideOrNullToRemove);

    /// Non-RT: enable/disable optional background persistence (`WAV + sidecar JSON`)
    /// for captured slots (`isCaptured == true`) into `capturedDir`.
    void configureCapturedPersistence(bool enabled, const QString& capturedDir);

    bool isCapturedPersistenceEnabled() const noexcept {
        return m_persistCaptured.load(std::memory_order_acquire);
    }

    QString capturedDir() const;

    /// Non-RT thread-safe snapshot of metadata for a single slot or all 8 slots.
    GrooveSlotInfo slotInfo(int index) const;
    std::array<GrooveSlotInfo, kNumGrooveSlots> slotInfoSnapshot() const;

    /// Non-RT: scan `searchDirs` (first non-empty directory wins) on a background
    /// QThreadPool worker and populate up to kNumGrooveSlots preset slots, overlay
    /// any explicit per-slot custom files (`slot_0_file..slot_7_file`) and metadata
    /// overrides (`slots_meta.json`), then overlay persisted captured slots.
    void loadPresetsFromDirectoriesAsync(
            const QStringList& searchDirs,
            double targetSampleRate,
            bool clearExistingPresetsFirst = false,
            const std::array<QString, kNumGrooveSlots>& explicitSlotFiles = {},
            const QString& metaJsonPath = QString());

    /// Non-RT: update target sample rate for future loads.
    void setTargetSampleRate(double sampleRate) {
        m_targetSampleRate.store(sampleRate, std::memory_order_release);
    }

    double targetSampleRate() const noexcept {
        return m_targetSampleRate.load(std::memory_order_acquire);
    }

    /// Helper: atomically save a GrooveSlot as 32-bit float stereo WAV + sidecar JSON.
    static bool saveSlotToWavAndJson(
            int slotIndex,
            const GrooveSlot& slot,
            const QString& dirPath);

    /// Helper: remove persisted `captured_slot_<N>.wav` and `.json` if present.
    static bool removePersistedSlotFiles(int slotIndex, const QString& dirPath);

    /// Helper: parse BPM, numBeats and optional isCaptured flag from sidecar JSON,
    /// filename tags, or duration fallback.
    static void inferSlotMetadata(const QString& filePath,
            double durationSeconds,
            QString* pOutName,
            double* pOutBpm,
            double* pOutNumBeats,
            bool* pOutIsCaptured = nullptr);

    /// Helper: linear resample of interleaved stereo PCM from srcRate to dstRate.
    static std::vector<CSAMPLE> resampleStereoLinear(
            const std::vector<CSAMPLE>& srcStereo,
            double srcRate,
            double dstRate);

  private:
    struct RetiredSlot {
        const GrooveSlot* ptr;
        uint64_t retiredAtEpoch;
    };

    void updateSlotStateControl(int index, GrooveSlotState state);
    void publishBankRevision(uint64_t revision);
    void publishSlotAndRevision(int index);

    std::array<std::atomic<const GrooveSlot*>, kNumGrooveSlots> m_slots;
    std::array<std::unique_ptr<ControlObject>, kNumGrooveSlots> m_slotStateControls;
    std::unique_ptr<ControlObject> m_pBankRevisionControl;
    uint64_t m_bankRevision = 0;
    std::array<std::atomic<uint8_t>, kNumGrooveSlots> m_latestSlotStates;
    std::atomic<uint64_t> m_latestBankRevision{0};
    std::atomic<uint64_t> m_audioEpoch{0};
    std::atomic<double> m_targetSampleRate{44100.0};
    std::atomic<bool> m_shuttingDown{false};
    std::atomic<bool> m_persistCaptured{false};
    std::atomic<bool> m_hasRetired{false};

    // Protects m_retired, m_capturedDir, m_slotInfos, m_activeAsyncTasks and
    // non-RT writers only; NEVER touched by the audio thread.
    mutable QMutex m_nonRtMutex;
    QWaitCondition m_tasksDoneCv;
    int m_activeAsyncTasks = 0;
    QString m_capturedDir;
    std::array<GrooveSlotInfo, kNumGrooveSlots> m_slotInfos;
    std::vector<RetiredSlot> m_retired;
};

} // namespace mixxx::groove
