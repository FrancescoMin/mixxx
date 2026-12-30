#include "engine/groove/ai/permanentstemstore.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <algorithm>
#include <vector>

#include "engine/groove/ai/ramstemmanager.h"
#include "track/steminfoimporter.h"
#include "track/track.h"
#include "util/logger.h"

namespace mixxx::groove::ai {

namespace {

const mixxx::Logger kLogger("PermanentStemStore");

constexpr int kMaxSanitizedBaseNameLen = 48;
constexpr int kHashSuffixLen = 17; // "_" + 16 hex chars
std::atomic<PermanentStemStore*> g_pActiveStore{nullptr};

} // namespace

// static
void PermanentStemStore::setActiveInstance(PermanentStemStore* pStore) noexcept {
    g_pActiveStore.store(pStore, std::memory_order_release);
}

// static
PermanentStemStore* PermanentStemStore::activeInstance() noexcept {
    return g_pActiveStore.load(std::memory_order_acquire);
}

PermanentStemStore::PermanentStemStore(
        QString cacheDir,
        bool sidecarMode,
        StemAudioCodec codec,
        int bitrateKbps,
        uint64_t maxDiskQuotaBytes)
        : m_cacheDir(std::move(cacheDir)),
          m_sidecarMode(sidecarMode),
          m_codec(static_cast<uint8_t>(codec)),
          m_bitrateKbps(std::clamp(
                  bitrateKbps,
                  StemMp4Writer::kMinBitrateKbps,
                  StemMp4Writer::kMaxBitrateKbps)),
          m_maxDiskQuotaBytes(maxDiskQuotaBytes) {
}

void PermanentStemStore::reconfigure(
        QString cacheDir,
        bool sidecarMode,
        StemAudioCodec codec,
        int bitrateKbps,
        uint64_t maxDiskQuotaBytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cacheDir = std::move(cacheDir);
    m_sidecarMode.store(sidecarMode, std::memory_order_release);
    m_codec.store(static_cast<uint8_t>(codec), std::memory_order_release);
    m_bitrateKbps.store(
            std::clamp(
                    bitrateKbps,
                    StemMp4Writer::kMinBitrateKbps,
                    StemMp4Writer::kMaxBitrateKbps),
            std::memory_order_release);
    m_maxDiskQuotaBytes.store(maxDiskQuotaBytes, std::memory_order_release);
    m_locationHitCache.clear();
    refreshDiskMetricsLocked();
    if (maxDiskQuotaBytes > 0) {
        enforceDiskQuotaLocked(QString());
    }
    m_indexRevision.fetch_add(1, std::memory_order_release);
}

QString PermanentStemStore::cacheDir() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cacheDir;
}

// static
QString PermanentStemStore::sanitizeBaseName(const QString& baseName) {
    QString out;
    out.reserve(std::min<int>(baseName.size(), kMaxSanitizedBaseNameLen));
    for (const QChar ch : baseName) {
        if (out.size() >= kMaxSanitizedBaseNameLen) {
            break;
        }
        if (ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_')) {
            out.append(ch);
        } else if (ch.isSpace() || ch == QLatin1Char('.')) {
            if (!out.isEmpty() && out.back() != QLatin1Char('_')) {
                out.append(QLatin1Char('_'));
            }
        }
    }
    while (out.endsWith(QLatin1Char('_'))) {
        out.chop(1);
    }
    if (out.isEmpty()) {
        return QStringLiteral("track");
    }
    return out;
}

// static
QString PermanentStemStore::extractSafeBaseFromStemFileName(const QString& stemFileName) {
    static const QString kSuffix = QStringLiteral(".stem.mp4");
    if (!stemFileName.endsWith(kSuffix, Qt::CaseInsensitive)) {
        return {};
    }
    const QString stemBase = stemFileName.left(stemFileName.size() - kSuffix.size());
    if (stemBase.size() <= kHashSuffixLen) {
        return {};
    }
    const int sepPos = stemBase.size() - kHashSuffixLen;
    if (stemBase.at(sepPos) != QLatin1Char('_')) {
        return {};
    }
    return stemBase.left(sepPos).toLower();
}

QString PermanentStemStore::stemPathForTrack(
        const QString& trackKey,
        const QString& sourceLocation) const {
    if (trackKey.isEmpty() || sourceLocation.isEmpty()) {
        return {};
    }

    const QFileInfo srcInfo(sourceLocation);
    if (sidecarMode()) {
        return srcInfo.dir().filePath(
                srcInfo.completeBaseName() + QStringLiteral(".stem.mp4"));
    }

    const QString dirPath = cacheDir();
    if (dirPath.isEmpty()) {
        return {};
    }

    const QByteArray digest = QCryptographicHash::hash(
            trackKey.toUtf8(), QCryptographicHash::Sha256);
    const QString hashHex = QString::fromLatin1(digest.toHex().left(16));
    const QString safeBase = sanitizeBaseName(srcInfo.completeBaseName());
    const QString fileName = QStringLiteral("%1_%2.stem.mp4").arg(safeBase, hashHex);
    return QDir(dirPath).filePath(fileName);
}

QString PermanentStemStore::findValidStemPath(const TrackPointer& pTrack) const {
    if (!pTrack || !pTrack->getStemInfo().isEmpty()) {
        return {};
    }
    const QString sourceLocation = pTrack->getLocation();
    if (sourceLocation.isEmpty() || StemInfoImporter::hasStemFileExtension(sourceLocation)) {
        return {};
    }
    const QString trackKey = RamStemManager::makeTrackKey(pTrack);
    return findValidStemPath(trackKey, sourceLocation);
}

QString PermanentStemStore::findValidStemPath(
        const QString& trackKey,
        const QString& sourceLocation) const {
    const QString candidate = stemPathForTrack(trackKey, sourceLocation);
    if (candidate.isEmpty()) {
        return {};
    }
    const QFileInfo fi(candidate);
    if (!fi.exists() || !fi.isFile() || fi.size() <= 0) {
        return {};
    }
    if (!StemInfoImporter::hasStemAtom(candidate)) {
        kLogger.warning() << "Ignoring invalid cached .stem.mp4 (missing moov/udta/stem):"
                          << candidate;
        return {};
    }
    return candidate;
}

bool PermanentStemStore::hasCachedStemForLocationFast(const QString& sourceLocation) const {
    if (sourceLocation.isEmpty() || StemInfoImporter::hasStemFileExtension(sourceLocation)) {
        return false;
    }

    const std::string locUtf8 = sourceLocation.toStdString();
    const bool isSidecar = sidecarMode();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_locationHitCache.find(locUtf8);
        if (it != m_locationHitCache.end()) {
            return it->second;
        }
        if (!isSidecar) {
            if (m_cachedSafeBasesLower.isEmpty()) {
                return false;
            }
            const QFileInfo srcInfo(sourceLocation);
            const QString safeBaseLower =
                    sanitizeBaseName(srcInfo.completeBaseName()).toLower();
            if (!m_cachedSafeBasesLower.contains(safeBaseLower)) {
                return false;
            }
        }
    }

    // Rare path: base name matched an entry in `cacheDir` (or sidecar mode is active).
    // Compute exact deterministic candidate and check existence once, then memoize.
    const QFileInfo fi(sourceLocation);
    bool hit = false;
    if (fi.exists()) {
        const QString canonical = fi.canonicalFilePath();
        const QString trackKey = QStringLiteral("%1|%2|%3")
                                         .arg(canonical)
                                         .arg(fi.size())
                                         .arg(fi.lastModified().toMSecsSinceEpoch());
        const QString candidate = stemPathForTrack(trackKey, sourceLocation);
        if (!candidate.isEmpty()) {
            if (!isSidecar) {
                const QString fileNameLower = QFileInfo(candidate).fileName().toLower();
                std::lock_guard<std::mutex> lock(m_mutex);
                hit = m_cachedFileNamesLower.contains(fileNameLower);
            } else {
                const QFileInfo candFi(candidate);
                hit = candFi.exists() && candFi.isFile() && candFi.size() > 0;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_locationHitCache.size() > 8192) {
            m_locationHitCache.clear();
        }
        m_locationHitCache[locUtf8] = hit;
    }
    return hit;
}

bool PermanentStemStore::removeStemForTrack(const TrackPointer& pTrack) {
    if (!pTrack) {
        return false;
    }
    const QString loc = pTrack->getLocation();
    if (loc.isEmpty()) {
        return false;
    }
    return removeStemForTrack(RamStemManager::makeTrackKey(pTrack), loc);
}

bool PermanentStemStore::removeStemForTrack(
        const QString& trackKey,
        const QString& sourceLocation) {
    const QString stemPath = stemPathForTrack(trackKey, sourceLocation);
    if (stemPath.isEmpty() || !QFile::exists(stemPath)) {
        return false;
    }
    if (!QFile::remove(stemPath)) {
        kLogger.warning() << "Failed to remove cached .stem.mp4:" << stemPath;
        return false;
    }
    kLogger.info() << "Removed cached .stem.mp4:" << stemPath;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_locationHitCache.clear();
        refreshDiskMetricsLocked();
        m_indexRevision.fetch_add(1, std::memory_order_release);
    }
    return true;
}

DiskCleanupStats PermanentStemStore::clearCacheDir() {
    DiskCleanupStats stats;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_cacheDir.isEmpty()) {
        QDir dir(m_cacheDir);
        if (dir.exists()) {
            const QFileInfoList entries = dir.entryInfoList(
                    {QStringLiteral("*.stem.mp4"), QStringLiteral("*.tmp.*")},
                    QDir::Files | QDir::NoDotAndDotDot);
            for (const QFileInfo& fi : entries) {
                const uint64_t sz = static_cast<uint64_t>(std::max<qint64>(0, fi.size()));
                if (QFile::remove(fi.absoluteFilePath())) {
                    ++stats.removedFiles;
                    stats.freedBytes += sz;
                }
            }
        }
    }
    m_locationHitCache.clear();
    refreshDiskMetricsLocked();
    m_indexRevision.fetch_add(1, std::memory_order_release);
    kLogger.info() << "Cleared disk stem cache:" << stats.removedFiles << "file(s),"
                   << (stats.freedBytes / (1024ULL * 1024ULL)) << "MiB freed";
    return stats;
}

int PermanentStemStore::cleanupStaleTempFiles() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_cacheDir.isEmpty()) {
        return 0;
    }
    QDir dir(m_cacheDir);
    if (!dir.exists()) {
        return 0;
    }
    int removed = 0;
    const QFileInfoList entries = dir.entryInfoList(
            {QStringLiteral("*.tmp.*")},
            QDir::Files | QDir::NoDotAndDotDot);
    for (const QFileInfo& fi : entries) {
        if (QFile::remove(fi.absoluteFilePath())) {
            ++removed;
        }
    }
    if (removed > 0) {
        kLogger.info() << "Removed" << removed << "stale temporary stem export file(s) from"
                       << m_cacheDir;
    }
    return removed;
}

DiskCleanupStats PermanentStemStore::cleanupInvalidAndStaleFiles() {
    DiskCleanupStats stats;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_cacheDir.isEmpty()) {
        QDir dir(m_cacheDir);
        if (dir.exists()) {
            const QFileInfoList tmpEntries = dir.entryInfoList(
                    {QStringLiteral("*.tmp.*")},
                    QDir::Files | QDir::NoDotAndDotDot);
            for (const QFileInfo& fi : tmpEntries) {
                const uint64_t sz = static_cast<uint64_t>(std::max<qint64>(0, fi.size()));
                if (QFile::remove(fi.absoluteFilePath())) {
                    ++stats.removedFiles;
                    stats.freedBytes += sz;
                }
            }

            const QFileInfoList stemEntries = dir.entryInfoList(
                    {QStringLiteral("*.stem.mp4")},
                    QDir::Files | QDir::NoDotAndDotDot);
            for (const QFileInfo& fi : stemEntries) {
                const bool corrupt =
                        (fi.size() <= 0) || !StemInfoImporter::hasStemAtom(fi.absoluteFilePath());
                if (corrupt) {
                    const uint64_t sz = static_cast<uint64_t>(std::max<qint64>(0, fi.size()));
                    if (QFile::remove(fi.absoluteFilePath())) {
                        ++stats.removedFiles;
                        stats.freedBytes += sz;
                    }
                }
            }
        }
    }
    if (stats.removedFiles > 0) {
        m_locationHitCache.clear();
        refreshDiskMetricsLocked();
        m_indexRevision.fetch_add(1, std::memory_order_release);
        kLogger.info() << "Cleaned up" << stats.removedFiles
                       << "stale/corrupt stem file(s) freeing"
                       << stats.freedBytes << "bytes";
    }
    return stats;
}

DiskCleanupStats PermanentStemStore::enforceDiskQuota(const QString& protectedPath) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return enforceDiskQuotaLocked(protectedPath);
}

DiskCleanupStats PermanentStemStore::enforceDiskQuotaLocked(const QString& protectedPath) {
    DiskCleanupStats stats;
    const uint64_t quotaBytes = m_maxDiskQuotaBytes.load(std::memory_order_acquire);
    if (quotaBytes == 0 || m_cacheDir.isEmpty()) {
        return stats;
    }

    QDir dir(m_cacheDir);
    if (!dir.exists()) {
        return stats;
    }

    QFileInfoList entries = dir.entryInfoList(
            {QStringLiteral("*.stem.mp4")},
            QDir::Files | QDir::NoDotAndDotDot);
    uint64_t totalBytes = 0;
    for (const QFileInfo& fi : entries) {
        if (fi.size() > 0) {
            totalBytes += static_cast<uint64_t>(fi.size());
        }
    }
    if (totalBytes <= quotaBytes) {
        return stats;
    }

    // Oldest modified first (LRU eviction).
    std::sort(entries.begin(), entries.end(), [](const QFileInfo& a, const QFileInfo& b) {
        const qint64 ta = a.lastModified().toMSecsSinceEpoch();
        const qint64 tb = b.lastModified().toMSecsSinceEpoch();
        if (ta != tb) {
            return ta < tb;
        }
        return a.fileName() < b.fileName();
    });

    const QString protectedCanon = protectedPath.isEmpty()
            ? QString()
            : QFileInfo(protectedPath).absoluteFilePath();

    for (const QFileInfo& fi : entries) {
        if (totalBytes <= quotaBytes) {
            break;
        }
        const QString absPath = fi.absoluteFilePath();
        if (!protectedCanon.isEmpty() &&
                absPath.compare(protectedCanon, Qt::CaseInsensitive) == 0) {
            continue;
        }
        const uint64_t sz = static_cast<uint64_t>(std::max<qint64>(0, fi.size()));
        if (QFile::remove(absPath)) {
            totalBytes = (totalBytes >= sz) ? (totalBytes - sz) : 0;
            ++stats.removedFiles;
            stats.freedBytes += sz;
        }
    }

    if (stats.removedFiles > 0) {
        m_locationHitCache.clear();
        refreshDiskMetricsLocked();
        m_indexRevision.fetch_add(1, std::memory_order_release);
        kLogger.info() << "Enforced disk stem quota ("
                       << (quotaBytes / (1024ULL * 1024ULL)) << "MiB): evicted"
                       << stats.removedFiles << "oldest file(s)";
    }
    return stats;
}

void PermanentStemStore::refreshDiskMetrics() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_locationHitCache.clear();
    refreshDiskMetricsLocked();
    m_indexRevision.fetch_add(1, std::memory_order_release);
}

void PermanentStemStore::refreshDiskMetricsLocked() {
    int count = 0;
    uint64_t totalBytes = 0;
    m_cachedFileNamesLower.clear();
    m_cachedSafeBasesLower.clear();

    if (!m_cacheDir.isEmpty()) {
        QDir dir(m_cacheDir);
        if (dir.exists()) {
            const QFileInfoList entries = dir.entryInfoList(
                    {QStringLiteral("*.stem.mp4")},
                    QDir::Files | QDir::NoDotAndDotDot);
            for (const QFileInfo& fi : entries) {
                if (fi.size() > 0) {
                    ++count;
                    totalBytes += static_cast<uint64_t>(fi.size());
                    const QString fname = fi.fileName();
                    m_cachedFileNamesLower.insert(fname.toLower());
                    const QString base = extractSafeBaseFromStemFileName(fname);
                    if (!base.isEmpty()) {
                        m_cachedSafeBasesLower.insert(base);
                    }
                }
            }
        }
    }
    m_cachedTrackCount.store(count, std::memory_order_relaxed);
    m_totalDiskBytes.store(totalBytes, std::memory_order_relaxed);
}

void PermanentStemStore::notifyFileWritten(const QString& stemFilePath) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_locationHitCache.clear();
    refreshDiskMetricsLocked();
    if (m_maxDiskQuotaBytes.load(std::memory_order_acquire) > 0) {
        enforceDiskQuotaLocked(stemFilePath);
    }
    m_indexRevision.fetch_add(1, std::memory_order_release);
}

} // namespace mixxx::groove::ai
