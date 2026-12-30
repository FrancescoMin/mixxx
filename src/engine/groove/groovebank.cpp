#include "engine/groove/groovebank.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QRunnable>
#include <QSaveFile>
#include <QThreadPool>
#include <algorithm>
#include <cmath>
#include <cstring>

#include "audio/frame.h"
#include "audio/types.h"
#include "control/controlobject.h"
#include "sources/audiosource.h"
#include "sources/soundsourceproxy.h"
#include "track/track.h"
#include "util/logger.h"
#include "util/samplebuffer.h"

namespace mixxx::groove {

namespace {

const mixxx::Logger kLogger("GrooveBank");

constexpr double kDefaultBpm = 128.0;
constexpr SINT kMaxPresetFrames = 48000 * 30; // Cap preset loops at 30 seconds

double roundToStandardBeats(double rawBeats) {
    static constexpr double kStandardBeats[] = {1.0, 2.0, 4.0, 8.0, 16.0, 32.0, 64.0};
    double best = 4.0;
    double bestDiff = std::abs(rawBeats - best);
    for (double candidate : kStandardBeats) {
        double diff = std::abs(rawBeats - candidate);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = candidate;
        }
    }
    return best;
}

} // namespace

GrooveBank::GrooveBank(const QString& controlGroup) {
    for (int i = 0; i < kNumGrooveSlots; ++i) {
        m_slots[static_cast<std::size_t>(i)].store(nullptr, std::memory_order_relaxed);
        m_latestSlotStates[static_cast<std::size_t>(i)].store(
                static_cast<uint8_t>(GrooveSlotState::Empty), std::memory_order_relaxed);
        m_slotInfos[static_cast<std::size_t>(i)].index = i;
        m_slotInfos[static_cast<std::size_t>(i)].state = GrooveSlotState::Empty;
    }
    if (!controlGroup.isEmpty()) {
        for (int i = 0; i < kNumGrooveSlots; ++i) {
            const ConfigKey key(controlGroup, QStringLiteral("slot_%1_state").arg(i));
            if (ControlObject::getControl(key, ControlFlag::NoWarnIfMissing) == nullptr) {
                auto pCo = std::make_unique<ControlObject>(key);
                pCo->setReadOnly();
                pCo->forceSet(static_cast<double>(GrooveSlotState::Empty));
                m_slotStateControls[static_cast<std::size_t>(i)] = std::move(pCo);
            }
        }
        const ConfigKey revKey(controlGroup, QStringLiteral("bank_revision"));
        if (ControlObject::getControl(revKey, ControlFlag::NoWarnIfMissing) == nullptr) {
            m_pBankRevisionControl = std::make_unique<ControlObject>(revKey);
            m_pBankRevisionControl->setReadOnly();
            m_pBankRevisionControl->forceSet(0.0);
        }
    }
}

void GrooveBank::updateSlotStateControl(int index, GrooveSlotState state) {
    if (index < 0 || index >= kNumGrooveSlots) {
        return;
    }
    auto& pCo = m_slotStateControls[static_cast<std::size_t>(index)];
    if (pCo) {
        pCo->forceSet(static_cast<double>(state));
    }
}

void GrooveBank::publishBankRevision(uint64_t revision) {
    if (m_pBankRevisionControl) {
        m_pBankRevisionControl->forceSet(static_cast<double>(revision));
    }
}

void GrooveBank::publishSlotAndRevision(int index) {
    if (index < 0 || index >= kNumGrooveSlots) {
        return;
    }
    const auto latestState = static_cast<GrooveSlotState>(
            m_latestSlotStates[static_cast<std::size_t>(index)].load(
                    std::memory_order_acquire));
    const uint64_t latestRev = m_latestBankRevision.load(std::memory_order_acquire);
    updateSlotStateControl(index, latestState);
    publishBankRevision(latestRev);
}

void GrooveBank::configureCapturedPersistence(bool enabled, const QString& capturedDir) {
    QMutexLocker locker(&m_nonRtMutex);
    m_capturedDir = capturedDir;
    m_persistCaptured.store(enabled && !capturedDir.isEmpty(), std::memory_order_release);
}

QString GrooveBank::capturedDir() const {
    QMutexLocker locker(&m_nonRtMutex);
    return m_capturedDir;
}

GrooveSlotInfo GrooveBank::slotInfo(int index) const {
    if (index < 0 || index >= kNumGrooveSlots) {
        return GrooveSlotInfo{};
    }
    QMutexLocker locker(&m_nonRtMutex);
    return m_slotInfos[static_cast<std::size_t>(index)];
}

std::array<GrooveSlotInfo, kNumGrooveSlots> GrooveBank::slotInfoSnapshot() const {
    QMutexLocker locker(&m_nonRtMutex);
    return m_slotInfos;
}

GrooveBank::~GrooveBank() {
    m_shuttingDown.store(true, std::memory_order_release);
    QMutexLocker locker(&m_nonRtMutex);
    // Wait for any in-flight QThreadPool preset loader task to finish so it can
    // never dereference this GrooveBank after destruction.
    while (m_activeAsyncTasks > 0) {
        m_tasksDoneCv.wait(&m_nonRtMutex);
    }
    for (auto& slot : m_slots) {
        const GrooveSlot* p = slot.exchange(nullptr, std::memory_order_acq_rel);
        delete p;
    }
    for (const auto& r : m_retired) {
        delete r.ptr;
    }
    m_retired.clear();
    m_hasRetired.store(false, std::memory_order_release);
}

void GrooveBank::setSlot(int index, std::unique_ptr<GrooveSlot> slot) {
    if (index < 0 || index >= kNumGrooveSlots) {
        return;
    }
    bool shouldPersist = false;
    bool published = false;
    QString persistDir;
    GrooveSlot persistCopy;

    {
        QMutexLocker locker(&m_nonRtMutex);
        if (m_shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        const bool validNew = (slot && slot->isValid());
        const GrooveSlotState newState = !validNew
                ? GrooveSlotState::Empty
                : (slot->isCaptured ? GrooveSlotState::Captured : GrooveSlotState::Preset);

        if (validNew && slot->isCaptured &&
                m_persistCaptured.load(std::memory_order_acquire) &&
                !m_capturedDir.isEmpty()) {
            shouldPersist = true;
            persistDir = m_capturedDir;
            persistCopy = *slot;
        }

        const GrooveSlot* pNew = validNew ? slot.release() : nullptr;
        auto& info = m_slotInfos[static_cast<std::size_t>(index)];
        info.index = index;
        info.state = newState;
        if (pNew != nullptr) {
            info.name = pNew->name;
            info.sourceFilePath = pNew->sourceFilePath;
            info.bpm = pNew->bpm;
            info.numBeats = pNew->numBeats;
        } else {
            info.name.clear();
            info.sourceFilePath.clear();
            info.bpm = 0.0;
            info.numBeats = 0.0;
        }
        const GrooveSlot* pOld = m_slots[static_cast<std::size_t>(index)].exchange(
                pNew, std::memory_order_acq_rel);
        if (pOld != nullptr) {
            const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
            m_retired.push_back(RetiredSlot{pOld, epoch});
        }
        published = true;
        m_latestSlotStates[static_cast<std::size_t>(index)].store(
                static_cast<uint8_t>(newState), std::memory_order_release);
        m_latestBankRevision.store(++m_bankRevision, std::memory_order_release);

        // Reclaim any older slots that are guaranteed to be unreachable by the audio thread.
        const uint64_t nowEpoch = m_audioEpoch.load(std::memory_order_acquire);
        auto it = m_retired.begin();
        while (it != m_retired.end()) {
            const bool wasIdle = (it->retiredAtEpoch & 1ULL) == 0ULL;
            const bool safeToFree = wasIdle
                    ? (nowEpoch == it->retiredAtEpoch || nowEpoch > it->retiredAtEpoch + 1ULL)
                    : (nowEpoch > it->retiredAtEpoch);
            if (safeToFree) {
                delete it->ptr;
                it = m_retired.erase(it);
            } else {
                ++it;
            }
        }
        m_hasRetired.store(!m_retired.empty(), std::memory_order_release);
    }

    // Emit ControlObject updates OUTSIDE m_nonRtMutex so GUI slots calling
    // back into GrooveBank::slotInfo() can never self-deadlock on the main thread,
    // reading the latest atomic mirrors so concurrent threads can never publish stale state.
    if (published) {
        publishSlotAndRevision(index);
    }

    if (shouldPersist) {
        class SaveCapturedSlotTask : public QRunnable {
          public:
            SaveCapturedSlotTask(int slotIdx, GrooveSlot slotData, QString dir)
                    : m_slotIdx(slotIdx),
                      m_slotData(std::move(slotData)),
                      m_dir(std::move(dir)) {
                setAutoDelete(true);
            }

            void run() override {
                GrooveBank::saveSlotToWavAndJson(m_slotIdx, m_slotData, m_dir);
            }

          private:
            int m_slotIdx;
            GrooveSlot m_slotData;
            QString m_dir;
        };
        QThreadPool::globalInstance()->start(
                new SaveCapturedSlotTask(index, std::move(persistCopy), std::move(persistDir)));
    }
}

void GrooveBank::clearSlot(int index) {
    setSlot(index, nullptr);
    QString persistDir;
    {
        QMutexLocker locker(&m_nonRtMutex);
        if (m_persistCaptured.load(std::memory_order_acquire) && !m_capturedDir.isEmpty()) {
            persistDir = m_capturedDir;
        }
    }
    if (!persistDir.isEmpty()) {
        class RemoveCapturedSlotTask : public QRunnable {
          public:
            RemoveCapturedSlotTask(int slotIdx, QString dir)
                    : m_slotIdx(slotIdx), m_dir(std::move(dir)) {
                setAutoDelete(true);
            }
            void run() override {
                GrooveBank::removePersistedSlotFiles(m_slotIdx, m_dir);
            }
          private:
            int m_slotIdx;
            QString m_dir;
        };
        QThreadPool::globalInstance()->start(
                new RemoveCapturedSlotTask(index, std::move(persistDir)));
    }
}

void GrooveBank::reclaimRetired() {
    if (!m_hasRetired.load(std::memory_order_acquire)) {
        return;
    }
    QMutexLocker locker(&m_nonRtMutex);
    const uint64_t nowEpoch = m_audioEpoch.load(std::memory_order_acquire);
    auto it = m_retired.begin();
    while (it != m_retired.end()) {
        const bool wasIdle = (it->retiredAtEpoch & 1ULL) == 0ULL;
        const bool safeToFree = wasIdle
                ? (nowEpoch == it->retiredAtEpoch || nowEpoch > it->retiredAtEpoch + 1ULL)
                : (nowEpoch > it->retiredAtEpoch);
        if (safeToFree) {
            delete it->ptr;
            it = m_retired.erase(it);
        } else {
            ++it;
        }
    }
    m_hasRetired.store(!m_retired.empty(), std::memory_order_release);
}

std::vector<CSAMPLE> GrooveBank::resampleStereoLinear(
        const std::vector<CSAMPLE>& srcStereo,
        double srcRate,
        double dstRate) {
    const std::size_t srcFrames = srcStereo.size() / 2;
    if (srcFrames == 0 || srcRate <= 0.0 || dstRate <= 0.0) {
        return {};
    }
    if (std::abs(srcRate - dstRate) < 1.0) {
        return srcStereo;
    }

    const double ratio = srcRate / dstRate;
    const auto dstFrames = static_cast<std::size_t>(
            std::max<double>(1.0, std::round(static_cast<double>(srcFrames) / ratio)));
    std::vector<CSAMPLE> dstStereo(dstFrames * 2, 0.0f);

    for (std::size_t f = 0; f < dstFrames; ++f) {
        const double srcPos = static_cast<double>(f) * ratio;
        auto idx0 = static_cast<std::size_t>(srcPos);
        if (idx0 >= srcFrames) {
            idx0 = srcFrames - 1;
        }
        const std::size_t idx1 = (idx0 + 1 < srcFrames) ? (idx0 + 1) : 0;
        const auto frac = static_cast<CSAMPLE>(srcPos - static_cast<double>(idx0));
        const CSAMPLE oneMinusFrac = 1.0f - frac;

        dstStereo[f * 2] = srcStereo[idx0 * 2] * oneMinusFrac + srcStereo[idx1 * 2] * frac;
        dstStereo[f * 2 + 1] =
                srcStereo[idx0 * 2 + 1] * oneMinusFrac + srcStereo[idx1 * 2 + 1] * frac;
    }
    return dstStereo;
}

// static
bool GrooveBank::saveSlotToWavAndJson(
        int slotIndex,
        const GrooveSlot& slot,
        const QString& dirPath) {
    if (slotIndex < 0 || slotIndex >= kNumGrooveSlots || !slot.isValid() || dirPath.isEmpty()) {
        return false;
    }
    QDir dir(dirPath);
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        kLogger.warning() << "Failed to create captured groove loop directory:" << dirPath;
        return false;
    }

    const QString baseName = QStringLiteral("captured_slot_%1").arg(slotIndex);
    const QString wavPath = dir.filePath(baseName + QStringLiteral(".wav"));
    const QString jsonPath = dir.filePath(baseName + QStringLiteral(".json"));

    // Write standard little-endian IEEE 32-bit float stereo RIFF WAV atomically via QSaveFile.
    const uint32_t sampleRate = static_cast<uint32_t>(std::lround(slot.sampleRate));
    constexpr uint16_t kChannels = 2;
    constexpr uint16_t kBitsPerSample = 32;
    constexpr uint16_t kAudioFormatFloat = 3; // WAVE_FORMAT_IEEE_FLOAT
    const uint16_t blockAlign = kChannels * (kBitsPerSample / 8);
    const uint32_t byteRate = sampleRate * blockAlign;
    const uint64_t dataBytes64 =
            static_cast<uint64_t>(slot.pcmStereo.size()) * sizeof(float);
    if (dataBytes64 == 0 || dataBytes64 > 0x7FFFFFF0ULL) {
        return false;
    }
    const uint32_t dataBytes = static_cast<uint32_t>(dataBytes64);
    const uint32_t riffChunkSize = 36u + dataBytes;

    QSaveFile wavFile(wavPath);
    if (!wavFile.open(QIODevice::WriteOnly)) {
        kLogger.warning() << "Failed to open captured WAV for writing:" << wavPath;
        return false;
    }

    auto writeU16 = [&](uint16_t v) {
        const char b[2] = {
                static_cast<char>(v & 0xFFu),
                static_cast<char>((v >> 8) & 0xFFu),
        };
        wavFile.write(b, 2);
    };
    auto writeU32 = [&](uint32_t v) {
        const char b[4] = {
                static_cast<char>(v & 0xFFu),
                static_cast<char>((v >> 8) & 0xFFu),
                static_cast<char>((v >> 16) & 0xFFu),
                static_cast<char>((v >> 24) & 0xFFu),
        };
        wavFile.write(b, 4);
    };

    wavFile.write("RIFF", 4);
    writeU32(riffChunkSize);
    wavFile.write("WAVE", 4);
    wavFile.write("fmt ", 4);
    writeU32(16u);
    writeU16(kAudioFormatFloat);
    writeU16(kChannels);
    writeU32(sampleRate);
    writeU32(byteRate);
    writeU16(blockAlign);
    writeU16(kBitsPerSample);
    wavFile.write("data", 4);
    writeU32(dataBytes);
    wavFile.write(reinterpret_cast<const char*>(slot.pcmStereo.data()),
            static_cast<qint64>(dataBytes));

    if (!wavFile.commit()) {
        kLogger.warning() << "Failed to commit captured WAV:" << wavPath;
        return false;
    }

    QJsonObject meta;
    meta[QStringLiteral("slot")] = slotIndex;
    meta[QStringLiteral("name")] = slot.name;
    meta[QStringLiteral("bpm")] = slot.bpm;
    meta[QStringLiteral("numBeats")] = slot.numBeats;
    meta[QStringLiteral("sampleRate")] = slot.sampleRate;
    meta[QStringLiteral("isCaptured")] = true;

    QSaveFile jsonFile(jsonPath);
    if (!jsonFile.open(QIODevice::WriteOnly)) {
        kLogger.warning() << "Failed to open captured sidecar JSON for writing:" << jsonPath;
        return false;
    }
    jsonFile.write(QJsonDocument(meta).toJson(QJsonDocument::Indented));
    if (!jsonFile.commit()) {
        kLogger.warning() << "Failed to commit captured sidecar JSON:" << jsonPath;
        return false;
    }

    kLogger.info() << "Persisted captured groove slot" << slotIndex << "to" << wavPath;
    return true;
}

// static
bool GrooveBank::removePersistedSlotFiles(int slotIndex, const QString& dirPath) {
    if (slotIndex < 0 || slotIndex >= kNumGrooveSlots || dirPath.isEmpty()) {
        return false;
    }
    QDir dir(dirPath);
    if (!dir.exists()) {
        return false;
    }
    const QString baseName = QStringLiteral("captured_slot_%1").arg(slotIndex);
    bool removedAny = false;
    const QString wavPath = dir.filePath(baseName + QStringLiteral(".wav"));
    const QString jsonPath = dir.filePath(baseName + QStringLiteral(".json"));
    if (QFile::exists(wavPath)) {
        removedAny |= QFile::remove(wavPath);
    }
    if (QFile::exists(jsonPath)) {
        removedAny |= QFile::remove(jsonPath);
    }
    return removedAny;
}

void GrooveBank::inferSlotMetadata(const QString& filePath,
        double durationSeconds,
        QString* pOutName,
        double* pOutBpm,
        double* pOutNumBeats,
        bool* pOutIsCaptured) {
    QFileInfo fi(filePath);
    QString name = fi.completeBaseName();
    double bpm = 0.0;
    double numBeats = 0.0;
    bool isCaptured = false;

    // 1. Optional sidecar JSON: <filePath>.json or <dir>/<baseName>.json
    const QStringList sidecarCandidates = {
            filePath + QStringLiteral(".json"),
            fi.dir().filePath(fi.completeBaseName() + QStringLiteral(".json")),
    };
    for (const QString& jsonPath : sidecarCandidates) {
        QFile f(jsonPath);
        if (f.exists() && f.open(QIODevice::ReadOnly)) {
            const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
            if (doc.isObject()) {
                const QJsonObject obj = doc.object();
                if (obj.contains(QStringLiteral("name")) && obj[QStringLiteral("name")].isString()) {
                    name = obj[QStringLiteral("name")].toString();
                }
                if (obj.contains(QStringLiteral("bpm")) && obj[QStringLiteral("bpm")].isDouble()) {
                    bpm = obj[QStringLiteral("bpm")].toDouble();
                }
                if (obj.contains(QStringLiteral("numBeats")) && obj[QStringLiteral("numBeats")].isDouble()) {
                    numBeats = obj[QStringLiteral("numBeats")].toDouble();
                }
                if (obj.contains(QStringLiteral("isCaptured")) && obj[QStringLiteral("isCaptured")].isBool()) {
                    isCaptured = obj[QStringLiteral("isCaptured")].toBool();
                }
                break;
            }
        }
    }

    // 2. Filename tag fallback (e.g. "01_house_128bpm_16beats.wav" or "02_tech_130bpm_4bars.wav")
    if (bpm <= 0.0) {
        static const QRegularExpression kBpmRe(
                QStringLiteral(R"((\d+(?:\.\d+)?)\s*bpm)"),
                QRegularExpression::CaseInsensitiveOption);
        const auto m = kBpmRe.match(name);
        if (m.hasMatch()) {
            bpm = m.captured(1).toDouble();
        }
    }
    if (numBeats <= 0.0) {
        static const QRegularExpression kBeatsRe(
                QStringLiteral(R"((\d+(?:\.\d+)?)\s*beats?)"),
                QRegularExpression::CaseInsensitiveOption);
        const auto mBeats = kBeatsRe.match(name);
        if (mBeats.hasMatch()) {
            numBeats = mBeats.captured(1).toDouble();
        } else {
            static const QRegularExpression kBarsRe(
                    QStringLiteral(R"((\d+(?:\.\d+)?)\s*bars?)"),
                    QRegularExpression::CaseInsensitiveOption);
            const auto mBars = kBarsRe.match(name);
            if (mBars.hasMatch()) {
                numBeats = mBars.captured(1).toDouble() * 4.0;
            }
        }
    }

    // 3. Duration fallback
    if (bpm <= 0.0) {
        bpm = kDefaultBpm;
    }
    if (numBeats <= 0.0) {
        if (durationSeconds > 0.0) {
            const double rawBeats = durationSeconds * (bpm / 60.0);
            numBeats = roundToStandardBeats(rawBeats);
        } else {
            numBeats = 4.0;
        }
    }

    if (pOutName != nullptr) {
        *pOutName = name;
    }
    if (pOutBpm != nullptr) {
        *pOutBpm = bpm;
    }
    if (pOutNumBeats != nullptr) {
        *pOutNumBeats = numBeats;
    }
    if (pOutIsCaptured != nullptr) {
        *pOutIsCaptured = isCaptured;
    }
}

// static
std::array<GrooveSlotMetaOverride, kNumGrooveSlots> GrooveBank::readSlotsMetaJson(
        const QString& metaJsonPath) {
    std::array<GrooveSlotMetaOverride, kNumGrooveSlots> result;
    if (metaJsonPath.isEmpty()) {
        return result;
    }
    QFile f(metaJsonPath);
    if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
        return result;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    if (!doc.isObject()) {
        return result;
    }
    const QJsonObject root = doc.object();
    for (int i = 0; i < kNumGrooveSlots; ++i) {
        const QString key = QString::number(i);
        if (!root.contains(key) || !root[key].isObject()) {
            continue;
        }
        const QJsonObject obj = root[key].toObject();
        auto& ov = result[static_cast<std::size_t>(i)];
        ov.filePath = obj[QStringLiteral("filePath")].toString();
        ov.name = obj[QStringLiteral("name")].toString();
        ov.bpm = obj[QStringLiteral("bpm")].toDouble(0.0);
        ov.numBeats = obj[QStringLiteral("numBeats")].toDouble(0.0);
    }
    return result;
}

// static
bool GrooveBank::writeSlotMetaJson(
        const QString& metaJsonPath,
        int slotIndex,
        const GrooveSlotMetaOverride* pOverrideOrNullToRemove) {
    if (metaJsonPath.isEmpty() || slotIndex < 0 || slotIndex >= kNumGrooveSlots) {
        return false;
    }
    QJsonObject root;
    QFile existing(metaJsonPath);
    if (existing.exists() && existing.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(existing.readAll());
        if (doc.isObject()) {
            root = doc.object();
        }
        existing.close();
    }
    const QString key = QString::number(slotIndex);
    if (pOverrideOrNullToRemove == nullptr) {
        root.remove(key);
    } else {
        QJsonObject obj;
        obj[QStringLiteral("filePath")] = pOverrideOrNullToRemove->filePath;
        obj[QStringLiteral("name")] = pOverrideOrNullToRemove->name;
        obj[QStringLiteral("bpm")] = pOverrideOrNullToRemove->bpm;
        obj[QStringLiteral("numBeats")] = pOverrideOrNullToRemove->numBeats;
        root[key] = obj;
    }

    const QFileInfo fi(metaJsonPath);
    QDir dir = fi.dir();
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        return false;
    }
    QSaveFile outFile(metaJsonPath);
    if (!outFile.open(QIODevice::WriteOnly)) {
        return false;
    }
    outFile.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    return outFile.commit();
}

bool GrooveBank::updateSlotMetadata(
        int index,
        const QString& name,
        double bpm,
        double numBeats,
        const QString& metaJsonPath) {
    if (index < 0 || index >= kNumGrooveSlots) {
        return false;
    }
    const QString cleanName = name.trimmed();
    const double cleanBpm = std::clamp(bpm, 30.0, 300.0);
    const double cleanBeats = std::clamp(numBeats, 1.0, 64.0);

    bool isCapturedSlot = false;
    QString persistDir;
    GrooveSlot updatedCopy;
    {
        QMutexLocker locker(&m_nonRtMutex);
        if (m_shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        const GrooveSlot* pCur = m_slots[static_cast<std::size_t>(index)].load(
                std::memory_order_acquire);
        if (pCur == nullptr || !pCur->isValid()) {
            return false;
        }
        auto pNew = std::make_unique<GrooveSlot>(*pCur);
        if (!cleanName.isEmpty()) {
            pNew->name = cleanName;
        }
        pNew->bpm = cleanBpm;
        pNew->numBeats = cleanBeats;

        isCapturedSlot = pNew->isCaptured;
        if (isCapturedSlot && m_persistCaptured.load(std::memory_order_acquire) &&
                !m_capturedDir.isEmpty()) {
            persistDir = m_capturedDir;
        }
        updatedCopy = *pNew;

        const GrooveSlotState newState = pNew->isCaptured
                ? GrooveSlotState::Captured
                : GrooveSlotState::Preset;
        const GrooveSlot* pPublished = pNew.release();
        auto& info = m_slotInfos[static_cast<std::size_t>(index)];
        info.index = index;
        info.state = newState;
        info.name = pPublished->name;
        info.sourceFilePath = pPublished->sourceFilePath;
        info.bpm = pPublished->bpm;
        info.numBeats = pPublished->numBeats;

        const GrooveSlot* pOld = m_slots[static_cast<std::size_t>(index)].exchange(
                pPublished, std::memory_order_acq_rel);
        if (pOld != nullptr) {
            const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
            m_retired.push_back(RetiredSlot{pOld, epoch});
            m_hasRetired.store(true, std::memory_order_release);
        }
        m_latestSlotStates[static_cast<std::size_t>(index)].store(
                static_cast<uint8_t>(newState), std::memory_order_release);
        m_latestBankRevision.store(++m_bankRevision, std::memory_order_release);
    }
    publishSlotAndRevision(index);
    reclaimRetired();

    if (isCapturedSlot && !persistDir.isEmpty()) {
        // Update captured sidecar JSON atomically (keeping WAV intact).
        const QString jsonPath = QDir(persistDir).filePath(
                QStringLiteral("captured_slot_%1.json").arg(index));
        QJsonObject meta;
        meta[QStringLiteral("slot")] = index;
        meta[QStringLiteral("name")] = updatedCopy.name;
        meta[QStringLiteral("bpm")] = updatedCopy.bpm;
        meta[QStringLiteral("numBeats")] = updatedCopy.numBeats;
        meta[QStringLiteral("sampleRate")] = updatedCopy.sampleRate;
        meta[QStringLiteral("isCaptured")] = true;
        QSaveFile jf(jsonPath);
        if (jf.open(QIODevice::WriteOnly)) {
            jf.write(QJsonDocument(meta).toJson(QJsonDocument::Indented));
            jf.commit();
        }
    } else if (!metaJsonPath.isEmpty()) {
        GrooveSlotMetaOverride ov;
        ov.filePath = updatedCopy.sourceFilePath;
        ov.name = updatedCopy.name;
        ov.bpm = updatedCopy.bpm;
        ov.numBeats = updatedCopy.numBeats;
        writeSlotMetaJson(metaJsonPath, index, &ov);
    }
    return true;
}

bool GrooveBank::loadSlotFromFile(int slotIndex,
        const QString& filePath,
        double targetSampleRate,
        const GrooveSlotMetaOverride* pMetaOverride,
        bool* pOutTruncated) {
    if (pOutTruncated != nullptr) {
        *pOutTruncated = false;
    }
    if (slotIndex < 0 || slotIndex >= kNumGrooveSlots) {
        return false;
    }
    if (!QFileInfo::exists(filePath)) {
        return false;
    }

    TrackPointer pTrack = Track::newTemporary(filePath);
    if (!pTrack) {
        return false;
    }

    SoundSourceProxy proxy(pTrack);
    mixxx::AudioSource::OpenParams openParams;
    openParams.setChannelCount(mixxx::audio::ChannelCount::stereo());
    mixxx::AudioSourcePointer pAudioSource = proxy.openAudioSource(openParams);
    if (!pAudioSource) {
        kLogger.warning() << "Failed to open groove loop preset:" << filePath;
        return false;
    }

    const SINT rawLength = pAudioSource->frameLength();
    if (pOutTruncated != nullptr) {
        *pOutTruncated = (rawLength > kMaxPresetFrames);
    }
    const SINT totalFrames = std::min<SINT>(rawLength, kMaxPresetFrames);
    if (totalFrames <= 0) {
        pAudioSource->close();
        return false;
    }

    const double srcSampleRate = pAudioSource->getSignalInfo().getSampleRate().toDouble();
    if (srcSampleRate <= 0.0) {
        pAudioSource->close();
        return false;
    }

    mixxx::SampleBuffer readBuf(static_cast<std::size_t>(totalFrames) * 2);
    const auto frameRange = mixxx::IndexRange::forward(
            pAudioSource->frameIndexMin(), totalFrames);
    const auto readable = pAudioSource->readSampleFrames(
            mixxx::WritableSampleFrames(
                    frameRange,
                    mixxx::SampleBuffer::WritableSlice(readBuf)));
    pAudioSource->close();

    const SINT framesRead = readable.frameLength();
    if (framesRead <= 0) {
        return false;
    }

    std::vector<CSAMPLE> rawStereo(
            readBuf.data(),
            readBuf.data() + static_cast<std::size_t>(framesRead) * 2);

    const double dstRate = (targetSampleRate > 0.0)
            ? targetSampleRate
            : m_targetSampleRate.load(std::memory_order_acquire);

    auto pSlot = std::make_unique<GrooveSlot>();
    const double durationSec = static_cast<double>(framesRead) / srcSampleRate;
    bool isCapturedFromJson = false;
    inferSlotMetadata(filePath,
            durationSec,
            &pSlot->name,
            &pSlot->bpm,
            &pSlot->numBeats,
            &isCapturedFromJson);
    if (pMetaOverride != nullptr) {
        if (!pMetaOverride->name.trimmed().isEmpty()) {
            pSlot->name = pMetaOverride->name.trimmed();
        }
        if (pMetaOverride->bpm > 0.0) {
            pSlot->bpm = std::clamp(pMetaOverride->bpm, 30.0, 300.0);
        }
        if (pMetaOverride->numBeats > 0.0) {
            pSlot->numBeats = std::clamp(pMetaOverride->numBeats, 1.0, 64.0);
        }
    }
    pSlot->sourceFilePath = QFileInfo(filePath).absoluteFilePath();
    pSlot->pcmStereo = resampleStereoLinear(rawStereo, srcSampleRate, dstRate);
    pSlot->sampleRate = dstRate;
    pSlot->isCaptured = isCapturedFromJson;

    if (!pSlot->isValid()) {
        return false;
    }

    kLogger.info() << "Loaded groove slot" << slotIndex
                   << ":" << pSlot->name
                   << "(" << pSlot->numFrames() << "frames @"
                   << pSlot->sampleRate << "Hz,"
                   << pSlot->bpm << "BPM,"
                   << pSlot->numBeats << "beats,"
                   << (pSlot->isCaptured ? "captured" : "preset") << ")";
    // Avoid re-persisting a file that was just loaded from disk by temporarily
    // bypassing save inside setSlot when loading from disk:
    {
        QMutexLocker locker(&m_nonRtMutex);
        if (m_shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        const GrooveSlotState newState = pSlot->isCaptured
                ? GrooveSlotState::Captured
                : GrooveSlotState::Preset;
        const GrooveSlot* pNew = pSlot.release();
        auto& info = m_slotInfos[static_cast<std::size_t>(slotIndex)];
        info.index = slotIndex;
        info.state = newState;
        info.name = pNew->name;
        info.sourceFilePath = pNew->sourceFilePath;
        info.bpm = pNew->bpm;
        info.numBeats = pNew->numBeats;
        const GrooveSlot* pOld = m_slots[static_cast<std::size_t>(slotIndex)].exchange(
                pNew, std::memory_order_acq_rel);
        if (pOld != nullptr) {
            const uint64_t epoch = m_audioEpoch.load(std::memory_order_acquire);
            m_retired.push_back(RetiredSlot{pOld, epoch});
            m_hasRetired.store(true, std::memory_order_release);
        }
        m_latestSlotStates[static_cast<std::size_t>(slotIndex)].store(
                static_cast<uint8_t>(newState), std::memory_order_release);
        m_latestBankRevision.store(++m_bankRevision, std::memory_order_release);
    }
    publishSlotAndRevision(slotIndex);
    reclaimRetired();
    return true;
}

void GrooveBank::loadSlotFromFileAsync(int slotIndex,
        const QString& filePath,
        double targetSampleRate,
        std::function<void(bool ok, bool wasTruncated)> onFinished) {
    if (slotIndex < 0 || slotIndex >= kNumGrooveSlots || filePath.trimmed().isEmpty()) {
        if (onFinished) {
            onFinished(false, false);
        }
        return;
    }

    class SingleSlotLoaderTask : public QRunnable {
      public:
        SingleSlotLoaderTask(
                GrooveBank* pBank,
                int slotIdx,
                QString path,
                double rate,
                std::function<void(bool, bool)> callback)
                : m_pBank(pBank),
                  m_slotIdx(slotIdx),
                  m_path(std::move(path)),
                  m_rate(rate),
                  m_callback(std::move(callback)) {
            setAutoDelete(true);
        }

        ~SingleSlotLoaderTask() override {
            releaseTaskRef();
        }

        void disarmBeforeEnqueue() noexcept {
            m_released = true;
        }

        void run() override {
            struct TaskDoneGuard {
                SingleSlotLoaderTask* self;
                ~TaskDoneGuard() {
                    self->releaseTaskRef();
                }
            } doneGuard{this};

            if (m_pBank->m_shuttingDown.load(std::memory_order_acquire)) {
                return;
            }
            bool wasTruncated = false;
            const bool ok = m_pBank->loadSlotFromFile(
                    m_slotIdx, m_path, m_rate, nullptr, &wasTruncated);
            if (m_callback && !m_pBank->m_shuttingDown.load(std::memory_order_acquire)) {
                m_callback(ok, wasTruncated);
            }
        }

      private:
        void releaseTaskRef() {
            if (m_released || m_pBank == nullptr) {
                return;
            }
            m_released = true;
            QMutexLocker locker(&m_pBank->m_nonRtMutex);
            if (m_pBank->m_activeAsyncTasks > 0) {
                --m_pBank->m_activeAsyncTasks;
            }
            if (m_pBank->m_activeAsyncTasks == 0) {
                m_pBank->m_tasksDoneCv.wakeAll();
            }
        }

        GrooveBank* m_pBank;
        int m_slotIdx;
        QString m_path;
        double m_rate;
        std::function<void(bool, bool)> m_callback;
        bool m_released = false;
    };

    auto pTask = std::make_unique<SingleSlotLoaderTask>(
            this, slotIndex, filePath, targetSampleRate, std::move(onFinished));
    {
        QMutexLocker locker(&m_nonRtMutex);
        if (m_shuttingDown.load(std::memory_order_acquire)) {
            pTask->disarmBeforeEnqueue();
            return;
        }
        ++m_activeAsyncTasks;
    }

    QThreadPool::globalInstance()->start(pTask.release());
}

void GrooveBank::loadPresetsFromDirectoriesAsync(
        const QStringList& searchDirs,
        double targetSampleRate,
        bool clearExistingPresetsFirst,
        const std::array<QString, kNumGrooveSlots>& explicitSlotFiles,
        const QString& metaJsonPath) {
    if (targetSampleRate > 0.0) {
        m_targetSampleRate.store(targetSampleRate, std::memory_order_release);
    }

    class PresetLoaderTask : public QRunnable {
      public:
        PresetLoaderTask(
                GrooveBank* pBank,
                QStringList dirs,
                double rate,
                bool clearPresets,
                std::array<QString, kNumGrooveSlots> explicitFiles,
                QString metaPath)
                : m_pBank(pBank),
                  m_dirs(std::move(dirs)),
                  m_rate(rate),
                  m_clearPresets(clearPresets),
                  m_explicitFiles(std::move(explicitFiles)),
                  m_metaPath(std::move(metaPath)) {
            setAutoDelete(true);
        }

        ~PresetLoaderTask() override {
            releaseTaskRef();
        }

        void disarmBeforeEnqueue() noexcept {
            m_released = true;
        }

        void run() override {
            struct TaskDoneGuard {
                PresetLoaderTask* self;
                ~TaskDoneGuard() {
                    self->releaseTaskRef();
                }
            } doneGuard{this};

            if (m_pBank->m_shuttingDown.load(std::memory_order_acquire)) {
                return;
            }
            const auto metaOverrides = GrooveBank::readSlotsMetaJson(m_metaPath);
            if (m_clearPresets) {
                for (int i = 0; i < kNumGrooveSlots; ++i) {
                    if (m_pBank->slotInfo(i).state == GrooveSlotState::Preset) {
                        m_pBank->setSlot(i, nullptr);
                    }
                }
            }
            const QStringList filters = {
                    QStringLiteral("*.wav"),
                    QStringLiteral("*.WAV"),
                    QStringLiteral("*.flac"),
                    QStringLiteral("*.ogg"),
            };
            for (const QString& dirPath : m_dirs) {
                QDir dir(dirPath);
                if (!dir.exists()) {
                    continue;
                }
                const QFileInfoList files = dir.entryInfoList(
                        filters, QDir::Files | QDir::Readable, QDir::Name);
                if (files.isEmpty()) {
                    continue;
                }
                int slotIdx = 0;
                for (const QFileInfo& fi : files) {
                    if (slotIdx >= kNumGrooveSlots ||
                            m_pBank->m_shuttingDown.load(std::memory_order_acquire)) {
                        break;
                    }
                    const auto& ov = metaOverrides[static_cast<std::size_t>(slotIdx)];
                    const bool matchOv = !ov.name.isEmpty() &&
                            (ov.filePath.isEmpty() ||
                                    QFileInfo(ov.filePath).absoluteFilePath().compare(
                                            fi.absoluteFilePath(), Qt::CaseInsensitive) == 0);
                    if (m_pBank->loadSlotFromFile(
                                slotIdx,
                                fi.absoluteFilePath(),
                                m_rate,
                                matchOv ? &ov : nullptr)) {
                        ++slotIdx;
                    }
                }
                if (slotIdx > 0) {
                    break;
                }
            }

            // Overlay explicit per-slot custom audio files (Option A: slot_0_file..slot_7_file).
            for (int i = 0; i < kNumGrooveSlots; ++i) {
                if (m_pBank->m_shuttingDown.load(std::memory_order_acquire)) {
                    break;
                }
                const QString customPath = m_explicitFiles[static_cast<std::size_t>(i)].trimmed();
                if (!customPath.isEmpty() && QFileInfo::exists(customPath)) {
                    const auto& ov = metaOverrides[static_cast<std::size_t>(i)];
                    const bool matchOv = !ov.name.isEmpty() &&
                            (ov.filePath.isEmpty() ||
                                    QFileInfo(ov.filePath).absoluteFilePath().compare(
                                            QFileInfo(customPath).absoluteFilePath(),
                                            Qt::CaseInsensitive) == 0);
                    m_pBank->loadSlotFromFile(
                            i, customPath, m_rate, matchOv ? &ov : nullptr);
                }
            }

            // Overlay any persisted captured slots if persistence is enabled.
            QString capturedDir;
            {
                QMutexLocker locker(&m_pBank->m_nonRtMutex);
                if (m_pBank->m_persistCaptured.load(std::memory_order_acquire)) {
                    capturedDir = m_pBank->m_capturedDir;
                }
            }
            if (!capturedDir.isEmpty()) {
                QDir capDir(capturedDir);
                if (capDir.exists()) {
                    for (int i = 0; i < kNumGrooveSlots; ++i) {
                        if (m_pBank->m_shuttingDown.load(std::memory_order_acquire)) {
                            break;
                        }
                        const QString wavPath = capDir.filePath(
                                QStringLiteral("captured_slot_%1.wav").arg(i));
                        if (QFileInfo::exists(wavPath)) {
                            m_pBank->loadSlotFromFile(i, wavPath, m_rate);
                        }
                    }
                }
            }
        }

      private:
        void releaseTaskRef() {
            if (m_released || m_pBank == nullptr) {
                return;
            }
            m_released = true;
            QMutexLocker locker(&m_pBank->m_nonRtMutex);
            if (m_pBank->m_activeAsyncTasks > 0) {
                --m_pBank->m_activeAsyncTasks;
            }
            if (m_pBank->m_activeAsyncTasks == 0) {
                m_pBank->m_tasksDoneCv.wakeAll();
            }
        }

        GrooveBank* m_pBank;
        QStringList m_dirs;
        double m_rate;
        bool m_clearPresets;
        std::array<QString, kNumGrooveSlots> m_explicitFiles;
        QString m_metaPath;
        bool m_released = false;
    };

    auto pTask = std::make_unique<PresetLoaderTask>(
            this,
            searchDirs,
            targetSampleRate,
            clearExistingPresetsFirst,
            explicitSlotFiles,
            metaJsonPath);
    {
        QMutexLocker locker(&m_nonRtMutex);
        if (m_shuttingDown.load(std::memory_order_acquire)) {
            pTask->disarmBeforeEnqueue();
            return;
        }
        ++m_activeAsyncTasks;
    }

    QThreadPool::globalInstance()->start(pTask.release());
}

} // namespace mixxx::groove
