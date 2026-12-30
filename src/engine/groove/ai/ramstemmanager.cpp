#include "engine/groove/ai/ramstemmanager.h"

#include <QFileInfo>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "audio/frame.h"
#include "audio/types.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/permanentstemstore.h"
#include "sources/audiosource.h"
#include "sources/soundsourceproxy.h"
#include "track/cue.h"
#include "track/track.h"
#include "util/logger.h"
#include "util/samplebuffer.h"

namespace mixxx::groove::ai {

namespace {

const mixxx::Logger kLogger("RamStemManager");

/// Collect Hotcue / Loop / Jump frame positions from a track in priority order
/// (numbered hotcues ascending first, then other cue points by frame position)
/// so the AI worker separates jump targets right after `[playhead, playhead+1]`.
std::vector<SINT> collectHotcuePriorityFrames(const TrackPointer& pTrack) {
    std::vector<SINT> frames;
    if (!pTrack) {
        return frames;
    }
    struct PriorityCue {
        int hotcueOrder = 100000;
        SINT frame = 0;
    };
    std::vector<PriorityCue> cues;
    const auto cueList = pTrack->getCuePoints();
    cues.reserve(static_cast<std::size_t>(cueList.size()));
    for (const auto& pCue : cueList) {
        if (!pCue) {
            continue;
        }
        const auto type = pCue->getType();
        if (type != mixxx::CueType::HotCue &&
                type != mixxx::CueType::Loop &&
                type != mixxx::CueType::Jump) {
            continue;
        }
        const auto pos = pCue->getPosition();
        if (!pos.isValid()) {
            continue;
        }
        const SINT frame = static_cast<SINT>(std::llround(pos.value()));
        if (frame < 0) {
            continue;
        }
        const int hc = pCue->getHotCue();
        cues.push_back(PriorityCue{
                (hc != Cue::kNoHotCue && hc >= 0) ? hc : 100000,
                frame});
    }
    std::sort(cues.begin(), cues.end(), [](const PriorityCue& a, const PriorityCue& b) {
        if (a.hotcueOrder != b.hotcueOrder) {
            return a.hotcueOrder < b.hotcueOrder;
        }
        return a.frame < b.frame;
    });
    frames.reserve(cues.size());
    for (const auto& c : cues) {
        frames.push_back(c.frame);
    }
    return frames;
}

/// Worker-local cached AudioSource reader so consecutive chunks of the same track
/// reuse the already-open decoder without reopening the file on every chunk.
class WorkerAudioReader {
  public:
    ~WorkerAudioReader() {
        close();
    }

    void close() {
        if (m_pAudioSource) {
            m_pAudioSource->close();
            m_pAudioSource.reset();
        }
        m_openKey.clear();
    }

    bool readStereoWindow(
            const std::string& keyUtf8,
            const QString& fileLocation,
            const TrackPointer& pTrack,
            SINT winStartFrame,
            SINT winEndFrame,
            float* pOutStereo) {
        if (pOutStereo == nullptr || winEndFrame <= winStartFrame) {
            return false;
        }

        if (m_openKey != keyUtf8 || !m_pAudioSource) {
            close();
            TrackPointer pOpenTrack = pTrack;
            if (!pOpenTrack && !fileLocation.isEmpty()) {
                pOpenTrack = Track::newTemporary(fileLocation);
            }
            if (!pOpenTrack) {
                return false;
            }
            SoundSourceProxy proxy(pOpenTrack);
            mixxx::AudioSource::OpenParams openParams;
            openParams.setChannelCount(mixxx::audio::ChannelCount::stereo());
            m_pAudioSource = proxy.openAudioSource(openParams);
            if (!m_pAudioSource) {
                kLogger.warning() << "Failed to open audio source for AI separation:"
                                  << fileLocation;
                return false;
            }
            m_openKey = keyUtf8;
        }

        const SINT reqFrames = winEndFrame - winStartFrame;
        std::memset(pOutStereo, 0, static_cast<std::size_t>(reqFrames) * 2 * sizeof(float));

        const auto srcRange = m_pAudioSource->frameIndexRange();
        const auto reqRange = mixxx::IndexRange::forward(
                srcRange.start() + winStartFrame, reqFrames);
        const auto clampedRange = intersect(reqRange, srcRange);
        if (clampedRange.empty()) {
            return true;
        }

        const SINT dstOffsetFrames = clampedRange.start() - reqRange.start();
        const SINT readFrames = clampedRange.length();

        if (m_tempBuffer.size() < readFrames * 2) {
            m_tempBuffer = mixxx::SampleBuffer(static_cast<std::size_t>(readFrames) * 2);
        }

        const auto readable = m_pAudioSource->readSampleFrames(
                mixxx::WritableSampleFrames(
                        clampedRange,
                        mixxx::SampleBuffer::WritableSlice(
                                m_tempBuffer.data(),
                                static_cast<std::size_t>(readFrames) * 2)));

        const SINT actualFrames = readable.frameLength();
        if (actualFrames > 0) {
            const SINT actualDstOffset =
                    dstOffsetFrames + (readable.frameIndexRange().start() - clampedRange.start());
            const SINT safeFrames = std::min<SINT>(actualFrames, reqFrames - actualDstOffset);
            if (actualDstOffset >= 0 && safeFrames > 0) {
                std::memcpy(
                        pOutStereo + static_cast<std::size_t>(actualDstOffset) * 2,
                        m_tempBuffer.data(),
                        static_cast<std::size_t>(safeFrames) * 2 * sizeof(float));
            }
        }
        return true;
    }

  private:
    std::string m_openKey;
    mixxx::AudioSourcePointer m_pAudioSource;
    mixxx::SampleBuffer m_tempBuffer;
};

} // namespace

// static
QString RamStemManager::makeTrackKey(const TrackPointer& pTrack) {
    if (!pTrack) {
        return {};
    }
    const QString loc = pTrack->getLocation();
    const QFileInfo fi(loc);
    const QString canonical = fi.exists() ? fi.canonicalFilePath() : loc;
    return QStringLiteral("%1|%2|%3")
            .arg(canonical)
            .arg(fi.size())
            .arg(fi.lastModified().toMSecsSinceEpoch());
}

// static
std::string RamStemManager::makeCacheKey(const QString& trackKey, AiStemMode mode) {
    std::string key = trackKey.toStdString();
    key += (mode == AiStemMode::FourStem) ? "|4S" : "|2S";
    return key;
}

RamStemManager::RamStemManager(
        const QStringList& modelSearchDirs,
        std::size_t maxCacheBytes,
        BackendPreference backendPref,
        const QString& preferredModelName,
        const QString& preferredFourStemModelName,
        int cpuThreads,
        const QString& knownFailedDmlFingerprint)
        : RamStemManager(
                  std::make_unique<OnnxDrumsSeparator>(
                          modelSearchDirs,
                          backendPref,
                          preferredModelName,
                          preferredFourStemModelName,
                          cpuThreads,
                          knownFailedDmlFingerprint),
                  maxCacheBytes) {
}

RamStemManager::RamStemManager(
        std::unique_ptr<IDrumsSeparator> pSeparator,
        std::size_t maxCacheBytes)
        : m_pSeparator(std::move(pSeparator)),
          m_maxCacheBytes(std::max<std::size_t>(maxCacheBytes, 1024 * 1024)) {
    startWorker();
}

void RamStemManager::reconfigureBackend(
        BackendPreference pref,
        int cpuThreads,
        bool resetDmlFallback) {
    if (m_pSeparator) {
        m_pSeparator->reconfigureBackend(pref, cpuThreads, resetDmlFallback);
    }
    m_cv.notify_one();
}

void RamStemManager::rescanModels(
        const QStringList& modelSearchDirs,
        const QString& preferredModelName,
        const QString& preferredFourStemModelName) {
    if (m_pSeparator) {
        m_pSeparator->rescanModels(
                modelSearchDirs, preferredModelName, preferredFourStemModelName);
    }
    if (isAvailable() && !m_workerThread.joinable()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_shuttingDown) {
            startWorker();
        }
    }
    m_cv.notify_one();
}

void RamStemManager::setMaxCacheBytes(std::size_t maxCacheBytes) {
    m_maxCacheBytes.store(
            std::max<std::size_t>(maxCacheBytes, 1024 * 1024),
            std::memory_order_release);
    std::lock_guard<std::mutex> lock(m_mutex);
    evictLruLocked();
    reclaimRetiredLocked();
}

RamStemManager::~RamStemManager() {
    stopExportWorker();
    stopWorker();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cache.clear();
    m_lruOrder.clear();
    m_retired.clear();
    m_hasRetired.store(false, std::memory_order_release);
    m_exportQueue.clear();
    m_savedTrackKeys.clear();
    m_totalCachedBytes = 0;
    syncAtomicsLocked();
}

void RamStemManager::syncEntryBytesLocked(CacheEntry& entry) {
    const std::size_t actual = entry.pBuffer ? entry.pBuffer->memoryBytes() : 0;
    if (actual != entry.accountedBytes) {
        m_totalCachedBytes = (m_totalCachedBytes >= entry.accountedBytes)
                ? (m_totalCachedBytes - entry.accountedBytes)
                : 0;
        m_totalCachedBytes += actual;
        entry.accountedBytes = actual;
    }
    syncAtomicsLocked();
}

void RamStemManager::syncAtomicsLocked() noexcept {
    m_atomicCachedTrackCount.store(m_cache.size(), std::memory_order_release);
    m_atomicTotalCachedBytes.store(m_totalCachedBytes, std::memory_order_release);
    const bool hasActive = !m_activeBatchKeyUtf8.empty() || m_batchMaterializing;
    const int remaining = static_cast<int>(m_batchQueue.size()) + (hasActive ? 1 : 0);
    m_atomicBatchQueued.store(remaining, std::memory_order_release);
    m_atomicBatchActive.store(remaining > 0, std::memory_order_release);
    m_hasRetired.store(!m_retired.empty(), std::memory_order_release);
}

void RamStemManager::setPermanentStemStore(PermanentStemStore* pStore) {
    if (pStore == nullptr) {
        stopExportWorker();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pPermanentStore = nullptr;
        m_savedTrackKeys.clear();
        bumpDiskStateRevision();
        return;
    }

    // Stop any existing export thread before swapping store pointer.
    stopExportWorker();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pPermanentStore = pStore;
        m_savedTrackKeys.clear();
        m_exportShuttingDown = false;
        m_exportCancelFlag.store(false, std::memory_order_release);
        startExportWorkerLocked();
        bumpDiskStateRevision();
    }
}

void RamStemManager::setAutoSavePermanent(bool enabled) noexcept {
    m_autoSavePermanent.store(enabled, std::memory_order_release);
}

void RamStemManager::startExportWorkerLocked() {
    if (m_pPermanentStore == nullptr || m_exportThread.joinable()) {
        return;
    }
    m_exportShuttingDown = false;
    m_exportCancelFlag.store(false, std::memory_order_release);
    m_exportThread = std::thread(&RamStemManager::exportLoop, this);
}

void RamStemManager::stopExportWorker() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_exportShuttingDown = true;
        m_exportCancelFlag.store(true, std::memory_order_release);
        // Release pins for any queued-but-not-yet-started export jobs.
        while (!m_exportQueue.empty()) {
            const auto job = std::move(m_exportQueue.front());
            m_exportQueue.pop_front();
            auto it = m_cache.find(job.keyUtf8);
            if (it != m_cache.end()) {
                if (it->second.pinnedCount > 0) {
                    --it->second.pinnedCount;
                }
                it->second.exportQueuedOrRunning = false;
                if (it->second.diskState == DiskStemState::Saving) {
                    it->second.diskState = DiskStemState::None;
                }
            }
        }
        bumpDiskStateRevision();
    }
    m_exportCv.notify_all();
    if (m_exportThread.joinable()) {
        m_exportThread.join();
    }
    m_exportIdleCv.notify_all();
}

bool RamStemManager::enqueueExportLocked(CacheEntry& entry) {
    if (m_pPermanentStore == nullptr || m_exportShuttingDown || m_shuttingDown) {
        return false;
    }
    if (entry.mode != AiStemMode::FourStem || !entry.pBuffer ||
            !entry.pBuffer->isComplete() || entry.pBuffer->failedChunkCount() > 0) {
        return false;
    }
    if (entry.exportQueuedOrRunning || entry.diskState == DiskStemState::Saved) {
        return true;
    }
    const std::string trackKeyUtf8 = entry.trackKey.toStdString();
    if (m_savedTrackKeys.find(trackKeyUtf8) != m_savedTrackKeys.end()) {
        entry.diskState = DiskStemState::Saved;
        entry.saveOnComplete = false;
        bumpDiskStateRevision();
        return true;
    }
    const QString targetPath =
            m_pPermanentStore->stemPathForTrack(entry.trackKey, entry.fileLocation);
    if (targetPath.isEmpty()) {
        return false;
    }
    if (!StemMp4Writer::isEncoderAvailable(m_pPermanentStore->codec())) {
        return false;
    }

    startExportWorkerLocked();

    ExportJob job;
    job.keyUtf8 = entry.keyUtf8;
    job.trackKey = entry.trackKey;
    job.fileLocation = entry.fileLocation;
    job.pTrack = entry.pPinnedTrack;
    job.customReader = entry.customReader;
    job.pBuffer = entry.pBuffer.get();
    job.targetStemPath = targetPath;
    job.sampleRate = entry.pBuffer->sampleRate();
    job.totalFrames = entry.pBuffer->totalFrames();
    job.codec = m_pPermanentStore->codec();
    job.bitrateKbps = m_pPermanentStore->bitrateKbps();
    job.isBatchJob = entry.isBatchEntry;

    // Pin the RAM buffer for the duration of the background export (0 extra RAM copy).
    ++entry.pinnedCount;
    entry.exportQueuedOrRunning = true;
    entry.exportProgressPct = 0;
    entry.saveOnComplete = false;
    entry.diskState = DiskStemState::Saving;

    m_exportQueue.push_back(std::move(job));
    bumpDiskStateRevision();
    m_exportCv.notify_one();
    return true;
}

void RamStemManager::triggerExportForCompletedFourStemEntries() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_pPermanentStore == nullptr || m_shuttingDown) {
        return;
    }
    for (auto& kv : m_cache) {
        auto& entry = kv.second;
        if (entry.mode == AiStemMode::FourStem && !entry.evictOnWorkerFinish &&
                entry.pBuffer && entry.pBuffer->isComplete() &&
                entry.pBuffer->failedChunkCount() == 0 &&
                entry.diskState == DiskStemState::None &&
                !entry.exportQueuedOrRunning) {
            enqueueExportLocked(entry);
        }
    }
}

bool RamStemManager::requestPermanentSave(
        const QString& trackKey,
        const QString& fileLocation,
        TrackPointer pTrack,
        int trackSampleRate,
        SINT totalFrames,
        AudioWindowReaderFn customReader) {
    if (trackKey.isEmpty() || fileLocation.isEmpty() ||
            trackSampleRate <= 0 || totalFrames <= 0) {
        return false;
    }

    PermanentStemStore* pStore = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pStore = m_pPermanentStore;
    }
    if (pStore == nullptr || !StemMp4Writer::isEncoderAvailable(pStore->codec())) {
        return false;
    }

    // Already present and valid on disk? Mark as Saved immediately.
    if (!pStore->findValidStemPath(trackKey, fileLocation).isEmpty()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_savedTrackKeys.insert(trackKey.toStdString());
        auto it4 = m_cache.find(makeCacheKey(trackKey, AiStemMode::FourStem));
        if (it4 != m_cache.end()) {
            it4->second.diskState = DiskStemState::Saved;
            it4->second.saveOnComplete = false;
        }
        bumpDiskStateRevision();
        return true;
    }

    if (!isFourStemAvailable()) {
        return false;
    }

    const std::string key4s = makeCacheKey(trackKey, AiStemMode::FourStem);
    bool wakeAiWorker = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shuttingDown || m_pPermanentStore == nullptr) {
            return false;
        }

        auto it = m_cache.find(key4s);
        if (it != m_cache.end() && it->second.pBuffer &&
                !it->second.evictOnWorkerFinish &&
                it->second.pBuffer->sampleRate() == trackSampleRate &&
                it->second.pBuffer->totalFrames() == totalFrames) {
            auto& entry = it->second;
            if (pTrack && !entry.pPinnedTrack) {
                entry.pPinnedTrack = std::move(pTrack);
            }
            if (customReader && !entry.customReader) {
                entry.customReader = std::move(customReader);
            }
            if (entry.pBuffer->isComplete() && entry.pBuffer->failedChunkCount() == 0) {
                return enqueueExportLocked(entry);
            }
            entry.saveOnComplete = true;
            entry.saveIncludedSeparation = true;
            entry.diskState = DiskStemState::Saving;
            entry.pBuffer->setCancelRequested(false);
            bumpDiskStateRevision();
            wakeAiWorker = true;
        } else {
            // Track was only separated in 2S (or not yet separated): create a 4S
            // cache entry with `saveOnComplete = true` so the AI worker separates
            // all 4 stems in background without disturbing any playing 2S deck.
            if (it != m_cache.end()) {
                if (it->second.pinnedCount == 0 && !it->second.workerActive) {
                    const std::size_t oldBytes = it->second.accountedBytes;
                    m_totalCachedBytes =
                            (m_totalCachedBytes >= oldBytes) ? (m_totalCachedBytes - oldBytes) : 0;
                    m_lruOrder.erase(it->second.lruIt);
                    const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
                    m_retired.push_back(RetiredBuffer{std::move(it->second.pBuffer), epoch});
                    m_cache.erase(it);
                } else {
                    return false;
                }
            }

            const int modelSr = m_pSeparator->modelSampleRate();
            const SINT modelSeg = m_pSeparator->modelSegmentFrames();
            const SINT modelOvl = m_pSeparator->modelOverlapFrames();
            const SINT modelStride = std::max<SINT>(1, modelSeg - modelOvl);
            const SINT modelHalfPad = std::max<SINT>(0, modelOvl / 2);

            const SINT chunkFrames = std::max<SINT>(
                    1,
                    static_cast<SINT>(std::llround(
                            static_cast<double>(modelStride) * trackSampleRate / modelSr)));
            const SINT padFrames = std::max<SINT>(
                    0,
                    static_cast<SINT>(std::llround(
                            static_cast<double>(modelHalfPad) * trackSampleRate / modelSr)));

            auto pBuf = std::make_unique<RamStemTrackBuffer>(
                    trackKey,
                    trackSampleRate,
                    totalFrames,
                    chunkFrames,
                    padFrames,
                    AiStemMode::FourStem);
            const std::size_t bufBytes = pBuf->memoryBytes();

            m_lruOrder.push_front(key4s);
            CacheEntry entry;
            entry.keyUtf8 = key4s;
            entry.trackKey = trackKey;
            entry.fileLocation = fileLocation;
            entry.pPinnedTrack = std::move(pTrack);
            entry.customReader = std::move(customReader);
            entry.pBuffer = std::move(pBuf);
            entry.mode = AiStemMode::FourStem;
            entry.accountedBytes = bufBytes;
            entry.pinnedCount = 0;
            entry.workerActive = false;
            entry.evictOnWorkerFinish = false;
            entry.saveOnComplete = true;
            entry.saveIncludedSeparation = true;
            entry.diskState = DiskStemState::Saving;
            entry.lruIt = m_lruOrder.begin();

            m_cache.emplace(key4s, std::move(entry));
            m_totalCachedBytes += bufBytes;
            evictLruLocked();
            reclaimRetiredLocked();
            syncAtomicsLocked();
            bumpDiskStateRevision();
            wakeAiWorker = true;
        }
    }

    if (wakeAiWorker) {
        m_cv.notify_one();
    }
    return true;
}

DiskStemState RamStemManager::diskStateForTrack(const QString& trackKey) const {
    if (trackKey.isEmpty()) {
        return DiskStemState::None;
    }
    const std::string tkUtf8 = trackKey.toStdString();
    const std::string key4s = makeCacheKey(trackKey, AiStemMode::FourStem);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_savedTrackKeys.find(tkUtf8) != m_savedTrackKeys.end()) {
        return DiskStemState::Saved;
    }
    auto it = m_cache.find(key4s);
    if (it != m_cache.end() && !it->second.evictOnWorkerFinish) {
        if (it->second.exportQueuedOrRunning || it->second.saveOnComplete) {
            return DiskStemState::Saving;
        }
        return it->second.diskState;
    }
    return DiskStemState::None;
}

int RamStemManager::exportProgressPctForTrack(const QString& trackKey) const {
    if (trackKey.isEmpty()) {
        return -1;
    }
    const std::string key4s = makeCacheKey(trackKey, AiStemMode::FourStem);
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_cache.find(key4s);
    if (it != m_cache.end() && !it->second.evictOnWorkerFinish) {
        if (it->second.exportQueuedOrRunning) {
            const int rawPct = std::clamp(it->second.exportProgressPct, 0, 100);
            return it->second.saveIncludedSeparation
                    ? (80 + (rawPct * 20) / 100)
                    : rawPct;
        }
        if (it->second.saveOnComplete && it->second.pBuffer) {
            // Background 4S separation preparing an on-demand SAVE (e.g. triggered
            // from a 2S-ready deck): report real 4S separation progress (0..80%)
            // instead of letting the deck fall back to the 2S buffer's 100%.
            const int sepPct = static_cast<int>(
                    std::lround(it->second.pBuffer->progress() * 80.0));
            return std::clamp(sepPct, 0, 80);
        }
    }
    return -1;
}

void RamStemManager::invalidateDiskStateForTrack(const QString& trackKey) {
    if (trackKey.isEmpty()) {
        return;
    }
    const std::string tkUtf8 = trackKey.toStdString();
    const std::string key4s = makeCacheKey(trackKey, AiStemMode::FourStem);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_savedTrackKeys.erase(tkUtf8);
    auto it = m_cache.find(key4s);
    if (it != m_cache.end() && !it->second.exportQueuedOrRunning) {
        it->second.diskState = DiskStemState::None;
        it->second.exportProgressPct = -1;
    }
    bumpDiskStateRevision();
}

void RamStemManager::invalidateAllDiskStates() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_savedTrackKeys.clear();
    for (auto& kv : m_cache) {
        if (!kv.second.exportQueuedOrRunning) {
            kv.second.diskState = DiskStemState::None;
            kv.second.exportProgressPct = -1;
        }
    }
    bumpDiskStateRevision();
}

int RamStemManager::enqueueBatchPreAnalysis(
        const std::vector<BatchPreAnalyzeItem>& items) {
    if (items.empty() || !isFourStemAvailable()) {
        return 0;
    }
    PermanentStemStore* pStore = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pStore = m_pPermanentStore;
    }
    if (pStore == nullptr || !StemMp4Writer::isEncoderAvailable(pStore->codec())) {
        return 0;
    }

    int added = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shuttingDown || m_pPermanentStore == nullptr) {
            return 0;
        }
        if (m_batchQueue.empty() && m_activeBatchKeyUtf8.empty() && !m_batchMaterializing) {
            m_batchCompletedCount = 0;
            m_batchFailedCount = 0;
            m_batchSessionTotal = 0;
            m_hasBatchStartTime = false;
            m_batchExportCancelFlag.store(false, std::memory_order_release);
            m_batchPaused.store(false, std::memory_order_release);
        }

        for (const auto& item : items) {
            if (item.trackKey.isEmpty() || item.fileLocation.isEmpty()) {
                continue;
            }
            const std::string tkUtf8 = item.trackKey.toStdString();
            const std::string key4s = makeCacheKey(item.trackKey, AiStemMode::FourStem);
            if (m_savedTrackKeys.find(tkUtf8) != m_savedTrackKeys.end()) {
                continue;
            }
            if (pStore->hasCachedStemForLocationFast(item.fileLocation)) {
                m_savedTrackKeys.insert(tkUtf8);
                continue;
            }
            if (key4s == m_activeBatchKeyUtf8) {
                continue;
            }
            bool duplicate = false;
            for (const auto& queued : m_batchQueue) {
                if (queued.trackKey == item.trackKey) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                continue;
            }
            m_batchQueue.push_back(item);
            ++added;
        }
        if (added > 0) {
            m_batchSessionTotal += added;
            if (!m_hasBatchStartTime) {
                m_batchStartTime = std::chrono::steady_clock::now();
                m_hasBatchStartTime = true;
            }
            syncAtomicsLocked();
        }
    }
    if (added > 0) {
        m_cv.notify_one();
    }
    return added;
}

void RamStemManager::setBatchPaused(bool paused) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_batchPaused.store(paused, std::memory_order_release);
    }
    if (!paused) {
        m_cv.notify_one();
    }
}

void RamStemManager::cancelBatchPreAnalysis() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_batchQueue.clear();
        m_batchPaused.store(false, std::memory_order_release);
        m_batchExportCancelFlag.store(true, std::memory_order_release);

        // Remove queued-but-not-yet-started batch exports.
        for (auto it = m_exportQueue.begin(); it != m_exportQueue.end();) {
            if (it->isBatchJob) {
                auto cacheIt = m_cache.find(it->keyUtf8);
                if (cacheIt != m_cache.end()) {
                    if (cacheIt->second.pinnedCount > 0) {
                        --cacheIt->second.pinnedCount;
                    }
                    cacheIt->second.exportQueuedOrRunning = false;
                    cacheIt->second.exportProgressPct = -1;
                    cacheIt->second.saveOnComplete = false;
                    cacheIt->second.saveIncludedSeparation = false;
                    if (cacheIt->second.diskState == DiskStemState::Saving) {
                        cacheIt->second.diskState = DiskStemState::None;
                    }
                    if (cacheIt->second.pinnedCount == 0 && !cacheIt->second.workerActive) {
                        const std::size_t bytes = cacheIt->second.accountedBytes;
                        m_totalCachedBytes =
                                (m_totalCachedBytes >= bytes) ? (m_totalCachedBytes - bytes) : 0;
                        m_lruOrder.erase(cacheIt->second.lruIt);
                        const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
                        m_retired.push_back(
                                RetiredBuffer{std::move(cacheIt->second.pBuffer), epoch});
                        m_cache.erase(cacheIt);
                    }
                }
                it = m_exportQueue.erase(it);
            } else {
                ++it;
            }
        }

        if (!m_activeBatchKeyUtf8.empty()) {
            auto it = m_cache.find(m_activeBatchKeyUtf8);
            if (it != m_cache.end()) {
                it->second.saveOnComplete = false;
                it->second.saveIncludedSeparation = false;
                it->second.isBatchEntry = false;
                if (it->second.pinnedCount == 0 && !it->second.exportQueuedOrRunning) {
                    if (it->second.pBuffer) {
                        it->second.pBuffer->setCancelRequested(true);
                    }
                    if (it->second.workerActive) {
                        it->second.evictOnWorkerFinish = true;
                    } else {
                        const std::size_t bytes = it->second.accountedBytes;
                        m_totalCachedBytes =
                                (m_totalCachedBytes >= bytes) ? (m_totalCachedBytes - bytes) : 0;
                        m_lruOrder.erase(it->second.lruIt);
                        const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
                        m_retired.push_back(RetiredBuffer{std::move(it->second.pBuffer), epoch});
                        m_cache.erase(it);
                    }
                }
            }
            if (!m_exportActiveIsBatch) {
                m_activeBatchKeyUtf8.clear();
                m_activeBatchLocation.clear();
            }
        }
        m_hasBatchStartTime = false;
        reclaimRetiredLocked();
        syncAtomicsLocked();
        bumpDiskStateRevision();
    }
    m_cv.notify_all();
    m_exportIdleCv.notify_all();
}

BatchPreAnalysisStats RamStemManager::batchStats() const {
    BatchPreAnalysisStats stats;
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool hasActive = !m_activeBatchKeyUtf8.empty() || m_batchMaterializing;
    stats.queuedRemaining =
            static_cast<int>(m_batchQueue.size()) + (hasActive ? 1 : 0);
    stats.active = stats.queuedRemaining > 0;
    stats.paused = stats.active && m_batchPaused.load(std::memory_order_acquire);
    stats.completedCount = m_batchCompletedCount;
    stats.failedCount = m_batchFailedCount;
    stats.totalCount = std::max(
            m_batchSessionTotal,
            stats.completedCount + stats.failedCount + stats.queuedRemaining);
    stats.currentTrackLocation = m_activeBatchLocation;
    if (!m_activeBatchKeyUtf8.empty()) {
        auto it = m_cache.find(m_activeBatchKeyUtf8);
        if (it != m_cache.end() && it->second.pBuffer) {
            if (it->second.exportQueuedOrRunning) {
                const int expPct = std::clamp(it->second.exportProgressPct, 0, 100);
                stats.currentTrackProgressPct = 80 + (expPct * 20) / 100;
            } else {
                const int sepPct = static_cast<int>(
                        std::lround(it->second.pBuffer->progress() * 80.0));
                stats.currentTrackProgressPct = std::clamp(sepPct, 0, 80);
            }
        }
    }
    if (stats.active && m_hasBatchStartTime) {
        const double doneUnits =
                static_cast<double>(stats.completedCount + stats.failedCount) +
                (static_cast<double>(stats.currentTrackProgressPct) / 100.0);
        const double remainingUnits =
                std::max(0.0,
                        static_cast<double>(stats.queuedRemaining) -
                                (static_cast<double>(stats.currentTrackProgressPct) / 100.0));
        if (doneUnits >= 0.05) {
            const double elapsedSec = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - m_batchStartTime)
                                              .count();
            if (elapsedSec > 0.25) {
                const double secPerUnit = elapsedSec / doneUnits;
                stats.estimatedRemainingSec =
                        std::max(0, static_cast<int>(std::lround(secPerUnit * remainingUnits)));
            }
        }
    }
    return stats;
}

bool RamStemManager::waitForExportsIdle(int timeoutMs) {
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_exportIdleCv.wait_for(
            lock,
            std::chrono::milliseconds(timeoutMs),
            [this]() {
                if (m_exportActive || !m_exportQueue.empty() ||
                        !m_batchQueue.empty() || !m_activeBatchKeyUtf8.empty() ||
                        m_batchMaterializing) {
                    return false;
                }
                for (const auto& kv : m_cache) {
                    if (kv.second.saveOnComplete || kv.second.exportQueuedOrRunning) {
                        return false;
                    }
                }
                return true;
            });
}

void RamStemManager::startWorker() {
    if (!isAvailable()) {
        return;
    }
    m_workerThread = std::thread(&RamStemManager::workerLoop, this);
}

void RamStemManager::stopWorker() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_shuttingDown = true;
        for (auto& kv : m_cache) {
            if (kv.second.pBuffer) {
                kv.second.pBuffer->setCancelRequested(true);
            }
        }
    }
    m_cv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
}

RamStemTrackBuffer* RamStemManager::attachTrack(
        const QString& trackKey,
        const QString& fileLocation,
        TrackPointer pTrack,
        int trackSampleRate,
        SINT totalFrames,
        AudioWindowReaderFn customReader,
        AiStemMode requestedMode) {
    if (!isAvailable() || trackKey.isEmpty() || trackSampleRate <= 0 || totalFrames <= 0) {
        return nullptr;
    }

    const AiStemMode resolvedMode = effectiveMode(requestedMode);
    const std::string keyUtf8 = makeCacheKey(trackKey, resolvedMode);
    const std::vector<SINT> hotcuePriorityFrames = collectHotcuePriorityFrames(pTrack);
    RamStemTrackBuffer* pResult = nullptr;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shuttingDown) {
            return nullptr;
        }

        // Free 4S -> 2S cache hit: if a compatible 4-stem buffer is already warm in
        // RAM for this track, reuse its Drums stem directly at 0 ms / 0 extra bytes.
        if (resolvedMode == AiStemMode::TwoStem) {
            const std::string key4s = makeCacheKey(trackKey, AiStemMode::FourStem);
            auto it4s = m_cache.find(key4s);
            if (it4s != m_cache.end() && it4s->second.pBuffer &&
                    !it4s->second.evictOnWorkerFinish &&
                    it4s->second.pBuffer->sampleRate() == trackSampleRate &&
                    it4s->second.pBuffer->totalFrames() == totalFrames &&
                    (it4s->second.pBuffer->readyChunkCount() > 0 || it4s->second.pinnedCount > 0)) {
                auto& entry = it4s->second;
                ++entry.pinnedCount;
                if (pTrack) {
                    entry.pPinnedTrack = std::move(pTrack);
                }
                if (customReader) {
                    entry.customReader = std::move(customReader);
                }
                entry.pBuffer->setCancelRequested(false);
                m_lruOrder.splice(m_lruOrder.begin(), m_lruOrder, entry.lruIt);
                pResult = entry.pBuffer.get();
            }
        }

        if (pResult == nullptr) {
            auto it = m_cache.find(keyUtf8);
            if (it != m_cache.end() && it->second.pBuffer &&
                    !it->second.evictOnWorkerFinish &&
                    it->second.pBuffer->sampleRate() == trackSampleRate &&
                    it->second.pBuffer->totalFrames() == totalFrames) {
                auto& entry = it->second;
                ++entry.pinnedCount;
                if (pTrack) {
                    entry.pPinnedTrack = std::move(pTrack);
                }
                if (customReader) {
                    entry.customReader = std::move(customReader);
                }
                entry.pBuffer->setCancelRequested(false);
                // Move to MRU front.
                m_lruOrder.splice(m_lruOrder.begin(), m_lruOrder, entry.lruIt);
                pResult = entry.pBuffer.get();
            } else {
                // If an incompatible stale entry existed under the same key and is unpinned,
                // retire it first.
                if (it != m_cache.end()) {
                    if (it->second.pinnedCount == 0 && !it->second.workerActive) {
                        const std::size_t oldBytes = it->second.accountedBytes;
                        m_totalCachedBytes =
                                (m_totalCachedBytes >= oldBytes) ? (m_totalCachedBytes - oldBytes) : 0;
                        m_lruOrder.erase(it->second.lruIt);
                        const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
                        m_retired.push_back(RetiredBuffer{std::move(it->second.pBuffer), epoch});
                        m_cache.erase(it);
                    } else {
                        // Entry is currently active with different geometry (should not happen).
                        ++it->second.pinnedCount;
                        it->second.evictOnWorkerFinish = false;
                        it->second.pBuffer->setCancelRequested(false);
                        return it->second.pBuffer.get();
                    }
                }

                const int modelSr = m_pSeparator->modelSampleRate();
                const SINT modelSeg = m_pSeparator->modelSegmentFrames();
                const SINT modelOvl = m_pSeparator->modelOverlapFrames();
                const SINT modelStride = std::max<SINT>(1, modelSeg - modelOvl);
                const SINT modelHalfPad = std::max<SINT>(0, modelOvl / 2);

                const SINT chunkFrames = std::max<SINT>(
                        1,
                        static_cast<SINT>(std::llround(
                                static_cast<double>(modelStride) * trackSampleRate / modelSr)));
                const SINT padFrames = std::max<SINT>(
                        0,
                        static_cast<SINT>(std::llround(
                                static_cast<double>(modelHalfPad) * trackSampleRate / modelSr)));

                auto pBuf = std::make_unique<RamStemTrackBuffer>(
                        trackKey,
                        trackSampleRate,
                        totalFrames,
                        chunkFrames,
                        padFrames,
                        resolvedMode);
                const std::size_t bufBytes = pBuf->memoryBytes();

                m_lruOrder.push_front(keyUtf8);
                CacheEntry entry;
                entry.keyUtf8 = keyUtf8;
                entry.trackKey = trackKey;
                entry.fileLocation = fileLocation;
                entry.pPinnedTrack = std::move(pTrack);
                entry.customReader = std::move(customReader);
                entry.pBuffer = std::move(pBuf);
                entry.mode = resolvedMode;
                entry.accountedBytes = bufBytes;
                entry.pinnedCount = 1;
                entry.workerActive = false;
                entry.evictOnWorkerFinish = false;
                entry.lruIt = m_lruOrder.begin();

                pResult = entry.pBuffer.get();
                m_cache.emplace(keyUtf8, std::move(entry));
                m_totalCachedBytes += bufBytes;

                evictLruLocked();
                reclaimRetiredLocked();
                syncAtomicsLocked();
            }
        }
    }

    if (pResult != nullptr && !hotcuePriorityFrames.empty()) {
        pResult->setPriorityFrames(hotcuePriorityFrames);
    }

    m_cv.notify_one();
    return pResult;
}

void RamStemManager::detachTrack(const RamStemTrackBuffer* pBuffer) {
    if (pBuffer == nullptr) {
        return;
    }

    const bool keepSeparatingUnloaded = m_finishUnloaded.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& kv : m_cache) {
            if (kv.second.pBuffer.get() == pBuffer) {
                if (kv.second.pinnedCount > 0) {
                    --kv.second.pinnedCount;
                }
                if (kv.second.pinnedCount == 0) {
                    if ((!keepSeparatingUnloaded && !kv.second.saveOnComplete) ||
                            kv.second.pBuffer->isComplete()) {
                        kv.second.pBuffer->setCancelRequested(true);
                        if (!kv.second.exportQueuedOrRunning) {
                            kv.second.pPinnedTrack.reset();
                        }
                    }
                }
                break;
            }
        }
        evictLruLocked();
        reclaimRetiredLocked();
    }
    m_cv.notify_one();
}

std::size_t RamStemManager::clearUnpinnedCache() {
    std::size_t cleared = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_lruOrder.begin();
        while (it != m_lruOrder.end()) {
            const std::string& key = *it;
            auto mapIt = m_cache.find(key);
            if (mapIt == m_cache.end()) {
                it = m_lruOrder.erase(it);
                continue;
            }
            auto& entry = mapIt->second;
            if (entry.pinnedCount > 0 || entry.exportQueuedOrRunning) {
                ++it;
                continue;
            }
            if (entry.pBuffer) {
                entry.pBuffer->setCancelRequested(true);
            }
            entry.saveOnComplete = false;
            entry.saveIncludedSeparation = false;
            if (entry.diskState == DiskStemState::Saving) {
                entry.diskState = DiskStemState::None;
            }
            entry.pPinnedTrack.reset();
            if (entry.workerActive) {
                entry.evictOnWorkerFinish = true;
                ++cleared;
                ++it;
                continue;
            }
            const std::size_t bytes = entry.accountedBytes;
            m_totalCachedBytes = (m_totalCachedBytes >= bytes) ? (m_totalCachedBytes - bytes) : 0;
            const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
            m_retired.push_back(RetiredBuffer{std::move(entry.pBuffer), epoch});
            m_cache.erase(mapIt);
            it = m_lruOrder.erase(it);
            ++cleared;
        }
        reclaimRetiredLocked();
        syncAtomicsLocked();
        bumpDiskStateRevision();
    }
    m_cv.notify_one();
    return cleared;
}

void RamStemManager::wakeWorker() {
    m_cv.notify_one();
}

void RamStemManager::reclaimRetired() {
    if (!m_hasRetired.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    reclaimRetiredLocked();
}

void RamStemManager::reclaimRetiredLocked() {
    if (m_retired.empty()) {
        m_hasRetired.store(false, std::memory_order_release);
        return;
    }
    const uint64_t nowEpoch = m_audioEpoch.load(std::memory_order_acquire);
    auto it = m_retired.begin();
    while (it != m_retired.end()) {
        const bool wasIdle = (it->retiredAtEpoch & 1ULL) == 0ULL;
        const bool safeToFree = wasIdle
                ? (nowEpoch == it->retiredAtEpoch || nowEpoch > it->retiredAtEpoch + 1ULL)
                : (nowEpoch > it->retiredAtEpoch);
        if (safeToFree) {
            it = m_retired.erase(it);
        } else {
            ++it;
        }
    }
    m_hasRetired.store(!m_retired.empty(), std::memory_order_release);
}

void RamStemManager::evictLruLocked() {
    const std::size_t limitBytes = m_maxCacheBytes.load(std::memory_order_acquire);
    if (m_totalCachedBytes <= limitBytes) {
        return;
    }
    // Walk from LRU back toward MRU front, evicting only unpinned & non-worker-active entries.
    auto it = m_lruOrder.end();
    while (m_totalCachedBytes > limitBytes && it != m_lruOrder.begin()) {
        --it;
        const std::string& key = *it;
        auto mapIt = m_cache.find(key);
        if (mapIt == m_cache.end()) {
            it = m_lruOrder.erase(it);
            continue;
        }
        auto& entry = mapIt->second;
        if (entry.pinnedCount > 0 || entry.workerActive ||
                entry.exportQueuedOrRunning || entry.saveOnComplete) {
            continue;
        }
        const std::size_t bytes = entry.accountedBytes;
        m_totalCachedBytes = (m_totalCachedBytes >= bytes) ? (m_totalCachedBytes - bytes) : 0;
        const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
        m_retired.push_back(RetiredBuffer{std::move(entry.pBuffer), epoch});
        m_hasRetired.store(true, std::memory_order_release);
        m_cache.erase(mapIt);
        it = m_lruOrder.erase(it);
    }
    syncAtomicsLocked();
}

bool RamStemManager::pickNextJobLocked(WorkerJob* pOutJob) {
    if (pOutJob == nullptr || m_shuttingDown) {
        return false;
    }

    // Priority Pass 1: any pinned, non-cancelled track whose playhead chunk or
    // immediate lookahead (playhead + 1) is still Empty. Walk MRU -> LRU so the
    // most recently loaded deck gets its first chunk ready immediately.
    for (const std::string& key : m_lruOrder) {
        auto it = m_cache.find(key);
        if (it == m_cache.end()) {
            continue;
        }
        auto& entry = it->second;
        if (entry.pinnedCount <= 0 || entry.workerActive || !entry.pBuffer ||
                entry.pBuffer->isCancelRequested()) {
            continue;
        }
        const SINT numChunks = entry.pBuffer->numChunks();
        if (numChunks <= 0) {
            continue;
        }
        const SINT hintFrame = std::clamp<SINT>(
                entry.pBuffer->playheadFrameHint(),
                0,
                std::max<SINT>(0, entry.pBuffer->totalFrames() - 1));
        const SINT playheadChunk = std::clamp<SINT>(
                hintFrame / entry.pBuffer->chunkFrames(), 0, numChunks - 1);

        const SINT urgentCandidates[2] = {playheadChunk, playheadChunk + 1};
        for (SINT cand : urgentCandidates) {
            if (cand >= 0 && cand < numChunks && entry.pBuffer->tryClaimChunk(cand)) {
                entry.workerActive = true;
                pOutJob->keyUtf8 = entry.keyUtf8;
                pOutJob->fileLocation = entry.fileLocation;
                pOutJob->pTrack = entry.pPinnedTrack;
                pOutJob->customReader = entry.customReader;
                pOutJob->pBuffer = entry.pBuffer.get();
                pOutJob->chunkIdx = cand;
                return true;
            }
        }
    }

    // Priority Pass 1.5: Hotcue / Loop jump-target chunks on pinned decks so
    // jumping to any hotcue during a live set hits pre-separated stems instead
    // of falling back to dry mix.
    for (const std::string& key : m_lruOrder) {
        auto it = m_cache.find(key);
        if (it == m_cache.end()) {
            continue;
        }
        auto& entry = it->second;
        if (entry.pinnedCount <= 0 || entry.workerActive || !entry.pBuffer ||
                entry.pBuffer->isCancelRequested()) {
            continue;
        }
        const SINT cand = entry.pBuffer->pickNextPriorityEmptyChunk();
        if (cand >= 0 && entry.pBuffer->tryClaimChunk(cand)) {
            entry.workerActive = true;
            pOutJob->keyUtf8 = entry.keyUtf8;
            pOutJob->fileLocation = entry.fileLocation;
            pOutJob->pTrack = entry.pPinnedTrack;
            pOutJob->customReader = entry.customReader;
            pOutJob->pBuffer = entry.pBuffer.get();
            pOutJob->chunkIdx = cand;
            return true;
        }
    }

    // Priority Pass 2: remaining chunks in playhead-first order (forward to end,
    // then wrap around prefix) for pinned tracks.
    for (const std::string& key : m_lruOrder) {
        auto it = m_cache.find(key);
        if (it == m_cache.end()) {
            continue;
        }
        auto& entry = it->second;
        if (entry.pinnedCount <= 0 || entry.workerActive || !entry.pBuffer ||
                entry.pBuffer->isCancelRequested()) {
            continue;
        }
        const SINT cand = entry.pBuffer->pickNextEmptyChunkPlayheadFirst();
        if (cand >= 0 && entry.pBuffer->tryClaimChunk(cand)) {
            entry.workerActive = true;
            pOutJob->keyUtf8 = entry.keyUtf8;
            pOutJob->fileLocation = entry.fileLocation;
            pOutJob->pTrack = entry.pPinnedTrack;
            pOutJob->customReader = entry.customReader;
            pOutJob->pBuffer = entry.pBuffer.get();
            pOutJob->chunkIdx = cand;
            return true;
        }
    }

    // Priority Pass 3: on-demand permanent save entries (`saveOnComplete` not from batch)
    // or unloaded entries when `ai_stem_finish_unloaded` is enabled, after all
    // pinned decks have completed 100% of their chunks.
    const bool finishUnloaded = m_finishUnloaded.load(std::memory_order_acquire);
    for (const std::string& key : m_lruOrder) {
        auto it = m_cache.find(key);
        if (it == m_cache.end()) {
            continue;
        }
        auto& entry = it->second;
        if (entry.pinnedCount > 0 || entry.workerActive || entry.evictOnWorkerFinish ||
                entry.isBatchEntry || !entry.pBuffer || entry.pBuffer->isCancelRequested()) {
            continue;
        }
        if (!finishUnloaded && !entry.saveOnComplete) {
            continue;
        }
        const SINT cand = entry.pBuffer->pickNextEmptyChunkPlayheadFirst();
        if (cand >= 0 && entry.pBuffer->tryClaimChunk(cand)) {
            entry.workerActive = true;
            pOutJob->keyUtf8 = entry.keyUtf8;
            pOutJob->fileLocation = entry.fileLocation;
            pOutJob->pTrack = entry.pPinnedTrack;
            pOutJob->customReader = entry.customReader;
            pOutJob->pBuffer = entry.pBuffer.get();
            pOutJob->chunkIdx = cand;
            return true;
        }
    }

    // Priority Pass 4: single active Library batch pre-analysis track (strictly
    // below pinned decks and on-demand deck saves; suspended while paused).
    if (!m_activeBatchKeyUtf8.empty() &&
            !m_batchPaused.load(std::memory_order_acquire)) {
        auto it = m_cache.find(m_activeBatchKeyUtf8);
        if (it != m_cache.end() && it->second.pBuffer &&
                !it->second.workerActive && !it->second.evictOnWorkerFinish &&
                !it->second.exportQueuedOrRunning && !it->second.pBuffer->isCancelRequested()) {
            const SINT cand = it->second.pBuffer->pickNextEmptyChunkPlayheadFirst();
            if (cand >= 0 && it->second.pBuffer->tryClaimChunk(cand)) {
                it->second.workerActive = true;
                pOutJob->keyUtf8 = it->second.keyUtf8;
                pOutJob->fileLocation = it->second.fileLocation;
                pOutJob->pTrack = it->second.pPinnedTrack;
                pOutJob->customReader = it->second.customReader;
                pOutJob->pBuffer = it->second.pBuffer.get();
                pOutJob->chunkIdx = cand;
                return true;
            }
        }
    }

    return false;
}

bool RamStemManager::popPendingBatchItemForMaterializationLocked(
        BatchPreAnalyzeItem* pOutItem) {
    if (pOutItem == nullptr || m_shuttingDown || m_pPermanentStore == nullptr ||
            !isFourStemAvailable() || !m_activeBatchKeyUtf8.empty() ||
            m_batchMaterializing || m_batchQueue.empty() ||
            m_batchPaused.load(std::memory_order_acquire)) {
        return false;
    }
    *pOutItem = std::move(m_batchQueue.front());
    m_batchQueue.pop_front();
    m_batchMaterializing = true;
    m_activeBatchLocation = pOutItem->fileLocation;
    syncAtomicsLocked();
    return true;
}

bool RamStemManager::materializeBatchItem(BatchPreAnalyzeItem item) {
    PermanentStemStore* pStore = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pStore = m_pPermanentStore;
    }
    if (pStore == nullptr || m_batchExportCancelFlag.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_batchMaterializing = false;
        m_activeBatchLocation.clear();
        syncAtomicsLocked();
        m_exportIdleCv.notify_all();
        return false;
    }

    // Already valid on disk? Skip directly without allocating a RAM buffer.
    if (!pStore->findValidStemPath(item.trackKey, item.fileLocation).isEmpty()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_savedTrackKeys.insert(item.trackKey.toStdString());
        m_batchMaterializing = false;
        m_activeBatchLocation.clear();
        ++m_batchCompletedCount;
        syncAtomicsLocked();
        bumpDiskStateRevision();
        m_exportIdleCv.notify_all();
        return false;
    }

    int trackSampleRate = item.sampleRate;
    SINT totalFrames = item.totalFrames;
    if ((trackSampleRate <= 0 || totalFrames <= 0) && !item.customReader) {
        TrackPointer pProbeTrack = item.pTrack;
        if (!pProbeTrack && !item.fileLocation.isEmpty()) {
            pProbeTrack = Track::newTemporary(item.fileLocation);
        }
        if (pProbeTrack) {
            SoundSourceProxy proxy(pProbeTrack);
            mixxx::AudioSource::OpenParams openParams;
            openParams.setChannelCount(mixxx::audio::ChannelCount::stereo());
            auto pSource = proxy.openAudioSource(openParams);
            if (pSource) {
                trackSampleRate = static_cast<int>(
                        pSource->getSignalInfo().getSampleRate().value());
                totalFrames = pSource->frameLength();
                pSource->close();
            }
        }
    }

    if (trackSampleRate <= 0 || totalFrames <= 0) {
        kLogger.warning() << "Skipping batch AI pre-analysis (cannot probe audio):"
                          << item.fileLocation;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_batchMaterializing = false;
        m_activeBatchLocation.clear();
        ++m_batchFailedCount;
        syncAtomicsLocked();
        m_exportIdleCv.notify_all();
        return false;
    }

    const std::string key4s = makeCacheKey(item.trackKey, AiStemMode::FourStem);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_batchMaterializing = false;
    if (m_shuttingDown || m_pPermanentStore == nullptr ||
            m_batchExportCancelFlag.load(std::memory_order_acquire)) {
        m_activeBatchLocation.clear();
        syncAtomicsLocked();
        m_exportIdleCv.notify_all();
        return false;
    }

    auto it = m_cache.find(key4s);
    if (it != m_cache.end() && it->second.pBuffer &&
            !it->second.evictOnWorkerFinish &&
            it->second.pBuffer->sampleRate() == trackSampleRate &&
            it->second.pBuffer->totalFrames() == totalFrames) {
        auto& entry = it->second;
        entry.isBatchEntry = true;
        entry.saveOnComplete = true;
        entry.diskState = DiskStemState::Saving;
        entry.pBuffer->setCancelRequested(false);
        if (item.pTrack && !entry.pPinnedTrack) {
            entry.pPinnedTrack = std::move(item.pTrack);
        }
        if (item.customReader && !entry.customReader) {
            entry.customReader = std::move(item.customReader);
        }
        m_activeBatchKeyUtf8 = key4s;
        m_activeBatchLocation = item.fileLocation;
        syncAtomicsLocked();
        bumpDiskStateRevision();
        if (entry.pBuffer->isComplete() && entry.pBuffer->failedChunkCount() == 0) {
            enqueueExportLocked(entry);
            return false;
        }
        entry.saveIncludedSeparation = true;
        return true;
    }

    if (it != m_cache.end()) {
        if (it->second.pinnedCount == 0 && !it->second.workerActive) {
            const std::size_t oldBytes = it->second.accountedBytes;
            m_totalCachedBytes =
                    (m_totalCachedBytes >= oldBytes) ? (m_totalCachedBytes - oldBytes) : 0;
            m_lruOrder.erase(it->second.lruIt);
            const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
            m_retired.push_back(RetiredBuffer{std::move(it->second.pBuffer), epoch});
            m_cache.erase(it);
        } else {
            m_activeBatchLocation.clear();
            ++m_batchFailedCount;
            syncAtomicsLocked();
            m_exportIdleCv.notify_all();
            return false;
        }
    }

    const int modelSr = m_pSeparator->modelSampleRate();
    const SINT modelSeg = m_pSeparator->modelSegmentFrames();
    const SINT modelOvl = m_pSeparator->modelOverlapFrames();
    const SINT modelStride = std::max<SINT>(1, modelSeg - modelOvl);
    const SINT modelHalfPad = std::max<SINT>(0, modelOvl / 2);

    const SINT chunkFrames = std::max<SINT>(
            1,
            static_cast<SINT>(std::llround(
                    static_cast<double>(modelStride) * trackSampleRate / modelSr)));
    const SINT padFrames = std::max<SINT>(
            0,
            static_cast<SINT>(std::llround(
                    static_cast<double>(modelHalfPad) * trackSampleRate / modelSr)));

    auto pBuf = std::make_unique<RamStemTrackBuffer>(
            item.trackKey,
            trackSampleRate,
            totalFrames,
            chunkFrames,
            padFrames,
            AiStemMode::FourStem);
    const std::size_t bufBytes = pBuf->memoryBytes();

    m_lruOrder.push_back(key4s); // Place at LRU tail so pinned decks stay ahead
    CacheEntry entry;
    entry.keyUtf8 = key4s;
    entry.trackKey = item.trackKey;
    entry.fileLocation = item.fileLocation;
    entry.pPinnedTrack = std::move(item.pTrack);
    entry.customReader = std::move(item.customReader);
    entry.pBuffer = std::move(pBuf);
    entry.mode = AiStemMode::FourStem;
    entry.accountedBytes = bufBytes;
    entry.pinnedCount = 0;
    entry.workerActive = false;
    entry.evictOnWorkerFinish = false;
    entry.saveOnComplete = true;
    entry.saveIncludedSeparation = true;
    entry.isBatchEntry = true;
    entry.diskState = DiskStemState::Saving;
    entry.lruIt = std::prev(m_lruOrder.end());

    m_cache.emplace(key4s, std::move(entry));
    m_totalCachedBytes += bufBytes;
    m_activeBatchKeyUtf8 = key4s;
    m_activeBatchLocation = item.fileLocation;
    evictLruLocked();
    reclaimRetiredLocked();
    syncAtomicsLocked();
    bumpDiskStateRevision();
    return true;
}

void RamStemManager::workerLoop() {
#ifdef _WIN32
    // Keep background AI inference below normal priority so it never competes
    // with the real-time audio callback or main UI thread.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif

    WorkerAudioReader audioReader;
    std::vector<float> windowMixStereo;

    while (true) {
        WorkerJob job;
        BatchPreAnalyzeItem batchToMaterialize;
        bool hasBatchToMaterialize = false;
        bool shouldReleaseIdleSession = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            auto tryAcquireWork = [&]() -> bool {
                if (m_shuttingDown) {
                    return true;
                }
                if (pickNextJobLocked(&job)) {
                    return true;
                }
                if (popPendingBatchItemForMaterializationLocked(&batchToMaterialize)) {
                    hasBatchToMaterialize = true;
                    return true;
                }
                return false;
            };

            if (!tryAcquireWork()) {
                // No immediate work: close the open AudioSource handle and release
                // scratch memory outside m_mutex so user files aren't kept locked
                // on Windows while Mixxx sits idle (NEW-3).
                lock.unlock();
                audioReader.close();
                if (windowMixStereo.capacity() > 0) {
                    std::vector<float>().swap(windowMixStereo);
                }
                lock.lock();

                const int idleMs = m_idleReleaseMs.load(std::memory_order_acquire);
                const uint64_t idleRev =
                        m_idleConfigRevision.load(std::memory_order_acquire);
                const bool canReleaseSession =
                        (idleMs > 0) && m_pSeparator && m_pSeparator->hasActiveSession();
                auto wakePredicate = [&]() -> bool {
                    if (m_idleConfigRevision.load(std::memory_order_acquire) != idleRev) {
                        return true;
                    }
                    return tryAcquireWork();
                };
                if (canReleaseSession) {
                    const bool wokeEarly = m_cv.wait_for(
                            lock,
                            std::chrono::milliseconds(idleMs),
                            wakePredicate);
                    if (!wokeEarly && !m_shuttingDown) {
                        shouldReleaseIdleSession = true;
                    }
                } else {
                    m_cv.wait(lock, wakePredicate);
                }
            }
            if (m_shuttingDown) {
                break;
            }
        }

        if (shouldReleaseIdleSession) {
            if (m_pSeparator && m_pSeparator->hasActiveSession()) {
                kLogger.info() << "AI worker idle timeout reached; releasing ONNX session to reclaim RAM.";
                m_pSeparator->releaseSession();
            }
            continue;
        }

        if (hasBatchToMaterialize) {
            materializeBatchItem(std::move(batchToMaterialize));
            continue;
        }

        if (job.pBuffer == nullptr || job.chunkIdx < 0) {
            continue;
        }

        bool cancelled = job.pBuffer->isCancelRequested();
        if (!cancelled) {
            SINT winStart = 0;
            SINT winEnd = 0;
            job.pBuffer->chunkContextWindow(job.chunkIdx, &winStart, &winEnd);
            const SINT winFrames = winEnd - winStart;

            if (winFrames > 0) {
                windowMixStereo.resize(static_cast<std::size_t>(winFrames) * 2);
                bool readOk = false;
                if (job.customReader) {
                    readOk = job.customReader(winStart, winEnd, windowMixStereo.data());
                } else {
                    readOk = audioReader.readStereoWindow(
                            job.keyUtf8,
                            job.fileLocation,
                            job.pTrack,
                            winStart,
                            winEnd,
                            windowMixStereo.data());
                }

                cancelled = job.pBuffer->isCancelRequested();
                if (!cancelled && readOk) {
                    const AiStemMode jobMode = job.pBuffer->mode();
                    const auto res = m_pSeparator->separateWindow(
                            windowMixStereo.data(),
                            winFrames,
                            job.pBuffer->sampleRate(),
                            jobMode,
                            job.pBuffer->cancelFlag(),
                            /*includeOtherStem=*/false);

                    cancelled = job.pBuffer->isCancelRequested();
                    if (!cancelled) {
                        if (res.usedCpuFallback) {
                            job.pBuffer->setUsedCpuFallback(true);
                        }
                        const std::size_t expectedSamples =
                                static_cast<std::size_t>(winFrames) * 2;
                        if (jobMode == AiStemMode::FourStem) {
                            if (res.ok &&
                                    res.mode == AiStemMode::FourStem &&
                                    res.stemsStereo[0].size() == expectedSamples &&
                                    res.stemsStereo[1].size() == expectedSamples &&
                                    res.stemsStereo[3].size() == expectedSamples) {
                                job.pBuffer->commitFourStemsChunk(
                                        job.chunkIdx,
                                        res.stemsStereo[0].data(),
                                        res.stemsStereo[1].data(),
                                        res.stemsStereo[3].data(),
                                        winStart,
                                        winFrames);
                            } else {
                                job.pBuffer->markChunkFailed(job.chunkIdx);
                            }
                        } else {
                            if (res.ok && res.drumsStereo.size() == expectedSamples) {
                                job.pBuffer->commitChunk(
                                        job.chunkIdx,
                                        res.drumsStereo.data(),
                                        winStart,
                                        winFrames);
                            } else {
                                job.pBuffer->markChunkFailed(job.chunkIdx);
                            }
                        }
                    }
                } else if (!cancelled && !readOk) {
                    job.pBuffer->markChunkFailed(job.chunkIdx);
                }
            } else {
                job.pBuffer->markChunkFailed(job.chunkIdx);
            }
        }

        if (cancelled) {
            // Release back to Empty so reloading the track later resumes cleanly.
            job.pBuffer->releaseClaimedChunk(job.chunkIdx);
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_cache.find(job.keyUtf8);
            if (it != m_cache.end()) {
                it->second.workerActive = false;
                syncEntryBytesLocked(it->second);
                if (it->second.saveOnComplete && !it->second.exportQueuedOrRunning) {
                    bumpDiskStateRevision();
                }
                const bool completedAll =
                        it->second.pBuffer && it->second.pBuffer->isComplete();
                const bool completedCleanly =
                        completedAll && it->second.pBuffer->failedChunkCount() == 0;

                if (completedCleanly && it->second.mode == AiStemMode::FourStem &&
                        !it->second.evictOnWorkerFinish &&
                        (m_autoSavePermanent.load(std::memory_order_acquire) ||
                                it->second.saveOnComplete)) {
                    enqueueExportLocked(it->second);
                } else if (completedAll && !completedCleanly && it->second.saveOnComplete) {
                    // Separation finished with failed chunks: cannot export a valid .stem.mp4.
                    it->second.saveOnComplete = false;
                    it->second.saveIncludedSeparation = false;
                    if (it->second.diskState == DiskStemState::Saving) {
                        it->second.diskState = DiskStemState::None;
                    }
                    if (it->second.keyUtf8 == m_activeBatchKeyUtf8) {
                        it->second.isBatchEntry = false;
                        m_activeBatchKeyUtf8.clear();
                        m_activeBatchLocation.clear();
                        ++m_batchFailedCount;
                        if (it->second.pinnedCount == 0) {
                            it->second.evictOnWorkerFinish = true;
                        }
                    }
                    bumpDiskStateRevision();
                    m_exportIdleCv.notify_all();
                }

                if (it->second.pinnedCount == 0 && !it->second.exportQueuedOrRunning &&
                        completedAll) {
                    // Release TrackPointer once background separation finishes on an
                    // unloaded track so Track metadata isn't retained unnecessarily.
                    it->second.pPinnedTrack.reset();
                }
                if (it->second.evictOnWorkerFinish && it->second.pinnedCount == 0 &&
                        !it->second.exportQueuedOrRunning) {
                    const std::size_t bytes = it->second.accountedBytes;
                    m_totalCachedBytes =
                            (m_totalCachedBytes >= bytes) ? (m_totalCachedBytes - bytes) : 0;
                    m_lruOrder.erase(it->second.lruIt);
                    const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
                    m_retired.push_back(RetiredBuffer{std::move(it->second.pBuffer), epoch});
                    m_cache.erase(it);
                }
            }
            evictLruLocked();
            reclaimRetiredLocked();
            syncAtomicsLocked();
        }
    }

    audioReader.close();
}

void RamStemManager::exportLoop() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif

    WorkerAudioReader exportAudioReader;
    std::vector<float> mixScratch;

    while (true) {
        ExportJob job;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_exportCv.wait(lock, [this]() {
                return m_exportShuttingDown || !m_exportQueue.empty();
            });
            if (m_exportShuttingDown && m_exportQueue.empty()) {
                break;
            }
            if (m_exportShuttingDown) {
                break;
            }
            job = std::move(m_exportQueue.front());
            m_exportQueue.pop_front();
            m_exportActive = true;
            m_exportActiveIsBatch = job.isBatchJob;
        }

        bool writeOk = false;
        QString writeErr;
        const std::atomic<bool>& activeCancelFlag =
                job.isBatchJob ? m_batchExportCancelFlag : m_exportCancelFlag;
        const bool isCancelled = m_exportCancelFlag.load(std::memory_order_acquire) ||
                activeCancelFlag.load(std::memory_order_acquire);
        if (!isCancelled &&
                job.pBuffer != nullptr && !job.targetStemPath.isEmpty()) {
            StemMp4WriteOptions opts;
            opts.sampleRate = job.sampleRate;
            opts.totalFrames = job.totalFrames;
            opts.bitrateKbps = job.bitrateKbps;
            opts.codec = job.codec;

            // Prefetch mix audio in 65536-frame (~1.5 s) blocks instead of hitting
            // SoundSource every 1024-frame AAC block (~64x fewer decoder calls).
            constexpr SINT kExportMixPrefetchFrames = 65536;
            SINT prefetchStart = 0;
            SINT prefetchEnd = 0;

            auto blockProvider = [&](SINT startFrame,
                                         SINT numFrames,
                                         const std::array<float*, 5>& out5) -> bool {
                if (m_exportCancelFlag.load(std::memory_order_acquire)) {
                    return false;
                }
                const SINT endFrame = startFrame + numFrames;
                if (startFrame < prefetchStart || endFrame > prefetchEnd) {
                    const SINT fetchEnd = std::min<SINT>(
                            job.totalFrames,
                            std::max<SINT>(endFrame, startFrame + kExportMixPrefetchFrames));
                    const SINT fetchFrames = fetchEnd - startFrame;
                    if (fetchFrames < numFrames) {
                        return false;
                    }
                    mixScratch.resize(static_cast<std::size_t>(fetchFrames) * 2);
                    bool readOk = false;
                    if (job.customReader) {
                        readOk = job.customReader(startFrame, fetchEnd, mixScratch.data());
                    } else {
                        readOk = exportAudioReader.readStereoWindow(
                                job.keyUtf8,
                                job.fileLocation,
                                job.pTrack,
                                startFrame,
                                fetchEnd,
                                mixScratch.data());
                    }
                    if (!readOk) {
                        prefetchStart = 0;
                        prefetchEnd = 0;
                        return false;
                    }
                    prefetchStart = startFrame;
                    prefetchEnd = fetchEnd;
                }
                const float* pMixBlock =
                        mixScratch.data() + static_cast<std::size_t>(startFrame - prefetchStart) * 2;

                float* outMix = out5[0];
                float* outDrums = out5[1];
                float* outBass = out5[2];
                float* outOther = out5[3];
                float* outVocals = out5[4];

                SINT frameOffset = 0;
                while (frameOffset < numFrames) {
                    const SINT curFrame = startFrame + frameOffset;
                    const SINT cIdx = job.pBuffer->chunkIndexForFrame(curFrame);
                    SINT chunkStart = 0;
                    SINT chunkEnd = 0;
                    const int16_t* pChunk =
                            job.pBuffer->chunkDataIfReady(cIdx, &chunkStart, &chunkEnd);
                    const SINT spanFrames = (pChunk != nullptr && chunkEnd > curFrame)
                            ? std::min<SINT>(numFrames - frameOffset, chunkEnd - curFrame)
                            : 1;
                    if (pChunk != nullptr) {
                        const int16_t* pSrc = pChunk +
                                static_cast<std::size_t>(curFrame - chunkStart) * 6;
                        for (SINT i = 0; i < spanFrames; ++i) {
                            const SINT fi = frameOffset + i;
                            const std::size_t idx = static_cast<std::size_t>(fi) * 2;
                            const float mixL = pMixBlock[idx];
                            const float mixR = pMixBlock[idx + 1];
                            const int16_t* pF = pSrc + static_cast<std::size_t>(i) * 6;
                            const float dL = static_cast<float>(pF[0]) * RamStemTrackBuffer::kInt16InvScale;
                            const float dR = static_cast<float>(pF[1]) * RamStemTrackBuffer::kInt16InvScale;
                            const float bL = static_cast<float>(pF[2]) * RamStemTrackBuffer::kInt16InvScale;
                            const float bR = static_cast<float>(pF[3]) * RamStemTrackBuffer::kInt16InvScale;
                            const float vL = static_cast<float>(pF[4]) * RamStemTrackBuffer::kInt16InvScale;
                            const float vR = static_cast<float>(pF[5]) * RamStemTrackBuffer::kInt16InvScale;
                            outMix[idx] = mixL;
                            outMix[idx + 1] = mixR;
                            outDrums[idx] = dL;
                            outDrums[idx + 1] = dR;
                            outBass[idx] = bL;
                            outBass[idx + 1] = bR;
                            outOther[idx] = mixL - (dL + bL + vL);
                            outOther[idx + 1] = mixR - (dR + bR + vR);
                            outVocals[idx] = vL;
                            outVocals[idx + 1] = vR;
                        }
                    } else {
                        const std::size_t idx = static_cast<std::size_t>(frameOffset) * 2;
                        const float mixL = pMixBlock[idx];
                        const float mixR = pMixBlock[idx + 1];
                        outMix[idx] = mixL;
                        outMix[idx + 1] = mixR;
                        outDrums[idx] = 0.0f;
                        outDrums[idx + 1] = 0.0f;
                        outBass[idx] = 0.0f;
                        outBass[idx + 1] = 0.0f;
                        outOther[idx] = mixL;
                        outOther[idx + 1] = mixR;
                        outVocals[idx] = 0.0f;
                        outVocals[idx + 1] = 0.0f;
                    }
                    frameOffset += spanFrames;
                }
                return true;
            };

            auto progressCb = [&](int pct) {
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_cache.find(job.keyUtf8);
                if (it != m_cache.end() && it->second.exportProgressPct != pct) {
                    it->second.exportProgressPct = pct;
                    bumpDiskStateRevision();
                }
            };

            writeOk = StemMp4Writer::writeAtomic(
                    job.targetStemPath,
                    opts,
                    blockProvider,
                    activeCancelFlag,
                    &writeErr,
                    progressCb);
            if (!writeOk && !m_exportCancelFlag.load(std::memory_order_acquire) &&
                    !activeCancelFlag.load(std::memory_order_acquire)) {
                kLogger.warning() << "Permanent .stem.mp4 export failed for"
                                  << job.fileLocation << ":" << writeErr;
            }
            exportAudioReader.close();
        }

        PermanentStemStore* pStoreToNotify = nullptr;
        bool wakeAiWorkerForNextBatch = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_exportActive = false;
            m_exportActiveIsBatch = false;
            if (writeOk) {
                m_savedTrackKeys.insert(job.trackKey.toStdString());
                pStoreToNotify = m_pPermanentStore;
            }
            const bool finishedActiveBatch =
                    job.isBatchJob && (job.keyUtf8 == m_activeBatchKeyUtf8);
            if (finishedActiveBatch) {
                m_activeBatchKeyUtf8.clear();
                m_activeBatchLocation.clear();
                if (writeOk) {
                    ++m_batchCompletedCount;
                } else if (!m_batchExportCancelFlag.load(std::memory_order_acquire)) {
                    ++m_batchFailedCount;
                }
                wakeAiWorkerForNextBatch = !m_batchQueue.empty();
            }

            auto it = m_cache.find(job.keyUtf8);
            if (it != m_cache.end()) {
                if (it->second.pinnedCount > 0) {
                    --it->second.pinnedCount;
                }
                it->second.exportQueuedOrRunning = false;
                it->second.exportProgressPct = -1;
                it->second.saveIncludedSeparation = false;
                it->second.diskState = writeOk ? DiskStemState::Saved : DiskStemState::None;
                const bool releaseBatchBuffer =
                        it->second.isBatchEntry && it->second.pinnedCount == 0;
                it->second.isBatchEntry = false;
                if (it->second.pinnedCount == 0 && it->second.pBuffer &&
                        it->second.pBuffer->isComplete()) {
                    it->second.pPinnedTrack.reset();
                }
                if ((it->second.evictOnWorkerFinish || releaseBatchBuffer) &&
                        it->second.pinnedCount == 0 && !it->second.workerActive) {
                    const std::size_t bytes = it->second.accountedBytes;
                    m_totalCachedBytes =
                            (m_totalCachedBytes >= bytes) ? (m_totalCachedBytes - bytes) : 0;
                    m_lruOrder.erase(it->second.lruIt);
                    const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
                    m_retired.push_back(RetiredBuffer{std::move(it->second.pBuffer), epoch});
                    m_cache.erase(it);
                }
            }
            evictLruLocked();
            reclaimRetiredLocked();
            syncAtomicsLocked();
            bumpDiskStateRevision();
        }

        if (pStoreToNotify != nullptr) {
            pStoreToNotify->notifyFileWritten(job.targetStemPath);
        }
        if (wakeAiWorkerForNextBatch) {
            m_cv.notify_one();
        }
        m_exportIdleCv.notify_all();
    }

    exportAudioReader.close();
}

AiStemStatus RamStemManager::computeStatusForBuffer(
        const RamStemTrackBuffer* pBuffer,
        bool aiEnabled) const noexcept {
    if (!aiEnabled) {
        return (pBuffer != nullptr)
                ? AiStemStatus::Disabled
                : AiStemStatus::IdleOrNativeStem;
    }
    if (!isAvailable()) {
        return AiStemStatus::ErrorOrMissingModel;
    }
    if (pBuffer == nullptr) {
        return AiStemStatus::IdleOrNativeStem;
    }
    if (pBuffer->isComplete() && pBuffer->readyChunkCount() == 0) {
        return AiStemStatus::ErrorOrMissingModel;
    }
    if (pBuffer->usedCpuFallback() || activeBackend() == ExecutionBackend::CpuFallback) {
        return AiStemStatus::FallbackCpu;
    }
    if (pBuffer->isComplete()) {
        return AiStemStatus::Ready;
    }
    return AiStemStatus::Separating;
}

bool RamStemManager::copyChunkStatesSnapshot(
        const QString& trackKey,
        std::vector<uint8_t>* pOutStates,
        SINT* pOutTotalFrames,
        SINT* pOutChunkFrames) const {
    if (trackKey.isEmpty()) {
        if (pOutStates != nullptr) {
            pOutStates->clear();
        }
        return false;
    }
    const AiStemMode pref = effectiveMode(preferredMode());
    const std::string key2s = makeCacheKey(trackKey, AiStemMode::TwoStem);
    const std::string key4s = makeCacheKey(trackKey, AiStemMode::FourStem);

    std::lock_guard<std::mutex> lock(m_mutex);
    auto findValid = [&](const std::string& key) -> decltype(m_cache)::const_iterator {
        auto it = m_cache.find(key);
        if (it != m_cache.end() && it->second.pBuffer && !it->second.evictOnWorkerFinish) {
            return it;
        }
        return m_cache.end();
    };

    auto it = m_cache.cend();
    if (pref == AiStemMode::FourStem) {
        it = findValid(key4s);
        if (it == m_cache.cend()) {
            it = findValid(key2s);
        }
    } else {
        // Mirror attachTrack()'s free 4S -> 2S lookup precedence so WOverview
        // reflects the buffer actually attached to the deck.
        auto it4 = findValid(key4s);
        if (it4 != m_cache.cend() &&
                (it4->second.pinnedCount > 0 || it4->second.pBuffer->readyChunkCount() > 0)) {
            it = it4;
        } else {
            it = findValid(key2s);
            if (it == m_cache.cend()) {
                it = it4;
            }
        }
    }
    if (it == m_cache.cend()) {
        if (pOutStates != nullptr) {
            pOutStates->clear();
        }
        return false;
    }
    it->second.pBuffer->copyChunkStatesSnapshot(pOutStates, pOutTotalFrames, pOutChunkFrames);
    return true;
}

std::size_t RamStemManager::retiredBufferCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_retired.size();
}

bool RamStemManager::isTrackCached(const QString& trackKey) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it2 = m_cache.find(makeCacheKey(trackKey, AiStemMode::TwoStem));
    if (it2 != m_cache.end() && !it2->second.evictOnWorkerFinish) {
        return true;
    }
    const auto it4 = m_cache.find(makeCacheKey(trackKey, AiStemMode::FourStem));
    return it4 != m_cache.end() && !it4->second.evictOnWorkerFinish;
}

bool RamStemManager::isTrackCached(const QString& trackKey, AiStemMode mode) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_cache.find(makeCacheKey(trackKey, mode));
    return it != m_cache.end() && !it->second.evictOnWorkerFinish;
}

} // namespace mixxx::groove::ai
