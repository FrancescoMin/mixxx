#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLocale>
#include <QMouseEvent>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "control/controlobject.h"
#include "control/controlpushbutton.h"
#include "controllers/controllermanager.h"
#include "controllers/keyboard/keyboardeventfilter.h"
#include "effects/effectsmanager.h"
#include "engine/channelhandle.h"
#include "engine/channels/enginedeck.h"
#include "engine/enginebuffer.h"
#include "engine/enginemixer.h"
#include "engine/groove/ai/drumsseparator.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/ai/stemmp4writer.h"
#include "mixer/deck.h"
#include "mixer/playermanager.h"
#include "skin/legacy/legacyskinparser.h"
#include "soundio/soundmanager.h"
#include "test/mixxxtest.h"
#include "test/soundsourceproviderregistration.h"
#include "track/beats.h"
#include "track/cue.h"
#include "track/steminfoimporter.h"
#include "track/track.h"
#include "util/samplebuffer.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wlabel.h"
#include "widget/wpushbutton.h"
#include "widget/wstemlabel.h"
#include "widget/wwidgetgroup.h"

namespace {

constexpr double kStep7TwoPi = 6.283185307179586476925286766559;

/// Write a stereo 16-bit PCM WAV containing a clean 440 Hz tone (so AAC encoding
/// preserves amplitude accurately, unlike DC which AAC high-pass attenuates).
bool writeStep7ToneStereoWav(
        const QString& path,
        int sampleRate,
        int numFrames,
        float amplitude = 0.8f,
        double freqHz = 440.0) {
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

    auto writeU32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto writeU16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };

    f.write("RIFF", 4);
    writeU32(riffSize);
    f.write("WAVE", 4);
    f.write("fmt ", 4);
    writeU32(16);
    writeU16(1);
    writeU16(numChannels);
    writeU32(static_cast<uint32_t>(sampleRate));
    writeU32(byteRate);
    writeU16(blockAlign);
    writeU16(bitsPerSample);
    f.write("data", 4);
    writeU32(dataBytes);

    std::vector<int16_t> pcm(static_cast<std::size_t>(numFrames) * 2);
    for (int i = 0; i < numFrames; ++i) {
        const float sample = amplitude *
                static_cast<float>(std::sin(
                        kStep7TwoPi * freqHz * static_cast<double>(i) /
                        static_cast<double>(sampleRate)));
        const int16_t s16 = static_cast<int16_t>(
                std::lround(std::clamp(sample, -1.0f, 1.0f) * 32767.0f));
        pcm[static_cast<std::size_t>(i) * 2] = s16;
        pcm[static_cast<std::size_t>(i) * 2 + 1] = s16;
    }
    f.write(reinterpret_cast<const char*>(pcm.data()), static_cast<qint64>(dataBytes));
    f.close();
    return true;
}

float bufferRmsStereo(const CSAMPLE* pData, std::size_t numSamples) {
    double sumSq = 0.0;
    for (std::size_t i = 0; i < numSamples; ++i) {
        sumSq += static_cast<double>(pData[i]) * static_cast<double>(pData[i]);
    }
    return static_cast<float>(std::sqrt(sumSq / static_cast<double>(std::max<std::size_t>(1, numSamples))));
}

/// Deterministic 4-stem-capable mock separator with call counters:
///   Drums = 0.25 * Mix, Bass = 0.20 * Mix, Other = 0.15 * Mix, Vocals = 0.40 * Mix
class Step7CountingFourStemSeparator final : public mixxx::groove::ai::IDrumsSeparator {
  public:
    explicit Step7CountingFourStemSeparator(SINT segFrames = 16000, SINT overlapFrames = 4000)
            : m_segFrames(segFrames),
              m_overlapFrames(overlapFrames) {
    }

    bool isModelAvailable() const override {
        return true;
    }

    bool supportsFourStem() const override {
        return true;
    }

    mixxx::groove::ai::ExecutionBackend activeBackend() const override {
        return mixxx::groove::ai::ExecutionBackend::Mock;
    }

    SINT modelSegmentFrames() const override {
        return m_segFrames;
    }

    SINT modelOverlapFrames() const override {
        return m_overlapFrames;
    }

    mixxx::groove::ai::SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int inputSampleRate,
            const std::atomic<bool>& cancelFlag) override {
        return separateWindow(
                pMixStereo, numFrames, inputSampleRate, mixxx::groove::ai::AiStemMode::TwoStem, cancelFlag);
    }

    mixxx::groove::ai::SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int,
            mixxx::groove::ai::AiStemMode mode,
            const std::atomic<bool>& cancelFlag) override {
        mixxx::groove::ai::SeparatorChunkResult res;
        res.mode = mode;
        if (cancelFlag.load(std::memory_order_acquire) || pMixStereo == nullptr || numFrames <= 0) {
            return res;
        }
        m_totalCalls.fetch_add(1, std::memory_order_acq_rel);
        const std::size_t samples = static_cast<std::size_t>(numFrames) * 2;
        if (mode == mixxx::groove::ai::AiStemMode::FourStem) {
            constexpr float fracs[4] = {0.25f, 0.20f, 0.15f, 0.40f};
            for (int s = 0; s < 4; ++s) {
                auto& dst = res.stemsStereo[static_cast<std::size_t>(s)];
                dst.resize(samples);
                for (std::size_t i = 0; i < samples; ++i) {
                    dst[i] = pMixStereo[i] * fracs[s];
                }
            }
        } else {
            res.drumsStereo.resize(samples);
            for (std::size_t i = 0; i < samples; ++i) {
                res.drumsStereo[i] = pMixStereo[i] * 0.25f;
            }
        }
        res.ok = true;
        return res;
    }

    int totalCalls() const {
        return m_totalCalls.load(std::memory_order_acquire);
    }

  private:
    SINT m_segFrames;
    SINT m_overlapFrames;
    std::atomic<int> m_totalCalls{0};
};

QString step7ArtifactDir() {
    return QDir::tempPath();
}

void clickStep7Widget(QWidget* pWidget, Qt::MouseButton btn = Qt::LeftButton) {
    ASSERT_NE(pWidget, nullptr);
    const QPointF center(pWidget->width() * 0.5, pWidget->height() * 0.5);
    const QPointF globalCenter = pWidget->mapToGlobal(center);
    QMouseEvent press(QEvent::MouseButtonPress, center, globalCenter, btn, btn, Qt::NoModifier);
    QApplication::sendEvent(pWidget, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, center, globalCenter, btn, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(pWidget, &release);
    QApplication::processEvents();
}

} // namespace

class GrooveStep7BehavioralTest : public MixxxTest, SoundSourceProviderRegistration {
  protected:
    void SetUp() override {
        WaveformWidgetFactory::createInstance();
        WaveformWidgetFactory::instance()->setConfig(config());
        config()->set(ConfigKey(QStringLiteral("[App]"), QStringLiteral("samplerate")),
                ConfigValue(44100));
        config()->set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_backend")),
                ConfigValue(QStringLiteral("cpu")));
        config()->set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode")),
                ConfigValue(0));
        config()->set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage")),
                ConfigValue(0));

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
        WaveformWidgetFactory::destroy();
    }

    std::shared_ptr<ChannelHandleFactory> m_pChannelHandleFactory;
    std::shared_ptr<EffectsManager> m_pEffectsManager;
    std::shared_ptr<EngineMixer> m_pEngine;
    std::shared_ptr<SoundManager> m_pSoundManager;
    std::shared_ptr<PlayerManager> m_pPlayerManager;
};

// ============================================================================
// 1. Full E2E: .STEM auto-export -> simulated Mixxx restart -> transparent
//    0 ms / 0 MB shadow-load with 4-stem isolation, Groove Swap, and intact
//    beatgrid / hotcue / Track DB metadata!
// ============================================================================
TEST_F(GrooveStep7BehavioralTest, AutoExportAndTransparentShadowLoadAcrossSimulatedRestart) {
    QTemporaryDir storeDir;
    QTemporaryDir mediaDir;
    ASSERT_TRUE(storeDir.isValid());
    ASSERT_TRUE(mediaDir.isValid());

    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(
            storeDir.path(), false, mixxx::groove::ai::StemAudioCodec::Aac, 192);
    auto pSep1 = std::make_unique<Step7CountingFourStemSeparator>();
    auto* pRawSep1 = pSep1.get();
    auto pMgr1 = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pSep1), 64 * 1024 * 1024);

    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr1));

    // Permanent .stem.mp4 storage is now available!
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage_available"))),
            1.0);

    // Enable .STEM storage mode -> auto-promotes 2S -> 4S and activates display=1!
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage")), 1.0);
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage_display"))),
            1.0);
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))),
            1.0);
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode_display"))),
            1.0);

    // Create a 3-second stereo WAV with beatgrid (128 BPM) and a hotcue.
    const QString wavPath = QDir(mediaDir.path()).filePath(QStringLiteral("club_track_128bpm.wav"));
    ASSERT_TRUE(writeStep7ToneStereoWav(wavPath, 44100, 44100 * 3, 0.8f, 440.0));

    auto createAnnotatedTrack = [&]() {
        TrackPointer pTrack = Track::newTemporary(wavPath);
        pTrack->setAudioProperties(
                mixxx::audio::ChannelCount::stereo(),
                mixxx::audio::SampleRate(44100),
                mixxx::audio::Bitrate(),
                mixxx::Duration::fromSeconds(3.0));
        pTrack->trySetBeats(mixxx::Beats::fromConstTempo(
                mixxx::audio::SampleRate(44100),
                mixxx::audio::kStartFramePos,
                mixxx::Bpm(128.0)));
        CuePointer pHotcue = pTrack->createAndAddCue(
                mixxx::CueType::HotCue,
                0,
                mixxx::audio::FramePos(22050.0),
                mixxx::audio::kInvalidFramePos);
        pHotcue->setLabel(QStringLiteral("Drop"));
        return pTrack;
    };

    Deck* pDeck1 = m_pPlayerManager->getDeck(0);
    ASSERT_NE(pDeck1, nullptr);
    EngineDeck* pEd1 = pDeck1->getEngineDeck();
    ASSERT_NE(pEd1, nullptr);

    constexpr std::size_t kBufSamples = 1024;
    TrackPointer pTrack1 = createAnnotatedTrack();
    pDeck1->slotLoadTrack(pTrack1, mixxx::StemChannelSelection(), false);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < deadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();
    EXPECT_FALSE(pEd1->getEngineBuffer()->isShadowStemActive());

    // Wait for 4S AI separation + automatic .stem.mp4 export to complete.
    auto* pAiBuf = pEd1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pAiBuf, nullptr);
    while (!pAiBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pAiBuf->isComplete());
    EXPECT_GT(pRawSep1->totalCalls(), 0);

    ASSERT_TRUE(m_pPlayerManager->ramStemManagerForTest()->waitForExportsIdle(10000));
    m_pPlayerManager->slotPollDrumSwaps();

    const QString gg1 = QStringLiteral("[Channel1_groove]");
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached"))), 2.0);
    EXPECT_GE(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_disk_cache_tracks"))), 1.0);

    const QString cachedStemPath =
            m_pPlayerManager->permanentStemStoreForTest()->findValidStemPath(pTrack1);
    ASSERT_FALSE(cachedStemPath.isEmpty());
    EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(cachedStemPath));

    // === EJECT & SIMULATE FULL MIXXX RESTART (empty fresh RamStemManager!) ===
    pEd1->getEngineBuffer()->ejectTrack();
    QApplication::processEvents();

    auto pSepAfterRestart = std::make_unique<Step7CountingFourStemSeparator>();
    auto* pRawSepAfterRestart = pSepAfterRestart.get();
    auto pMgrAfterRestart = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pSepAfterRestart), 64 * 1024 * 1024);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgrAfterRestart));
    ASSERT_EQ(m_pPlayerManager->ramStemManagerForTest()->cachedTrackCount(), 0u);
    ASSERT_EQ(m_pPlayerManager->ramStemManagerForTest()->totalCachedBytes(), 0u);

    // Reload the SAME original stereo WAV (even with storage toggled back to RAM!).
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage")), 0.0);
    TrackPointer pTrack2 = createAnnotatedTrack();
    pDeck1->slotLoadTrack(pTrack2, mixxx::StemChannelSelection(), true);

    const auto shadowDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < shadowDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();
    m_pPlayerManager->slotPollDrumSwaps();

    // Verify 0 ms / 0 MB transparent shadow-load!
    EXPECT_TRUE(pEd1->getEngineBuffer()->isShadowStemActive());
    EXPECT_EQ(pEd1->getEngineBuffer()->getAiStemBuffer(), nullptr);
    EXPECT_EQ(pEd1->getEngineBuffer()->getChannelCount(), mixxx::audio::ChannelCount::stem());
    EXPECT_EQ(pRawSepAfterRestart->totalCalls(), 0);
    EXPECT_EQ(m_pPlayerManager->ramStemManagerForTest()->cachedTrackCount(), 0u);
    EXPECT_EQ(m_pPlayerManager->ramStemManagerForTest()->totalCachedBytes(), 0u);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_tracks"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_mb"))), 0.0);

    // Verify deck ControlObjects & Track DB immutability!
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count"))), 4.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_active"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached"))), 2.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_status"))), 2.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct"))), 100.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready"))), 1.0);

    // Crucial DB invariants: original stereo Track record is completely untouched!
    EXPECT_TRUE(pTrack2->getStemInfo().isEmpty());
    EXPECT_EQ(pTrack2->getChannels(), mixxx::audio::ChannelCount::stereo());
    ASSERT_TRUE(pTrack2->getBeats());
    EXPECT_NEAR(pTrack2->getBeats()->getBpmInRange(
                        mixxx::audio::kStartFramePos, mixxx::audio::FramePos(44100.0))
                        .value(),
            128.0,
            0.01);
    const auto hotcues = pTrack2->getCuePoints();
    bool foundDropHotcue = false;
    for (const auto& pCue : hotcues) {
        if (pCue && pCue->getType() == mixxx::CueType::HotCue &&
                pCue->getHotCue() == 0 && pCue->getLabel() == QStringLiteral("Drop")) {
            EXPECT_DOUBLE_EQ(pCue->getPosition().value(), 22050.0);
            foundDropHotcue = true;
        }
    }
    EXPECT_TRUE(foundDropHotcue);

    // Verify live audio decoding & per-stem isolation on the shadow-loaded deck!
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("play")), 1.0);
    mixxx::SampleBuffer out(kBufSamples);
    auto pumpDeck = [&](int callbacks) {
        for (int i = 0; i < callbacks; ++i) {
            m_pEngine->process(kBufSamples);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            pEd1->process(out.data(), kBufSamples);
            pEd1->postProcessLocalBpm();
            pEd1->postProcess(kBufSamples);
        }
    };

    // Full mix (all 4 stems unmuted): expected RMS ~= 0.8 / sqrt(2) ~= 0.566
    pumpDeck(8);
    const float fullRms = bufferRmsStereo(out.data(), kBufSamples);
    EXPECT_EQ(pEd1->subChannelCount(), 4);
    EXPECT_NEAR(fullRms, 0.566f, 0.08f);

    // Vocals-only solo (mute Drums=1, Bass=2, Other=3): expected RMS ~= 0.40 * fullRms
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute")), 0.0);
    pumpDeck(6);
    const float vocalsRms = bufferRmsStereo(out.data(), kBufSamples);
    EXPECT_NEAR(vocalsRms / fullRms, 0.40f, 0.06f);

    // Mute all 4 stems -> complete silence!
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute")), 1.0);
    pumpDeck(4);
    EXPECT_LT(bufferRmsStereo(out.data(), kBufSamples), 1e-4f);
    EXPECT_EQ(pRawSepAfterRestart->totalCalls(), 0);
}

// ============================================================================
// 2. On-demand save in RAM mode (even starting from 2S!) + corrupt cache fallback
// ============================================================================
TEST_F(GrooveStep7BehavioralTest, OnDemandSaveFromRamModeAndFallbackOnCorruptCache) {
    QTemporaryDir storeDir;
    QTemporaryDir mediaDir;
    ASSERT_TRUE(storeDir.isValid());
    ASSERT_TRUE(mediaDir.isValid());

    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(
            storeDir.path(), false, mixxx::groove::ai::StemAudioCodec::Aac, 192);
    auto pSep = std::make_unique<Step7CountingFourStemSeparator>();
    auto pMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pSep), 64 * 1024 * 1024);

    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr));

    // Stay in 2S + RAM mode (no auto-export).
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage")), 0.0);

    const QString wavPath = QDir(mediaDir.path()).filePath(QStringLiteral("ram_ondemand.wav"));
    ASSERT_TRUE(writeStep7ToneStereoWav(wavPath, 44100, 44100 * 2, 0.7f, 440.0));
    TrackPointer pTrack = Track::newTemporary(wavPath);
    pTrack->setAudioProperties(
            mixxx::audio::ChannelCount::stereo(),
            mixxx::audio::SampleRate(44100),
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(2.0));

    Deck* pDeck1 = m_pPlayerManager->getDeck(0);
    EngineDeck* pEd1 = pDeck1->getEngineDeck();
    constexpr std::size_t kBufSamples = 1024;
    pDeck1->slotLoadTrack(pTrack, mixxx::StemChannelSelection(), false);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < deadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();
    m_pPlayerManager->slotPollDrumSwaps();

    const QString gg1 = QStringLiteral("[Channel1_groove]");
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached"))), 0.0);
    EXPECT_TRUE(m_pPlayerManager->permanentStemStoreForTest()->findValidStemPath(pTrack).isEmpty());

    // Trigger on-demand save from 2S + RAM mode!
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_save_permanent")), 1.0);
    ASSERT_TRUE(m_pPlayerManager->ramStemManagerForTest()->waitForExportsIdle(10000));
    m_pPlayerManager->slotPollDrumSwaps();

    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached"))), 2.0);
    const QString stemPath =
            m_pPlayerManager->permanentStemStoreForTest()->findValidStemPath(pTrack);
    ASSERT_FALSE(stemPath.isEmpty());
    EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(stemPath));

    // Corrupt the cached .stem.mp4 on disk -> reloading must seamlessly fall back to original WAV!
    pEd1->getEngineBuffer()->ejectTrack();
    QApplication::processEvents();
    {
        QFile f(stemPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("CORRUPT_DATA");
    }
    EXPECT_TRUE(m_pPlayerManager->permanentStemStoreForTest()->findValidStemPath(pTrack).isEmpty());

    pDeck1->slotLoadTrack(pTrack, mixxx::StemChannelSelection(), false);
    const auto reloadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < reloadDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();
    EXPECT_FALSE(pEd1->getEngineBuffer()->isShadowStemActive());
}

// ============================================================================
// 3. LateNight UI: .STEM active emerald state + SAVE / SAV... / DISK pill
// ============================================================================
TEST_F(GrooveStep7BehavioralTest, LateNightStorageSelectorActiveAndSaveDiskPill) {
    QTemporaryDir storeDir;
    QTemporaryDir skinDir;
    ASSERT_TRUE(storeDir.isValid());
    ASSERT_TRUE(skinDir.isValid());

    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(storeDir.path());
    auto pSep = std::make_unique<Step7CountingFourStemSeparator>();
    auto pMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pSep), 32 * 1024 * 1024);
    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr));

    const QString skinXml = QStringLiteral(
            "<skin>\n"
            "  <manifest><title>Step7LateNightTest</title></manifest>\n"
            "  <Style src=\"skins:LateNight/style.qss\"/>\n"
            "  <SetVariable name=\"PotiMinAngle\">-135</SetVariable>\n"
            "  <SetVariable name=\"PotiMaxAngle\">135</SetVariable>\n"
            "  <SetVariable name=\"KnobScheme\">palemoon</SetVariable>\n"
            "  <SetVariable name=\"ArcRadiusBig\">15</SetVariable>\n"
            "  <SetVariable name=\"ArcThicknessBig\">2.5</SetVariable>\n"
            "  <ObjectName>Mixxx</ObjectName>\n"
            "  <Layout>vertical</Layout>\n"
            "  <Children>\n"
            "    <Template src=\"skins:LateNight/waveform.xml\">\n"
            "      <SetVariable name=\"ChanNum\">1</SetVariable>\n"
            "    </Template>\n"
            "    <Template src=\"skins:LateNight/decks/groove_controls.xml\">\n"
            "      <SetVariable name=\"ChanNum\">1</SetVariable>\n"
            "    </Template>\n"
            "  </Children>\n"
            "</skin>\n");
    {
        QFile f(QDir(skinDir.path()).filePath(QStringLiteral("skin.xml")));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(skinXml.toUtf8());
    }

    ControlPushButton touchShift(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("touch_shift")));
    ControlPushButton showGroove(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_drum_swap")));
    showGroove.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showGroove.set(1.0);
    ControlPushButton showStems(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_stem_controls")));
    showStems.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showStems.set(1.0);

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
    pRoot->resize(520, 220);
    pRoot->show();
    QApplication::processEvents();

    auto* pStemControls = pRoot->findChild<WWidgetGroup*>(QStringLiteral("StemControls"));
    auto* pStemDisk = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiStorageDiskBtn"));
    auto* pStemSave = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiSaveDiskBtn"));
    auto* pGrooveStor = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiStorageBtn"));
    ASSERT_NE(pStemControls, nullptr);
    ASSERT_NE(pStemDisk, nullptr);
    ASSERT_NE(pStemSave, nullptr);
    ASSERT_NE(pGrooveStor, nullptr);

    // Click .STEM -> emerald active state (displayValue == 1) on both StemControls & GrooveStrip!
    clickStep7Widget(pStemDisk, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage_display"))), 1.0);
    EXPECT_EQ(pStemDisk->readDisplayValue(), 1);
    EXPECT_EQ(pGrooveStor->readDisplayValue(), 1);

    // Simulate shadow-loaded deck (stem_count == 4, ai_stem_disk_cached == 2 -> DISK green pill).
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count")))
            ->forceSet(4.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_disk_cached")))
            ->forceSet(2.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_status")))
            ->forceSet(2.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_progress_pct")))
            ->forceSet(100.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_chunk_ready")))
            ->forceSet(1.0);
    QApplication::processEvents();

    EXPECT_EQ(pStemSave->readDisplayValue(), 2);

    QImage panelImg(pStemControls->size(), QImage::Format_ARGB32);
    panelImg.fill(QColor(0x18, 0x18, 0x1a));
    pStemControls->render(&panelImg);
    EXPECT_TRUE(panelImg.save(step7ArtifactDir() + QStringLiteral("/step7_latenight_stem_panel_disk.png")));
}

// ============================================================================
// 4. Real ONNX (htdemucs_fp16weights.onnx) + Real WAV -> Real FFmpeg .stem.mp4
//    -> Simulated Mixxx Restart -> Real 0 ms / 0 MB Shadow-Load E2E Smoke Test
// ============================================================================
TEST_F(GrooveStep7BehavioralTest, RealOnnxFourStemExportAndShadowLoadSmokeTest) {
    const QString modelsDir = QStandardPaths::writableLocation(
                                      QStandardPaths::GenericDataLocation) +
            QStringLiteral("/Mixxx/models");
    const QString sourceWav =
            qEnvironmentVariable("MIXXX_GROOVE_TEST_WAV");
    if (sourceWav.isEmpty() || !QFileInfo::exists(sourceWav)) {
        GTEST_SKIP() << "Reference audio not provided (set MIXXX_GROOVE_TEST_WAV): "
                     << sourceWav.toStdString();
    }

    auto pRealSep = std::make_unique<mixxx::groove::ai::OnnxDrumsSeparator>(
            QStringList{modelsDir}, mixxx::groove::ai::BackendPreference::Auto);
    if (!pRealSep->supportsFourStem()) {
        GTEST_SKIP() << "4-stem ONNX model not installed in " << modelsDir.toStdString();
    }

    QTemporaryDir storeDir;
    QTemporaryDir mediaDir;
    ASSERT_TRUE(storeDir.isValid());
    ASSERT_TRUE(mediaDir.isValid());

    // Extract an exact 8-second slice (352,800 frames @ 44.1 kHz) from the real
    // 128 BPM test WAV so real ONNX separation completes in ~2 chunks while
    // exercising real music audio end-to-end.
    const QString clipWav = QDir(mediaDir.path()).filePath(QStringLiteral("real_8s_128bpm.wav"));
    {
        QFile inF(sourceWav);
        ASSERT_TRUE(inF.open(QIODevice::ReadOnly));
        const QByteArray header = inF.read(44);
        ASSERT_EQ(header.size(), 44);
        constexpr uint32_t kClipFrames = 44100 * 8;
        constexpr uint32_t kDataBytes = kClipFrames * 4; // stereo 16-bit
        const QByteArray pcm = inF.read(kDataBytes);
        ASSERT_EQ(static_cast<uint32_t>(pcm.size()), kDataBytes);

        QByteArray outHdr = header;
        const uint32_t riffSize = 36 + kDataBytes;
        std::memcpy(outHdr.data() + 4, &riffSize, 4);
        std::memcpy(outHdr.data() + 40, &kDataBytes, 4);

        QFile outF(clipWav);
        ASSERT_TRUE(outF.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(outF.write(outHdr), 44);
        ASSERT_EQ(outF.write(pcm), static_cast<qint64>(kDataBytes));
    }

    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(
            storeDir.path(), false, mixxx::groove::ai::StemAudioCodec::Aac, 192);
    auto pRealMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pRealSep), 256 * 1024 * 1024);
    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pRealMgr));

    ASSERT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage_available"))),
            1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage")), 1.0);
    ASSERT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))),
            1.0);

    Deck* pDeck1 = m_pPlayerManager->getDeck(0);
    EngineDeck* pEd1 = pDeck1->getEngineDeck();
    constexpr std::size_t kBufSamples = 1024;

    TrackPointer pTrack1 = Track::newTemporary(clipWav);
    pTrack1->setAudioProperties(
            mixxx::audio::ChannelCount::stereo(),
            mixxx::audio::SampleRate(44100),
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(8.0));
    pTrack1->trySetBeats(mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(44100),
            mixxx::audio::kStartFramePos,
            mixxx::Bpm(128.0)));

    QElapsedTimer sepTimer;
    sepTimer.start();
    pDeck1->slotLoadTrack(pTrack1, mixxx::StemChannelSelection(), false);

    const auto sepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < sepDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();

    auto* pAiBuf = pEd1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pAiBuf, nullptr);
    EXPECT_EQ(pAiBuf->mode(), mixxx::groove::ai::AiStemMode::FourStem);
    while (!pAiBuf->isComplete() && std::chrono::steady_clock::now() < sepDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ASSERT_TRUE(pAiBuf->isComplete());
    EXPECT_EQ(pAiBuf->failedChunkCount(), 0);
    const qint64 sepMs = sepTimer.elapsed();

    QElapsedTimer exportTimer;
    exportTimer.start();
    ASSERT_TRUE(m_pPlayerManager->ramStemManagerForTest()->waitForExportsIdle(30000));
    const qint64 exportMs = exportTimer.elapsed();
    m_pPlayerManager->slotPollDrumSwaps();

    const QString gg1 = QStringLiteral("[Channel1_groove]");
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached"))), 2.0);
    const QString stemPath =
            m_pPlayerManager->permanentStemStoreForTest()->findValidStemPath(pTrack1);
    ASSERT_FALSE(stemPath.isEmpty());
    const qint64 stemFileBytes = QFileInfo(stemPath).size();
    EXPECT_GT(stemFileBytes, 50 * 1024);
    EXPECT_TRUE(mixxx::StemInfoImporter::hasStemAtom(stemPath));
    EXPECT_EQ(mixxx::StemInfoImporter::importStemInfos(stemPath).size(), 4);

    // Eject and simulate full Mixxx restart (zero ONNX models loaded in fresh manager!).
    pEd1->getEngineBuffer()->ejectTrack();
    QApplication::processEvents();

    auto pAfterRestartSep = std::make_unique<Step7CountingFourStemSeparator>();
    auto* pRawAfterRestartSep = pAfterRestartSep.get();
    auto pAfterRestartMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pAfterRestartSep), 64 * 1024 * 1024);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pAfterRestartMgr));

    QElapsedTimer shadowTimer;
    shadowTimer.start();
    TrackPointer pTrack2 = Track::newTemporary(clipWav);
    pTrack2->setAudioProperties(
            mixxx::audio::ChannelCount::stereo(),
            mixxx::audio::SampleRate(44100),
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(8.0));
    pDeck1->slotLoadTrack(pTrack2, mixxx::StemChannelSelection(), true);

    const auto shadowDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < shadowDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    const qint64 shadowLoadMs = shadowTimer.elapsed();
    QApplication::processEvents();
    m_pPlayerManager->slotPollDrumSwaps();

    EXPECT_TRUE(pEd1->getEngineBuffer()->isShadowStemActive());
    EXPECT_EQ(pRawAfterRestartSep->totalCalls(), 0);
    EXPECT_EQ(m_pPlayerManager->ramStemManagerForTest()->cachedTrackCount(), 0u);
    EXPECT_EQ(m_pPlayerManager->ramStemManagerForTest()->totalCachedBytes(), 0u);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count"))), 4.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached"))), 2.0);
    EXPECT_TRUE(pTrack2->getStemInfo().isEmpty());

    // Pump audio on the real shadow-loaded .stem.mp4 and verify real non-silent output.
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("play")), 1.0);
    mixxx::SampleBuffer out(kBufSamples);
    for (int i = 0; i < 12; ++i) {
        m_pEngine->process(kBufSamples);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        pEd1->process(out.data(), kBufSamples);
        pEd1->postProcessLocalBpm();
        pEd1->postProcess(kBufSamples);
    }
    EXPECT_EQ(pEd1->subChannelCount(), 4);
    const float rms = bufferRmsStereo(out.data(), kBufSamples);
    EXPECT_GT(rms, 0.01f);

    qInfo() << "RealOnnxFourStemExportAndShadowLoadSmokeTest PASSED:"
            << "8s real WAV | ONNX 4S sep=" << sepMs << "ms"
            << "| FFmpeg AAC export=" << exportMs << "ms"
            << "| .stem.mp4 size=" << (stemFileBytes / 1024) << "KB"
            << "| post-restart shadow-load=" << shadowLoadMs << "ms"
            << "| RAM cache=0 B | shadow RMS=" << rms;
}
