#pragma once

#include <QByteArray>
#include <QString>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>

#include "util/types.h"

namespace mixxx::groove::ai {

/// Audio codec for generated permanent `.stem.mp4` files.
enum class StemAudioCodec : uint8_t {
    Aac = 0,  // Default: FFmpeg native AAC (AV_CODEC_ID_AAC, compact & standard NI Stem)
    Alac = 1, // Optional lossless: Apple Lossless (AV_CODEC_ID_ALAC, standard NI Stem)
};

inline StemAudioCodec parseStemAudioCodec(const QString& raw) {
    const QString norm = raw.trimmed().toLower();
    if (norm == QStringLiteral("alac") || norm == QStringLiteral("lossless")) {
        return StemAudioCodec::Alac;
    }
    return StemAudioCodec::Aac;
}

inline QString stemAudioCodecToString(StemAudioCodec codec) {
    switch (codec) {
    case StemAudioCodec::Alac:
        return QStringLiteral("alac");
    case StemAudioCodec::Aac:
    default:
        return QStringLiteral("aac");
    }
}

struct StemMp4WriteOptions {
    int sampleRate = 44100;
    SINT totalFrames = 0;
    int bitrateKbps = 192; // Clamped to [128, 320] for AAC
    StemAudioCodec codec = StemAudioCodec::Aac;
};

/// Callback supplying `numFrames` interleaved stereo float32 frames for the 5
/// synchronized NI Stem streams starting at `startFrame`:
///   - `outInterleavedStereo[0]`: Mix (original stereo mix)
///   - `outInterleavedStereo[1]`: Drums
///   - `outInterleavedStereo[2]`: Bass
///   - `outInterleavedStereo[3]`: Other
///   - `outInterleavedStereo[4]`: Vocals
/// Each pointer points to at least `numFrames * 2` floats.
using StemBlockProviderFn = std::function<bool(
        SINT startFrame,
        SINT numFrames,
        const std::array<float*, 5>& outInterleavedStereo)>;

/// Optional progress callback receiving percentage `[0, 100]`.
using StemExportProgressFn = std::function<void(int progressPct)>;

/// In-process FFmpeg `.stem.mp4` encoder/muxer + NI Stem v1 atom injector.
///
/// Produces standard 5-stream stereo MP4 files (`Mix`, `Drums`, `Bass`, `Other`,
/// `Vocals`) with an injected `moov/udta/stem` JSON manifest box recognized
/// natively by Mixxx's `StemInfoImporter` and `SoundSourceSTEM`, written
/// atomically via a same-directory `.tmp` file.
class StemMp4Writer {
  public:
    static constexpr int kDefaultBitrateKbps = 192;
    static constexpr int kMinBitrateKbps = 128;
    static constexpr int kMaxBitrateKbps = 320;

    /// Returns true if the requested FFmpeg encoder and MP4 muxer are compiled in.
    static bool isEncoderAvailable(StemAudioCodec codec = StemAudioCodec::Aac);

    /// Default NI Stem v1 JSON manifest matching Mixxx's 4-stem labels & palette:
    /// Drums (`#00d2af`), Bass (`#b565f2`), Other (`#e09638`), Vocals (`#4ea8de`).
    static QByteArray defaultStemManifestJson();

    /// Encodes 5 synchronized stereo streams to a temporary file alongside
    /// `targetFilePath`, injects `moov/udta/stem`, validates it via
    /// `StemInfoImporter::hasStemAtom()`, and atomically replaces `targetFilePath`.
    /// Removes the temporary file on any error or cooperative cancellation.
    static bool writeAtomic(
            const QString& targetFilePath,
            const StemMp4WriteOptions& options,
            const StemBlockProviderFn& blockProvider,
            const std::atomic<bool>& cancelFlag,
            QString* pOutError = nullptr,
            const StemExportProgressFn& progressCallback = {});

    /// Low-level MP4 atom patcher: inserts or replaces the `stem` box inside
    /// `moov/udta` when `moov` follows `mdat` (FFmpeg default layout without
    /// `+faststart`), updating only box sizes inside `moov` without altering
    /// `stco`/`co64` chunk offsets.
    static bool injectStemAtom(
            const QString& mp4FilePath,
            const QByteArray& stemManifestJson,
            QString* pOutError = nullptr);
};

} // namespace mixxx::groove::ai
