#include "engine/groove/ai/stemmp4writer.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdio>
#endif

#ifdef __FFMPEG__
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}
#endif

#include "track/steminfoimporter.h"
#include "util/logger.h"

namespace mixxx::groove::ai {

namespace {

const mixxx::Logger kLogger("StemMp4Writer");

std::atomic<uint64_t> g_tmpFileSeq{0};

/// Bitwise IEEE-754 finite check (safe under MSVC `/fp:fast`).
inline float sanitizeSample(float v) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    if ((bits & 0x7F800000u) == 0x7F800000u) {
        return 0.0f;
    }
    return std::clamp(v, -1.0f, 1.0f);
}

inline int16_t floatToInt16(float v) noexcept {
    const float clamped = sanitizeSample(v);
    const int scaled = static_cast<int>(std::lround(clamped * 32767.0f));
    return static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
}

bool atomicReplaceFile(
        const QString& tmpPath,
        const QString& targetPath,
        QString* pOutError) {
#ifdef _WIN32
    const std::wstring wTmp = tmpPath.toStdWString();
    const std::wstring wDst = targetPath.toStdWString();
    if (!MoveFileExW(
                wTmp.c_str(),
                wDst.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        if (pOutError) {
            *pOutError = QStringLiteral("MoveFileExW failed (Win32 error %1)").arg(err);
        }
        return false;
    }
    return true;
#else
    const QByteArray tmpUtf8 = QFile::encodeName(tmpPath);
    const QByteArray dstUtf8 = QFile::encodeName(targetPath);
    if (std::rename(tmpUtf8.constData(), dstUtf8.constData()) != 0) {
        if (pOutError) {
            *pOutError = QStringLiteral("rename() failed");
        }
        return false;
    }
    return true;
#endif
}

struct Mp4BoxSpan {
    qint64 offset = 0;
    qint64 size = 0;
    int headerSize = 8;
    char type[4] = {};
};

bool readBoxHeader(QFile& file, qint64 pos, qint64 parentEnd, Mp4BoxSpan* pOut) {
    if (pos < 0 || pos + 8 > parentEnd || !file.seek(pos)) {
        return false;
    }
    char hdr[8];
    if (file.read(hdr, 8) != 8) {
        return false;
    }
    quint32 size32 = 0;
    std::memcpy(&size32, hdr, 4);
    size32 = qFromBigEndian(size32);
    std::memcpy(pOut->type, hdr + 4, 4);
    pOut->offset = pos;

    if (size32 == 1) {
        if (pos + 16 > parentEnd) {
            return false;
        }
        quint64 size64 = 0;
        if (file.read(reinterpret_cast<char*>(&size64), 8) != 8) {
            return false;
        }
        size64 = qFromBigEndian(size64);
        if (size64 < 16 || pos + static_cast<qint64>(size64) > parentEnd) {
            return false;
        }
        pOut->size = static_cast<qint64>(size64);
        pOut->headerSize = 16;
        return true;
    }
    if (size32 == 0) {
        pOut->size = parentEnd - pos;
        pOut->headerSize = 8;
        return pOut->size >= 8;
    }
    if (size32 < 8 || pos + static_cast<qint64>(size32) > parentEnd) {
        return false;
    }
    pOut->size = static_cast<qint64>(size32);
    pOut->headerSize = 8;
    return true;
}

inline bool boxTypeIs(const Mp4BoxSpan& box, const char tag[4]) {
    return std::memcmp(box.type, tag, 4) == 0;
}

QByteArray makeMp4Box(const char tag[4], const QByteArray& payload) {
    const quint32 totalSize = static_cast<quint32>(8 + payload.size());
    const quint32 beSize = qToBigEndian(totalSize);
    QByteArray out;
    out.reserve(static_cast<int>(totalSize));
    out.append(reinterpret_cast<const char*>(&beSize), 4);
    out.append(tag, 4);
    out.append(payload);
    return out;
}

#ifdef __FFMPEG__
QString ffmpegErrorString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(errnum, buf, sizeof(buf));
    return QString::fromLocal8Bit(buf);
}

const AVCodec* findStemEncoder(StemAudioCodec codec) {
    if (codec == StemAudioCodec::Alac) {
        return avcodec_find_encoder(AV_CODEC_ID_ALAC);
    }
    // Prefer FFmpeg's built-in native AAC encoder for predictable 1024-sample
    // priming delay (auto-compensated via MP4 `elst` edit list) and portability.
    if (const AVCodec* pNativeAac = avcodec_find_encoder_by_name("aac")) {
        return pNativeAac;
    }
    return avcodec_find_encoder(AV_CODEC_ID_AAC);
}

bool encoderSupportsSampleFormat(const AVCodec* pCodec, AVSampleFormat fmt) {
    if (!pCodec) {
        return false;
    }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void* pFormats = nullptr;
    int numFormats = 0;
    if (avcodec_get_supported_config(
                nullptr,
                pCodec,
                AV_CODEC_CONFIG_SAMPLE_FORMAT,
                0,
                &pFormats,
                &numFormats) >= 0 &&
            pFormats != nullptr && numFormats > 0) {
        const auto* fmts = static_cast<const AVSampleFormat*>(pFormats);
        for (int i = 0; i < numFormats; ++i) {
            if (fmts[i] == fmt) {
                return true;
            }
        }
        return false;
    }
#endif
    return fmt == AV_SAMPLE_FMT_FLTP || fmt == AV_SAMPLE_FMT_S16P;
}

bool drainEncoderPackets(
        AVCodecContext* pEncCtx,
        AVFormatContext* pFmtCtx,
        AVStream* pStream,
        AVPacket* pPkt,
        QString* pOutError) {
    while (true) {
        const int ret = avcodec_receive_packet(pEncCtx, pPkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return true;
        }
        if (ret < 0) {
            if (pOutError) {
                *pOutError = QStringLiteral("avcodec_receive_packet failed: %1")
                                     .arg(ffmpegErrorString(ret));
            }
            return false;
        }
        pPkt->stream_index = pStream->index;
        av_packet_rescale_ts(pPkt, pEncCtx->time_base, pStream->time_base);
        const int writeRet = av_interleaved_write_frame(pFmtCtx, pPkt);
        av_packet_unref(pPkt);
        if (writeRet < 0) {
            if (pOutError) {
                *pOutError = QStringLiteral("av_interleaved_write_frame failed: %1")
                                     .arg(ffmpegErrorString(writeRet));
            }
            return false;
        }
    }
}
#endif // __FFMPEG__

} // namespace

// static
bool StemMp4Writer::isEncoderAvailable(StemAudioCodec codec) {
#ifdef __FFMPEG__
    const AVOutputFormat* pFmt = av_guess_format("mp4", nullptr, nullptr);
    if (!pFmt) {
        return false;
    }
    return findStemEncoder(codec) != nullptr;
#else
    Q_UNUSED(codec);
    return false;
#endif
}

// static
QByteArray StemMp4Writer::defaultStemManifestJson() {
    // Standard Native Instruments Stem v1 JSON manifest.
    // Colors match WStemLabel's 4-stem palette (Drums/Bass/Other/Vocals).
    return QByteArrayLiteral(
            "{\"version\":1,"
            "\"mastering_dsp\":{\"compressor\":{\"enabled\":false},\"limiter\":{\"enabled\":false}},"
            "\"stems\":["
            "{\"name\":\"Drums\",\"color\":\"#00d2af\"},"
            "{\"name\":\"Bass\",\"color\":\"#b565f2\"},"
            "{\"name\":\"Other\",\"color\":\"#e09638\"},"
            "{\"name\":\"Vocals\",\"color\":\"#4ea8de\"}"
            "]}");
}

// static
bool StemMp4Writer::injectStemAtom(
        const QString& mp4FilePath,
        const QByteArray& stemManifestJson,
        QString* pOutError) {
    if (stemManifestJson.isEmpty()) {
        if (pOutError) {
            *pOutError = QStringLiteral("Stem manifest JSON is empty");
        }
        return false;
    }

    QFile file(mp4FilePath);
    if (!file.open(QIODevice::ReadWrite)) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to open MP4 for atom injection: %1")
                                 .arg(file.errorString());
        }
        return false;
    }

    const qint64 fileSize = file.size();
    qint64 cursor = 0;
    bool foundMoov = false;
    bool foundMdat = false;
    Mp4BoxSpan moovBox{};
    Mp4BoxSpan mdatBox{};

    while (cursor < fileSize) {
        Mp4BoxSpan box{};
        if (!readBoxHeader(file, cursor, fileSize, &box)) {
            if (pOutError) {
                *pOutError = QStringLiteral("Malformed top-level MP4 box at offset %1").arg(cursor);
            }
            return false;
        }
        if (boxTypeIs(box, "moov")) {
            moovBox = box;
            foundMoov = true;
        } else if (boxTypeIs(box, "mdat")) {
            mdatBox = box;
            foundMdat = true;
        }
        cursor += box.size;
    }

    if (!foundMoov) {
        if (pOutError) {
            *pOutError = QStringLiteral("MP4 missing moov box");
        }
        return false;
    }
    if (foundMdat && moovBox.offset < mdatBox.offset) {
        if (pOutError) {
            *pOutError = QStringLiteral("MP4 has moov before mdat; refusing to invalidate stco/co64");
        }
        return false;
    }
    if (moovBox.headerSize != 8) {
        if (pOutError) {
            *pOutError = QStringLiteral("Unsupported 64-bit extended moov box");
        }
        return false;
    }

    // Read the entire moov payload (typically ~50-200 KB) into memory, insert/replace
    // `udta/stem`, and rewrite moov (+ any rare trailing boxes after moov).
    const qint64 moovPayloadOffset = moovBox.offset + moovBox.headerSize;
    const qint64 moovPayloadSize = moovBox.size - moovBox.headerSize;
    const qint64 trailingOffset = moovBox.offset + moovBox.size;
    const qint64 trailingSize = fileSize - trailingOffset;

    if (!file.seek(moovPayloadOffset)) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to seek to moov payload");
        }
        return false;
    }
    const QByteArray moovPayload = file.read(moovPayloadSize);
    if (moovPayload.size() != moovPayloadSize) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to read moov payload");
        }
        return false;
    }
    QByteArray trailingData;
    if (trailingSize > 0) {
        if (!file.seek(trailingOffset)) {
            return false;
        }
        trailingData = file.read(trailingSize);
        if (trailingData.size() != trailingSize) {
            return false;
        }
    }

    const QByteArray stemBox = makeMp4Box("stem", stemManifestJson);

    // Search for an existing `udta` child inside `moovPayload`.
    qint64 childPos = 0;
    qint64 udtaPos = -1;
    qint64 udtaSize = 0;
    int udtaHeaderSize = 8;
    while (childPos + 8 <= moovPayload.size()) {
        quint32 sz32 = 0;
        std::memcpy(&sz32, moovPayload.constData() + childPos, 4);
        sz32 = qFromBigEndian(sz32);
        const char* pTag = moovPayload.constData() + childPos + 4;
        qint64 boxSz = sz32;
        int hdrSz = 8;
        if (sz32 == 1 && childPos + 16 <= moovPayload.size()) {
            quint64 sz64 = 0;
            std::memcpy(&sz64, moovPayload.constData() + childPos + 8, 8);
            boxSz = static_cast<qint64>(qFromBigEndian(sz64));
            hdrSz = 16;
        } else if (sz32 == 0) {
            boxSz = moovPayload.size() - childPos;
        }
        if (boxSz < hdrSz || childPos + boxSz > moovPayload.size()) {
            break;
        }
        if (std::memcmp(pTag, "udta", 4) == 0) {
            udtaPos = childPos;
            udtaSize = boxSz;
            udtaHeaderSize = hdrSz;
            break;
        }
        childPos += boxSz;
    }

    QByteArray newMoovPayload;
    if (udtaPos >= 0) {
        // Rebuild `udta` preserving all existing children except any stale `stem` box,
        // then append the fresh `stem` box.
        const QByteArray udtaChildren = moovPayload.mid(
                static_cast<int>(udtaPos + udtaHeaderSize),
                static_cast<int>(udtaSize - udtaHeaderSize));
        QByteArray filteredUdtaChildren;
        filteredUdtaChildren.reserve(udtaChildren.size() + stemBox.size());

        qint64 uPos = 0;
        while (uPos + 8 <= udtaChildren.size()) {
            quint32 uSz32 = 0;
            std::memcpy(&uSz32, udtaChildren.constData() + uPos, 4);
            uSz32 = qFromBigEndian(uSz32);
            const char* uTag = udtaChildren.constData() + uPos + 4;
            qint64 uBoxSz = (uSz32 == 0) ? (udtaChildren.size() - uPos) : static_cast<qint64>(uSz32);
            if (uBoxSz < 8 || uPos + uBoxSz > udtaChildren.size()) {
                // Preserve any opaque trailing bytes verbatim.
                filteredUdtaChildren.append(udtaChildren.mid(static_cast<int>(uPos)));
                break;
            }
            if (std::memcmp(uTag, "stem", 4) != 0) {
                filteredUdtaChildren.append(
                        udtaChildren.mid(static_cast<int>(uPos), static_cast<int>(uBoxSz)));
            }
            uPos += uBoxSz;
        }
        filteredUdtaChildren.append(stemBox);
        const QByteArray newUdtaBox = makeMp4Box("udta", filteredUdtaChildren);

        newMoovPayload.reserve(moovPayload.size() - static_cast<int>(udtaSize) + newUdtaBox.size());
        newMoovPayload.append(moovPayload.left(static_cast<int>(udtaPos)));
        newMoovPayload.append(newUdtaBox);
        newMoovPayload.append(moovPayload.mid(static_cast<int>(udtaPos + udtaSize)));
    } else {
        const QByteArray newUdtaBox = makeMp4Box("udta", stemBox);
        newMoovPayload.reserve(moovPayload.size() + newUdtaBox.size());
        newMoovPayload.append(moovPayload);
        newMoovPayload.append(newUdtaBox);
    }

    const QByteArray newMoovBox = makeMp4Box("moov", newMoovPayload);
    if (!file.seek(moovBox.offset)) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to seek to moov offset for rewrite");
        }
        return false;
    }
    if (file.write(newMoovBox) != newMoovBox.size()) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to write updated moov box");
        }
        return false;
    }
    if (!trailingData.isEmpty() && file.write(trailingData) != trailingData.size()) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to write trailing MP4 boxes");
        }
        return false;
    }
    const qint64 newEnd = moovBox.offset + newMoovBox.size() + trailingData.size();
    if (!file.resize(newEnd) || !file.flush()) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to flush/resize MP4 after atom injection");
        }
        return false;
    }
    file.close();
    return true;
}

// static
bool StemMp4Writer::writeAtomic(
        const QString& targetFilePath,
        const StemMp4WriteOptions& options,
        const StemBlockProviderFn& blockProvider,
        const std::atomic<bool>& cancelFlag,
        QString* pOutError,
        const StemExportProgressFn& progressCallback) {
#ifndef __FFMPEG__
    Q_UNUSED(targetFilePath);
    Q_UNUSED(options);
    Q_UNUSED(blockProvider);
    Q_UNUSED(cancelFlag);
    Q_UNUSED(progressCallback);
    if (pOutError) {
        *pOutError = QStringLiteral("FFmpeg support is not compiled in");
    }
    return false;
#else
    if (targetFilePath.isEmpty() || !blockProvider ||
            options.sampleRate <= 0 || options.totalFrames <= 0) {
        if (pOutError) {
            *pOutError = QStringLiteral("Invalid StemMp4Writer parameters");
        }
        return false;
    }

    const AVCodec* pEncoder = findStemEncoder(options.codec);
    if (!pEncoder) {
        if (pOutError) {
            *pOutError = QStringLiteral("FFmpeg encoder not available for codec %1")
                                 .arg(stemAudioCodecToString(options.codec));
        }
        return false;
    }

    const QFileInfo targetInfo(targetFilePath);
    QDir parentDir = targetInfo.dir();
    if (!parentDir.exists() && !parentDir.mkpath(QStringLiteral("."))) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to create output directory: %1")
                                 .arg(parentDir.absolutePath());
        }
        return false;
    }

    const uint64_t seq = g_tmpFileSeq.fetch_add(1, std::memory_order_relaxed);
    const QString tmpPath = QStringLiteral("%1.tmp.%2.%3")
                                    .arg(targetFilePath)
                                    .arg(QCoreApplication::applicationPid())
                                    .arg(seq);

    struct TmpFileGuard {
        QString path;
        bool committed = false;
        ~TmpFileGuard() {
            if (!committed && !path.isEmpty()) {
                QFile::remove(path);
            }
        }
    } tmpGuard{tmpPath, false};

    const QByteArray tmpUtf8 = tmpPath.toUtf8();
    AVFormatContext* pFmtCtx = nullptr;
    int ret = avformat_alloc_output_context2(
            &pFmtCtx, nullptr, "mp4", tmpUtf8.constData());
    if (ret < 0 || !pFmtCtx) {
        if (pOutError) {
            *pOutError = QStringLiteral("avformat_alloc_output_context2 failed: %1")
                                 .arg(ffmpegErrorString(ret));
        }
        return false;
    }

    struct FmtCleanup {
        AVFormatContext* pFmt = nullptr;
        std::array<AVCodecContext*, 5> encs{};
        AVFrame* pFrame = nullptr;
        AVPacket* pPkt = nullptr;
        bool ioOpened = false;

        void closeAll() {
            if (pPkt) {
                av_packet_free(&pPkt);
            }
            if (pFrame) {
                av_frame_free(&pFrame);
            }
            for (auto*& pEnc : encs) {
                if (pEnc) {
                    avcodec_free_context(&pEnc);
                }
            }
            if (pFmt) {
                if (ioOpened && pFmt->pb && !(pFmt->oformat->flags & AVFMT_NOFILE)) {
                    avio_closep(&pFmt->pb);
                }
                ioOpened = false;
                avformat_free_context(pFmt);
                pFmt = nullptr;
            }
        }
        ~FmtCleanup() {
            closeAll();
        }
    } cleanup;
    cleanup.pFmt = pFmtCtx;

    // Choose planar sample format supported by encoder.
    AVSampleFormat encSampleFmt = AV_SAMPLE_FMT_FLTP;
    if (options.codec == StemAudioCodec::Alac) {
        encSampleFmt = AV_SAMPLE_FMT_S16P;
    } else if (!encoderSupportsSampleFormat(pEncoder, AV_SAMPLE_FMT_FLTP) &&
            encoderSupportsSampleFormat(pEncoder, AV_SAMPLE_FMT_S16P)) {
        encSampleFmt = AV_SAMPLE_FMT_S16P;
    }

    const int clampedBitrate = std::clamp(
            options.bitrateKbps, kMinBitrateKbps, kMaxBitrateKbps);
    const std::array<const char*, 5> kStreamTitles = {
            "Mix", "Drums", "Bass", "Other", "Vocals"};

    std::array<AVStream*, 5> streams{};
    for (int s = 0; s < 5; ++s) {
        AVStream* pStream = avformat_new_stream(pFmtCtx, nullptr);
        if (!pStream) {
            if (pOutError) {
                *pOutError = QStringLiteral("avformat_new_stream failed");
            }
            return false;
        }
        pStream->id = s;
        pStream->time_base = AVRational{1, options.sampleRate};
        pStream->disposition = (s == 0) ? AV_DISPOSITION_DEFAULT : 0;
        av_dict_set(&pStream->metadata, "title", kStreamTitles[s], 0);
        streams[s] = pStream;

        AVCodecContext* pEnc = avcodec_alloc_context3(pEncoder);
        if (!pEnc) {
            if (pOutError) {
                *pOutError = QStringLiteral("avcodec_alloc_context3 failed");
            }
            return false;
        }
        cleanup.encs[s] = pEnc;

        pEnc->sample_fmt = encSampleFmt;
        pEnc->sample_rate = options.sampleRate;
        av_channel_layout_default(&pEnc->ch_layout, 2);
        pEnc->time_base = AVRational{1, options.sampleRate};
        if (options.codec == StemAudioCodec::Aac) {
            // Give stream 0 (Mix) a small bitrate boost over stems 1..4 so
            // players that ignore MP4 `tkhd` track_enabled flags and pick the
            // highest-bitrate audio track (notably Windows Media Player / WinRT
            // MediaPlaybackItem) default to the full Mix instead of a single stem.
            // Mixxx's SoundSourceSTEM skips stream 0 and checks codec/sample_rate
            // consistency only across stems 1..4.
            const int streamBitrateKbps = (s == 0) ? (clampedBitrate + 32) : clampedBitrate;
            pEnc->bit_rate = static_cast<int64_t>(streamBitrateKbps) * 1000;
            pEnc->profile = AV_PROFILE_AAC_LOW;
        }
        if (pFmtCtx->oformat->flags & AVFMT_GLOBALHEADER) {
            pEnc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        }

        ret = avcodec_open2(pEnc, pEncoder, nullptr);
        if (ret < 0) {
            if (pOutError) {
                *pOutError = QStringLiteral("avcodec_open2 failed on stream %1: %2")
                                     .arg(s)
                                     .arg(ffmpegErrorString(ret));
            }
            return false;
        }

        ret = avcodec_parameters_from_context(pStream->codecpar, pEnc);
        if (ret < 0) {
            if (pOutError) {
                *pOutError = QStringLiteral("avcodec_parameters_from_context failed: %1")
                                     .arg(ffmpegErrorString(ret));
            }
            return false;
        }
    }

    if (!(pFmtCtx->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&pFmtCtx->pb, tmpUtf8.constData(), AVIO_FLAG_WRITE);
        if (ret < 0) {
            if (pOutError) {
                *pOutError = QStringLiteral("avio_open failed for %1: %2")
                                     .arg(tmpPath, ffmpegErrorString(ret));
            }
            return false;
        }
        cleanup.ioOpened = true;
    }

    // Write MP4 header WITHOUT `+faststart` so `moov` is written after `mdat`
    // and `injectStemAtom()` never invalidates `stco`/`co64` chunk offsets.
    ret = avformat_write_header(pFmtCtx, nullptr);
    if (ret < 0) {
        if (pOutError) {
            *pOutError = QStringLiteral("avformat_write_header failed: %1")
                                 .arg(ffmpegErrorString(ret));
        }
        return false;
    }

    const int blockFrames = (cleanup.encs[0]->frame_size > 0)
            ? cleanup.encs[0]->frame_size
            : 1024;
    const bool supportsSmallLastFrame =
            (pEncoder->capabilities &
                    (AV_CODEC_CAP_VARIABLE_FRAME_SIZE | AV_CODEC_CAP_SMALL_LAST_FRAME)) != 0;

    cleanup.pFrame = av_frame_alloc();
    cleanup.pPkt = av_packet_alloc();
    if (!cleanup.pFrame || !cleanup.pPkt) {
        if (pOutError) {
            *pOutError = QStringLiteral("Failed to allocate AVFrame/AVPacket");
        }
        return false;
    }

    cleanup.pFrame->format = encSampleFmt;
    cleanup.pFrame->sample_rate = options.sampleRate;
    av_channel_layout_default(&cleanup.pFrame->ch_layout, 2);
    cleanup.pFrame->nb_samples = blockFrames;
    ret = av_frame_get_buffer(cleanup.pFrame, 0);
    if (ret < 0) {
        if (pOutError) {
            *pOutError = QStringLiteral("av_frame_get_buffer failed: %1")
                                 .arg(ffmpegErrorString(ret));
        }
        return false;
    }

    std::array<std::vector<float>, 5> interleavedBlocks;
    std::array<float*, 5> blockPtrs{};
    for (int s = 0; s < 5; ++s) {
        interleavedBlocks[s].resize(static_cast<std::size_t>(blockFrames) * 2, 0.0f);
        blockPtrs[s] = interleavedBlocks[s].data();
    }

    SINT frameCursor = 0;
    int lastReportedPct = -1;
    if (progressCallback) {
        progressCallback(0);
        lastReportedPct = 0;
    }
    while (frameCursor < options.totalFrames) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            if (pOutError) {
                *pOutError = QStringLiteral("Cancelled");
            }
            return false;
        }

        const SINT remaining = options.totalFrames - frameCursor;
        const SINT validFrames = std::min<SINT>(remaining, blockFrames);
        const SINT sendFrames =
                (validFrames < blockFrames && !supportsSmallLastFrame)
                ? blockFrames
                : validFrames;

        if (!blockProvider(frameCursor, validFrames, blockPtrs)) {
            if (pOutError) {
                *pOutError = QStringLiteral("Stem block provider failed at frame %1")
                                     .arg(frameCursor);
            }
            return false;
        }

        for (int s = 0; s < 5; ++s) {
            ret = av_frame_make_writable(cleanup.pFrame);
            if (ret < 0) {
                if (pOutError) {
                    *pOutError = QStringLiteral("av_frame_make_writable failed: %1")
                                         .arg(ffmpegErrorString(ret));
                }
                return false;
            }
            cleanup.pFrame->nb_samples = static_cast<int>(sendFrames);
            cleanup.pFrame->pts = frameCursor;

            const float* pSrc = blockPtrs[s];
            if (encSampleFmt == AV_SAMPLE_FMT_FLTP) {
                auto* dstL = reinterpret_cast<float*>(cleanup.pFrame->data[0]);
                auto* dstR = reinterpret_cast<float*>(cleanup.pFrame->data[1]);
                for (SINT i = 0; i < validFrames; ++i) {
                    dstL[i] = sanitizeSample(pSrc[i * 2]);
                    dstR[i] = sanitizeSample(pSrc[i * 2 + 1]);
                }
                if (sendFrames > validFrames) {
                    std::memset(dstL + validFrames, 0,
                            static_cast<std::size_t>(sendFrames - validFrames) * sizeof(float));
                    std::memset(dstR + validFrames, 0,
                            static_cast<std::size_t>(sendFrames - validFrames) * sizeof(float));
                }
            } else {
                auto* dstL = reinterpret_cast<int16_t*>(cleanup.pFrame->data[0]);
                auto* dstR = reinterpret_cast<int16_t*>(cleanup.pFrame->data[1]);
                for (SINT i = 0; i < validFrames; ++i) {
                    dstL[i] = floatToInt16(pSrc[i * 2]);
                    dstR[i] = floatToInt16(pSrc[i * 2 + 1]);
                }
                if (sendFrames > validFrames) {
                    std::memset(dstL + validFrames, 0,
                            static_cast<std::size_t>(sendFrames - validFrames) * sizeof(int16_t));
                    std::memset(dstR + validFrames, 0,
                            static_cast<std::size_t>(sendFrames - validFrames) * sizeof(int16_t));
                }
            }

            ret = avcodec_send_frame(cleanup.encs[s], cleanup.pFrame);
            if (ret < 0) {
                if (pOutError) {
                    *pOutError = QStringLiteral("avcodec_send_frame failed on stream %1: %2")
                                         .arg(s)
                                         .arg(ffmpegErrorString(ret));
                }
                return false;
            }
            if (!drainEncoderPackets(cleanup.encs[s], pFmtCtx, streams[s], cleanup.pPkt, pOutError)) {
                return false;
            }
        }

        frameCursor += validFrames;
        if (progressCallback && options.totalFrames > 0) {
            const int pct = std::clamp(
                    static_cast<int>((frameCursor * 95LL) / options.totalFrames),
                    0,
                    95);
            if (pct >= lastReportedPct + 2) {
                lastReportedPct = pct;
                progressCallback(pct);
            }
        }
    }

    // Flush all 5 encoders and drain all remaining packets.
    for (int s = 0; s < 5; ++s) {
        if (cancelFlag.load(std::memory_order_acquire)) {
            if (pOutError) {
                *pOutError = QStringLiteral("Cancelled during flush");
            }
            return false;
        }
        ret = avcodec_send_frame(cleanup.encs[s], nullptr);
        if (ret < 0 && ret != AVERROR_EOF) {
            if (pOutError) {
                *pOutError = QStringLiteral("avcodec_send_frame(flush) failed on stream %1: %2")
                                     .arg(s)
                                     .arg(ffmpegErrorString(ret));
            }
            return false;
        }
        if (!drainEncoderPackets(cleanup.encs[s], pFmtCtx, streams[s], cleanup.pPkt, pOutError)) {
            return false;
        }
    }

    ret = av_write_trailer(pFmtCtx);
    if (ret < 0) {
        if (pOutError) {
            *pOutError = QStringLiteral("av_write_trailer failed: %1")
                                 .arg(ffmpegErrorString(ret));
        }
        return false;
    }

    // Close FFmpeg file handles BEFORE patching MP4 atoms and renaming.
    cleanup.closeAll();

    if (cancelFlag.load(std::memory_order_acquire)) {
        if (pOutError) {
            *pOutError = QStringLiteral("Cancelled before atom injection");
        }
        return false;
    }

    if (!injectStemAtom(tmpPath, defaultStemManifestJson(), pOutError)) {
        return false;
    }

    if (!StemInfoImporter::hasStemAtom(tmpPath)) {
        if (pOutError) {
            *pOutError = QStringLiteral("Post-write StemInfoImporter::hasStemAtom validation failed");
        }
        return false;
    }

    if (!atomicReplaceFile(tmpPath, targetFilePath, pOutError)) {
        return false;
    }

    tmpGuard.committed = true;
    if (progressCallback) {
        progressCallback(100);
    }
    kLogger.info() << "Wrote permanent .stem.mp4:" << targetFilePath
                   << "codec=" << stemAudioCodecToString(options.codec)
                   << "bitrate=" << clampedBitrate << "kbps"
                   << "frames=" << options.totalFrames
                   << "sr=" << options.sampleRate;
    return true;
#endif // __FFMPEG__
}

} // namespace mixxx::groove::ai
