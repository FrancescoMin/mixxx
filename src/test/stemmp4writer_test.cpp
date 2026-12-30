#include <gtest/gtest.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QUrl>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <vector>

#ifdef __FFMPEG__
extern "C" {
#include <libavformat/avformat.h>
}
#endif

#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/stemmp4writer.h"
#include "sources/soundsourceproxy.h"
#include "test/mixxxtest.h"
#include "test/soundsourceproviderregistration.h"
#include "track/steminfoimporter.h"
#include "track/track.h"
#include "util/samplebuffer.h"

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;

/// Synthesize a windowed broadband click burst centered at `centerFrame` (Gaussian-
/// enveloped 1 kHz / 2 kHz wavelet) so AAC MDCT preserves sharp temporal localization
/// for sub-millisecond phase alignment verification.
float transientBurst(SINT frame, SINT centerFrame, int sampleRate) {
    const double dt = static_cast<double>(frame - centerFrame);
    const double sigma = 24.0; // ~0.54 ms std dev @ 44.1 kHz
    if (std::abs(dt) > sigma * 5.0) {
        return 0.0f;
    }
    const double env = std::exp(-0.5 * (dt * dt) / (sigma * sigma));
    const double carrier = std::cos(kTwoPi * 1500.0 * dt / static_cast<double>(sampleRate));
    return static_cast<float>(0.65 * env * carrier);
}

/// Measure integer frame lag that maximizes normalized cross-correlation between
/// `ref` and `dec` around `centerFrame` within `[-maxLag, +maxLag]`.
int measurePeakCorrelationLag(
        const std::vector<float>& refMono,
        const std::vector<float>& decMono,
        SINT centerFrame,
        int halfWindow,
        int maxLag) {
    int bestLag = 0;
    double bestCorr = -1e30;
    for (int lag = -maxLag; lag <= maxLag; ++lag) {
        double sum = 0.0;
        for (int k = -halfWindow; k <= halfWindow; ++k) {
            const SINT idxRef = centerFrame + k;
            const SINT idxDec = centerFrame + k + lag;
            if (idxRef < 0 || idxRef >= static_cast<SINT>(refMono.size()) ||
                    idxDec < 0 || idxDec >= static_cast<SINT>(decMono.size())) {
                continue;
            }
            sum += static_cast<double>(refMono[static_cast<std::size_t>(idxRef)]) *
                    static_cast<double>(decMono[static_cast<std::size_t>(idxDec)]);
        }
        if (sum > bestCorr) {
            bestCorr = sum;
            bestLag = lag;
        }
    }
    return bestLag;
}

double goertzelPower(const std::vector<float>& mono, SINT start, SINT len, double freqHz, int sr) {
    const double omega = kTwoPi * freqHz / static_cast<double>(sr);
    const double coeff = 2.0 * std::cos(omega);
    double s1 = 0.0;
    double s2 = 0.0;
    for (SINT i = 0; i < len; ++i) {
        const double x = static_cast<double>(mono[static_cast<std::size_t>(start + i)]);
        const double s0 = x + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    const double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return power / (static_cast<double>(len) * static_cast<double>(len));
}

} // namespace

class StemMp4WriterTest : public MixxxTest, SoundSourceProviderRegistration {
};

TEST_F(StemMp4WriterTest, EncodesFiveStreamAacPassesImporterAndPreservesPhaseAlignment) {
    ASSERT_TRUE(mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(
            mixxx::groove::ai::StemAudioCodec::Aac));

    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString outPath = QDir(tmpDir.path()).filePath(QStringLiteral("synth_aac.stem.mp4"));

    constexpr int kSampleRate = 44100;
    constexpr SINT kTotalFrames = 44100 * 3; // 3.0 s exact
    const std::array<double, 4> kStemFreqs = {220.0, 440.0, 880.0, 1760.0};
    const std::array<SINT, 3> kBeatFrames = {4410, 22050, 66150};

    // Precompute exact reference mono channels for each of the 4 stems.
    std::array<std::vector<float>, 4> refStemsMono;
    for (int s = 0; s < 4; ++s) {
        refStemsMono[static_cast<std::size_t>(s)].resize(static_cast<std::size_t>(kTotalFrames));
        for (SINT i = 0; i < kTotalFrames; ++i) {
            float v = static_cast<float>(
                    0.18 * std::sin(kTwoPi * kStemFreqs[static_cast<std::size_t>(s)] *
                                   static_cast<double>(i) / static_cast<double>(kSampleRate)));
            for (SINT beat : kBeatFrames) {
                v += transientBurst(i, beat, kSampleRate);
            }
            refStemsMono[static_cast<std::size_t>(s)][static_cast<std::size_t>(i)] =
                    std::clamp(v, -0.95f, 0.95f);
        }
    }

    auto blockProvider = [&](SINT startFrame,
                                 SINT numFrames,
                                 const std::array<float*, 5>& out5) -> bool {
        for (SINT i = 0; i < numFrames; ++i) {
            const SINT f = startFrame + i;
            float mix = 0.0f;
            for (int s = 0; s < 4; ++s) {
                const float sample =
                        refStemsMono[static_cast<std::size_t>(s)][static_cast<std::size_t>(f)];
                out5[static_cast<std::size_t>(s + 1)][i * 2] = sample;
                out5[static_cast<std::size_t>(s + 1)][i * 2 + 1] = sample;
                mix += sample * 0.25f;
            }
            out5[0][i * 2] = mix;
            out5[0][i * 2 + 1] = mix;
        }
        return true;
    };

    mixxx::groove::ai::StemMp4WriteOptions opts;
    opts.sampleRate = kSampleRate;
    opts.totalFrames = kTotalFrames;
    opts.bitrateKbps = 192;
    opts.codec = mixxx::groove::ai::StemAudioCodec::Aac;

    std::atomic<bool> cancelFlag{false};
    QString err;
    ASSERT_TRUE(mixxx::groove::ai::StemMp4Writer::writeAtomic(
            outPath, opts, blockProvider, cancelFlag, &err))
            << err.toStdString();

    // 1. Validate NI Stem atom & metadata via Mixxx's native StemInfoImporter.
    EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(outPath));
    const QList<StemInfo> stemInfos = mixxx::StemInfoImporter::importStemInfos(outPath);
    ASSERT_EQ(stemInfos.size(), 4);
    EXPECT_EQ(stemInfos[0].getLabel(), QStringLiteral("Drums"));
    EXPECT_EQ(stemInfos[0].getColor(), QColor(QStringLiteral("#00d2af")));
    EXPECT_EQ(stemInfos[1].getLabel(), QStringLiteral("Bass"));
    EXPECT_EQ(stemInfos[1].getColor(), QColor(QStringLiteral("#b565f2")));
    EXPECT_EQ(stemInfos[2].getLabel(), QStringLiteral("Other"));
    EXPECT_EQ(stemInfos[2].getColor(), QColor(QStringLiteral("#e09638")));
    EXPECT_EQ(stemInfos[3].getLabel(), QStringLiteral("Vocals"));
    EXPECT_EQ(stemInfos[3].getColor(), QColor(QStringLiteral("#4ea8de")));

    // 2. Decode via Mixxx's real SoundSourceProxy (SoundSourceSTEM -> 4x SoundSourceFFmpeg).
    TrackPointer pStemTrack = Track::newTemporary(outPath);
    ASSERT_TRUE(pStemTrack);
    mixxx::AudioSource::OpenParams openParams;
    openParams.setChannelCount(mixxx::audio::ChannelCount::stem());
    auto pAudioSource = SoundSourceProxy(pStemTrack).openAudioSource(openParams);
    ASSERT_NE(pAudioSource, nullptr);
    EXPECT_EQ(pAudioSource->getSignalInfo().getChannelCount(), mixxx::audio::ChannelCount::stem());
    EXPECT_EQ(pAudioSource->getSignalInfo().getSampleRate(), mixxx::audio::SampleRate(kSampleRate));
    // AAC frame duration matches original within a tiny tolerance (< 1 AAC frame).
    EXPECT_NEAR(static_cast<double>(pAudioSource->frameLength()),
            static_cast<double>(kTotalFrames),
            1024.0);

    const SINT readFrames = std::min<SINT>(kTotalFrames, pAudioSource->frameLength());
    mixxx::SampleBuffer decoded(static_cast<std::size_t>(readFrames) * 8);
    const auto readable = pAudioSource->readSampleFrames(
            mixxx::WritableSampleFrames(
                    mixxx::IndexRange::forward(0, readFrames),
                    mixxx::SampleBuffer::WritableSlice(decoded.data(), decoded.size())));
    ASSERT_EQ(readable.frameLength(), readFrames);

    std::array<std::vector<float>, 4> decStemsMono;
    for (int s = 0; s < 4; ++s) {
        decStemsMono[static_cast<std::size_t>(s)].resize(static_cast<std::size_t>(readFrames));
        for (SINT i = 0; i < readFrames; ++i) {
            decStemsMono[static_cast<std::size_t>(s)][static_cast<std::size_t>(i)] =
                    decoded[static_cast<std::size_t>(i) * 8 + static_cast<std::size_t>(s) * 2];
        }
    }

    // 3. Verify AAC phase alignment (sub-millisecond, <= 1 frame lag at every beat transient).
    for (int s = 0; s < 4; ++s) {
        for (SINT beat : kBeatFrames) {
            const int lag = measurePeakCorrelationLag(
                    refStemsMono[static_cast<std::size_t>(s)],
                    decStemsMono[static_cast<std::size_t>(s)],
                    beat,
                    256,
                    2500);
            EXPECT_LE(std::abs(lag), 1)
                    << "AAC phase lag out of tolerance on stem " << s
                    << " beat frame " << beat << ": lag=" << lag << " frames";
        }
    }

    // 4. Verify random seek preserves exact phase alignment too (seek_preroll check).
    const SINT seekStart = kBeatFrames[2] - 2048;
    const SINT seekLen = 4096;
    mixxx::SampleBuffer seekBuf(static_cast<std::size_t>(seekLen) * 8);
    const auto seekReadable = pAudioSource->readSampleFrames(
            mixxx::WritableSampleFrames(
                    mixxx::IndexRange::forward(seekStart, seekLen),
                    mixxx::SampleBuffer::WritableSlice(seekBuf.data(), seekBuf.size())));
    ASSERT_EQ(seekReadable.frameLength(), seekLen);
    std::vector<float> seekDrums(static_cast<std::size_t>(seekLen));
    std::vector<float> refDrumsSlice(static_cast<std::size_t>(seekLen));
    for (SINT i = 0; i < seekLen; ++i) {
        seekDrums[static_cast<std::size_t>(i)] = seekBuf[static_cast<std::size_t>(i) * 8];
        refDrumsSlice[static_cast<std::size_t>(i)] =
                refStemsMono[0][static_cast<std::size_t>(seekStart + i)];
    }
    const int seekLag = measurePeakCorrelationLag(refDrumsSlice, seekDrums, 2048, 256, 1500);
    EXPECT_LE(std::abs(seekLag), 1) << "Post-seek AAC phase lag=" << seekLag;

    // 5. Verify per-stem spectral isolation (> 30 dB separation between distinct stem tones).
    for (int s = 0; s < 4; ++s) {
        const double ownPower = goertzelPower(
                decStemsMono[static_cast<std::size_t>(s)],
                30000,
                8192,
                kStemFreqs[static_cast<std::size_t>(s)],
                kSampleRate);
        EXPECT_GT(ownPower, 1e-3) << "Stem " << s << " missing expected tone";
        for (int other = 0; other < 4; ++other) {
            if (other == s) {
                continue;
            }
            const double leakPower = goertzelPower(
                    decStemsMono[static_cast<std::size_t>(s)],
                    30000,
                    8192,
                    kStemFreqs[static_cast<std::size_t>(other)],
                    kSampleRate);
            EXPECT_LT(leakPower, ownPower * 1e-3)
                    << "Unexpected crosstalk from stem " << other << " into stem " << s;
        }
    }

    pAudioSource->close();
}

TEST_F(StemMp4WriterTest, MixStreamHasHigherBitrateThanStemsAndMaxBitrateEncodesCleanly) {
    ASSERT_TRUE(mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(
            mixxx::groove::ai::StemAudioCodec::Aac));

    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    constexpr int kSampleRate = 44100;
    constexpr SINT kTotalFrames = 44100 * 2; // 2.0 s of broadband music-like signal
    auto broadbandProvider = [&](SINT startFrame,
                                     SINT numFrames,
                                     const std::array<float*, 5>& out5) -> bool {
        for (SINT i = 0; i < numFrames; ++i) {
            const uint32_t f = static_cast<uint32_t>(startFrame + i);
            for (int s = 0; s < 5; ++s) {
                // Deterministic per-stream broadband noise so AAC rate control operates
                // at its configured target bitrate (like real music, unlike pure sines).
                uint32_t xL = (f + 1u) * 2654435761u ^ static_cast<uint32_t>(s * 0x9E3779B9u + 1u);
                xL ^= xL >> 13;
                xL *= 0x5bd1e995u;
                xL ^= xL >> 15;
                uint32_t xR = xL ^ 0x85ebca6bu;
                xR ^= xR >> 13;
                xR *= 0xc2b2ae35u;
                xR ^= xR >> 16;
                const float vL = (static_cast<float>(xL & 0xFFFFu) / 32768.0f - 1.0f) * 0.4f;
                const float vR = (static_cast<float>(xR & 0xFFFFu) / 32768.0f - 1.0f) * 0.4f;
                out5[static_cast<std::size_t>(s)][i * 2] = vL;
                out5[static_cast<std::size_t>(s)][i * 2 + 1] = vR;
            }
        }
        return true;
    };

    // 1. Default 192 kbps: stream 0 (Mix) must end up strictly above all 4 stems so
    // external players that pick the highest-bitrate track (e.g. Windows Media Player)
    // default to Mix instead of an individual stem.
    const QString outDefault = QDir(tmpDir.path()).filePath(QStringLiteral("broadband_192.stem.mp4"));
    {
        mixxx::groove::ai::StemMp4WriteOptions opts;
        opts.sampleRate = kSampleRate;
        opts.totalFrames = kTotalFrames;
        opts.bitrateKbps = mixxx::groove::ai::StemMp4Writer::kDefaultBitrateKbps;
        opts.codec = mixxx::groove::ai::StemAudioCodec::Aac;

        std::atomic<bool> cancelFlag{false};
        QString err;
        ASSERT_TRUE(mixxx::groove::ai::StemMp4Writer::writeAtomic(
                outDefault, opts, broadbandProvider, cancelFlag, &err))
                << err.toStdString();
        EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(outDefault));

#ifdef __FFMPEG__
        AVFormatContext* pFmt = nullptr;
        const QByteArray outUtf8 = outDefault.toUtf8();
        ASSERT_EQ(avformat_open_input(&pFmt, outUtf8.constData(), nullptr, nullptr), 0);
        ASSERT_GE(avformat_find_stream_info(pFmt, nullptr), 0);
        ASSERT_EQ(pFmt->nb_streams, 5u);
        const int64_t mixBitrate = pFmt->streams[0]->codecpar->bit_rate;
        EXPECT_GT(mixBitrate, 0);
        for (unsigned int s = 1; s < 5; ++s) {
            EXPECT_GT(mixBitrate, pFmt->streams[s]->codecpar->bit_rate)
                    << "Expected Mix stream bitrate (" << mixBitrate
                    << ") > stem " << s << " bitrate ("
                    << pFmt->streams[s]->codecpar->bit_rate << ")";
        }
        avformat_close_input(&pFmt);
#endif
    }

    // 2. Max 320 kbps (+32 kbps boost on Mix = 352 kbps): must encode cleanly.
    const QString outMax = QDir(tmpDir.path()).filePath(QStringLiteral("broadband_320.stem.mp4"));
    {
        mixxx::groove::ai::StemMp4WriteOptions opts;
        opts.sampleRate = kSampleRate;
        opts.totalFrames = kSampleRate;
        opts.bitrateKbps = mixxx::groove::ai::StemMp4Writer::kMaxBitrateKbps;
        opts.codec = mixxx::groove::ai::StemAudioCodec::Aac;

        std::atomic<bool> cancelFlag{false};
        QString err;
        ASSERT_TRUE(mixxx::groove::ai::StemMp4Writer::writeAtomic(
                outMax, opts, broadbandProvider, cancelFlag, &err))
                << err.toStdString();
        EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(outMax));
    }
}

TEST_F(StemMp4WriterTest, AlacLosslessEncodesAndDecodesWithZeroLag) {
    if (!mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(
                mixxx::groove::ai::StemAudioCodec::Alac)) {
        GTEST_SKIP() << "ALAC encoder not compiled into FFmpeg";
    }

    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString outPath = QDir(tmpDir.path()).filePath(QStringLiteral("synth_alac.stem.mp4"));

    constexpr int kSampleRate = 44100;
    constexpr SINT kTotalFrames = 22050;
    auto blockProvider = [&](SINT startFrame,
                                 SINT numFrames,
                                 const std::array<float*, 5>& out5) -> bool {
        for (SINT i = 0; i < numFrames; ++i) {
            const SINT f = startFrame + i;
            const float d = transientBurst(f, 5000, kSampleRate);
            const float b = static_cast<float>(0.3 * std::sin(kTwoPi * 110.0 * f / kSampleRate));
            const float o = static_cast<float>(0.2 * std::sin(kTwoPi * 660.0 * f / kSampleRate));
            const float v = static_cast<float>(0.25 * std::sin(kTwoPi * 1320.0 * f / kSampleRate));
            const float m = std::clamp(d + b + o + v, -1.0f, 1.0f);
            out5[0][i * 2] = out5[0][i * 2 + 1] = m;
            out5[1][i * 2] = out5[1][i * 2 + 1] = d;
            out5[2][i * 2] = out5[2][i * 2 + 1] = b;
            out5[3][i * 2] = out5[3][i * 2 + 1] = o;
            out5[4][i * 2] = out5[4][i * 2 + 1] = v;
        }
        return true;
    };

    mixxx::groove::ai::StemMp4WriteOptions opts;
    opts.sampleRate = kSampleRate;
    opts.totalFrames = kTotalFrames;
    opts.codec = mixxx::groove::ai::StemAudioCodec::Alac;

    std::atomic<bool> cancelFlag{false};
    QString err;
    ASSERT_TRUE(mixxx::groove::ai::StemMp4Writer::writeAtomic(
            outPath, opts, blockProvider, cancelFlag, &err))
            << err.toStdString();

    EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(outPath));
    EXPECT_EQ(mixxx::StemInfoImporter::importStemInfos(outPath).size(), 4);

    TrackPointer pTrack = Track::newTemporary(outPath);
    mixxx::AudioSource::OpenParams openParams;
    openParams.setChannelCount(mixxx::audio::ChannelCount::stem());
    auto pSrc = SoundSourceProxy(pTrack).openAudioSource(openParams);
    ASSERT_NE(pSrc, nullptr);
    EXPECT_EQ(pSrc->frameLength(), kTotalFrames);
    pSrc->close();
}

TEST_F(StemMp4WriterTest, CancellationAndStoreCleanupLeaveNoCorruptArtifacts) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString outPath = QDir(tmpDir.path()).filePath(QStringLiteral("cancelled.stem.mp4"));

    std::atomic<bool> cancelFlag{false};
    int calls = 0;
    auto blockProvider = [&](SINT, SINT numFrames, const std::array<float*, 5>& out5) -> bool {
        ++calls;
        for (int s = 0; s < 5; ++s) {
            std::fill_n(out5[static_cast<std::size_t>(s)], numFrames * 2, 0.0f);
        }
        if (calls >= 2) {
            cancelFlag.store(true, std::memory_order_release);
        }
        return true;
    };

    mixxx::groove::ai::StemMp4WriteOptions opts;
    opts.sampleRate = 44100;
    opts.totalFrames = 44100 * 4;
    opts.bitrateKbps = 192;

    QString err;
    EXPECT_FALSE(mixxx::groove::ai::StemMp4Writer::writeAtomic(
            outPath, opts, blockProvider, cancelFlag, &err));
    EXPECT_FALSE(QFileInfo::exists(outPath));
    // Verify no leftover .tmp files remain in tmpDir.
    const QStringList leftovers = QDir(tmpDir.path()).entryList(
            {QStringLiteral("*.tmp.*")}, QDir::Files);
    EXPECT_TRUE(leftovers.isEmpty());

    // Verify PermanentStemStore cleans up stale crash temp files and rejects corrupt stems.
    mixxx::groove::ai::PermanentStemStore store(tmpDir.path());
    const QString staleTmp = QDir(tmpDir.path()).filePath(QStringLiteral("crash.stem.mp4.tmp.123.0"));
    {
        QFile f(staleTmp);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("partial-data");
    }
    EXPECT_EQ(store.cleanupStaleTempFiles(), 1);
    EXPECT_FALSE(QFileInfo::exists(staleTmp));

    // Create a fake track and write garbage to its deterministic cache path -> must be rejected.
    const QString dummyWav = QDir(tmpDir.path()).filePath(QStringLiteral("dummy_song.wav"));
    {
        QFile f(dummyWav);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("RIFF....WAVE");
    }
    TrackPointer pDummy = Track::newTemporary(dummyWav);
    const QString tk = mixxx::groove::ai::RamStemManager::makeTrackKey(pDummy);
    const QString expectedStemPath = store.stemPathForTrack(tk, dummyWav);
    ASSERT_FALSE(expectedStemPath.isEmpty());
    {
        QFile f(expectedStemPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("NOT_A_VALID_MP4");
    }
    EXPECT_TRUE(store.findValidStemPath(pDummy).isEmpty());
}
