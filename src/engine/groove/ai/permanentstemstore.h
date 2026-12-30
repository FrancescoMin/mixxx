#pragma once

#include <QSet>
#include <QString>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#include "engine/groove/ai/stemmp4writer.h"
#include "track/track_decl.h"

namespace mixxx::groove::ai {

/// Summary returned by disk cache cleanup / clear operations.
struct DiskCleanupStats {
    int removedFiles = 0;
    uint64_t freedBytes = 0;
};

/// Thread-safe deterministic disk store for permanent AI-generated `.stem.mp4`
/// files.
///
/// Default layout (Option A): `<settingsPath>/stems_cache/<safe_basename>_<sha256_16>.stem.mp4`,
/// keeping the user's music folders clean and preventing Mixxx's library scanner
/// from seeing duplicate tracks. Optional sidecar mode (`ai_stem_sidecar = true`)
/// stores `<sourceDir>/<basename>.stem.mp4` next to the original track.
class PermanentStemStore {
  public:
    PermanentStemStore(
            QString cacheDir,
            bool sidecarMode = false,
            StemAudioCodec codec = StemAudioCodec::Aac,
            int bitrateKbps = StemMp4Writer::kDefaultBitrateKbps,
            uint64_t maxDiskQuotaBytes = 0);

    /// Live thread-safe reconfiguration from Preferences (updates dir/sidecar/codec/
    /// bitrate/quota, refreshes metrics and enforces disk quota if configured).
    void reconfigure(
            QString cacheDir,
            bool sidecarMode,
            StemAudioCodec codec,
            int bitrateKbps,
            uint64_t maxDiskQuotaBytes);

    QString cacheDir() const;
    bool sidecarMode() const noexcept {
        return m_sidecarMode.load(std::memory_order_acquire);
    }
    StemAudioCodec codec() const noexcept {
        return static_cast<StemAudioCodec>(m_codec.load(std::memory_order_acquire));
    }
    int bitrateKbps() const noexcept {
        return m_bitrateKbps.load(std::memory_order_acquire);
    }
    uint64_t maxDiskQuotaBytes() const noexcept {
        return m_maxDiskQuotaBytes.load(std::memory_order_acquire);
    }

    /// Deterministic `.stem.mp4` destination path for a track.
    QString stemPathForTrack(
            const QString& trackKey,
            const QString& sourceLocation) const;

    /// Fast thread-safe lookup for transparent shadow-load in CachingReaderWorker.
    /// Returns the absolute `.stem.mp4` path if a valid, non-empty file with a
    /// verified `moov/udta/stem` atom exists for `pTrack`; otherwise returns empty.
    QString findValidStemPath(const TrackPointer& pTrack) const;

    /// Same lookup using an already-computed `(trackKey, sourceLocation)` pair.
    QString findValidStemPath(
            const QString& trackKey,
            const QString& sourceLocation) const;

    /// Fast O(1) in-memory check suitable for Library table rendering and context
    /// menus (zero disk I/O for non-cached tracks).
    bool hasCachedStemForLocationFast(const QString& sourceLocation) const;

    /// Remove the cached `.stem.mp4` for a specific track (supports both cacheDir
    /// and sidecar mode). Returns true if a file was removed.
    bool removeStemForTrack(const TrackPointer& pTrack);
    bool removeStemForTrack(
            const QString& trackKey,
            const QString& sourceLocation);

    /// Remove all `*.stem.mp4` and `*.tmp.*` files in `cacheDir`.
    DiskCleanupStats clearCacheDir();

    /// Remove orphaned `*.tmp.*` files left behind in `cacheDir` after a crash.
    int cleanupStaleTempFiles();

    /// Remove `*.tmp.*` orphans AND empty or corrupted `*.stem.mp4` files
    /// (missing a valid `moov/udta/stem` atom) in `cacheDir`.
    DiskCleanupStats cleanupInvalidAndStaleFiles();

    /// Enforce optional LRU disk quota (`maxDiskQuotaBytes > 0`) by evicting the
    /// oldest `*.stem.mp4` files in `cacheDir` (excluding `protectedPath`).
    DiskCleanupStats enforceDiskQuota(const QString& protectedPath = QString());

    /// Scan `cacheDir` once to initialize disk metrics (`cachedTrackCount`,
    /// `totalDiskBytes`) and the in-memory lookup index. Safe to call on startup.
    void refreshDiskMetrics();

    /// Update cached disk metrics after a successful export and enforce disk quota.
    void notifyFileWritten(const QString& stemFilePath);

    int cachedTrackCount() const noexcept {
        return m_cachedTrackCount.load(std::memory_order_relaxed);
    }

    uint64_t totalDiskBytes() const noexcept {
        return m_totalDiskBytes.load(std::memory_order_relaxed);
    }

    /// Monotonically increasing revision counter bumped whenever disk cache
    /// membership changes (lets UI models refresh badges cleanly).
    uint64_t indexRevision() const noexcept {
        return m_indexRevision.load(std::memory_order_acquire);
    }

    /// Non-owning global pointer to the active PlayerManager's store for
    /// O(1) read-only Library table badge queries (zero DB schema changes).
    static void setActiveInstance(PermanentStemStore* pStore) noexcept;
    static PermanentStemStore* activeInstance() noexcept;

  private:
    static QString sanitizeBaseName(const QString& baseName);
    static QString extractSafeBaseFromStemFileName(const QString& stemFileName);
    void refreshDiskMetricsLocked();
    DiskCleanupStats enforceDiskQuotaLocked(const QString& protectedPath);

    mutable std::mutex m_mutex;
    QString m_cacheDir;
    std::atomic<bool> m_sidecarMode{false};
    std::atomic<uint8_t> m_codec{static_cast<uint8_t>(StemAudioCodec::Aac)};
    std::atomic<int> m_bitrateKbps{StemMp4Writer::kDefaultBitrateKbps};
    std::atomic<uint64_t> m_maxDiskQuotaBytes{0};

    // O(1) in-memory cache membership index (protected by m_mutex).
    QSet<QString> m_cachedFileNamesLower;
    QSet<QString> m_cachedSafeBasesLower;
    mutable std::unordered_map<std::string, bool> m_locationHitCache;

    std::atomic<int> m_cachedTrackCount{0};
    std::atomic<uint64_t> m_totalDiskBytes{0};
    std::atomic<uint64_t> m_indexRevision{1};
};

} // namespace mixxx::groove::ai
