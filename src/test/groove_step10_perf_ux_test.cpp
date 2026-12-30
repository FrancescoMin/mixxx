#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLocale>
#include <QMimeData>
#include <QMouseEvent>
#include <QPushButton>
#include <QSet>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QUrl>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#include "control/controlobject.h"
#include "control/controlpushbutton.h"
#include "controllers/controllermanager.h"
#include "controllers/keyboard/keyboardeventfilter.h"
#include "effects/effectsmanager.h"
#include "engine/cachingreader/cachingreader.h"
#include "engine/channels/enginedeck.h"
#include "engine/controls/cuecontrol.h"
#include "engine/controls/loopingcontrol.h"
#include "engine/enginemixer.h"
#include "engine/groove/ai/drumsseparator.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/groovebank.h"
#include "engine/readaheadmanager.h"
#include "library/dateformatbroadcaster.h"
#include "mixer/deck.h"
#include "mixer/playermanager.h"
#include "preferences/dialog/dlgprefgroove.h"
#include "skin/legacy/legacyskinparser.h"
#include "soundio/soundmanager.h"
#include "test/mixxxtest.h"
#include "test/soundsourceproviderregistration.h"
#include "track/track.h"
#include "util/samplebuffer.h"
#include "util/time.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wgroovebatchpill.h"
#include "widget/wgrooveslotbutton.h"
#include "widget/wgrooveslotlabel.h"
#include "widget/wnumber.h"
#include "widget/woverview.h"
#include "widget/wpushbutton.h"
#include "widget/wwidgetgroup.h"

namespace {

using namespace mixxx::groove;
using namespace mixxx::groove::ai;

bool writeStep10ToneWav(
        const QString& path,
        int sampleRate,
        int numFrames,
        float amplitude = 0.6f,
        double freqHz = 220.0) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    const uint16_t numChannels = 2;
    const uint16_t bitsPerSample = 16;
    const uint32_t dataBytes = static_cast<uint32_t>(numFrames) * numChannels * (bitsPerSample / 8);
    const uint32_t riffSize = 36 + dataBytes;
    const uint32_t byteRate = static_cast<uint32_t>(sampleRate) * numChannels * (bitsPerSample / 8);
    const uint16_t blockAlign = numChannels * (bitsPerSample / 8);

    auto w16 = [&](uint16_t v) {
        const char b[2] = {static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF)};
        f.write(b, 2);
    };
    auto w32 = [&](uint32_t v) {
        const char b[4] = {
                static_cast<char>(v & 0xFF),
                static_cast<char>((v >> 8) & 0xFF),
                static_cast<char>((v >> 16) & 0xFF),
                static_cast<char>((v >> 24) & 0xFF),
        };
        f.write(b, 4);
    };
    f.write("RIFF", 4);
    w32(riffSize);
    f.write("WAVE", 4);
    f.write("fmt ", 4);
    w32(16);
    w16(1);
    w16(numChannels);
    w32(static_cast<uint32_t>(sampleRate));
    w32(byteRate);
    w16(blockAlign);
    w16(bitsPerSample);
    f.write("data", 4);
    w32(dataBytes);

    std::vector<int16_t> pcm(static_cast<std::size_t>(numFrames) * 2);
    for (int i = 0; i < numFrames; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
        const float s = amplitude * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * freqHz * t));
        const int16_t q = static_cast<int16_t>(std::lround(std::clamp(s, -1.0f, 1.0f) * 32767.0f));
        pcm[static_cast<std::size_t>(i) * 2] = q;
        pcm[static_cast<std::size_t>(i) * 2 + 1] = q;
    }
    f.write(reinterpret_cast<const char*>(pcm.data()), static_cast<qint64>(dataBytes));
    f.close();
    return true;
}

class BenchCachingReader : public CachingReader {
  public:
    BenchCachingReader(const QString& group, SINT totalFrames)
            : CachingReader(group, UserSettingsPointer(), mixxx::audio::ChannelCount::stereo()),
              m_pcm(static_cast<std::size_t>(totalFrames) * 2, 0.25f),
              m_totalFrames(totalFrames) {
        for (SINT f = 0; f < totalFrames; ++f) {
            const float v = static_cast<float>(std::sin(0.01 * static_cast<double>(f))) * 0.5f;
            m_pcm[static_cast<std::size_t>(f) * 2] = v;
            m_pcm[static_cast<std::size_t>(f) * 2 + 1] = -v * 0.8f;
        }
    }

    const std::vector<float>& pcm() const {
        return m_pcm;
    }

    CachingReader::ReadResult read(SINT startSample,
            SINT numSamples,
            bool reverse,
            CSAMPLE* buffer,
            mixxx::audio::ChannelCount /*channelCount*/) override {
        const SINT numFrames = numSamples / 2;
        const SINT startFrame = startSample / 2;
        for (SINT i = 0; i < numFrames; ++i) {
            const SINT srcFrame = reverse ? (startFrame - 1 - i) : (startFrame + i);
            if (srcFrame >= 0 && srcFrame < m_totalFrames) {
                buffer[i * 2] = m_pcm[static_cast<std::size_t>(srcFrame) * 2];
                buffer[i * 2 + 1] = m_pcm[static_cast<std::size_t>(srcFrame) * 2 + 1];
            } else {
                buffer[i * 2] = 0.0f;
                buffer[i * 2 + 1] = 0.0f;
            }
        }
        return CachingReader::ReadResult::AVAILABLE;
    }

  private:
    std::vector<float> m_pcm;
    SINT m_totalFrames;
};

class BenchLoopControl : public LoopingControl {
  public:
    explicit BenchLoopControl(const QString& group)
            : LoopingControl(group, UserSettingsPointer()) {
    }
    mixxx::audio::FramePos nextTrigger(bool,
            mixxx::audio::FramePos,
            mixxx::audio::FramePos* pTargetPosition) override {
        *pTargetPosition = mixxx::audio::kInvalidFramePos;
        return mixxx::audio::kInvalidFramePos;
    }
};

class BenchCueControl : public CueControl {
  public:
    explicit BenchCueControl(const QString& group)
            : CueControl(group, UserSettingsPointer()) {
    }
    mixxx::audio::FramePos nextTrigger(bool,
            mixxx::audio::FramePos,
            mixxx::audio::FramePos* pTargetPosition,
            mixxx::audio::FrameDiff_t) override {
        *pTargetPosition = mixxx::audio::kInvalidFramePos;
        return mixxx::audio::kInvalidFramePos;
    }
};

class SessionTrackingMockSeparator : public IDrumsSeparator {
  public:
    explicit SessionTrackingMockSeparator(
            SINT segFrames = 4000, SINT ovlFrames = 1000, int sleepMs = 0)
            : m_segFrames(segFrames),
              m_ovlFrames(ovlFrames),
              m_sleepMs(sleepMs) {
    }

    bool isModelAvailable() const override {
        return true;
    }
    bool supportsFourStem() const override {
        return true;
    }
    ExecutionBackend activeBackend() const override {
        return ExecutionBackend::Mock;
    }
    SINT modelSegmentFrames() const override {
        return m_segFrames;
    }
    SINT modelOverlapFrames() const override {
        return m_ovlFrames;
    }
    bool hasActiveSession() const override {
        return m_sessionLoaded.load(std::memory_order_acquire);
    }
    void releaseSession() override {
        if (m_sessionLoaded.exchange(false, std::memory_order_acq_rel)) {
            m_releaseCount.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    int releaseCount() const noexcept {
        return m_releaseCount.load(std::memory_order_acquire);
    }
    int initCount() const noexcept {
        return m_initCount.load(std::memory_order_acquire);
    }
    int skipOtherCallCount() const noexcept {
        return m_skipOtherCalls.load(std::memory_order_acquire);
    }

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            const std::atomic<bool>& cancelFlag) override {
        return separateWindow(pMixStereo, numFrames, inputSampleRate, AiStemMode::TwoStem, cancelFlag, true);
    }

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            AiStemMode mode,
            const std::atomic<bool>& cancelFlag) override {
        return separateWindow(pMixStereo, numFrames, inputSampleRate, mode, cancelFlag, true);
    }

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int /*inputSampleRate*/,
            AiStemMode mode,
            const std::atomic<bool>& cancelFlag,
            bool includeOtherStem) override {
        if (!m_sessionLoaded.exchange(true, std::memory_order_acq_rel)) {
            m_initCount.fetch_add(1, std::memory_order_acq_rel);
        }
        if (m_sleepMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(m_sleepMs));
        }
        if (!includeOtherStem) {
            m_skipOtherCalls.fetch_add(1, std::memory_order_acq_rel);
        }
        SeparatorChunkResult res;
        if (cancelFlag.load(std::memory_order_acquire)) {
            return res;
        }
        res.ok = true;
        res.mode = mode;
        const std::size_t n = static_cast<std::size_t>(numFrames) * 2;
        if (mode == AiStemMode::TwoStem) {
            res.drumsStereo.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                res.drumsStereo[i] = pMixStereo ? (pMixStereo[i] * 0.3f) : 0.1f;
            }
        } else {
            for (int s = 0; s < 4; ++s) {
                if (!includeOtherStem && s == 2) {
                    continue;
                }
                auto& dst = res.stemsStereo[static_cast<std::size_t>(s)];
                dst.resize(n);
                const float gain = 0.15f * static_cast<float>(s + 1);
                for (std::size_t i = 0; i < n; ++i) {
                    dst[i] = pMixStereo ? (pMixStereo[i] * gain) : (0.05f * static_cast<float>(s + 1));
                }
            }
        }
        return res;
    }

  private:
    SINT m_segFrames;
    SINT m_ovlFrames;
    int m_sleepMs;
    std::atomic<bool> m_sessionLoaded{false};
    std::atomic<int> m_releaseCount{0};
    std::atomic<int> m_initCount{0};
    std::atomic<int> m_skipOtherCalls{0};
};

} // namespace

class GrooveStep10PerfUxTest : public MixxxTest, SoundSourceProviderRegistration {
  protected:
    void SetUp() override {
        MixxxTest::SetUp();
        WaveformWidgetFactory::createInstance();
        WaveformWidgetFactory::instance()->setConfig(config());
        mixxx::Time::setTestMode(true);
        mixxx::Time::addTestTime(std::chrono::milliseconds(1000));

        config()->set(ConfigKey(QStringLiteral("[App]"), QStringLiteral("samplerate")),
                ConfigValue(44100));
        config()->set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_backend")),
                ConfigValue(QStringLiteral("cpu")));

        m_pChannelHandleFactory = std::make_shared<ChannelHandleFactory>();
        m_pEffectsManager = std::make_shared<EffectsManager>(config(), m_pChannelHandleFactory);
        m_pEngine = std::make_shared<EngineMixer>(
                config(),
                QStringLiteral("[Master]"),
                m_pEffectsManager.get(),
                m_pChannelHandleFactory,
                true);
        m_pSoundManager = std::make_shared<SoundManager>(config(), m_pEngine.get());
        m_pEngine->registerNonEngineChannelSoundIO(gsl::make_not_null(m_pSoundManager.get()));
        m_pPlayerManager = std::make_shared<PlayerManager>(
                config(),
                m_pSoundManager.get(),
                m_pEffectsManager.get(),
                m_pEngine.get());
        ControlObject::set(ConfigKey(QStringLiteral("[App]"), QStringLiteral("num_decks")), 2.0);
        m_pPlayerManager->addConfiguredDecks();
        m_pEffectsManager->setup();
    }

    void TearDown() override {
        m_pPlayerManager.reset();
        m_pSoundManager.reset();
        m_pEngine.reset();
        m_pEffectsManager.reset();
        m_pChannelHandleFactory.reset();
        if (StemCacheChangedBroadcaster::isCreated()) {
            StemCacheChangedBroadcaster::destroy();
        }
        WaveformWidgetFactory::destroy();
        mixxx::Time::setTestMode(false);
        MixxxTest::TearDown();
    }

    ChannelHandleFactoryPointer m_pChannelHandleFactory;
    std::shared_ptr<EffectsManager> m_pEffectsManager;
    std::shared_ptr<EngineMixer> m_pEngine;
    std::shared_ptr<SoundManager> m_pSoundManager;
    std::shared_ptr<PlayerManager> m_pPlayerManager;
};

// ============================================================================
// Quantitative Benchmark (BEFORE vs AFTER Step 10)
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, DISABLED_PerfBenchmark) {
    using Clock = std::chrono::steady_clock;

    // 1. Zapping RAM footprint: 10 tracks x 5 min @ 44.1 kHz in 4S, 2 chunks committed each
    constexpr SINT kFiveMinFrames = 5 * 60 * 44100;
    constexpr SINT kChunkFrames = 257986;
    std::vector<float> dummyChunk(static_cast<std::size_t>(kChunkFrames) * 2, 0.1f);
    std::size_t totalZappingBytes = 0;
    for (int t = 0; t < 10; ++t) {
        RamStemTrackBuffer buf(
                QStringLiteral("zap_%1").arg(t),
                44100,
                kFiveMinFrames,
                kChunkFrames,
                0,
                AiStemMode::FourStem);
        for (int c = 0; c < 2; ++c) {
            ASSERT_TRUE(buf.tryClaimChunk(c));
            SINT cs = 0, ce = 0;
            buf.chunkFrameRange(c, &cs, &ce);
            ASSERT_TRUE(buf.commitFourStemsChunk(
                    c, dummyChunk.data(), dummyChunk.data(), dummyChunk.data(), cs, ce - cs));
        }
        totalZappingBytes += buf.memoryBytes();
    }
    const double zappingMiB = static_cast<double>(totalZappingBytes) / (1024.0 * 1024.0);

    // 2. RT Audio Hot Path: ReadAheadManager 4S (8ch), 40,000 callbacks x 512 frames (fwd + rev)
    constexpr SINT kAudioFrames = 65536;
    constexpr SINT kAudioChunk = 8192;
    const QString group = QStringLiteral("[Channel1_step10_bench]");
    BenchCachingReader reader(group, kAudioFrames);
    BenchLoopControl loopCtrl(group);
    BenchCueControl cueCtrl(group);
    ReadAheadManager ram(&reader, &loopCtrl, &cueCtrl);

    RamStemTrackBuffer aiBuf(
            QStringLiteral("rt_bench"), 44100, kAudioFrames, kAudioChunk, 0, AiStemMode::FourStem);
    std::vector<float> cStem(static_cast<std::size_t>(kAudioChunk) * 2, 0.15f);
    for (SINT c = 0; c < aiBuf.numChunks(); ++c) {
        ASSERT_TRUE(aiBuf.tryClaimChunk(c));
        SINT cs = 0, ce = 0;
        aiBuf.chunkFrameRange(c, &cs, &ce);
        ASSERT_TRUE(aiBuf.commitFourStemsChunk(
                c, cStem.data(), cStem.data(), cStem.data(), cs, ce - cs));
    }
    ram.setAiStemBuffer(nullptr, &aiBuf, 44100);
    ram.setAiStemEnabled(true);
    const auto ch8 = mixxx::audio::ChannelCount::fromInt(8);
    std::vector<CSAMPLE> outBuf(512 * 8, 0.0f);

    ram.notifySeek(0.0);
    ram.getNextSamples(1.0, outBuf.data(), 512 * 8, ch8);
    ram.getNextSamples(1.0, outBuf.data(), 512 * 8, ch8);

    constexpr int kCallbacks = 40000;
    double accumSink = 0.0;
    const auto tRtStart = Clock::now();
    for (int i = 0; i < kCallbacks; ++i) {
        const bool rev = (i & 1) != 0;
        ram.notifySeek(rev ? static_cast<double>(32768 * 8) : static_cast<double>(4096 * 8));
        ram.getNextSamples(rev ? -1.0 : 1.0, outBuf.data(), 512 * 8, ch8);
        accumSink += outBuf[0] + outBuf[511 * 8 + 4];
    }
    const double rtMs = std::chrono::duration<double, std::milli>(Clock::now() - tRtStart).count();
    const double rtUsPerCb = (rtMs * 1000.0) / static_cast<double>(kCallbacks);

    // 3. Idle polling overhead: 20,000 ticks x (lock-free cache/batch metrics + 4 decks rev check)
    RamStemManager mgr(std::make_unique<SessionTrackingMockSeparator>(), 64 * 1024 * 1024);
    const QString trackKeys[4] = {
            QStringLiteral("C:/Music/Track1.mp3|5000000|1700000000"),
            QStringLiteral("C:/Music/Track2.mp3|6000000|1700000001"),
            QStringLiteral("C:/Music/Track3.mp3|7000000|1700000002"),
            QStringLiteral("C:/Music/Track4.mp3|8000000|1700000003"),
    };
    uint64_t lastRev[4] = {0, 0, 0, 0};
    int cachedState[4] = {0, 0, 0, 0};
    constexpr int kPollTicks = 20000;
    std::size_t pollSink = 0;
    const auto tPollStart = Clock::now();
    for (int i = 0; i < kPollTicks; ++i) {
        pollSink += mgr.cachedTrackCount();
        pollSink += mgr.totalCachedBytes();
        pollSink += static_cast<std::size_t>(mgr.batchQueuedFast());
        for (int d = 0; d < 4; ++d) {
            const uint64_t rev = mgr.diskStateRevision();
            if (rev != lastRev[d]) {
                lastRev[d] = rev;
                cachedState[d] = static_cast<int>(mgr.diskStateForTrack(trackKeys[d]));
            }
            pollSink += static_cast<std::size_t>(cachedState[d]);
        }
    }
    const double pollMs =
            std::chrono::duration<double, std::milli>(Clock::now() - tPollStart).count();

    // 4. 48 kHz 4S resampling AFTER (skip Other = 3 output stems + reused scratch buffers)
    constexpr SINT k48kFrames = 96000;
    constexpr SINT k44kFrames = 88200;
    std::vector<float> src48k(static_cast<std::size_t>(k48kFrames) * 2, 0.25f);
    std::vector<float> padScratch, rawOutScratch, in44Scratch, out48Scratch;
    ASSERT_TRUE(OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
            src48k.data(), k48kFrames, 48000, 44100, k44kFrames,
            &in44Scratch, &padScratch, &rawOutScratch));
    ASSERT_TRUE(OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
            in44Scratch.data(), k44kFrames, 44100, 48000, k48kFrames,
            &out48Scratch, &padScratch, &rawOutScratch));

    const auto tResampStart = Clock::now();
    double resampSink = 0.0;
    for (int c = 0; c < 10; ++c) {
        ASSERT_TRUE(OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
                src48k.data(), k48kFrames, 48000, 44100, k44kFrames,
                &in44Scratch, &padScratch, &rawOutScratch));
        resampSink += in44Scratch[0];
        for (int s = 0; s < 3; ++s) { // Other stem skipped (NEW-2)!
            ASSERT_TRUE(OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
                    in44Scratch.data(), k44kFrames, 44100, 48000, k48kFrames,
                    &out48Scratch, &padScratch, &rawOutScratch));
            resampSink += out48Scratch[0];
        }
    }
    const double resampMs =
            std::chrono::duration<double, std::milli>(Clock::now() - tResampStart).count();

    std::cout << "\n=== STEP 10 BENCHMARK (AFTER) ==="
              << "\n  [1] Zapping RAM (10 x 5min 4S, 2 chunks/track): " << zappingMiB << " MiB"
              << "\n  [2] RT ReadAheadManager 4S (40k x 512f fwd+rev): " << rtMs << " ms ("
              << rtUsPerCb << " us/cb) [sink=" << accumSink << "]"
              << "\n  [3] Idle Polling (20k ticks x 4 decks, lock-free): " << pollMs << " ms [sink="
              << pollSink << "]"
              << "\n  [4] Resample 48kHz 4S 3-stem+scratch (10 chunks): " << resampMs << " ms [sink="
              << resampSink << "]"
              << "\n=================================\n"
              << std::flush;
    EXPECT_LT(zappingMiB, 100.0);
}

// ============================================================================
// S1 + NEW-3: Lazy Per-Chunk RAM Allocation, Seam Auto-Free & LRU Accounting
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, S1_LazyChunkAllocationSeamReleaseAndManagerAccounting) {
    constexpr SINT kTotalFrames = 9000;
    constexpr SINT kChunkFrames = 3000;
    constexpr SINT kPadFrames = 1000;

    RamStemTrackBuffer buf(
            QStringLiteral("lazy_4s"), 44100, kTotalFrames, kChunkFrames, kPadFrames, AiStemMode::FourStem);
    EXPECT_EQ(buf.memoryBytes(), 0u);
    EXPECT_EQ(buf.maxMemoryBytes(), static_cast<std::size_t>(kTotalFrames) * 6 * sizeof(int16_t));
    EXPECT_EQ(buf.chunkDataIfReady(0), nullptr);

    const std::size_t oneChunkBytes = static_cast<std::size_t>(kChunkFrames) * 6 * sizeof(int16_t);
    for (SINT c = 0; c < 3; ++c) {
        SINT ws = 0, we = 0;
        buf.chunkContextWindow(c, &ws, &we);
        const SINT wLen = we - ws;
        std::vector<float> stem(static_cast<std::size_t>(wLen) * 2, 0.2f * static_cast<float>(c + 1));
        ASSERT_TRUE(buf.tryClaimChunk(c));
        ASSERT_TRUE(buf.commitFourStemsChunk(c, stem.data(), stem.data(), stem.data(), ws, wLen));
        EXPECT_EQ(buf.memoryBytes(), oneChunkBytes * static_cast<std::size_t>(c + 1));
        EXPECT_NE(buf.chunkDataIfReady(c), nullptr);
    }

    // All adjacent boundaries are now Ready -> all seam overhangs must have been freed (NEW-3).
    EXPECT_EQ(buf.seamOverhangBytes(), 0u);

    // Verify RamStemManager accounts dynamic lazy bytes accurately & returns to 0 after clear.
    auto pMock = std::make_unique<SessionTrackingMockSeparator>(4000, 1000, 0);
    auto* pMockRaw = pMock.get();
    RamStemManager mgr(std::move(pMock), 64 * 1024 * 1024);
    auto zeroReader = [](SINT ws, SINT we, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(we - ws) * 2, 0.25f);
        return true;
    };
    RamStemTrackBuffer* pBuf = mgr.attachTrack(
            QStringLiteral("mgr_lazy"), QString(), TrackPointer(), 44100, 9000, zeroReader, AiStemMode::FourStem);
    ASSERT_NE(pBuf, nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf->isComplete());
    // Wait with bounded polling for workerLoop to run syncEntryBytesLocked after last chunk commit.
    const auto acctDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (mgr.totalCachedBytes() != pBuf->maxMemoryBytes() &&
            std::chrono::steady_clock::now() < acctDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(mgr.totalCachedBytes(), pBuf->maxMemoryBytes());
    // Verify NEW-2: RamStemManager called separator with includeOtherStem = false!
    EXPECT_GT(pMockRaw->skipOtherCallCount(), 0);

    mgr.detachTrack(pBuf);
    EXPECT_EQ(mgr.clearUnpinnedCache(), 1u);
    EXPECT_EQ(mgr.totalCachedBytes(), 0u);
    EXPECT_EQ(mgr.cachedTrackCount(), 0u);
}

// ============================================================================
// S2 + NEW-3: Automatic Idle ONNX Session Release & OS File Handle Closure
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, S2_New3_IdleSessionReleaseAndFileHandleClosed) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString wavPath = tmpDir.filePath(QStringLiteral("idle_lock_test.wav"));
    ASSERT_TRUE(writeStep10ToneWav(wavPath, 44100, 6000));

    auto pMock = std::make_unique<SessionTrackingMockSeparator>(4000, 1000, 0);
    auto* pMockRaw = pMock.get();
    RamStemManager mgr(std::move(pMock), 64 * 1024 * 1024);
    mgr.setIdleSessionReleaseMsForTest(80); // 80 ms idle timeout for fast test

    TrackPointer pTrack = Track::newTemporary(wavPath);
    RamStemTrackBuffer* pBuf = mgr.attachTrack(
            RamStemManager::makeTrackKey(pTrack),
            wavPath,
            pTrack,
            44100,
            6000,
            {},
            AiStemMode::TwoStem);
    ASSERT_NE(pBuf, nullptr);

    const auto finishDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < finishDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf->isComplete());
    EXPECT_EQ(pMockRaw->initCount(), 1);

    // Wait for idle timeout to trigger automatic releaseSession() (S2).
    const auto releaseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (mgr.hasActiveSeparatorSession() && std::chrono::steady_clock::now() < releaseDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_FALSE(mgr.hasActiveSeparatorSession());
    EXPECT_EQ(pMockRaw->releaseCount(), 1);

    // Verify NEW-3: WorkerAudioReader closed the audio file handle on idle, so
    // Windows allows renaming the WAV file while Mixxx is still running!
    const QString renamedPath = tmpDir.filePath(QStringLiteral("idle_lock_renamed.wav"));
    EXPECT_TRUE(QFile::rename(wavPath, renamedPath));

    // Verify transparent session re-initialization when a new track arrives!
    auto zeroReader = [](SINT ws, SINT we, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(we - ws) * 2, 0.1f);
        return true;
    };
    RamStemTrackBuffer* pBuf2 = mgr.attachTrack(
            QStringLiteral("second_track"), QString(), TrackPointer(), 44100, 6000, zeroReader, AiStemMode::TwoStem);
    ASSERT_NE(pBuf2, nullptr);
    const auto resumeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!pBuf2->isComplete() && std::chrono::steady_clock::now() < resumeDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf2->isComplete());
    EXPECT_EQ(pMockRaw->initCount(), 2);

    mgr.detachTrack(pBuf);
    mgr.detachTrack(pBuf2);
}

// ============================================================================
// S3: Span-Based ReadAheadManager Equivalence (Forward, Reverse, Cross-Chunk, Ramp)
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, S3_SpanReadAheadManagerBitExactForwardReverseAndCrossChunk) {
    constexpr SINT kTotalFrames = 12288;
    constexpr SINT kChunkFrames = 4096; // 3 chunks: [0..4096), [4096..8192), [8192..12288)
    const QString group = QStringLiteral("[Channel1_s3_test]");

    BenchCachingReader reader(group, kTotalFrames);
    BenchLoopControl loopCtrl(group);
    BenchCueControl cueCtrl(group);
    ReadAheadManager ram(&reader, &loopCtrl, &cueCtrl);

    RamStemTrackBuffer aiBuf(
            QStringLiteral("s3_4s"), 44100, kTotalFrames, kChunkFrames, 0, AiStemMode::FourStem);
    // Commit chunk 0 and chunk 2, leave chunk 1 Empty to test Ready <-> Empty boundaries!
    for (SINT c : {SINT(0), SINT(2)}) {
        SINT cs = 0, ce = 0;
        aiBuf.chunkFrameRange(c, &cs, &ce);
        const SINT len = ce - cs;
        std::vector<float> d(static_cast<std::size_t>(len) * 2);
        std::vector<float> b(static_cast<std::size_t>(len) * 2);
        std::vector<float> v(static_cast<std::size_t>(len) * 2);
        for (SINT f = 0; f < len; ++f) {
            const float mL = reader.pcm()[static_cast<std::size_t>(cs + f) * 2];
            const float mR = reader.pcm()[static_cast<std::size_t>(cs + f) * 2 + 1];
            d[static_cast<std::size_t>(f) * 2] = mL * 0.20f;
            d[static_cast<std::size_t>(f) * 2 + 1] = mR * 0.20f;
            b[static_cast<std::size_t>(f) * 2] = mL * 0.30f;
            b[static_cast<std::size_t>(f) * 2 + 1] = mR * 0.30f;
            v[static_cast<std::size_t>(f) * 2] = mL * 0.15f;
            v[static_cast<std::size_t>(f) * 2 + 1] = mR * 0.15f;
        }
        ASSERT_TRUE(aiBuf.tryClaimChunk(c));
        ASSERT_TRUE(aiBuf.commitFourStemsChunk(c, d.data(), b.data(), v.data(), cs, len));
    }

    ram.setAiStemBuffer(nullptr, &aiBuf, 44100);
    ram.setAiStemEnabled(true);
    const auto ch8 = mixxx::audio::ChannelCount::fromInt(8);

    // 1. Forward steady-state in chunk 0 (ramp up to alpha=1.0 then verify exact stem levels)
    std::vector<CSAMPLE> block(1024 * 8, 0.0f);
    ram.notifySeek(0.0);
    ASSERT_EQ(ram.getNextSamples(1.0, block.data(), 1024 * 8, ch8), 1024 * 8);
    EXPECT_FLOAT_EQ(ram.aiMixAlpha(), 1.0f);
    for (SINT f = 0; f < 1024; ++f) {
        const float mixL = reader.pcm()[static_cast<std::size_t>(f) * 2];
        const float mixR = reader.pcm()[static_cast<std::size_t>(f) * 2 + 1];
        const float sumL = block[f * 8 + 0] + block[f * 8 + 2] + block[f * 8 + 4] + block[f * 8 + 6];
        const float sumR = block[f * 8 + 1] + block[f * 8 + 3] + block[f * 8 + 5] + block[f * 8 + 7];
        EXPECT_NEAR(sumL, mixL, 1e-6f);
        EXPECT_NEAR(sumR, mixR, 1e-6f);
    }

    // 2. Forward crossing chunk 0 (Ready) -> chunk 1 (Empty): frames 3800..4824
    ram.notifySeek(static_cast<double>(3800 * 8));
    ASSERT_EQ(ram.getNextSamples(1.0, block.data(), 1024 * 8, ch8), 1024 * 8);
    for (SINT f = 0; f < 1024; ++f) {
        const SINT src = 3800 + f;
        const float mixL = reader.pcm()[static_cast<std::size_t>(src) * 2];
        const float mixR = reader.pcm()[static_cast<std::size_t>(src) * 2 + 1];
        const float sumL = block[f * 8 + 0] + block[f * 8 + 2] + block[f * 8 + 4] + block[f * 8 + 6];
        const float sumR = block[f * 8 + 1] + block[f * 8 + 3] + block[f * 8 + 5] + block[f * 8 + 7];
        EXPECT_NEAR(sumL, mixL, 1e-6f);
        EXPECT_NEAR(sumR, mixR, 1e-6f);
    }
    EXPECT_FLOAT_EQ(ram.aiMixAlpha(), 0.0f);

    // 3. Reverse playback inside chunk 2 -> crossing into chunk 1 (Empty): start at 8700, read 1024 reverse
    // First warm up alpha = 1.0 inside chunk 2
    ram.notifySeek(static_cast<double>(9500 * 8));
    ASSERT_EQ(ram.getNextSamples(-1.0, block.data(), 1024 * 8, ch8), 1024 * 8);
    EXPECT_FLOAT_EQ(ram.aiMixAlpha(), 1.0f);
    // Verify reverse frame alignment against scalar readFourStemsFrame!
    for (SINT f = 600; f < 1024; ++f) {
        const SINT src = 9500 - 1 - f;
        float dbv[6] = {};
        ASSERT_TRUE(aiBuf.readFourStemsFrame(src, dbv));
        EXPECT_NEAR(block[f * 8 + 0], dbv[0], 1e-6f);
        EXPECT_NEAR(block[f * 8 + 2], dbv[2], 1e-6f);
        EXPECT_NEAR(block[f * 8 + 6], dbv[4], 1e-6f);
        const float mixL = reader.pcm()[static_cast<std::size_t>(src) * 2];
        const float sumL = block[f * 8 + 0] + block[f * 8 + 2] + block[f * 8 + 4] + block[f * 8 + 6];
        EXPECT_NEAR(sumL, mixL, 1e-6f);
    }

    // Now reverse across boundary 8192 -> chunk 1 (Empty)
    ram.notifySeek(static_cast<double>(8500 * 8));
    ASSERT_EQ(ram.getNextSamples(-1.0, block.data(), 1024 * 8, ch8), 1024 * 8);
    for (SINT f = 0; f < 1024; ++f) {
        const SINT src = 8500 - 1 - f;
        const float mixL = reader.pcm()[static_cast<std::size_t>(src) * 2];
        const float mixR = reader.pcm()[static_cast<std::size_t>(src) * 2 + 1];
        const float sumL = block[f * 8 + 0] + block[f * 8 + 2] + block[f * 8 + 4] + block[f * 8 + 6];
        const float sumR = block[f * 8 + 1] + block[f * 8 + 3] + block[f * 8 + 5] + block[f * 8 + 7];
        EXPECT_NEAR(sumL, mixL, 1e-6f);
        EXPECT_NEAR(sumR, mixR, 1e-6f);
    }
    EXPECT_FLOAT_EQ(ram.aiMixAlpha(), 0.0f);
}

// ============================================================================
// NEW-1 + S4 + S6(INT8 discovery) + S5 Broadcaster
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, New1_S4_S5_S6_LockFreeAvailabilityScratchResampleAndInt8Discovery) {
    // 1. S6 optional INT8 model discovery
    QTemporaryDir modelDir;
    ASSERT_TRUE(modelDir.isValid());
    const QString int8FourStem = modelDir.filePath(QStringLiteral("htdemucs_int8.onnx"));
    {
        QFile f(int8FourStem);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("stub_onnx_bytes");
    }
    EXPECT_EQ(
            QFileInfo(OnnxDrumsSeparator::findFourStemModelFile({modelDir.path()})).fileName(),
            QStringLiteral("htdemucs_int8.onnx"));

    // 2. NEW-1: lock-free isModelAvailable() / supportsFourStem() concurrent with rescanModels()
    OnnxDrumsSeparator sep(QStringList{modelDir.path()}, BackendPreference::Cpu);
    std::atomic<bool> stopReader{false};
    std::thread rtReader([&]() {
        while (!stopReader.load(std::memory_order_acquire)) {
            (void)sep.isModelAvailable();
            (void)sep.supportsFourStem();
        }
    });
    for (int i = 0; i < 30; ++i) {
        sep.rescanModels((i & 1) ? QStringList{} : QStringList{modelDir.path()});
    }
    stopReader.store(true, std::memory_order_release);
    rtReader.join();
    sep.rescanModels({modelDir.path()});
#ifdef __GROOVE_AI_STEMS__
    EXPECT_TRUE(sep.isModelAvailable());
    EXPECT_TRUE(sep.supportsFourStem());
#endif

    // 3. S4: resampleStereoZeroPhaseInto with reused scratch buffers matches static reference bit-exact
    std::vector<float> padScratch, rawOutScratch, outScratch;
    for (SINT srcFrames : {SINT(4800), SINT(7321), SINT(12000)}) {
        const SINT dstFrames = static_cast<SINT>(std::llround(static_cast<double>(srcFrames) * 44100.0 / 48000.0));
        std::vector<float> src(static_cast<std::size_t>(srcFrames) * 2);
        for (SINT i = 0; i < srcFrames; ++i) {
            const float v = static_cast<float>(std::sin(0.05 * static_cast<double>(i))) * 0.7f;
            src[static_cast<std::size_t>(i) * 2] = v;
            src[static_cast<std::size_t>(i) * 2 + 1] = -v;
        }
        const auto ref = OnnxDrumsSeparator::resampleStereoZeroPhase(
                src.data(), srcFrames, 48000, 44100, dstFrames);
        ASSERT_TRUE(OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
                src.data(), srcFrames, 48000, 44100, dstFrames,
                &outScratch, &padScratch, &rawOutScratch));
        ASSERT_EQ(outScratch.size(), ref.size());
        for (std::size_t k = 0; k < ref.size(); ++k) {
            EXPECT_FLOAT_EQ(outScratch[k], ref[k]);
        }
    }

    // 4. S5: StemCacheChangedBroadcaster signal delivery
    auto* pBroadcaster = StemCacheChangedBroadcaster::ensureInstance();
    ASSERT_NE(pBroadcaster, nullptr);
    QSignalSpy spy(pBroadcaster, &StemCacheChangedBroadcaster::diskStemCacheChanged);
    emit pBroadcaster->diskStemCacheChanged();
    EXPECT_EQ(spy.count(), 1);
}

// ============================================================================
// U1–U6 End-to-End UX + LateNight Classic & PaleMoon Visual Verification
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, U1ToU6_SmartSoloCaptureMarkerSlotManagerPrefsOverviewAndScreenshots) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString customLoopWav = tmpDir.filePath(QStringLiteral("breakbeat_134bpm_8beats.wav"));
    ASSERT_TRUE(writeStep10ToneWav(customLoopWav, 44100, 44100 * 2));

    // --- U1: Smart Solo / Un-Solo in 4S and 2S ---
    const QString deck1 = QStringLiteral("[Channel1]");
    const QString gg1 = QStringLiteral("[Channel1_groove]");
    ControlObject::getControl(ConfigKey(deck1, QStringLiteral("stem_count")))->forceSet(4.0);
    for (int s = 1; s <= 4; ++s) {
        ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem%1]").arg(s), QStringLiteral("mute")), 0.0);
    }
    // Right-click Stem 4 (Vocals) -> Solo Vocals (Stems 1,2,3 muted; Stem 4 unmuted)
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("solo_toggle")), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute"))), 0.0);

    // Right-click Stem 4 again -> Un-Solo (all 4 unmuted)
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("solo_toggle")), 1.0);
    for (int s = 1; s <= 4; ++s) {
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem%1]").arg(s), QStringLiteral("mute"))), 0.0);
    }

    // Verify 2S mode respects active stem_count = 2
    ControlObject::getControl(ConfigKey(deck1, QStringLiteral("stem_count")))->forceSet(2.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("solo_toggle")), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute"))), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("solo_toggle")), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute"))), 0.0);
    ControlObject::getControl(ConfigKey(deck1, QStringLiteral("stem_count")))->forceSet(4.0);

    // --- U2: Capture Target Slot Display (1..8) ---
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_capture_target_slot")), 3.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_target_display"))), 4.0);

    // --- U3 + NEW-6: Load custom WAV into Slot 5 (index 4), edit metadata, verify persistence ---
    ASSERT_TRUE(m_pPlayerManager->loadGrooveSlotFromFile(4, customLoopWav));
    EXPECT_EQ(
            config()->getValue<QString>(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("slot_4_file"))),
            QFileInfo(customLoopWav).absoluteFilePath());
    ASSERT_TRUE(m_pPlayerManager->updateGrooveSlotMetadata(4, QStringLiteral("Jungle Break"), 136.5, 8.0));
    const auto info4 = m_pPlayerManager->grooveBank()->slotInfo(4);
    EXPECT_EQ(info4.state, GrooveSlotState::Preset);
    EXPECT_EQ(info4.name, QStringLiteral("Jungle Break"));
    EXPECT_DOUBLE_EQ(info4.bpm, 136.5);
    EXPECT_DOUBLE_EQ(info4.numBeats, 8.0);

    // --- U4: Quick Toggle & Open Groove Preferences signal ---
    QSignalSpy prefSpy(m_pPlayerManager.get(), &PlayerManager::openGroovePreferencesRequested);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")))->forceSet(2.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_badge_click")), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_badge_click")), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 1.0);

    // Trigger open_groove_preferences CO -> signal emitted on queued connection
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("open_groove_preferences")), 1.0);
    QApplication::processEvents();
    EXPECT_GE(prefSpy.count(), 1);

    // --- U5: WGrooveBatchPill ETA formatting ---
    EXPECT_EQ(WGrooveBatchPill::formatEta(-1), QString());
    EXPECT_EQ(WGrooveBatchPill::formatEta(42), QStringLiteral("~42s"));
    EXPECT_EQ(WGrooveBatchPill::formatEta(95), QStringLiteral("~1m 35s"));

    // --- DlgPrefGroove UI verification (U3 Load/Edit/Clear + S2 Idle Release default) ---
    DlgPrefGroove prefDlg(nullptr, config(), m_pPlayerManager);
    prefDlg.resize(780, 920);
    prefDlg.show();
    QApplication::processEvents();
    auto* pIdleSpin = prefDlg.findChild<QSpinBox*>(QStringLiteral("grooveIdleReleaseSpin"));
    ASSERT_NE(pIdleSpin, nullptr);
    EXPECT_EQ(pIdleSpin->value(), RamStemManager::kDefaultIdleSessionReleaseSec);
    EXPECT_NE(prefDlg.findChild<QPushButton*>(QStringLiteral("grooveLoadSlotBtn_4")), nullptr);
    auto* pEditBtn4 = prefDlg.findChild<QPushButton*>(QStringLiteral("grooveEditSlotBtn_4"));
    ASSERT_NE(pEditBtn4, nullptr);
    EXPECT_TRUE(pEditBtn4->isEnabled());

    const QString shotDir = qEnvironmentVariable("MIXXX_STEP10_SCREENSHOT_DIR");
    if (!shotDir.isEmpty()) {
        QDir().mkpath(shotDir);
        QImage prefImg(prefDlg.size(), QImage::Format_ARGB32);
        prefImg.fill(QColor(0x22, 0x22, 0x24));
        prefDlg.render(&prefImg);
        EXPECT_TRUE(prefImg.save(shotDir + QStringLiteral("/step10_dlgprefgroove.png")));
    }

    // --- U6: WOverview DISK (emerald line) & SAV... (amber progress bar) ---
    TrackPointer pDummyTrack = Track::newTemporary(customLoopWav);
    WOverview overview(deck1, m_pPlayerManager.get(), config(), nullptr);
    overview.resize(420, 48);
    overview.initWithTrack(pDummyTrack);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_active")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached")))->forceSet(2.0); // DISK
    QApplication::processEvents();
    QImage ovDisk(overview.size(), QImage::Format_ARGB32);
    ovDisk.fill(QColor(0x16, 0x16, 0x18));
    overview.render(&ovDisk);
    // Bottom edge row must contain emerald pixels (G significantly > R)
    int emeraldCount = 0;
    for (int x = 10; x < ovDisk.width() - 10; x += 4) {
        const QColor c = ovDisk.pixelColor(x, ovDisk.height() - 1);
        if (c.green() > 140 && c.green() > c.red() + 60) {
            ++emeraldCount;
        }
    }
    EXPECT_GT(emeraldCount, 50);

    // Switch to SAV... at 55% -> left half amber, right half dim track background
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct")))->forceSet(55.0);
    QApplication::processEvents();
    QImage ovSav(overview.size(), QImage::Format_ARGB32);
    ovSav.fill(QColor(0x16, 0x16, 0x18));
    overview.render(&ovSav);
    const QColor leftBar = ovSav.pixelColor(ovSav.width() / 4, ovSav.height() - 2);
    const QColor rightBar = ovSav.pixelColor((ovSav.width() * 3) / 4, ovSav.height() - 2);
    EXPECT_GT(leftBar.red(), 160);
    EXPECT_GT(leftBar.green(), 100);
    EXPECT_LT(rightBar.red(), 140);

    if (!shotDir.isEmpty()) {
        EXPECT_TRUE(ovDisk.save(shotDir + QStringLiteral("/step10_woverview_disk.png")));
        EXPECT_TRUE(ovSav.save(shotDir + QStringLiteral("/step10_woverview_saving.png")));
    }

    // --- LateNight Classic & PaleMoon full parsing + widgets + screenshots ---
    ControlPushButton touchShift(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("touch_shift")));
    ControlPushButton showGroove(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_drum_swap")));
    showGroove.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showGroove.set(1.0);
    ControlPushButton showMaxLib(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_maximized_library")));
    showMaxLib.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showMaxLib.set(0.0);

    // Populate slot 0 (Preset) & slot 2 (Captured) alongside slot 4 (Jungle Break)
    auto pSlot0 = std::make_unique<GrooveSlot>();
    pSlot0->name = QStringLiteral("01_House_128bpm");
    pSlot0->bpm = 128.0;
    pSlot0->numBeats = 16.0;
    pSlot0->sampleRate = 44100.0;
    pSlot0->pcmStereo.assign(512 * 2, 0.1f);
    m_pPlayerManager->grooveBank()->setSlot(0, std::move(pSlot0));

    auto pSlot2 = std::make_unique<GrooveSlot>();
    pSlot2->name = QStringLiteral("Cap_Deck1");
    pSlot2->bpm = 126.0;
    pSlot2->numBeats = 16.0;
    pSlot2->sampleRate = 44100.0;
    pSlot2->isCaptured = true;
    pSlot2->pcmStereo.assign(512 * 2, 0.1f);
    m_pPlayerManager->grooveBank()->setSlot(2, std::move(pSlot2));

    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 4.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_capture_target_slot")), 2.0); // ->3
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")))->forceSet(6.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct")))->forceSet(100.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_mb")))->forceSet(64.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_disk_cache_tracks")))->forceSet(7.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_batch_queued")))->forceSet(3.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_batch_active")))->forceSet(1.0);

    struct ThemeSpec {
        QString name;
        QString key;
        QString qss;
        QColor bg;
    };
    const std::vector<ThemeSpec> themes = {
            {QStringLiteral("PaleMoon"), QStringLiteral("palemoon"), QStringLiteral("skins:LateNight/style_palemoon.qss"), QColor(0x1e, 0x1e, 0x20)},
            {QStringLiteral("Classic"), QStringLiteral("classic"), QStringLiteral("skins:LateNight/style_classic.qss"), QColor(0x1e, 0x1e, 0x1e)},
    };
    for (const auto& t : themes) {
        QTemporaryDir skinDir;
        ASSERT_TRUE(skinDir.isValid());
        const QString skinXml = QStringLiteral(
                "<!DOCTYPE skin>\n"
                "<skin>\n"
                "  <manifest><title>Step10_%1</title></manifest>\n"
                "  <Schemes><Scheme><Name>%1</Name><Style src=\"%2\"/></Scheme></Schemes>\n"
                "  <ObjectName>Mixxx</ObjectName>\n"
                "  <Style src=\"skins:LateNight/style.qss\"/>\n"
                "  <Layout>vertical</Layout>\n"
                "  <Children>\n"
                "    <SetVariable name=\"ChanNum\">1</SetVariable>\n"
                "    <SetVariable name=\"BtnScheme\">%3</SetVariable>\n"
                "    <SetVariable name=\"KnobScheme\">%3</SetVariable>\n"
                "    <SetVariable name=\"StyleScheme\">%3</SetVariable>\n"
                "    <SetVariable name=\"PotiMinAngle\">-130</SetVariable>\n"
                "    <SetVariable name=\"PotiMaxAngle\">130</SetVariable>\n"
                "    <Template src=\"skins:LateNight/toolbar.xml\"/>\n"
                "    <Template src=\"skins:LateNight/decks/groove_controls.xml\"/>\n"
                "  </Children>\n"
                "</skin>\n")
                                        .arg(t.name, t.qss, t.key);
        {
            QFile f(QDir(skinDir.path()).filePath(QStringLiteral("skin.xml")));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(skinXml.toUtf8());
        }
        config()->set(ConfigKey(QStringLiteral("[Config]"), QStringLiteral("Scheme")), ConfigValue(t.name));
        config()->set(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("Tooltips")), ConfigValue(1));

        KeyboardEventFilter keyboard(config(), QLocale::c());
        ControllerManager controllerManager(config());
        QSet<ControlObject*> skinCreatedControls;
        LegacySkinParser parser(config(),
                &skinCreatedControls,
                &keyboard,
                m_pPlayerManager.get(),
                &controllerManager,
                nullptr,
                nullptr,
                m_pEffectsManager.get(),
                nullptr);
        std::unique_ptr<QWidget> pRoot(parser.parseSkin(skinDir.path(), nullptr));
        ASSERT_NE(pRoot, nullptr);
        pRoot->resize(1280, 120);
        pRoot->show();
        QApplication::processEvents();

        auto* pCapTarget = pRoot->findChild<WNumber*>(QStringLiteral("GrooveCapTarget"));
        ASSERT_NE(pCapTarget, nullptr);
        EXPECT_EQ(pCapTarget->text(), QStringLiteral("S3"));

        auto* pSlotLabel = pRoot->findChild<WGrooveSlotLabel*>(QStringLiteral("GrooveSlotNameLabel"));
        ASSERT_NE(pSlotLabel, nullptr);
        EXPECT_TRUE(pSlotLabel->text().contains(QStringLiteral("S5")));
        EXPECT_TRUE(pSlotLabel->text().contains(QStringLiteral("Jungle")));

        const auto slotBtns = pRoot->findChildren<WGrooveSlotButton*>(QStringLiteral("GrooveSlotBtn"));
        ASSERT_EQ(slotBtns.size(), 8);
        // Slot 3 (idx 2) is capture target -> highlight == 1, NOT swap displayValue == 1 (NEW-5 fix!)
        EXPECT_EQ(slotBtns[2]->property("highlight").toInt(), 1);
        EXPECT_EQ(slotBtns[4]->property("highlight").toInt(), 0);
        // Dynamic tooltip on slot 5 (idx 4) mentions "Jungle Break" and "136.5 BPM"!
        EXPECT_TRUE(slotBtns[4]->toolTip().contains(QStringLiteral("Jungle Break")));
        EXPECT_TRUE(slotBtns[4]->toolTip().contains(QStringLiteral("136.5")));

        auto* pBatchPill = pRoot->findChild<WGrooveBatchPill*>(QStringLiteral("GrooveCacheBatchCancelBtn"));
        ASSERT_NE(pBatchPill, nullptr);

        if (!shotDir.isEmpty()) {
            auto* pStrip = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveStrip"));
            auto* pToolbar = pRoot->findChild<WWidgetGroup*>(QStringLiteral("ToolBar"));
            ASSERT_NE(pStrip, nullptr);
            ASSERT_NE(pToolbar, nullptr);

            pStrip->resize(600, 56);
            QApplication::processEvents();
            QImage imgFull(pStrip->size(), QImage::Format_ARGB32);
            imgFull.fill(t.bg);
            pStrip->render(&imgFull);
            EXPECT_TRUE(imgFull.save(shotDir + QStringLiteral("/step10_%1_strip_full.png").arg(t.key)));

            pStrip->resize(470, 56);
            QApplication::processEvents();
            QImage imgCompact(pStrip->size(), QImage::Format_ARGB32);
            imgCompact.fill(t.bg);
            pStrip->render(&imgCompact);
            EXPECT_TRUE(imgCompact.save(shotDir + QStringLiteral("/step10_%1_strip_compact.png").arg(t.key)));

            QImage imgToolbar(pToolbar->size(), QImage::Format_ARGB32);
            imgToolbar.fill(t.bg);
            pToolbar->render(&imgToolbar);
            EXPECT_TRUE(imgToolbar.save(shotDir + QStringLiteral("/step10_%1_toolbar.png").arg(t.key)));
        }
    }

    // Cleanup slot 4 config override
    m_pPlayerManager->clearGrooveSlot(4);
}

// ============================================================================
// Adversarial Regression Suite: S1 Double-Commit, S2 Live Idle Timeout Wakeup,
// S3 Reverse-to-Chunk-Start-0 (No Pointer Underflow UB), S5 Clean Singleton
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, Adversarial_S1_S2_S3_DoubleCommitLiveIdleAndReverseToZero) {
    // 1. S1 defensive double-commit guard: never overwrite Ready chunk or double-count RAM
    constexpr SINT kTotalFrames = 4096;
    constexpr SINT kChunkFrames = 2048;
    RamStemTrackBuffer buf(
            QStringLiteral("double_commit"), 44100, kTotalFrames, kChunkFrames, 0, AiStemMode::FourStem);
    std::vector<float> firstStem(static_cast<std::size_t>(kChunkFrames) * 2, 0.25f);
    std::vector<float> secondStem(static_cast<std::size_t>(kChunkFrames) * 2, 0.75f);
    ASSERT_TRUE(buf.tryClaimChunk(0));
    ASSERT_TRUE(buf.commitFourStemsChunk(
            0, firstStem.data(), firstStem.data(), firstStem.data(), 0, kChunkFrames));
    const std::size_t bytesAfterFirst = buf.memoryBytes();
    EXPECT_GT(bytesAfterFirst, 0u);
    EXPECT_FALSE(buf.commitFourStemsChunk(
            0, secondStem.data(), secondStem.data(), secondStem.data(), 0, kChunkFrames));
    EXPECT_EQ(buf.memoryBytes(), bytesAfterFirst);
    EXPECT_EQ(buf.chunkState(0), ChunkState::Ready);
    float dbv[6] = {};
    ASSERT_TRUE(buf.readFourStemsFrame(0, dbv));
    EXPECT_NEAR(dbv[0], 0.25f, 1e-3f);

    // 2. S3 reverse playback reaching exact frame 0 (chunkStart == 0) in 2S & 4S
    const QString group = QStringLiteral("[Channel1_adv_s3]");
    BenchCachingReader reader(group, kTotalFrames);
    BenchLoopControl loopCtrl(group);
    BenchCueControl cueCtrl(group);
    ReadAheadManager ram(&reader, &loopCtrl, &cueCtrl);
    ram.setAiStemBuffer(nullptr, &buf, 44100);
    ram.setAiStemEnabled(true);

    const auto ch8 = mixxx::audio::ChannelCount::fromInt(8);
    const auto ch4 = mixxx::audio::ChannelCount::fromInt(4);
    std::vector<CSAMPLE> out8(512 * 8, 0.0f);
    // Warm alpha = 1.0, then reverse across frames [511..0] hitting frame 0 on last iteration
    ram.notifySeek(static_cast<double>(1024 * 8));
    ASSERT_EQ(ram.getNextSamples(-1.0, out8.data(), 512 * 8, ch8), 512 * 8);
    EXPECT_FLOAT_EQ(ram.aiMixAlpha(), 1.0f);
    ram.notifySeek(static_cast<double>(512 * 8));
    ASSERT_EQ(ram.getNextSamples(-1.0, out8.data(), 512 * 8, ch8), 512 * 8);
    // Last sample in out8 (k = 511) corresponds to exact frame 0
    EXPECT_NEAR(out8[511 * 8 + 0], dbv[0], 1e-6f);
    EXPECT_NEAR(out8[511 * 8 + 2], dbv[2], 1e-6f);
    EXPECT_NEAR(out8[511 * 8 + 6], dbv[4], 1e-6f);
    EXPECT_NEAR(
            out8[511 * 8 + 0] + out8[511 * 8 + 2] + out8[511 * 8 + 4] + out8[511 * 8 + 6],
            reader.pcm()[0],
            1e-6f);

    // Same exact-frame-0 reverse check in 2S mode (4ch reading from 4S buffer)
    std::vector<CSAMPLE> out4(512 * 4, 0.0f);
    ram.notifySeek(static_cast<double>(512 * 4));
    ASSERT_EQ(ram.getNextSamples(-1.0, out4.data(), 512 * 4, ch4), 512 * 4);
    EXPECT_NEAR(out4[511 * 4 + 0], dbv[0], 1e-6f);
    EXPECT_NEAR(out4[511 * 4 + 0] + out4[511 * 4 + 2], reader.pcm()[0], 1e-6f);

    // 3. S2 live idle timeout change (0 -> 60 ms) while worker is ALREADY sleeping in m_cv.wait()
    auto pMock = std::make_unique<SessionTrackingMockSeparator>(4000, 1000, 0);
    auto* pMockRaw = pMock.get();
    RamStemManager mgr(std::move(pMock), 64 * 1024 * 1024);
    mgr.setIdleSessionReleaseMsForTest(0); // Disabled initially -> worker enters unbounded wait()
    auto zeroReader = [](SINT ws, SINT we, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(we - ws) * 2, 0.1f);
        return true;
    };
    RamStemTrackBuffer* pTrackBuf = mgr.attachTrack(
            QStringLiteral("live_idle_test"), QString(), TrackPointer(), 44100, 6000, zeroReader, AiStemMode::TwoStem);
    ASSERT_NE(pTrackBuf, nullptr);
    const auto sepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!pTrackBuf->isComplete() && std::chrono::steady_clock::now() < sepDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pTrackBuf->isComplete());
    // Let worker enter unbounded idle wait() and verify session stays loaded while disabled
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_TRUE(mgr.hasActiveSeparatorSession());

    // Now enable idle timeout live (0 -> 60 ms) with NO new tracks arriving: worker MUST wake & release!
    mgr.setIdleSessionReleaseMsForTest(60);
    const auto relDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (mgr.hasActiveSeparatorSession() && std::chrono::steady_clock::now() < relDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_FALSE(mgr.hasActiveSeparatorSession());
    EXPECT_EQ(pMockRaw->releaseCount(), 1);
    mgr.detachTrack(pTrackBuf);
}

// ============================================================================
// Adversarial UI Regression Suite:
// - U1 real mouse Right-Click Solo + single Left-Click Unmute on LateNight stem_channel.xml
// - U3 persisted captured_slot_X.wav does NOT overwrite newly loaded custom loop on reload
// - U3 WGrooveSlotButton real Drag & Drop + GrooveBank destructor thread-pool join
// - U4 real click on GrooveAiBadge in DISK/NO AI states + real toolbar GrooveCachePrefOverlay click
// - U6 WOverview AI OFF hides emerald DISK line on non-shadow tracks
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, Adversarial_U1_U3_U4_U6_RealUiClicksCaptureReloadDropAndOverview) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString customWav = tmpDir.filePath(QStringLiteral("custom_dnb_172bpm_8beats.wav"));
    ASSERT_TRUE(writeStep10ToneWav(customWav, 44100, 44100 * 2));

    auto clickWidget = [](QWidget* pWidget, Qt::MouseButton btn) {
        const QPointF center = QRectF(pWidget->rect()).center();
        const QPointF globalPos = pWidget->mapToGlobal(center.toPoint());
        QMouseEvent press(QEvent::MouseButtonPress, center, globalPos, btn, btn, Qt::NoModifier);
        QApplication::sendEvent(pWidget, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, center, globalPos, btn, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(pWidget, &release);
        QApplication::processEvents();
    };

    const QString deck1 = QStringLiteral("[Channel1]");
    const QString gg1 = QStringLiteral("[Channel1_groove]");
    ControlObject::getControl(ConfigKey(deck1, QStringLiteral("stem_count")))->forceSet(4.0);
    for (int s = 1; s <= 4; ++s) {
        ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem%1]").arg(s), QStringLiteral("mute")), 0.0);
    }

    // Parse a skin containing LateNight toolbar + groove_controls + all 4 stem_channel rows
    ControlPushButton touchShift(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("touch_shift")));
    ControlPushButton showGroove(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_drum_swap")));
    showGroove.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showGroove.set(1.0);
    ControlPushButton showMaxLib(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_maximized_library")));
    showMaxLib.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showMaxLib.set(0.0);

    QTemporaryDir skinDir;
    ASSERT_TRUE(skinDir.isValid());
    const QString skinXml = QStringLiteral(
            "<!DOCTYPE skin>\n"
            "<skin>\n"
            "  <manifest><title>Step10_Adversarial</title></manifest>\n"
            "  <Schemes><Scheme><Name>PaleMoon</Name><Style src=\"skins:LateNight/style_palemoon.qss\"/></Scheme></Schemes>\n"
            "  <ObjectName>Mixxx</ObjectName>\n"
            "  <Style src=\"skins:LateNight/style.qss\"/>\n"
            "  <Layout>vertical</Layout>\n"
            "  <Children>\n"
            "    <SetVariable name=\"ChanNum\">1</SetVariable>\n"
            "    <SetVariable name=\"Group\">[Channel1]</SetVariable>\n"
            "    <SetVariable name=\"BtnScheme\">palemoon</SetVariable>\n"
            "    <SetVariable name=\"BtnType\">embedded</SetVariable>\n"
            "    <SetVariable name=\"KnobScheme\">palemoon</SetVariable>\n"
            "    <SetVariable name=\"KnobIndicator\">regular</SetVariable>\n"
            "    <SetVariable name=\"KnobColorQuickEffect\">green</SetVariable>\n"
            "    <SetVariable name=\"ArcRadiusSmall\">10</SetVariable>\n"
            "    <SetVariable name=\"ArcColorGain\">#ff8800</SetVariable>\n"
            "    <SetVariable name=\"ArcColorFx12Quick\">#00cc66</SetVariable>\n"
            "    <SetVariable name=\"ArcThickness\">2</SetVariable>\n"
            "    <SetVariable name=\"ArcRoundCaps\">true</SetVariable>\n"
            "    <SetVariable name=\"StyleScheme\">palemoon</SetVariable>\n"
            "    <SetVariable name=\"PotiMinAngle\">-130</SetVariable>\n"
            "    <SetVariable name=\"PotiMaxAngle\">130</SetVariable>\n"
            "    <Template src=\"skins:LateNight/toolbar.xml\"/>\n"
            "    <Template src=\"skins:LateNight/decks/groove_controls.xml\"/>\n"
            "    <Template src=\"skins:LateNight/stem_channel.xml\"><SetVariable name=\"StemNum\">1</SetVariable></Template>\n"
            "    <Template src=\"skins:LateNight/stem_channel.xml\"><SetVariable name=\"StemNum\">2</SetVariable></Template>\n"
            "    <Template src=\"skins:LateNight/stem_channel.xml\"><SetVariable name=\"StemNum\">3</SetVariable></Template>\n"
            "    <Template src=\"skins:LateNight/stem_channel.xml\"><SetVariable name=\"StemNum\">4</SetVariable></Template>\n"
            "  </Children>\n"
            "</skin>\n");
    {
        QFile f(QDir(skinDir.path()).filePath(QStringLiteral("skin.xml")));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(skinXml.toUtf8());
    }
    config()->set(ConfigKey(QStringLiteral("[Config]"), QStringLiteral("Scheme")), ConfigValue(QStringLiteral("PaleMoon")));
    config()->set(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("Tooltips")), ConfigValue(1));

    KeyboardEventFilter keyboard(config(), QLocale::c());
    ControllerManager controllerManager(config());
    QSet<ControlObject*> skinCreatedControls;
    LegacySkinParser parser(config(),
            &skinCreatedControls,
            &keyboard,
            m_pPlayerManager.get(),
            &controllerManager,
            nullptr,
            nullptr,
            m_pEffectsManager.get(),
            nullptr);
    std::unique_ptr<QWidget> pRoot(parser.parseSkin(skinDir.path(), nullptr));
    ASSERT_NE(pRoot, nullptr);
    pRoot->resize(1280, 320);
    pRoot->show();
    QApplication::processEvents();

    // --- U1 REAL UI CLICK TEST: Right-click Solo -> single Left-click Unmute (no mute_toggle desync!) ---
    const auto muteBtns = pRoot->findChildren<WPushButton*>(QStringLiteral("StemMuteButton"));
    ASSERT_EQ(muteBtns.size(), 4);

    // Right-click Stem 4 (Vocals) -> Solo Vocals
    clickWidget(muteBtns[3], Qt::RightButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute"))), 0.0);

    // SINGLE Left-click on muted Stem 1 MUST immediately unmute it (regression test for mute_toggle desync!)
    clickWidget(muteBtns[0], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute"))), 0.0);

    // Right-click Stem 4 again -> re-solo Vocals; right-click Stem 4 again -> un-solo all 4
    clickWidget(muteBtns[3], Qt::RightButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute"))), 1.0);
    clickWidget(muteBtns[3], Qt::RightButton);
    for (int s = 1; s <= 4; ++s) {
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem%1]").arg(s), QStringLiteral("mute"))), 0.0);
    }

    // --- U4 REAL UI CLICK TEST: DISK (6) & NO AI (4) open Preferences without silently disabling AI ---
    QSignalSpy prefSpy(m_pPlayerManager.get(), &PlayerManager::openGroovePreferencesRequested);
    auto* pAiBadge = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiBadge"));
    ASSERT_NE(pAiBadge, nullptr);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 1.0);

    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")))->forceSet(6.0); // DISK
    clickWidget(pAiBadge, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 1.0);
    EXPECT_EQ(prefSpy.count(), 1);

    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")))->forceSet(4.0); // NO AI
    clickWidget(pAiBadge, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 1.0);
    EXPECT_EQ(prefSpy.count(), 2);

    // Toolbar GrooveCachePrefOverlay click opens Preferences on EVERY click (1st and 2nd!)
    const auto prefOverlays = pRoot->findChildren<WPushButton*>(QStringLiteral("GrooveCachePrefOverlay"));
    ASSERT_GE(prefOverlays.size(), 2);
    clickWidget(prefOverlays[0], Qt::LeftButton);
    EXPECT_EQ(prefSpy.count(), 3);
    clickWidget(prefOverlays[0], Qt::LeftButton);
    EXPECT_EQ(prefSpy.count(), 4);

    // --- U3 REAL DRAG & DROP TEST onto WGrooveSlotButton (Slot 6 / idx 5) ---
    const auto slotBtns = pRoot->findChildren<WGrooveSlotButton*>(QStringLiteral("GrooveSlotBtn"));
    ASSERT_EQ(slotBtns.size(), 8);
    {
        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(customWav)});
        QDragEnterEvent dragEnter(QPoint(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(slotBtns[5], &dragEnter);
        EXPECT_TRUE(dragEnter.isAccepted());

        QDropEvent dropEv(QPointF(4, 4), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(slotBtns[5], &dropEv);
        EXPECT_TRUE(dropEv.isAccepted());
        ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(5000));
        QApplication::processEvents();
        EXPECT_EQ(m_pPlayerManager->grooveBank()->slotInfo(5).state, GrooveSlotState::Preset);
        EXPECT_TRUE(slotBtns[5]->toolTip().contains(QStringLiteral("172.0")));
    }

    // --- U3 PERSISTED CAPTURED LOOP OVERWRITE REGRESSION + RELOAD ---
    const QString grooveDir = tmpDir.filePath(QStringLiteral("groove_loops_adv"));
    const QString capturedDir = grooveDir + QStringLiteral("/captured");
    config()->set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("groove_loops_dir")),
            ConfigValue(grooveDir));
    config()->set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("persist_captured_loops")),
            ConfigValue(1));
    m_pPlayerManager->grooveBank()->configureCapturedPersistence(true, capturedDir);

    // Persist an older captured loop in Slot 2
    GrooveSlot oldCap;
    oldCap.name = QStringLiteral("Old_Captured_Loop");
    oldCap.bpm = 120.0;
    oldCap.numBeats = 8.0;
    oldCap.sampleRate = 44100.0;
    oldCap.isCaptured = true;
    oldCap.pcmStereo.assign(1024 * 2, 0.2f);
    ASSERT_TRUE(GrooveBank::saveSlotToWavAndJson(2, oldCap, capturedDir));
    ASSERT_TRUE(QFileInfo::exists(capturedDir + QStringLiteral("/captured_slot_2.wav")));

    // User loads customWav into Slot 2 -> old captured_slot_2.wav MUST be removed!
    ASSERT_TRUE(m_pPlayerManager->loadGrooveSlotFromFile(2, customWav));
    EXPECT_FALSE(QFileInfo::exists(capturedDir + QStringLiteral("/captured_slot_2.wav")));

    // Reload groove bank asynchronously and wait for PresetLoaderTask to actually finish
    // before verifying Slot 2 keeps customWav (NOT oldCap!).
    const double revBeforeReload = ControlObject::get(
            ConfigKey(QStringLiteral("[GrooveBank]"), QStringLiteral("bank_revision")));
    m_pPlayerManager->reloadGrooveBank();
    ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(5000));
    EXPECT_GT(
            ControlObject::get(ConfigKey(
                    QStringLiteral("[GrooveBank]"), QStringLiteral("bank_revision"))),
            revBeforeReload);
    const auto reloadedInfo = m_pPlayerManager->grooveBank()->slotInfo(2);
    EXPECT_EQ(reloadedInfo.state, GrooveSlotState::Preset);
    EXPECT_DOUBLE_EQ(reloadedInfo.bpm, 172.0);

    // --- U3 GrooveBank destructor safety while async PresetLoaderTask is running ---
    {
        GrooveBank tempBank;
        tempBank.loadPresetsFromDirectoriesAsync({tmpDir.path()}, 44100.0, false);
        // Immediate destruction must join async task cleanly without UAF
    }

    // --- U6 WOverview AI OFF hides emerald DISK line on non-shadow track ---
    TrackPointer pDummyTrack = Track::newTemporary(customWav);
    WOverview overview(deck1, m_pPlayerManager.get(), config(), nullptr);
    overview.resize(420, 48);
    overview.initWithTrack(pDummyTrack);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_active")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(deck1, QStringLiteral("stem_count")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached")))->forceSet(2.0);
    QApplication::processEvents();
    QImage ovAiOff(overview.size(), QImage::Format_ARGB32);
    ovAiOff.fill(QColor(0x16, 0x16, 0x18));
    overview.render(&ovAiOff);
    int emeraldCountOff = 0;
    for (int x = 10; x < ovAiOff.width() - 10; x += 4) {
        const QColor c = ovAiOff.pixelColor(x, ovAiOff.height() - 1);
        if (c.green() > 140 && c.green() > c.red() + 60) {
            ++emeraldCountOff;
        }
    }
    EXPECT_EQ(emeraldCountOff, 0);

    // Cleanup slot overrides
    m_pPlayerManager->clearGrooveSlot(2);
    m_pPlayerManager->clearGrooveSlot(5);
}

// ============================================================================
// Second-Level Adversarial Regression Guards (B1–B6)
// ============================================================================
TEST_F(GrooveStep10PerfUxTest, Adversarial_B1ToB6_ReviewRegressionGuards) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    // --- B1: OnnxDrumsSeparator idle reconfigure cleanly resets backend under lock ---
    {
        OnnxDrumsSeparator sep(QStringList{}, BackendPreference::Cpu);
        sep.reconfigureBackend(BackendPreference::Auto, 2, true);
        EXPECT_EQ(sep.activeBackend(), ExecutionBackend::None);
        EXPECT_FALSE(sep.hasActiveSession());
    }

    // --- B2: Repeated live idle timeout changes (0 -> 25 ms) never lose CV wakeup ---
    {
        auto pMock = std::make_unique<SessionTrackingMockSeparator>(4000, 1000, 0);
        auto* pMockRaw = pMock.get();
        RamStemManager mgr(std::move(pMock), 64 * 1024 * 1024);
        auto zeroReader = [](SINT ws, SINT we, float* pOut) -> bool {
            std::fill(pOut, pOut + static_cast<std::size_t>(we - ws) * 2, 0.1f);
            return true;
        };
        for (int iter = 0; iter < 3; ++iter) {
            mgr.setIdleSessionReleaseMsForTest(0);
            RamStemTrackBuffer* pBuf = mgr.attachTrack(
                    QStringLiteral("b2_live_%1").arg(iter),
                    QString(),
                    TrackPointer(),
                    44100,
                    6000,
                    zeroReader,
                    AiStemMode::TwoStem);
            ASSERT_NE(pBuf, nullptr);
            const auto sepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (!pBuf->isComplete() && std::chrono::steady_clock::now() < sepDeadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            ASSERT_TRUE(pBuf->isComplete());
            mgr.setIdleSessionReleaseMsForTest(25);
            const auto relDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (mgr.hasActiveSeparatorSession() &&
                    std::chrono::steady_clock::now() < relDeadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            EXPECT_FALSE(mgr.hasActiveSeparatorSession());
            EXPECT_EQ(pMockRaw->releaseCount(), iter + 1);
            mgr.detachTrack(pBuf);
        }
    }

    // --- B3: Concurrent GrooveBank async preset load + GUI edits never leave stale slot_N_state ---
    {
        const QString presetDir = tmpDir.filePath(QStringLiteral("b3_presets"));
        ASSERT_TRUE(QDir().mkpath(presetDir));
        for (int i = 0; i < 4; ++i) {
            const QString wav = QDir(presetDir).filePath(
                    QStringLiteral("0%1_loop_128bpm_4beats.wav").arg(i + 1));
            ASSERT_TRUE(writeStep10ToneWav(wav, 44100, 4096));
        }
        const QString b3Group = QStringLiteral("[GrooveBank_B3Test]");
        GrooveBank bank(b3Group);
        for (int round = 0; round < 3; ++round) {
            bank.loadPresetsFromDirectoriesAsync({presetDir}, 44100.0, true);
            bank.clearSlot(0);
            auto pCustom = std::make_unique<GrooveSlot>();
            pCustom->name = QStringLiteral("Custom_B3");
            pCustom->bpm = 130.0;
            pCustom->numBeats = 4.0;
            pCustom->sampleRate = 44100.0;
            pCustom->isCaptured = true;
            pCustom->pcmStereo.assign(1024 * 2, 0.2f);
            bank.setSlot(1, std::move(pCustom));
            ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(5000));
            for (int i = 0; i < kNumGrooveSlots; ++i) {
                const double coVal = ControlObject::get(
                        ConfigKey(b3Group, QStringLiteral("slot_%1_state").arg(i)));
                EXPECT_DOUBLE_EQ(coVal, static_cast<double>(bank.slotInfo(i).state))
                        << "Desync on slot " << i << " round " << round;
            }
        }
    }

    // --- B4: Monotonic exportProgressPctForTrack() on SAVE from 2S (no 80% -> 0% backward jump) ---
    if (StemMp4Writer::isEncoderAvailable(StemAudioCodec::Aac)) {
        const QString storeDir = tmpDir.filePath(QStringLiteral("b4_stems"));
        const QString srcWav = tmpDir.filePath(QStringLiteral("b4_track.wav"));
        ASSERT_TRUE(writeStep10ToneWav(srcWav, 44100, 24000));

        PermanentStemStore store(storeDir, false, StemAudioCodec::Aac, 192, 0);
        auto pMock = std::make_unique<SessionTrackingMockSeparator>(4000, 1000, 10);
        RamStemManager mgr(std::move(pMock), 64 * 1024 * 1024);
        mgr.setPermanentStemStore(&store);

        TrackPointer pTrack = Track::newTemporary(srcWav);
        const QString tk = RamStemManager::makeTrackKey(pTrack);
        auto toneReader = [](SINT ws, SINT we, float* pOut) -> bool {
            const SINT n = we - ws;
            for (SINT i = 0; i < n; ++i) {
                const float s = 0.25f * static_cast<float>(std::sin(0.02 * static_cast<double>(ws + i)));
                pOut[static_cast<std::size_t>(i) * 2] = s;
                pOut[static_cast<std::size_t>(i) * 2 + 1] = -s;
            }
            return true;
        };

        RamStemTrackBuffer* pBuf2s = mgr.attachTrack(
                tk, srcWav, pTrack, 44100, 24000, toneReader, AiStemMode::TwoStem);
        ASSERT_NE(pBuf2s, nullptr);
        const auto sep2sDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!pBuf2s->isComplete() && std::chrono::steady_clock::now() < sep2sDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(pBuf2s->isComplete());

        ASSERT_TRUE(mgr.requestPermanentSave(tk, srcWav, pTrack, 44100, 24000, toneReader));
        int maxSeenPct = -1;
        bool sawPreparationPct = false;
        const auto saveDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (mgr.diskStateForTrack(tk) != DiskStemState::Saved &&
                std::chrono::steady_clock::now() < saveDeadline) {
            const int pct = mgr.exportProgressPctForTrack(tk);
            if (pct >= 0) {
                EXPECT_GE(pct, maxSeenPct)
                        << "Backward export progress jump detected: " << maxSeenPct << " -> " << pct;
                if (pct > 0 && pct <= 80) {
                    sawPreparationPct = true;
                }
                maxSeenPct = std::max(maxSeenPct, pct);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_EQ(mgr.diskStateForTrack(tk), DiskStemState::Saved);
        EXPECT_TRUE(sawPreparationPct);
        mgr.detachTrack(pBuf2s);
        mgr.setPermanentStemStore(nullptr);
    }

    // --- B5: PlayerManager disk refresh timer never creates StemCacheChangedBroadcaster without Library ---
    {
        if (StemCacheChangedBroadcaster::isCreated()) {
            StemCacheChangedBroadcaster::destroy();
        }
        ASSERT_FALSE(StemCacheChangedBroadcaster::isCreated());
        auto* pStore = m_pPlayerManager->permanentStemStoreForTest();
        ASSERT_NE(pStore, nullptr);
        const QString cacheDir = pStore->cacheDir();
        ASSERT_FALSE(cacheDir.isEmpty());
        ASSERT_TRUE(QDir().mkpath(cacheDir));
        {
            QFile staleTmp(QDir(cacheDir).filePath(QStringLiteral("b5_stale.tmp.1")));
            ASSERT_TRUE(staleTmp.open(QIODevice::WriteOnly));
            staleTmp.write("stale");
        }
        const uint64_t revBefore = m_pPlayerManager->diskStemIndexRevision();
        m_pPlayerManager->cleanupStaleAiDiskCache();
        EXPECT_GT(m_pPlayerManager->diskStemIndexRevision(), revBefore);
        const auto waitEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(550);
        while (std::chrono::steady_clock::now() < waitEnd) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        EXPECT_FALSE(StemCacheChangedBroadcaster::isCreated());
    }

    // --- B6: WPushButton PowerWindow hold-Left + Right latch never emits spurious RightUp on Push right CO ---
    {
        const QString b6Group = QStringLiteral("[TestB6]");
        ControlPushButton leftPw(ConfigKey(b6Group, QStringLiteral("left_pw")));
        leftPw.setButtonMode(mixxx::control::ButtonMode::PowerWindow);
        leftPw.set(0.0);

        ControlPushButton rightPush(ConfigKey(b6Group, QStringLiteral("right_push")));
        rightPush.setButtonMode(mixxx::control::ButtonMode::Push);
        rightPush.set(1.0);

        QTemporaryDir skinDir;
        ASSERT_TRUE(skinDir.isValid());
        const QString skinXml = QStringLiteral(
                "<!DOCTYPE skin>\n"
                "<skin>\n"
                "  <manifest><title>Step10_B6</title></manifest>\n"
                "  <ObjectName>Mixxx</ObjectName>\n"
                "  <Layout>horizontal</Layout>\n"
                "  <Children>\n"
                "    <PushButton>\n"
                "      <ObjectName>B6PowerWindowBtn</ObjectName>\n"
                "      <Size>24f,24f</Size>\n"
                "      <NumberStates>2</NumberStates>\n"
                "      <Connection>\n"
                "        <ConfigKey>[TestB6],left_pw</ConfigKey>\n"
                "        <ButtonState>LeftButton</ButtonState>\n"
                "      </Connection>\n"
                "      <Connection>\n"
                "        <ConfigKey>[TestB6],right_push</ConfigKey>\n"
                "        <ButtonState>RightButton</ButtonState>\n"
                "        <EmitOnPressAndRelease>true</EmitOnPressAndRelease>\n"
                "        <ConnectValueToWidget>false</ConnectValueToWidget>\n"
                "      </Connection>\n"
                "    </PushButton>\n"
                "  </Children>\n"
                "</skin>\n");
        {
            QFile f(QDir(skinDir.path()).filePath(QStringLiteral("skin.xml")));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(skinXml.toUtf8());
        }

        KeyboardEventFilter keyboard(config(), QLocale::c());
        ControllerManager controllerManager(config());
        QSet<ControlObject*> skinCreatedControls;
        LegacySkinParser parser(config(),
                &skinCreatedControls,
                &keyboard,
                m_pPlayerManager.get(),
                &controllerManager,
                nullptr,
                nullptr,
                m_pEffectsManager.get(),
                nullptr);
        std::unique_ptr<QWidget> pRoot(parser.parseSkin(skinDir.path(), nullptr));
        ASSERT_NE(pRoot, nullptr);
        auto* pBtn = pRoot->findChild<WPushButton*>(QStringLiteral("B6PowerWindowBtn"));
        ASSERT_NE(pBtn, nullptr);

        const QPointF center = QRectF(pBtn->rect()).center();
        const QPointF globalPos = pBtn->mapToGlobal(center.toPoint());

        // 1. Hold Left -> 2. Press Right (PowerWindow latch, RightDown suppressed)
        // -> 3. Release Left -> 4. Release Right (MUST NOT emit spurious RightUp(0.0)!)
        QMouseEvent lPress(QEvent::MouseButtonPress, center, globalPos, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(pBtn, &lPress);
        QMouseEvent rPressLatch(QEvent::MouseButtonPress, center, globalPos, Qt::RightButton, Qt::LeftButton | Qt::RightButton, Qt::NoModifier);
        QApplication::sendEvent(pBtn, &rPressLatch);
        QMouseEvent lRelease(QEvent::MouseButtonRelease, center, globalPos, Qt::LeftButton, Qt::RightButton, Qt::NoModifier);
        QApplication::sendEvent(pBtn, &lRelease);
        QMouseEvent rReleaseLatch(QEvent::MouseButtonRelease, center, globalPos, Qt::RightButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(pBtn, &rReleaseLatch);
        EXPECT_DOUBLE_EQ(rightPush.get(), 1.0);

        // 5. Standalone Right press + release MUST still work normally (1.0 -> 0.0 on release).
        QMouseEvent rPressSolo(QEvent::MouseButtonPress, center, globalPos, Qt::RightButton, Qt::RightButton, Qt::NoModifier);
        QApplication::sendEvent(pBtn, &rPressSolo);
        EXPECT_DOUBLE_EQ(rightPush.get(), 1.0);
        QMouseEvent rReleaseSolo(QEvent::MouseButtonRelease, center, globalPos, Qt::RightButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(pBtn, &rReleaseSolo);
        EXPECT_DOUBLE_EQ(rightPush.get(), 0.0);
    }
}

