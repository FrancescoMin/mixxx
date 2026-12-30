#include <gtest/gtest.h>

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QDomDocument>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QMenu>
#include <QMimeData>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QUrl>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "control/controlobject.h"
#include "effects/effectsmanager.h"
#include "engine/enginemixer.h"
#include "engine/groove/ai/drumsseparator.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/ai/stemmp4writer.h"
#include "engine/groove/groovebank.h"
#include "library/basetrackcache.h"
#include "library/dao/trackschema.h"
#include "library/dateformatbroadcaster.h"
#include "library/librarytablemodel.h"
#include "mixer/playermanager.h"
#include "skin/legacy/skincontext.h"
#include "soundio/soundmanager.h"
#include "test/librarytest.h"
#include "test/mixxxtest.h"
#include "test/soundsourceproviderregistration.h"
#include "track/cue.h"
#include "track/steminfoimporter.h"
#include "track/track.h"
#include "util/time.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wgroovebatchpill.h"
#include "widget/wgrooveslotbutton.h"

namespace {

using namespace mixxx::groove;
using namespace mixxx::groove::ai;

bool writeStep11Wav(
        const QString& path,
        int sampleRate,
        int numFrames,
        float amplitude = 0.4f,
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
                static_cast<char>((v >> 24) & 0xFF)};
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
        const auto q = static_cast<int16_t>(std::lround(std::clamp(s, -1.0f, 1.0f) * 32767.0f));
        pcm[static_cast<std::size_t>(i) * 2] = q;
        pcm[static_cast<std::size_t>(i) * 2 + 1] = q;
    }
    f.write(reinterpret_cast<const char*>(pcm.data()),
            static_cast<qint64>(pcm.size() * sizeof(int16_t)));
    f.close();
    return true;
}

/// Deterministic mock separator that can record inferred chunk indices and
/// optionally gate inference for testing batch pause/resume.
class RecordingMockSeparator final : public IDrumsSeparator {
  public:
    RecordingMockSeparator(SINT segFrames, SINT ovlFrames, int sleepMs = 0)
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
    int modelSampleRate() const noexcept override {
        return 44100;
    }
    SINT modelSegmentFrames() const noexcept override {
        return m_segFrames;
    }
    SINT modelOverlapFrames() const noexcept override {
        return m_ovlFrames;
    }

    int callCount() const noexcept {
        return m_calls.load(std::memory_order_acquire);
    }

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            const std::atomic<bool>& cancelFlag) override {
        return separateWindow(
                pMixStereo, numFrames, inputSampleRate, AiStemMode::TwoStem, cancelFlag, true);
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
        m_calls.fetch_add(1, std::memory_order_acq_rel);
        if (m_sleepMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(m_sleepMs));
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
                res.drumsStereo[i] = pMixStereo ? (pMixStereo[i] * 0.25f) : 0.1f;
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
                    dst[i] = pMixStereo ? (pMixStereo[i] * gain) : 0.05f;
                }
            }
        }
        return res;
    }

  private:
    SINT m_segFrames;
    SINT m_ovlFrames;
    int m_sleepMs;
    std::atomic<int> m_calls{0};
};

} // namespace

class GrooveStep11OptUxTest : public MixxxTest, SoundSourceProviderRegistration {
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
// OPT-1: Hotcue-aware chunk priority (Pass 1.5 strictly after [playhead, +1]
// and strictly before linear non-hotcue chunks)
// ============================================================================
TEST_F(GrooveStep11OptUxTest, Opt1_HotcueChunkPriorityPass1Point5) {
    constexpr SINT kChunkFrames = 4096;
    constexpr SINT kTotalFrames = kChunkFrames * 8; // 8 chunks [0..7]

    auto pSep = std::make_unique<RecordingMockSeparator>(kChunkFrames, 0, 0);
    RamStemManager mgr(std::move(pSep), 64ULL * 1024 * 1024);

    TrackPointer pTrack = Track::newTemporary(QStringLiteral("/fake/hotcue_prio.wav"));
    ASSERT_NE(pTrack, nullptr);

    // Hotcue #1 (idx 0) at chunk 6, Hotcue #2 (idx 1) at chunk 4.
    CuePointer pHc1 = pTrack->createAndAddCue(
            mixxx::CueType::HotCue,
            0,
            mixxx::audio::FramePos(static_cast<double>(kChunkFrames * 6 + 500)),
            mixxx::audio::kInvalidFramePos);
    CuePointer pHc2 = pTrack->createAndAddCue(
            mixxx::CueType::HotCue,
            1,
            mixxx::audio::FramePos(static_cast<double>(kChunkFrames * 4 + 250)),
            mixxx::audio::kInvalidFramePos);
    ASSERT_NE(pHc1, nullptr);
    ASSERT_NE(pHc2, nullptr);

    std::mutex orderMtx;
    std::vector<SINT> readOrder;
    auto customReader = [&](SINT winStart, SINT winEnd, float* pOut) -> bool {
        const SINT cIdx = winStart / kChunkFrames;
        {
            std::lock_guard<std::mutex> lk(orderMtx);
            readOrder.push_back(cIdx);
        }
        const SINT frames = winEnd - winStart;
        std::fill(pOut, pOut + static_cast<std::size_t>(frames) * 2, 0.2f);
        return true;
    };

    RamStemTrackBuffer* pBuf = mgr.attachTrack(
            QStringLiteral("track_hotcue_prio"),
            QStringLiteral("/fake/hotcue_prio.wav"),
            pTrack,
            44100,
            kTotalFrames,
            customReader,
            AiStemMode::TwoStem);
    ASSERT_NE(pBuf, nullptr);

    // Wait for all 8 chunks to complete.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf->isComplete());
    EXPECT_EQ(pBuf->readyChunkCount(), 8);

    std::vector<SINT> observed;
    {
        std::lock_guard<std::mutex> lk(orderMtx);
        observed = readOrder;
    }
    ASSERT_EQ(observed.size(), 8u);
    // Pass 1: playhead chunk (0) and lookahead chunk (1)
    EXPECT_EQ(observed[0], 0);
    EXPECT_EQ(observed[1], 1);
    // Pass 1.5: Hotcue 0 (chunk 6) then Hotcue 1 (chunk 4)
    EXPECT_EQ(observed[2], 6);
    EXPECT_EQ(observed[3], 4);
    // Pass 2: remaining linear chunks [2, 3, 5, 7]
    EXPECT_EQ(observed[4], 2);
    EXPECT_EQ(observed[5], 3);
    EXPECT_EQ(observed[6], 5);
    EXPECT_EQ(observed[7], 7);

    mgr.detachTrack(pBuf);
}

// ============================================================================
// OPT-2 & OPT-3: Reusable SwrContext bit-exact equivalence + GPU-aware DirectML
// ============================================================================
TEST_F(GrooveStep11OptUxTest, Opt2_Opt3_ReusableSwrContextBitExactAndGpuAwareDirectMl) {
    // --- OPT-3: GPU-aware DirectML session policy ---
    {
        HardwareAiProfile intelIgpu;
        intelIgpu.isIntegratedGpu = true;
        intelIgpu.gpuDedicatedVramMb = 128;
        EXPECT_TRUE(OnnxDrumsSeparator::shouldUseConservativeDirectMlOptions(intelIgpu));

        HardwareAiProfile lowVramDgpu;
        lowVramDgpu.isIntegratedGpu = false;
        lowVramDgpu.gpuDedicatedVramMb = 2048;
        EXPECT_TRUE(OnnxDrumsSeparator::shouldUseConservativeDirectMlOptions(lowVramDgpu));

        HardwareAiProfile rtxDgpu;
        rtxDgpu.isIntegratedGpu = false;
        rtxDgpu.gpuDedicatedVramMb = 8192;
        EXPECT_FALSE(OnnxDrumsSeparator::shouldUseConservativeDirectMlOptions(rtxDgpu));
    }

    // --- OPT-2: ReusableSwrContext produces bit-exact results across repeated chunks ---
    constexpr SINT kFrames48k = 8192;
    const SINT kFrames44k = static_cast<SINT>(std::llround(kFrames48k * 44100.0 / 48000.0));

    OnnxDrumsSeparator::ReusableSwrContext swrReusable;
    std::vector<float> padScratch;
    std::vector<float> rawScratch;
    std::vector<float> outReused;

    for (int iter = 0; iter < 4; ++iter) {
        std::vector<float> src48k(static_cast<std::size_t>(kFrames48k) * 2);
        const double freq = 180.0 + iter * 110.0;
        for (SINT i = 0; i < kFrames48k; ++i) {
            const double t = static_cast<double>(i) / 48000.0;
            src48k[static_cast<std::size_t>(i) * 2] =
                    0.7f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * freq * t));
            src48k[static_cast<std::size_t>(i) * 2 + 1] =
                    0.5f * static_cast<float>(std::cos(2.0 * 3.14159265358979323846 * (freq * 1.5) * t));
        }

        const auto refFresh = OnnxDrumsSeparator::resampleStereoZeroPhase(
                src48k.data(), kFrames48k, 48000, 44100, kFrames44k);
        ASSERT_TRUE(OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
                src48k.data(),
                kFrames48k,
                48000,
                44100,
                kFrames44k,
                &outReused,
                &padScratch,
                &rawScratch,
                &swrReusable));

        ASSERT_EQ(outReused.size(), refFresh.size());
        float maxDiff = 0.0f;
        for (std::size_t i = 0; i < refFresh.size(); ++i) {
            maxDiff = std::max(maxDiff, std::abs(outReused[i] - refFresh[i]));
        }
        EXPECT_LT(maxDiff, 1e-6f) << "Divergence on reused SwrContext iteration " << iter;
    }
#ifdef __FFMPEG__
    EXPECT_EQ(swrReusable.allocCount(), 1);
#endif

    // Switching sample rate (96 kHz -> 44.1 kHz) reallocates cleanly once and stays exact.
    constexpr SINT kFrames96k = 8192;
    const SINT kFrames44kFrom96 = static_cast<SINT>(std::llround(kFrames96k * 44100.0 / 96000.0));
    std::vector<float> src96k(static_cast<std::size_t>(kFrames96k) * 2);
    for (SINT i = 0; i < kFrames96k; ++i) {
        const double t = static_cast<double>(i) / 96000.0;
        src96k[static_cast<std::size_t>(i) * 2] =
                0.6f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 440.0 * t));
        src96k[static_cast<std::size_t>(i) * 2 + 1] =
                0.4f * static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 660.0 * t));
    }
    const auto ref96 = OnnxDrumsSeparator::resampleStereoZeroPhase(
            src96k.data(), kFrames96k, 96000, 44100, kFrames44kFrom96);
    ASSERT_TRUE(OnnxDrumsSeparator::resampleStereoZeroPhaseInto(
            src96k.data(),
            kFrames96k,
            96000,
            44100,
            kFrames44kFrom96,
            &outReused,
            &padScratch,
            &rawScratch,
            &swrReusable));
    ASSERT_EQ(outReused.size(), ref96.size());
    float maxDiff96 = 0.0f;
    for (std::size_t i = 0; i < ref96.size(); ++i) {
        maxDiff96 = std::max(maxDiff96, std::abs(outReused[i] - ref96[i]));
    }
    EXPECT_LT(maxDiff96, 1e-6f);
#ifdef __FFMPEG__
    EXPECT_EQ(swrReusable.allocCount(), 2);
#endif
    swrReusable.reset();
    EXPECT_EQ(swrReusable.srcSampleRate(), 0);
}

// ============================================================================
// OPT-4: Buffered mix reads in exportLoop() (~64x fewer SoundSource reads)
// ============================================================================
TEST_F(GrooveStep11OptUxTest, Opt4_BufferedExportMixReads) {
    if (!StemMp4Writer::isEncoderAvailable(StemAudioCodec::Aac)) {
        GTEST_SKIP() << "FFmpeg AAC encoder unavailable in this build";
    }

    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    PermanentStemStore store(
            tmpDir.filePath(QStringLiteral("stems_cache")),
            false,
            StemAudioCodec::Aac,
            192);

    // 150,000 frames (~3.4 s) spans ~147 AAC 1024-frame blocks and 3 × 65536 prefetch windows.
    constexpr SINT kTotalFrames = 150000;
    constexpr SINT kChunkFrames = 50000;
    auto pSep = std::make_unique<RecordingMockSeparator>(kChunkFrames, 0, 0);
    RamStemManager mgr(std::move(pSep), 128ULL * 1024 * 1024);
    mgr.setPermanentStemStore(&store);

    std::atomic<int> exportReadCalls{0};
    std::atomic<bool> inExportPhase{false};
    auto reader = [&](SINT winStart, SINT winEnd, float* pOut) -> bool {
        if (inExportPhase.load(std::memory_order_acquire)) {
            exportReadCalls.fetch_add(1, std::memory_order_acq_rel);
        }
        const SINT frames = winEnd - winStart;
        for (SINT i = 0; i < frames; ++i) {
            const float v = 0.35f * static_cast<float>(std::sin(0.02 * static_cast<double>(winStart + i)));
            pOut[static_cast<std::size_t>(i) * 2] = v;
            pOut[static_cast<std::size_t>(i) * 2 + 1] = -v;
        }
        return true;
    };

    const QString trackKey = QStringLiteral("opt4_buffered_export_track");
    const QString fakePath = tmpDir.filePath(QStringLiteral("opt4_song.wav"));
    RamStemTrackBuffer* pBuf = mgr.attachTrack(
            trackKey,
            fakePath,
            TrackPointer(),
            44100,
            kTotalFrames,
            reader,
            AiStemMode::FourStem);
    ASSERT_NE(pBuf, nullptr);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf->isComplete());

    // Now start export and verify prefetch batching keeps reader calls <= 4
    // (instead of ~147 unbuffered 1024-frame reads!).
    inExportPhase.store(true, std::memory_order_release);
    ASSERT_TRUE(mgr.requestPermanentSave(trackKey, fakePath, TrackPointer(), 44100, kTotalFrames, reader));
    ASSERT_TRUE(mgr.waitForExportsIdle(15000));

    EXPECT_LE(exportReadCalls.load(std::memory_order_acquire), 4);
    EXPECT_GE(exportReadCalls.load(std::memory_order_acquire), 1);

    const QString stemPath = store.findValidStemPath(trackKey, fakePath);
    ASSERT_FALSE(stemPath.isEmpty());
    EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(stemPath));

    mgr.detachTrack(pBuf);
}

// ============================================================================
// OPT-5 + UX-3: Async Drag & Drop in GrooveBank + dragHover QSS + 30 s trim notice
// ============================================================================
TEST_F(GrooveStep11OptUxTest, Opt5_Ux3_AsyncSlotDropDragHoverAndTruncationNotice) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    const QString shortWav = tmpDir.filePath(QStringLiteral("QuickLoop_128bpm_4beats.wav"));
    ASSERT_TRUE(writeStep11Wav(shortWav, 44100, 44100 / 4));

    // > kMaxPresetFrames (48000 * 30 = 1,440,000 frames) to verify truncation notice.
    const QString longWav = tmpDir.filePath(QStringLiteral("LongTrack_124bpm.wav"));
    ASSERT_TRUE(writeStep11Wav(longWav, 48000, 48000 * 30 + 2048));

    WGrooveSlotButton btn(nullptr, m_pPlayerManager.get());
    // Manually point slot 3 (index 3) via setup XML-free path? Setup parses SlotIdx,
    // so let's build a minimal QDomDocument with SlotIdx=3.
    QDomDocument doc;
    ASSERT_TRUE(doc.setContent(QStringLiteral("<GrooveSlotButton><SlotIdx>3</SlotIdx><NumberStates>2</NumberStates></GrooveSlotButton>")));
    SkinContext ctx(config(), QString());
    btn.setup(doc.documentElement(), ctx);

    EXPECT_EQ(btn.getDragHover(), 0);
    EXPECT_EQ(btn.property("dragHover").toInt(), 0);

    // Drag enter with valid audio file sets dragHover=1; drag leave resets to 0.
    {
        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(shortWav)});
        QDragEnterEvent enterEv(QPoint(2, 2), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&btn, &enterEv);
        EXPECT_TRUE(enterEv.isAccepted());
        EXPECT_EQ(btn.getDragHover(), 1);
        EXPECT_EQ(btn.property("dragHover").toInt(), 1);

        QDragLeaveEvent leaveEv;
        QApplication::sendEvent(&btn, &leaveEv);
        EXPECT_EQ(btn.getDragHover(), 0);
        EXPECT_EQ(btn.property("dragHover").toInt(), 0);
    }

    // Async drop of short loop: dragHover clears immediately, worker completes off GUI thread.
    {
        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(shortWav)});
        QDragEnterEvent enterEv(QPoint(2, 2), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&btn, &enterEv);
        EXPECT_EQ(btn.getDragHover(), 1);

        QDropEvent dropEv(QPointF(2, 2), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&btn, &dropEv);
        EXPECT_TRUE(dropEv.isAccepted());
        EXPECT_EQ(btn.getDragHover(), 0);

        ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(5000));
        QApplication::processEvents();
        EXPECT_EQ(m_pPlayerManager->grooveBank()->slotInfo(3).state, GrooveSlotState::Preset);
        EXPECT_DOUBLE_EQ(m_pPlayerManager->grooveBank()->slotInfo(3).bpm, 128.0);
        EXPECT_FALSE(btn.toolTip().contains(QStringLiteral("30 s")));
    }

    // Async drop of >30 s audio file: loads truncated loop and surfaces 30 s notice in tooltip.
    {
        ASSERT_TRUE(QFileInfo::exists(longWav));
        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(longWav)});
        QDragEnterEvent enterEv(QPoint(2, 2), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&btn, &enterEv);
        EXPECT_TRUE(enterEv.isAccepted());
        EXPECT_EQ(btn.getDragHover(), 1);

        QDropEvent dropEv(QPointF(2, 2), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&btn, &dropEv);
        EXPECT_TRUE(dropEv.isAccepted());
        EXPECT_EQ(btn.getDragHover(), 0);

        ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(10000));
        QApplication::processEvents();
        EXPECT_EQ(m_pPlayerManager->grooveBank()->slotInfo(3).state, GrooveSlotState::Preset);
        EXPECT_DOUBLE_EQ(m_pPlayerManager->grooveBank()->slotInfo(3).bpm, 124.0);
        EXPECT_TRUE(btn.toolTip().contains(QStringLiteral("trimmed to the first 30 s")));
    }

    // Immediate GrooveBank destruction while loadSlotFromFileAsync is queued must join cleanly.
    {
        GrooveBank tempBank;
        tempBank.loadSlotFromFileAsync(0, shortWav, 44100.0);
    }
}

// ============================================================================
// UX-2: Batch Queue Pause / Resume + non-destructive WGrooveBatchPill menu
// ============================================================================
TEST_F(GrooveStep11OptUxTest, Ux2_BatchPauseResumeAndNonDestructivePillMenu) {
    if (!StemMp4Writer::isEncoderAvailable(StemAudioCodec::Aac)) {
        GTEST_SKIP() << "FFmpeg AAC encoder unavailable in this build";
    }

    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    PermanentStemStore store(
            tmpDir.filePath(QStringLiteral("batch_cache")),
            false,
            StemAudioCodec::Aac,
            192);

    constexpr SINT kChunkFrames = 4096;
    constexpr SINT kTotalFrames = kChunkFrames * 3;
    auto pSep = std::make_unique<RecordingMockSeparator>(kChunkFrames, 0, 30);
    auto* pSepRaw = pSep.get();
    RamStemManager mgr(std::move(pSep), 64ULL * 1024 * 1024);
    mgr.setPermanentStemStore(&store);

    auto dummyReader = [](SINT winStart, SINT winEnd, float* pOut) -> bool {
        const SINT frames = winEnd - winStart;
        std::fill(pOut, pOut + static_cast<std::size_t>(frames) * 2, 0.15f);
        return true;
    };

    // Pause before enqueuing -> enqueueBatchPreAnalysis clears pause on fresh queue,
    // then immediately pause right after enqueuing 3 items.
    std::vector<BatchPreAnalyzeItem> items;
    for (int i = 0; i < 3; ++i) {
        BatchPreAnalyzeItem item;
        item.trackKey = QStringLiteral("batch_pause_track_%1").arg(i);
        item.fileLocation = tmpDir.filePath(QStringLiteral("track_%1.wav").arg(i));
        item.sampleRate = 44100;
        item.totalFrames = kTotalFrames;
        item.customReader = dummyReader;
        items.push_back(std::move(item));
    }

    ASSERT_EQ(mgr.enqueueBatchPreAnalysis(items), 3);
    mgr.setBatchPaused(true);
    EXPECT_TRUE(mgr.isBatchPaused());
    EXPECT_TRUE(mgr.batchStats().paused);

    // Wait briefly for any single in-flight chunk to settle, then verify no more chunks run while paused.
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const int callsWhilePaused1 = pSepRaw->callCount();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const int callsWhilePaused2 = pSepRaw->callCount();
    EXPECT_EQ(callsWhilePaused1, callsWhilePaused2);
    EXPECT_GT(mgr.batchStats().queuedRemaining, 0);

    // Resume and verify all 3 batch tracks complete cleanly.
    mgr.setBatchPaused(false);
    EXPECT_FALSE(mgr.isBatchPaused());
    ASSERT_TRUE(mgr.waitForExportsIdle(15000));
    EXPECT_EQ(mgr.batchStats().completedCount, 3);
    EXPECT_FALSE(mgr.batchStats().active);

    // Verify WGrooveBatchPill::buildBatchMenu exposes Pause/Resume, Preferences, and Cancel actions.
    WGrooveBatchPill pill(nullptr, m_pPlayerManager.get());
    auto pMenu = pill.buildBatchMenu();
    ASSERT_NE(pMenu, nullptr);
    QAction* pStatusAct = pMenu->findChild<QAction*>(QStringLiteral("batchStatusAction"));
    QAction* pPauseAct = pMenu->findChild<QAction*>(QStringLiteral("batchPauseResumeAction"));
    QAction* pPrefsAct = pMenu->findChild<QAction*>(QStringLiteral("batchPrefsAction"));
    QAction* pCancelAct = pMenu->findChild<QAction*>(QStringLiteral("batchCancelAction"));
    ASSERT_NE(pStatusAct, nullptr);
    ASSERT_NE(pPauseAct, nullptr);
    ASSERT_NE(pPrefsAct, nullptr);
    ASSERT_NE(pCancelAct, nullptr);
    EXPECT_FALSE(pStatusAct->isEnabled());
}

// ============================================================================
// UX-1 + UX-4: Skin Smart Solo parity (Deere/Tango/LateNightQML) & Library Filetype visibility
// ============================================================================
TEST_F(GrooveStep11OptUxTest, Ux4_SkinSmartSoloParityAcrossSkins) {
    const QString resPath = config()->getResourcePath();
    const QStringList skinFiles = {
            resPath + QStringLiteral("/skins/LateNight/stem_channel.xml"),
            resPath + QStringLiteral("/skins/Deere/stem_channel.xml"),
            resPath + QStringLiteral("/skins/Tango/stem_channel.xml"),
            resPath + QStringLiteral("/skins/LateNightQML/Waveforms/StemMuteButton.qml"),
    };
    for (const QString& path : skinFiles) {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly | QIODevice::Text)) << "Cannot open " << path.toStdString();
        const QString content = QString::fromUtf8(f.readAll());
        EXPECT_TRUE(content.contains(QStringLiteral("solo_toggle")))
                << "Missing solo_toggle Smart Solo wiring in " << path.toStdString();
        EXPECT_TRUE(content.contains(QStringLiteral("RightButton")))
                << "Missing RightButton Smart Solo trigger in " << path.toStdString();
    }
}

class GrooveStep11LibraryUxTest : public LibraryTest {
  protected:
    GrooveStep11LibraryUxTest()
            : m_pTrackCache(QSharedPointer<BaseTrackCache>::create(
                      internalCollection(),
                      LIBRARY_TABLE,
                      LIBRARYTABLE_ID,
                      QStringList{
                              LIBRARYTABLE_ID,
                              LIBRARYTABLE_ARTIST,
                              LIBRARYTABLE_TITLE,
                              LIBRARYTABLE_FILETYPE,
                              LIBRARYTABLE_BITRATE},
                      QStringList{},
                      true)) {
        internalCollection()->connectTrackSource(m_pTrackCache);
        m_pTrackCache->buildIndex();
    }

    ~GrooveStep11LibraryUxTest() override {
        internalCollection()->disconnectTrackSource();
    }

    const QSharedPointer<BaseTrackCache> m_pTrackCache;
};

TEST_F(GrooveStep11LibraryUxTest, Ux1_FiletypeColumnVisibleByDefaultForStemBadge) {
    LibraryTableModel model(nullptr, trackCollectionManager(), "mixxx.db.model.step11_ux1");
    const int filetypeCol = model.fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_FILETYPE);
    const int bitrateCol = model.fieldIndex(ColumnCache::COLUMN_LIBRARYTABLE_BITRATE);
    ASSERT_GE(filetypeCol, 0);
    ASSERT_GE(bitrateCol, 0);
    EXPECT_TRUE(model.isColumnHiddenByDefault(bitrateCol));
#ifdef __STEM__
    EXPECT_FALSE(model.isColumnHiddenByDefault(filetypeCol));
#else
    EXPECT_TRUE(model.isColumnHiddenByDefault(filetypeCol));
#endif
}
