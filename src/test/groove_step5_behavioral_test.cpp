#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QImage>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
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
#include "controllers/legacycontrollermappingfilehandler.h"
#include "controllers/midi/legacymidicontrollermapping.h"
#include "controllers/midi/midicontroller.h"
#include "controllers/scripting/legacy/controllerscriptenginelegacy.h"
#include "effects/effectsmanager.h"
#include "engine/channelhandle.h"
#include "engine/channels/enginedeck.h"
#include "engine/enginebuffer.h"
#include "engine/enginemixer.h"
#include "engine/groove/ai/drumsseparator.h"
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
#include "widget/woverview.h"
#include "widget/wpushbutton.h"
#include "widget/wstemlabel.h"
#include "widget/wwidgetgroup.h"

namespace {

/// Write a tiny deterministic 16-bit stereo WAV file (constant DC amplitude)
/// so real CachingReader + EngineDeck::processAiStems() tests run cleanly in-process.
bool writeConstantStereoWav(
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
    writeU16(1); // PCM
    writeU16(numChannels);
    writeU32(static_cast<uint32_t>(sampleRate));
    writeU32(byteRate);
    writeU16(blockAlign);
    writeU16(bitsPerSample);
    f.write("data", 4);
    writeU32(dataBytes);

    const int16_t sL = static_cast<int16_t>(std::lround(std::clamp(amplitudeL, -1.0f, 1.0f) * 32767.0f));
    const int16_t sR = static_cast<int16_t>(std::lround(std::clamp(amplitudeR, -1.0f, 1.0f) * 32767.0f));
    std::vector<int16_t> pcm(static_cast<std::size_t>(numFrames) * 2);
    for (int i = 0; i < numFrames; ++i) {
        pcm[static_cast<std::size_t>(i) * 2] = sL;
        pcm[static_cast<std::size_t>(i) * 2 + 1] = sR;
    }
    f.write(reinterpret_cast<const char*>(pcm.data()), static_cast<qint64>(dataBytes));
    f.close();
    return true;
}

/// Deterministic mock separator: returns `drumsFraction * mix` as Drums so
/// `Residual = (1 - drumsFraction) * mix`.
class ConstantRatioSeparator final : public mixxx::groove::ai::IDrumsSeparator {
  public:
    explicit ConstantRatioSeparator(
            float drumsFraction = 0.625f, // 0.5 / 0.8 -> Drums=0.5, Residual=0.3 for 0.8 mix
            SINT segFrames = 8000,
            SINT overlapFrames = 2000)
            : m_drumsFraction(drumsFraction),
              m_segFrames(segFrames),
              m_overlapFrames(overlapFrames) {
    }

    bool isModelAvailable() const override {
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
            int /*inputSampleRate*/,
            const std::atomic<bool>& cancelFlag) override {
        mixxx::groove::ai::SeparatorChunkResult res;
        if (cancelFlag.load(std::memory_order_acquire)) {
            return res;
        }
        res.drumsStereo.resize(static_cast<std::size_t>(numFrames) * 2);
        for (SINT i = 0; i < numFrames * 2; ++i) {
            res.drumsStereo[static_cast<std::size_t>(i)] = pMixStereo[i] * m_drumsFraction;
        }
        res.ok = true;
        return res;
    }

  private:
    float m_drumsFraction;
    SINT m_segFrames;
    SINT m_overlapFrames;
};

struct Step5RecordedMidiMsg {
    unsigned char status;
    unsigned char control;
    unsigned char value;
};

class Step5MidiController : public MidiController {
  public:
    Step5MidiController()
            : MidiController(QStringLiteral("Step5BehavioralMidiController")) {
        startEngine();
        getScriptEngine()->setTesting(true);
    }

    ~Step5MidiController() override {
        stopEngine();
    }

    using MidiController::applyMapping;

    void clearRecorded() {
        m_sent.clear();
    }

    int lastValueFor(unsigned char status, unsigned char control) const {
        for (auto it = m_sent.rbegin(); it != m_sent.rend(); ++it) {
            if (it->status == status && it->control == control) {
                return static_cast<int>(it->value);
            }
        }
        return -1;
    }

    QJSValue evaluateJs(const QString& code) {
        return getScriptEngine()->jsEngine()->evaluate(code);
    }

    PhysicalTransportProtocol getPhysicalTransportProtocol() const override {
        return PhysicalTransportProtocol::USB;
    }
    DataRepresentationProtocol getDataRepresentationProtocol() const override {
        return DataRepresentationProtocol::MIDI;
    }
    QString getVendorString() const override {
        return QStringLiteral("TestVendor");
    }
    std::optional<uint16_t> getVendorId() const override {
        return std::nullopt;
    }
    QString getProductString() const override {
        return QStringLiteral("TestProduct");
    }
    std::optional<uint16_t> getProductId() const override {
        return std::nullopt;
    }
    QString getSerialNumber() const override {
        return QStringLiteral("0000");
    }
    std::optional<uint8_t> getUsbInterfaceNumber() const override {
        return std::nullopt;
    }

  protected:
    void sendShortMsg(unsigned char status, unsigned char byte1, unsigned char byte2) override {
        m_sent.push_back(Step5RecordedMidiMsg{status, byte1, byte2});
    }
    bool sendBytes(const QByteArray&) override {
        return true;
    }

  private:
    int open(const QString&) override {
        return 0;
    }
    int close() override {
        return 0;
    }
    std::vector<Step5RecordedMidiMsg> m_sent;
};

QString step5ArtifactDir() {
    return QDir::tempPath();
}

void clickStep5Widget(QWidget* pWidget, Qt::MouseButton button = Qt::LeftButton) {
    ASSERT_NE(pWidget, nullptr);
    const QPoint center = pWidget->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress,
            QPointF(center),
            pWidget->mapToGlobal(QPointF(center)),
            button,
            button,
            Qt::NoModifier);
    QApplication::sendEvent(pWidget, &press);
    QMouseEvent release(QEvent::MouseButtonRelease,
            QPointF(center),
            pWidget->mapToGlobal(QPointF(center)),
            button,
            Qt::NoButton,
            Qt::NoModifier);
    QApplication::sendEvent(pWidget, &release);
    QApplication::processEvents();
}

} // namespace

class GrooveStep5BehavioralTest : public MixxxTest, SoundSourceProviderRegistration {
  protected:
    void SetUp() override {
        WaveformWidgetFactory::createInstance();
        WaveformWidgetFactory::instance()->setConfig(config());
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
// 1. EngineDeck::processAiStems() — 2-Stem Mute, Volume, VU, QuickEffect sub-channels,
//    simultaneous DrumSwap, live AI toggle, and native stem isolation
// ============================================================================
TEST_F(GrooveStep5BehavioralTest, EngineDeckTwoStemMuteVolumeVuAndDrumSwap) {
    // Inject deterministic mock RamStemManager into PlayerManager & all Decks.
    auto pMockMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<ConstantRatioSeparator>(0.625f, 8000, 2000),
            16 * 1024 * 1024);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMockMgr));
    Deck* pDeck1 = m_pPlayerManager->getDeck(0);
    ASSERT_NE(pDeck1, nullptr);
    EngineDeck* pEngDeck1 = pDeck1->getEngineDeck();
    ASSERT_NE(pEngDeck1, nullptr);

    // Load a synthetic constant 0.8 stereo WAV track (Drums=0.5, Residual=0.3).
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString wavPath = QDir(tmpDir.path()).filePath(QStringLiteral("const_08.wav"));
    ASSERT_TRUE(writeConstantStereoWav(wavPath, 44100, 44100, 0.8f, 0.8f));

    TrackPointer pTrack = Track::newTemporary(wavPath);
    ASSERT_TRUE(pTrack);
    pTrack->setAudioProperties(
            mixxx::audio::ChannelCount::stereo(),
            mixxx::audio::SampleRate(44100),
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(1.0));
    pTrack->trySetBeats(mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(44100),
            mixxx::audio::kStartFramePos,
            mixxx::Bpm(120.0)));

    const QString ch1 = QStringLiteral("[Channel1]");
    const QString gg1 = QStringLiteral("[Channel1_groove]");
    const QString stem1 = QStringLiteral("[Channel1_Stem1]");
    const QString stem2 = QStringLiteral("[Channel1_Stem2]");

    // Load track via Deck::slotLoadTrack and pump EngineMixer so EngineWorkerScheduler
    // executes CachingReaderWorker and delivers trackLoaded().
    constexpr std::size_t kBufSamples = 1024; // 512 stereo frames
    pDeck1->slotLoadTrack(pTrack, mixxx::StemChannelSelection(), true);
    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pEngDeck1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < loadDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEngDeck1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();

    // Verify [Channel1],stem_count == 2 and [Channel1_groove],ai_stem_active == 1,
    // and Track::getStemInfo() was NEVER mutated!
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(ch1, QStringLiteral("stem_count"))), 2.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_active"))), 1.0);
    EXPECT_TRUE(pTrack->getStemInfo().isEmpty());

    // Wait for mock AI separation to reach 100% Ready.
    auto* pAiBuf = pEngDeck1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pAiBuf, nullptr);
    const auto sepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pAiBuf->isComplete() && std::chrono::steady_clock::now() < sepDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pAiBuf->isComplete());

    // Pump engine callbacks so CachingReader primes audio, ReadAheadManager alpha ramps to 1.0,
    // and EngineDeck::processAiStems() settles.
    mixxx::SampleBuffer outBuf(kBufSamples);
    auto pumpDeck = [&](int callbacks) {
        for (int i = 0; i < callbacks; ++i) {
            m_pEngine->process(kBufSamples);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            pEngDeck1->process(outBuf.data(), kBufSamples);
            pEngDeck1->postProcessLocalBpm();
            pEngDeck1->postProcess(kBufSamples);
        }
    };

    ControlObject::set(ConfigKey(ch1, QStringLiteral("play")), 1.0);
    pumpDeck(6);
    pEngDeck1->pollDrumSwap();

    // Active 2-stem sub-channels must be exposed to ChannelMixer for per-stem QuickEffect!
    EXPECT_EQ(pEngDeck1->subChannelCount(), 2);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready"))), 1.0);

    // Unity check: Drums (~0.5) + Residual (~0.3) == ~0.8
    EXPECT_NEAR(outBuf[kBufSamples - 2], 0.8f, 0.05f);
    EXPECT_GT(ControlObject::get(ConfigKey(stem1, QStringLiteral("vu_meter"))), 0.1);
    EXPECT_GT(ControlObject::get(ConfigKey(stem2, QStringLiteral("vu_meter"))), 0.05);

    // Mute Stem 1 (Drums) -> output must isolate Residual (~0.3)!
    ControlObject::set(ConfigKey(stem1, QStringLiteral("mute")), 1.0);
    pumpDeck(3);
    EXPECT_NEAR(outBuf[kBufSamples - 2], 0.3f, 0.04f);

    // Unmute Stem 1, Mute Stem 2 (Residual) -> output must isolate Drums (~0.5)!
    ControlObject::set(ConfigKey(stem1, QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(stem2, QStringLiteral("mute")), 1.0);
    pumpDeck(3);
    EXPECT_NEAR(outBuf[kBufSamples - 2], 0.5f, 0.04f);

    // Volume scaling on both stems: Drums * 0.5 (=0.25) + Residual * 0.5 (=0.15) = 0.40
    ControlObject::set(ConfigKey(stem2, QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(stem1, QStringLiteral("volume")), 0.5);
    ControlObject::set(ConfigKey(stem2, QStringLiteral("volume")), 0.5);
    pumpDeck(3);
    EXPECT_NEAR(outBuf[kBufSamples - 2], 0.4f, 0.05f);

    // Simultaneous Drum Swap (constant -0.2 loop) + Residual muted ->
    // Drums stem gets replaced by Groove loop (-0.2) and scaled by Stem 1 volume (1.0)!
    ControlObject::set(ConfigKey(stem1, QStringLiteral("volume")), 1.0);
    ControlObject::set(ConfigKey(stem2, QStringLiteral("mute")), 1.0);
    auto pSlot = std::make_unique<mixxx::groove::GrooveSlot>();
    pSlot->name = QStringLiteral("TestSwapConst");
    pSlot->sampleRate = 44100.0;
    pSlot->bpm = 120.0;
    pSlot->numBeats = 4.0;
    pSlot->pcmStereo.assign(44100 * 2, -0.2f);
    m_pPlayerManager->m_pGrooveBank->setSlot(0, std::move(pSlot));
    ControlObject::set(ConfigKey(ch1, QStringLiteral("quantize")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 1.0);
    pumpDeck(4);
    EXPECT_NEAR(outBuf[kBufSamples - 2], -0.2f, 0.05f);

    // Turn Swap off and restore stem controls
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 0.0);
    ControlObject::set(ConfigKey(stem2, QStringLiteral("mute")), 0.0);
    ControlObject::set(ConfigKey(stem2, QStringLiteral("volume")), 1.0);

    // Toggle AI OFF -> stem_count drops to 0, ai_stem_active == 0, subChannelCount == 0 (clean passthrough)
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 0.0);
    pumpDeck(4);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(ch1, QStringLiteral("stem_count"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_active"))), 0.0);
    EXPECT_EQ(pEngDeck1->subChannelCount(), 0);
    EXPECT_NEAR(outBuf[kBufSamples - 2], 0.8f, 0.05f);

    // Toggle AI back ON -> stem_count returns to 2 immediately!
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 1.0);
    pumpDeck(4);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(ch1, QStringLiteral("stem_count"))), 2.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_active"))), 1.0);
    EXPECT_EQ(pEngDeck1->subChannelCount(), 2);

    // Stop and eject cleanly
    ControlObject::set(ConfigKey(ch1, QStringLiteral("play")), 0.0);
    pumpDeck(2);
    pEngDeck1->getEngineBuffer()->ejectTrack();
    QApplication::processEvents();
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(ch1, QStringLiteral("stem_count"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_active"))), 0.0);
}

// ============================================================================
// 2. LateNight Stem Panel (2S vs 4S rows, WStemLabel virtual labels, no DB pollution)
//    + Selectors (2S|4S & RAM|.STEM) + Persistence + Headless PNG screenshots
// ============================================================================
TEST_F(GrooveStep5BehavioralTest, LateNightStemPanelTwoStemVirtualLabelsAndSelectorsRender) {
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Regular.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Semibold.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Bold.ttf"));
    QDir::addSearchPath(QStringLiteral("skins"), QStringLiteral(RESOURCE_FOLDER "/skins"));

    QTemporaryDir skinDir;
    ASSERT_TRUE(skinDir.isValid());
    const QString skinXml = QStringLiteral(
            "<!DOCTYPE skin>\n"
            "<skin>\n"
            "  <manifest><title>TestStep5StemAndGroove</title></manifest>\n"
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
    pRoot->resize(520, 210);
    pRoot->show();
    QApplication::processEvents();

    auto* pStemControls = pRoot->findChild<WWidgetGroup*>(QStringLiteral("StemControls"));
    auto* pNoStemLabel = pRoot->findChild<WLabel*>(QStringLiteral("NoStemLabel"));
    auto* pStemCh3Row = pRoot->findChild<WWidgetGroup*>(QStringLiteral("StemCh3Row"));
    auto* pStemCh4Row = pRoot->findChild<WWidgetGroup*>(QStringLiteral("StemCh4Row"));
    const auto stemLabels = pRoot->findChildren<WStemLabel*>(QStringLiteral("StemLabel"));
    ASSERT_NE(pStemControls, nullptr);
    ASSERT_NE(pNoStemLabel, nullptr);
    ASSERT_NE(pStemCh3Row, nullptr);
    ASSERT_NE(pStemCh4Row, nullptr);
    ASSERT_EQ(stemLabels.size(), 4);

    // State A: stem_count == 0 -> "Track has no STEMs" visible
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count")))
            ->forceSet(0.0);
    QApplication::processEvents();
    EXPECT_TRUE(pNoStemLabel->isVisible());

    // State B: stem_count == 2 (AI 2-Stem) -> NoStemLabel HIDDEN, rows 1-2 visible ("Drums" / "Residual"), rows 3-4 HIDDEN!
    TrackPointer pStereoTrack = Track::newTemporary(QStringLiteral("virtual_ai_track.mp3"));
    ASSERT_TRUE(pStereoTrack->getStemInfo().isEmpty());
    for (WStemLabel* pLbl : stemLabels) {
        pLbl->slotTrackLoaded(pStereoTrack);
    }
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_active")))
            ->forceSet(1.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count")))
            ->forceSet(2.0);
    QApplication::processEvents();

    EXPECT_FALSE(pNoStemLabel->isVisible());
    EXPECT_TRUE(stemLabels[0]->isVisible());
    EXPECT_TRUE(stemLabels[1]->isVisible());
    EXPECT_FALSE(pStemCh3Row->isVisible());
    EXPECT_FALSE(pStemCh4Row->isVisible());
    EXPECT_EQ(stemLabels[0]->text(), QStringLiteral("Drums"));
    EXPECT_EQ(stemLabels[1]->text(), QStringLiteral("Residual"));
    EXPECT_EQ(stemLabels[0]->palette().color(QPalette::WindowText), QColor(0x00, 0xd2, 0xaf));
    EXPECT_EQ(stemLabels[1]->palette().color(QPalette::WindowText), QColor(0xe0, 0x96, 0x38));
    // Crucial architectural invariant: Track DB metadata was NEVER polluted!
    EXPECT_TRUE(pStereoTrack->getStemInfo().isEmpty());

    // Verify 2S|4S & RAM|.STEM selectors synchronized across StemControls & GrooveStrip + mixxx.cfg persistence!
    auto* pStem2s = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiMode2sBtn"));
    auto* pStem4s = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiMode4sBtn"));
    auto* pStemRam = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiStorageRamBtn"));
    auto* pStemDisk = pRoot->findChild<WPushButton*>(QStringLiteral("StemAiStorageDiskBtn"));
    auto* pGroove2s = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiMode2sBtn"));
    auto* pGroove4s = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiMode4sBtn"));
    auto* pGrooveStorOverlay = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiStorageOverlay"));
    auto* pGrooveStor = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiStorageBtn"));
    ASSERT_NE(pStem2s, nullptr);
    ASSERT_NE(pStem4s, nullptr);
    ASSERT_NE(pStemRam, nullptr);
    ASSERT_NE(pStemDisk, nullptr);
    ASSERT_NE(pGroove2s, nullptr);
    ASSERT_NE(pGroove4s, nullptr);
    ASSERT_NE(pGrooveStorOverlay, nullptr);
    ASSERT_NE(pGrooveStor, nullptr);

    // Default state: 2S active (0), RAM active (0)
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode_display"))), 0.0);
    EXPECT_EQ(pStem2s->readDisplayValue(), 1);
    EXPECT_EQ(pGroove2s->readDisplayValue(), 1);
    EXPECT_EQ(pStemRam->readDisplayValue(), 1);
    EXPECT_EQ(pGrooveStor->readDisplayValue(), 0);

    // Click 4S in StemControls -> mode=1 persisted, display=2 (amber fallback to 2S in Step 5), synced to GrooveStrip!
    clickStep5Widget(pStem4s, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode_display"))), 2.0);
    EXPECT_EQ(config()->getValue(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode")), 0), 1);
    EXPECT_EQ(pStem4s->readDisplayValue(), 2);
    EXPECT_EQ(pGroove4s->readDisplayValue(), 2);

    // Click .STEM in StemControls -> storage=1 persisted, display=2 (amber predisposto Step 7), synced to GrooveStrip!
    clickStep5Widget(pStemDisk, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage_display"))), 2.0);
    EXPECT_EQ(config()->getValue(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage")), 0), 1);
    EXPECT_EQ(pStemDisk->readDisplayValue(), 2);
    EXPECT_EQ(pGrooveStor->readDisplayValue(), 2);

    // Toggle back to RAM via GrooveStrip single-button overlay toggle and 2S via GrooveStrip 2S button!
    clickStep5Widget(pGrooveStorOverlay, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage"))), 0.0);
    EXPECT_EQ(pStemRam->readDisplayValue(), 1);
    EXPECT_EQ(pGrooveStor->readDisplayValue(), 0);

    clickStep5Widget(pGroove2s, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 0.0);
    EXPECT_EQ(pStem2s->readDisplayValue(), 1);

    // Capture crisp visual screenshot of LateNight 2-Stem Panel + updated Groove Strip!
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_status")))
            ->forceSet(2.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_progress_pct")))
            ->forceSet(100.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_chunk_ready")))
            ->forceSet(1.0);
    QApplication::processEvents();

    QImage panelImg(pStemControls->size(), QImage::Format_ARGB32);
    panelImg.fill(QColor(0x18, 0x18, 0x1a));
    pStemControls->render(&panelImg);
    EXPECT_TRUE(panelImg.save(step5ArtifactDir() + QStringLiteral("/step5_latenight_stem_panel_2s.png")));

    auto* pStrip = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveStrip"));
    ASSERT_NE(pStrip, nullptr);
    pStrip->resize(440, 56);
    QApplication::processEvents();
    QImage stripImg(pStrip->size(), QImage::Format_ARGB32);
    stripImg.fill(QColor(0x1e, 0x1e, 0x20));
    pStrip->render(&stripImg);
    EXPECT_TRUE(stripImg.save(step5ArtifactDir() + QStringLiteral("/step5_latenight_groove_strip.png")));

    // State C: stem_count == 4 (virtual 4S ready for Step 6) -> all 4 rows visible with Drums/Bass/Other/Vocals
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count")))
            ->forceSet(4.0);
    QApplication::processEvents();
    EXPECT_TRUE(pStemCh3Row->isVisible());
    EXPECT_TRUE(pStemCh4Row->isVisible());
    EXPECT_EQ(stemLabels[0]->text(), QStringLiteral("Drums"));
    EXPECT_EQ(stemLabels[1]->text(), QStringLiteral("Bass"));
    EXPECT_EQ(stemLabels[2]->text(), QStringLiteral("Other"));
    EXPECT_EQ(stemLabels[3]->text(), QStringLiteral("Vocals"));
    EXPECT_TRUE(pStereoTrack->getStemInfo().isEmpty());

    pRoot->hide();
    pRoot.reset();
    qDeleteAll(skinCreatedControls);
    skinCreatedControls.clear();
}

// ============================================================================
// 3. WOverview AI chunk bar stays visible with stem_count==2 & ai_stem_active==1,
//    plus [DrumSwap],ai_cache_tracks / ai_cache_mb / ai_cache_clear metrics
// ============================================================================
TEST_F(GrooveStep5BehavioralTest, WOverviewDrawsAiChunksWithStemCount2AndCacheMetrics) {
    auto pMockMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<ConstantRatioSeparator>(0.5f, 4000, 1000),
            16 * 1024 * 1024);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMockMgr));

    TrackPointer pTrack = Track::newTemporary(QStringLiteral("step5_overview_ai2s.wav"));
    const QString key = mixxx::groove::ai::RamStemManager::makeTrackKey(pTrack);
    auto reader = [](SINT s, SINT e, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(e - s) * 2, 0.25f);
        return true;
    };
    // ~1.1 MiB buffer (300000 stereo int16 frames = 1.2 MB) so ai_cache_mb rounds to 1 MiB
    auto* pBuf = m_pPlayerManager->m_pRamStemManager->attachTrack(
            key, QString(), pTrack, 44100, 300000, reader);
    ASSERT_NE(pBuf, nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf->isComplete());

    // Poll PlayerManager cache COs -> must reflect 1 cached track and 1 MiB!
    m_pPlayerManager->slotPollDrumSwaps();
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_tracks"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_mb"))), 1.0);
    EXPECT_GE(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_limit_mb"))), 256.0);

    // Render WOverview with stem_count=2 AND ai_stem_active=1 -> cyan Ready bar MUST be drawn!
    WOverview overview(QStringLiteral("[Channel1]"), m_pPlayerManager.get(), config(), nullptr);
    overview.resize(400, 48);
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_enabled")), 1.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_status")))
            ->forceSet(2.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1_groove]"), QStringLiteral("ai_stem_active")))
            ->forceSet(1.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count")))
            ->forceSet(2.0);
    overview.initWithTrack(pTrack);
    QApplication::processEvents();

    QImage img(400, 48, QImage::Format_ARGB32);
    img.fill(QColor(0x18, 0x18, 0x1a));
    overview.render(&img);
    const QColor cBar = img.pixelColor(200, 46);
    // Cyan Ready color (0, 210, 175) blended on dark bg -> G & B strongly elevated vs R!
    EXPECT_GT(cBar.green(), cBar.red() + 60);
    EXPECT_GT(cBar.blue(), cBar.red() + 40);

    // Unpin track and trigger [DrumSwap],ai_cache_clear -> cache drops to 0 tracks & 0 MB!
    m_pPlayerManager->m_pRamStemManager->detachTrack(pBuf);
    ControlObject::set(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_clear")), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_tracks"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_mb"))), 0.0);
}

// ============================================================================
// 4. Controller LED compatibility: FLX4 & GRV6 preserve AI-waiting double-flash
//    cadence when stem_count == 2 and ai_stem_active == 1
// ============================================================================
TEST_F(GrooveStep5BehavioralTest, FLX4AndGRV6KeepAiWaitingBlinkWhenStemCountIs2) {
    const QString controllersDir = QStringLiteral(RESOURCE_FOLDER "/controllers");
    const QString gg1 = QStringLiteral("[Channel1_groove]");
    const QString ch1 = QStringLiteral("[Channel1]");

    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_slot_loaded")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_armed")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_active")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(ch1, QStringLiteral("stem_count")))->forceSet(2.0);

    // Pioneer DDJ-FLX4: double-flash pattern [1,0,1,0,0,0,0,0] on Pad 1 (0x97, 0x10)
    {
        auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
                QFileInfo(controllersDir + QStringLiteral("/Pioneer-DDJ-FLX4.midi.xml")),
                QDir(controllersDir));
        ASSERT_NE(pMapping, nullptr);
        Step5MidiController ctrl;
        ctrl.setMapping(pMapping);
        ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

        std::vector<int> pattern;
        for (int t = 0; t < 8; ++t) {
            ctrl.clearRecorded();
            ctrl.evaluateJs(QStringLiteral(
                    "PioneerDDJFLX4.grooveBlinkTick = %1; "
                    "PioneerDDJFLX4.updateGroovePadLights('[Channel1]');").arg(t));
            pattern.push_back(ctrl.lastValueFor(0x97, 0x10) > 0 ? 1 : 0);
        }
        EXPECT_EQ(pattern, (std::vector<int>{1, 0, 1, 0, 0, 0, 0, 0}));
    }

    // Pioneer DDJ-GRV6: double-flash pattern [1,0,1,0,0,0,0,0] on Drum Swap LED (0x90, 0x70)
    {
        auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
                QFileInfo(controllersDir + QStringLiteral("/Pioneer-DDJ-GRV6.midi.xml")),
                QDir(controllersDir));
        ASSERT_NE(pMapping, nullptr);
        Step5MidiController ctrl;
        ctrl.setMapping(pMapping);
        ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

        std::vector<int> pattern;
        for (int t = 0; t < 8; ++t) {
            ctrl.clearRecorded();
            ctrl.evaluateJs(QStringLiteral(
                    "PioneerDDJGRV6.grooveBlinkTick = %1; "
                    "PioneerDDJGRV6.updateGrooveLights('[Channel1]');").arg(t));
            pattern.push_back(ctrl.lastValueFor(0x90, 0x70) > 0 ? 1 : 0);
        }
        EXPECT_EQ(pattern, (std::vector<int>{1, 0, 1, 0, 0, 0, 0, 0}));
    }
}
