#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QImage>
#include <QLocale>
#include <QMouseEvent>
#include <QSet>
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
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/groovebank.h"
#include "engine/groove/grooveslot.h"
#include "mixer/deck.h"
#include "mixer/playermanager.h"
#include "skin/legacy/legacyskinparser.h"
#include "soundio/soundmanager.h"
#include "test/mixxxtest.h"
#include "test/soundsourceproviderregistration.h"
#include "track/beats.h"
#include "track/track.h"
#include "util/samplebuffer.h"
#include "util/time.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wlabel.h"
#include "widget/wpushbutton.h"
#include "widget/wstemlabel.h"
#include "widget/wwidgetgroup.h"

namespace {

bool writeStep6ConstantStereoWav(
        const QString& path,
        int sampleRate,
        int numFrames,
        float amplitudeL,
        float amplitudeR) {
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

    const int16_t sL = static_cast<int16_t>(
            std::lround(std::clamp(amplitudeL, -1.0f, 1.0f) * 32767.0f));
    const int16_t sR = static_cast<int16_t>(
            std::lround(std::clamp(amplitudeR, -1.0f, 1.0f) * 32767.0f));
    std::vector<int16_t> pcm(static_cast<std::size_t>(numFrames) * 2);
    for (int i = 0; i < numFrames; ++i) {
        pcm[static_cast<std::size_t>(i) * 2] = sL;
        pcm[static_cast<std::size_t>(i) * 2 + 1] = sR;
    }
    f.write(reinterpret_cast<const char*>(pcm.data()), static_cast<qint64>(dataBytes));
    f.close();
    return true;
}

/// Deterministic 4-stem-capable mock separator:
/// - In 2S: Drums = 0.25 * Mix (so Residual = 0.75 * Mix)
/// - In 4S: Drums = 0.25 * Mix, Bass = 0.20 * Mix, Other = 0.15 * Mix, Vocals = 0.40 * Mix
class FourStemRatioSeparator final : public mixxx::groove::ai::IDrumsSeparator {
  public:
    explicit FourStemRatioSeparator(SINT segFrames = 8000, SINT overlapFrames = 2000)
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
                pMixStereo,
                numFrames,
                inputSampleRate,
                mixxx::groove::ai::AiStemMode::TwoStem,
                cancelFlag);
    }

    mixxx::groove::ai::SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int /*inputSampleRate*/,
            mixxx::groove::ai::AiStemMode mode,
            const std::atomic<bool>& cancelFlag) override {
        mixxx::groove::ai::SeparatorChunkResult res;
        res.mode = mode;
        if (cancelFlag.load(std::memory_order_acquire)) {
            return res;
        }
        const std::size_t samples = static_cast<std::size_t>(numFrames) * 2;
        if (mode == mixxx::groove::ai::AiStemMode::FourStem) {
            m_fourStemCalls.fetch_add(1, std::memory_order_acq_rel);
            const float fracs[4] = {0.25f, 0.20f, 0.15f, 0.40f};
            for (int s = 0; s < 4; ++s) {
                auto& dst = res.stemsStereo[static_cast<std::size_t>(s)];
                dst.resize(samples);
                for (std::size_t i = 0; i < samples; ++i) {
                    dst[i] = pMixStereo[i] * fracs[s];
                }
            }
        } else {
            m_twoStemCalls.fetch_add(1, std::memory_order_acq_rel);
            res.drumsStereo.resize(samples);
            for (std::size_t i = 0; i < samples; ++i) {
                res.drumsStereo[i] = pMixStereo[i] * 0.25f;
            }
        }
        res.ok = true;
        return res;
    }

    int twoStemCalls() const {
        return m_twoStemCalls.load(std::memory_order_acquire);
    }

    int fourStemCalls() const {
        return m_fourStemCalls.load(std::memory_order_acquire);
    }

  private:
    SINT m_segFrames;
    SINT m_overlapFrames;
    std::atomic<int> m_twoStemCalls{0};
    std::atomic<int> m_fourStemCalls{0};
};

QString step6ArtifactDir() {
    return QDir::tempPath();
}

void clickStep6Widget(QWidget* pWidget, Qt::MouseButton btn = Qt::LeftButton) {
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

class GrooveStep6BehavioralTest : public MixxxTest, SoundSourceProviderRegistration {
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
// 1. EngineDeck::processAiStems() 8-channel 4S: Acapella, Instrumental, Bass,
//    Other, live Drum Swap on Drums, and single 8-ch Keylock (+6%) scaler
// ============================================================================
TEST_F(GrooveStep6BehavioralTest, EngineDeckFourStemIsolationAcapellaInstrumentalBassAndGrooveSwap) {
    auto pSep = std::make_unique<FourStemRatioSeparator>(8000, 2000);
    auto pMockMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pSep), 32 * 1024 * 1024);
    pMockMgr->setPreferredMode(mixxx::groove::ai::AiStemMode::FourStem);

    // Install 4-stem-capable RamStemManager cleanly across PlayerManager + all decks
    Deck* pDeck1 = m_pPlayerManager->getDeck(0);
    ASSERT_NE(pDeck1, nullptr);
    EngineDeck* pEd1 = pDeck1->getEngineDeck();
    ASSERT_NE(pEd1, nullptr);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMockMgr));
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode")), 1.0);

    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_4stem_available"))),
            1.0);
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode_display"))),
            1.0);

    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString wavPath = QDir(tmpDir.path()).filePath(QStringLiteral("step6_4s_dc.wav"));
    ASSERT_TRUE(writeStep6ConstantStereoWav(wavPath, 44100, 44100 * 3, 0.8f, 0.8f));

    TrackPointer pTrack = Track::newTemporary(wavPath);
    ASSERT_TRUE(pTrack);
    pTrack->setAudioProperties(
            mixxx::audio::ChannelCount::stereo(),
            mixxx::audio::SampleRate(44100),
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(3.0));
    pTrack->trySetBeats(mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(44100),
            mixxx::audio::kStartFramePos,
            mixxx::Bpm(128.0)));
    constexpr std::size_t kBufSamples = 1024; // 512 stereo frames
    pDeck1->slotLoadTrack(pTrack, mixxx::StemChannelSelection(), true);

    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < loadDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();

    EXPECT_TRUE(pEd1->getEngineBuffer()->isAiStemActive());
    EXPECT_EQ(pEd1->getEngineBuffer()->aiStemPairCount(), 4);
    EXPECT_EQ(pEd1->getEngineBuffer()->getChannelCount(), mixxx::audio::ChannelCount::stem());
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count"))),
            4.0);
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_active"))),
            1.0);

    auto* pAiBuf = pEd1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pAiBuf, nullptr);
    EXPECT_EQ(pAiBuf->mode(), mixxx::groove::ai::AiStemMode::FourStem);
    while (!pAiBuf->isComplete() && std::chrono::steady_clock::now() < loadDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pAiBuf->isComplete());

    // Start playback & warm up CachingReader + 10 ms alpha ramp
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("play")), 1.0);
    mixxx::SampleBuffer out(kBufSamples);
    auto pumpDeck = [&](int callbacks) {
        for (int i = 0; i < callbacks; ++i) {
            m_pEngine->process(kBufSamples);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            pEd1->process(out.data(), kBufSamples);
            pEd1->postProcessLocalBpm();
            pEd1->postProcess(kBufSamples);
        }
    };
    pumpDeck(6);

    // 1) Full 4-stem mix (all unmuted): sum == original 0.8 (Drums 0.20 + Bass 0.16 + Other 0.12 + Vocals 0.32)
    EXPECT_EQ(pEd1->subChannelCount(), 4);
    EXPECT_NEAR(out[kBufSamples - 2], 0.80f, 0.04f);

    // 2) Acapella (solo Vocals = Stem 4): mute Drums(1), Bass(2), Other(3) -> output == 0.32
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute")), 1.0);
    pumpDeck(3);
    EXPECT_NEAR(out[kBufSamples - 2], 0.32f, 0.04f);

    // 3) Instrumental (mute Vocals = Stem 4, unmute 1..3) -> 0.20 + 0.16 + 0.12 == 0.48
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute")), 1.0);
    pumpDeck(3);
    EXPECT_NEAR(out[kBufSamples - 2], 0.48f, 0.04f);

    // 4) Bass-only (mute 1, 3, 4; unmute 2) -> 0.16
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute")), 1.0);
    pumpDeck(3);
    EXPECT_NEAR(out[kBufSamples - 2], 0.16f, 0.04f);

    // 5) Other-only (mute 1, 2, 4; unmute 3) -> 0.12
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute")), 0.0);
    pumpDeck(3);
    EXPECT_NEAR(out[kBufSamples - 2], 0.12f, 0.04f);

    // 6) Drum Swap live on Drums (Stem 1) with Vocals + Bass + Other active!
    // Unmute all 4 stems; replace Drums (0.20) with GrooveBank slot 0 loop (+0.45) -> 0.45 + 0.16 + 0.12 + 0.32 == 1.05
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem3]"), QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute")), 0.0);
    {
        auto pSlot = std::make_unique<mixxx::groove::GrooveSlot>();
        pSlot->name = QStringLiteral("Step6SwapLoop");
        pSlot->bpm = 128.0;
        pSlot->sampleRate = 44100.0;
        pSlot->numBeats = 4.0;
        pSlot->pcmStereo.assign(44100 * 2, 0.45f);
        m_pPlayerManager->m_pGrooveBank->setSlot(0, std::move(pSlot));
    }
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("quantize")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("drum_swap_enabled")), 1.0);
    pumpDeck(4);
    EXPECT_NEAR(out[kBufSamples - 2], 1.05f, 0.05f);

    // Verify independent Vocals mute during active Drum Swap: 1.05 - 0.32 == 0.73!
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute")), 1.0);
    pumpDeck(3);
    EXPECT_NEAR(out[kBufSamples - 2], 0.73f, 0.05f);

    // 7) Keylock ON (+6% tempo) through single 8-ch EngineBufferScale
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem4]"), QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("keylock")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("rate")), 0.75);
    pumpDeck(3);
    EXPECT_EQ(pEd1->subChannelCount(), 4);
    EXPECT_TRUE(mixxx::groove::ai::OnnxDrumsSeparator::validateFiniteSamples(
            out.data(), kBufSamples));

    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("play")), 0.0);
}

// ============================================================================
// 2. Live 2S <-> 4S switch on a playing deck + LateNight 4-row Stem panel,
//    Drums preservation, free 4S->2S RAM cache hit, and visual PNG snapshot
// ============================================================================
TEST_F(GrooveStep6BehavioralTest, LiveSwitch2STo4SAndBackOnPlayingDeckWithLateNightPanel) {
    auto pSep = std::make_unique<FourStemRatioSeparator>(8000, 2000);
    FourStemRatioSeparator* pRawSep = pSep.get();
    auto pMockMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pSep), 32 * 1024 * 1024);

    Deck* pDeck1 = m_pPlayerManager->getDeck(0);
    ASSERT_NE(pDeck1, nullptr);
    EngineDeck* pEd1 = pDeck1->getEngineDeck();
    ASSERT_NE(pEd1, nullptr);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMockMgr));

    // Start in 2S mode
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode")), 0.0);

    // Load real LateNight waveform.xml + groove_controls.xml with full fonts & PaleMoon scheme
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Regular.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Semibold.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Bold.ttf"));
    QDir::addSearchPath(QStringLiteral("skins"), QStringLiteral(RESOURCE_FOLDER "/skins"));

    QTemporaryDir skinDir;
    ASSERT_TRUE(skinDir.isValid());
    const QString skinXml = QStringLiteral(
            "<!DOCTYPE skin>\n"
            "<skin>\n"
            "  <manifest><title>Step6Test</title></manifest>\n"
            "  <Schemes>\n"
            "    <Scheme>\n"
            "      <Name>PaleMoon</Name>\n"
            "      <Style src=\"skins:LateNight/style_palemoon.qss\"/>\n"
            "    </Scheme>\n"
            "  </Schemes>\n"
            "  <ObjectName>Mixxx</ObjectName>\n"
            "  <Style src=\"skins:LateNight/style.qss\"/>\n"
            "  <Layout>vertical</Layout>\n"
            "  <Children>\n"
            "    <SetVariable name=\"ChanNum\">1</SetVariable>\n"
            "    <SetVariable name=\"Group\">[Channel1]</SetVariable>\n"
            "    <SetVariable name=\"BtnScheme\">palemoon</SetVariable>\n"
            "    <SetVariable name=\"KnobScheme\">palemoon</SetVariable>\n"
            "    <SetVariable name=\"StyleScheme\">palemoon</SetVariable>\n"
            "    <SetVariable name=\"KnobColorQuickEffect\">green</SetVariable>\n"
            "    <SetVariable name=\"PotiMinAngle\">-130</SetVariable>\n"
            "    <SetVariable name=\"PotiMaxAngle\">130</SetVariable>\n"
            "    <SetVariable name=\"ArcRadiusSmall\">10</SetVariable>\n"
            "    <SetVariable name=\"ArcRadiusBig\">14</SetVariable>\n"
            "    <SetVariable name=\"ArcThickness\">2</SetVariable>\n"
            "    <SetVariable name=\"ArcThicknessBig\">2</SetVariable>\n"
            "    <SetVariable name=\"ArcRoundCaps\">true</SetVariable>\n"
            "    <SetVariable name=\"ArcColorGain\">#ff8c00</SetVariable>\n"
            "    <SetVariable name=\"ArcColorFx12Quick\">#00c4a7</SetVariable>\n"
            "    <SetVariable name=\"BgColorWaveform\">#141416</SetVariable>\n"
            "    <SetVariable name=\"SignalColor\">#ffffff</SetVariable>\n"
            "    <SetVariable name=\"BeatColor\">#ffffff</SetVariable>\n"
            "    <SetVariable name=\"AxesColor\">#666666</SetVariable>\n"
            "    <SetVariable name=\"PlayPosColor\">#ff4400</SetVariable>\n"
            "    <SetVariable name=\"EndOfTrackColor\">#ff0000</SetVariable>\n"
            "    <SetVariable name=\"SlipBorderOutlineColor\">#00aaff</SetVariable>\n"
            "    <SetVariable name=\"PassthroughLabelColor\">#ffaa00</SetVariable>\n"
            "    <SetVariable name=\"DimBrightThresholdWaveform\">0.5</SetVariable>\n"
            "    <SetVariable name=\"CueColor\">#ff3300</SetVariable>\n"
            "    <SetVariable name=\"LoopColor\">#00cc66</SetVariable>\n"
            "    <SetVariable name=\"IntroOutroColor\">#0088ff</SetVariable>\n"
            "    <SetVariable name=\"Highlight\">[Channel1],play_indicator</SetVariable>\n"
            "    <Template src=\"skins:LateNight/waveform.xml\"/>\n"
            "    <Template src=\"skins:LateNight/decks/groove_controls.xml\"/>\n"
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
    auto* pStemCh3Row = pRoot->findChild<WWidgetGroup*>(QStringLiteral("StemCh3Row"));
    auto* pStemCh4Row = pRoot->findChild<WWidgetGroup*>(QStringLiteral("StemCh4Row"));
    auto* pStem2s = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiMode2sBtn"));
    auto* pStem4s = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiMode4sBtn"));
    const auto stemLabels = pRoot->findChildren<WStemLabel*>(QStringLiteral("StemLabel"));
    ASSERT_NE(pStemControls, nullptr);
    ASSERT_NE(pStemCh3Row, nullptr);
    ASSERT_NE(pStemCh4Row, nullptr);
    ASSERT_NE(pStem2s, nullptr);
    ASSERT_NE(pStem4s, nullptr);
    ASSERT_EQ(stemLabels.size(), 4);

    // Load stereo WAV on Deck 1 in 2S mode
    QTemporaryDir wavDir;
    ASSERT_TRUE(wavDir.isValid());
    const QString wavPath = QDir(wavDir.path()).filePath(QStringLiteral("step6_live_switch.wav"));
    ASSERT_TRUE(writeStep6ConstantStereoWav(wavPath, 44100, 44100 * 3, 0.8f, 0.8f));
    TrackPointer pTrack = Track::newTemporary(wavPath);
    ASSERT_TRUE(pTrack);
    pTrack->setAudioProperties(
            mixxx::audio::ChannelCount::stereo(),
            mixxx::audio::SampleRate(44100),
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(3.0));
    constexpr std::size_t kBufSamples = 1024;
    pDeck1->slotLoadTrack(pTrack, mixxx::StemChannelSelection(), true);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < deadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    for (WStemLabel* pLbl : stemLabels) {
        pLbl->slotTrackLoaded(pTrack);
    }
    QApplication::processEvents();

    auto* pBuf2s = pEd1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pBuf2s, nullptr);
    EXPECT_EQ(pBuf2s->mode(), mixxx::groove::ai::AiStemMode::TwoStem);
    while (!pBuf2s->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf2s->isComplete());

    // Start playing in 2S mode; mute Drums (Stem 1) and Residual (Stem 2)
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("play")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute")), 1.0);
    mixxx::SampleBuffer out(kBufSamples);
    auto pumpDeck = [&](int callbacks) {
        for (int i = 0; i < callbacks; ++i) {
            m_pEngine->process(kBufSamples);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            pEd1->process(out.data(), kBufSamples);
            pEd1->postProcessLocalBpm();
            pEd1->postProcess(kBufSamples);
        }
    };
    pumpDeck(4);
    QApplication::processEvents();

    EXPECT_EQ(pEd1->getEngineBuffer()->getChannelCount(), mixxx::audio::ChannelCount::fromInt(4));
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count"))), 2.0);
    EXPECT_FALSE(pStemCh3Row->isVisible());
    EXPECT_FALSE(pStemCh4Row->isVisible());
    EXPECT_EQ(stemLabels[0]->text(), QStringLiteral("Drums"));
    EXPECT_EQ(stemLabels[1]->text(), QStringLiteral("Residual"));

    // === LIVE SWITCH 2S -> 4S WHILE PLAYING ===
    clickStep6Widget(pStem4s, Qt::LeftButton);
    QApplication::processEvents();

    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode_display"))), 1.0);
    EXPECT_EQ(pStem4s->readDisplayValue(), 1);
    EXPECT_EQ(pEd1->getEngineBuffer()->getChannelCount(), mixxx::audio::ChannelCount::stem());
    EXPECT_EQ(pEd1->getEngineBuffer()->aiStemPairCount(), 4);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count"))), 4.0);
    EXPECT_TRUE(pStemCh3Row->isVisible());
    EXPECT_TRUE(pStemCh4Row->isVisible());
    EXPECT_EQ(stemLabels[0]->text(), QStringLiteral("Drums"));
    EXPECT_EQ(stemLabels[1]->text(), QStringLiteral("Bass"));
    EXPECT_EQ(stemLabels[2]->text(), QStringLiteral("Other"));
    EXPECT_EQ(stemLabels[3]->text(), QStringLiteral("Vocals"));
    // Stem 0 (Drums) mute preserved, Stem 1..3 reset cleanly!
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem1]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1_Stem2]"), QStringLiteral("mute"))), 0.0);

    auto* pBuf4s = pEd1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pBuf4s, nullptr);
    EXPECT_NE(pBuf4s, pBuf2s);
    EXPECT_EQ(pBuf4s->mode(), mixxx::groove::ai::AiStemMode::FourStem);
    while (!pBuf4s->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf4s->isComplete());
    EXPECT_GT(pRawSep->fourStemCalls(), 0);

    pumpDeck(6);
    // Drums muted (0.20 removed) -> Bass(0.16) + Other(0.12) + Vocals(0.32) == 0.60
    EXPECT_EQ(pEd1->subChannelCount(), 4);
    EXPECT_NEAR(out[kBufSamples - 2], 0.60f, 0.04f);

    // Visual verification PNGs of LateNight 4-Stem Panel + Groove Strip
    m_pPlayerManager->slotPollDrumSwaps();
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_status")))
            ->forceSet(2.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_progress_pct")))
            ->forceSet(100.0);
    QApplication::processEvents();

    QImage panelImg(pStemControls->size(), QImage::Format_ARGB32);
    panelImg.fill(QColor(0x18, 0x18, 0x1a));
    pStemControls->render(&panelImg);
    EXPECT_TRUE(panelImg.save(step6ArtifactDir() + QStringLiteral("/step6_latenight_stem_panel_4s.png")));

    auto* pStrip = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveStrip"));
    ASSERT_NE(pStrip, nullptr);
    pStrip->resize(440, 56);
    QApplication::processEvents();
    QImage stripImg(pStrip->size(), QImage::Format_ARGB32);
    stripImg.fill(QColor(0x1e, 0x1e, 0x20));
    pStrip->render(&stripImg);
    EXPECT_TRUE(stripImg.save(step6ArtifactDir() + QStringLiteral("/step6_latenight_groove_strip_4s.png")));

    // === LIVE SWITCH 4S -> 2S WHILE PLAYING (FREE 4S -> 2S CACHE HIT!) ===
    const int twoStemCallsBefore = pRawSep->twoStemCalls();
    const std::size_t cachedBytesBefore = m_pPlayerManager->m_pRamStemManager->totalCachedBytes();
    clickStep6Widget(pStem2s, Qt::LeftButton);
    QApplication::processEvents();

    EXPECT_EQ(pEd1->getEngineBuffer()->getChannelCount(), mixxx::audio::ChannelCount::fromInt(4));
    EXPECT_EQ(pEd1->getEngineBuffer()->aiStemPairCount(), 2);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count"))), 2.0);
    EXPECT_FALSE(pStemCh3Row->isVisible());
    EXPECT_FALSE(pStemCh4Row->isVisible());
    EXPECT_EQ(stemLabels[0]->text(), QStringLiteral("Drums"));
    EXPECT_EQ(stemLabels[1]->text(), QStringLiteral("Residual"));
    // Reused the exact warm 4S buffer at 0 ms / 0 extra bytes / 0 new inference calls!
    EXPECT_EQ(pEd1->getEngineBuffer()->getAiStemBuffer(), pBuf4s);
    EXPECT_EQ(m_pPlayerManager->m_pRamStemManager->totalCachedBytes(), cachedBytesBefore);
    EXPECT_EQ(pRawSep->twoStemCalls(), twoStemCallsBefore);

    // Run audio callback in 2S mode (Drums still muted -> Residual = 0.60!)
    pumpDeck(6);
    EXPECT_EQ(pEd1->subChannelCount(), 2);
    EXPECT_NEAR(out[kBufSamples - 2], 0.60f, 0.04f);

    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("play")), 0.0);
    pRoot->hide();
    pRoot.reset();
    qDeleteAll(skinCreatedControls);
    skinCreatedControls.clear();
}
