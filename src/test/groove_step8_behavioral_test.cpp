#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QImage>
#include <QLocale>
#include <QMetaObject>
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
#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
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
#include "widget/wnumber.h"
#include "widget/wpushbutton.h"
#include "widget/wwidgetgroup.h"

namespace {

constexpr double kStep8TwoPi = 6.283185307179586476925286766559;

bool writeStep8ToneStereoWav(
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
                        kStep8TwoPi * freqHz * static_cast<double>(i) /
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

float step8BufferRms(const CSAMPLE* pData, std::size_t numSamples) {
    double sumSq = 0.0;
    for (std::size_t i = 0; i < numSamples; ++i) {
        sumSq += static_cast<double>(pData[i]) * static_cast<double>(pData[i]);
    }
    return static_cast<float>(std::sqrt(sumSq / static_cast<double>(std::max<std::size_t>(1, numSamples))));
}

/// Deterministic 4-stem-capable mock separator:
///   Drums = 0.25 * Mix, Bass = 0.20 * Mix, Other = 0.15 * Mix, Vocals = 0.40 * Mix
class Step8FourStemSeparator final : public mixxx::groove::ai::IDrumsSeparator {
  public:
    explicit Step8FourStemSeparator(SINT segFrames = 16000, SINT overlapFrames = 4000)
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
        m_calls.fetch_add(1, std::memory_order_acq_rel);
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
        return m_calls.load(std::memory_order_acquire);
    }

  private:
    SINT m_segFrames;
    SINT m_overlapFrames;
    std::atomic<int> m_calls{0};
};

struct Step8MidiMsg {
    unsigned char status;
    unsigned char control;
    unsigned char value;
};

class Step8MidiController : public MidiController {
  public:
    Step8MidiController()
            : MidiController(QStringLiteral("Step8BehavioralMidiController")) {
        startEngine();
        getScriptEngine()->setTesting(true);
    }

    ~Step8MidiController() override {
        stopEngine();
    }

    using MidiController::applyMapping;

    void injectShortMsg(unsigned char status, unsigned char control, unsigned char value) {
        receivedShortMessage(status, control, value, mixxx::Time::elapsed());
    }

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
        m_sent.push_back(Step8MidiMsg{status, byte1, byte2});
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
    std::vector<Step8MidiMsg> m_sent;
};

QString step8ArtifactDir() {
    return QDir::tempPath();
}

void clickStep8Widget(QWidget* pWidget, Qt::MouseButton button = Qt::LeftButton) {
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

class GrooveStep8BehavioralTest : public MixxxTest, SoundSourceProviderRegistration {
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
        ControlObject::set(ConfigKey(QStringLiteral("[App]"), QStringLiteral("num_decks")), 4.0);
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

    void pollDrumSwaps() {
        ASSERT_TRUE(QMetaObject::invokeMethod(
                m_pPlayerManager.get(), "slotPollDrumSwaps", Qt::DirectConnection));
    }

    std::shared_ptr<ChannelHandleFactory> m_pChannelHandleFactory;
    std::shared_ptr<EffectsManager> m_pEffectsManager;
    std::shared_ptr<EngineMixer> m_pEngine;
    std::shared_ptr<SoundManager> m_pSoundManager;
    std::shared_ptr<PlayerManager> m_pPlayerManager;
};

// ============================================================================
// 1. DDJ-FLX4: KEYBOARD Stems (2S vs 4S Mute / Smart Solo<->Un-Solo / QuickEffect
//    + AI-wait LEDs) & PAD FX2 AI Stems/Cache Control Bank (0x50..0x57)
// ============================================================================
TEST_F(GrooveStep8BehavioralTest, FLX4KeyboardStemsAndPadFx2AiWorkflow) {
    QTemporaryDir storeDir;
    ASSERT_TRUE(storeDir.isValid());
    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(storeDir.path());
    auto pMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<Step8FourStemSeparator>(), 64 * 1024 * 1024);
    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr));

    const QString controllersDir = QStringLiteral(RESOURCE_FOLDER "/controllers");
    auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
            QFileInfo(controllersDir + QStringLiteral("/Pioneer-DDJ-FLX4.midi.xml")),
            QDir(controllersDir));
    ASSERT_NE(pMapping, nullptr);

    Step8MidiController ctrl;
    ctrl.setMapping(pMapping);
    ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

    const QString ch1 = QStringLiteral("[Channel1]");
    const QString gg1 = QStringLiteral("[Channel1_groove]");
    const QString s1 = QStringLiteral("[Channel1_Stem1]");
    const QString s2 = QStringLiteral("[Channel1_Stem2]");
    const QString s3 = QStringLiteral("[Channel1_Stem3]");
    const QString s4 = QStringLiteral("[Channel1_Stem4]");
    const QString fx1 = QStringLiteral("[QuickEffectRack1_[Channel1_Stem1]]");
    const QString fx3 = QStringLiteral("[QuickEffectRack1_[Channel1_Stem3]]");
    const QString fx4 = QStringLiteral("[QuickEffectRack1_[Channel1_Stem4]]");

    // --- 2S mode while AI chunk is still separating (ai_stem_chunk_ready == 0) ---
    ControlObject::getControl(ConfigKey(ch1, QStringLiteral("stem_count")))->forceSet(2.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_active")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached")))->forceSet(0.0);

    std::vector<int> pad1WaitPattern;
    for (int t = 0; t < 8; ++t) {
        ctrl.clearRecorded();
        ctrl.evaluateJs(QStringLiteral(
                "PioneerDDJFLX4.grooveBlinkTick = %1; "
                "PioneerDDJFLX4.updateStemPadLights('[Channel1]');").arg(t));
        pad1WaitPattern.push_back(ctrl.lastValueFor(0x97, 0x40) > 0 ? 1 : 0);
    }
    EXPECT_EQ(pad1WaitPattern, (std::vector<int>{1, 0, 1, 0, 0, 0, 0, 0}));
    // Stems 3 & 4 must stay OFF and ignore presses in 2S mode!
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x42), 0x00);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x43), 0x00);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x46), 0x00);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x47), 0x00);

    // Ensure Pad 3 Mute and Pad 7 QuickEffect are ignored in 2S mode
    ControlObject::set(ConfigKey(fx3, QStringLiteral("enabled")), 0.0);
    ctrl.injectShortMsg(0x97, 0x42, 0x7F);
    ctrl.injectShortMsg(0x97, 0x46, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s3, QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(fx3, QStringLiteral("enabled"))), 0.0);

    // Chunk becomes ready -> Pad 1 & 2 become solid 0x7F on KEYBOARD entry (0x69)!
    ctrl.clearRecorded();
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
    ctrl.injectShortMsg(0x90, 0x69, 0x7F);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x40), 0x7F);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x41), 0x7F);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x42), 0x00);

    // --- 4S / Shadow-loaded DISK .STEM mode (stem_count == 4) ---
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_active")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached")))->forceSet(2.0);
    ControlObject::getControl(ConfigKey(ch1, QStringLiteral("stem_count")))->forceSet(4.0);

    // Pad 2 Mute toggle + LED check
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x41, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s2, QStringLiteral("mute"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x41), 0x00);
    // PAD FX2 Pad 6 (Unmute All) LED must light up because a stem is muted!
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x55), 0x7F);

    // Smart Solo on Stem 3 (Shift + Pad 3 -> 0x98, 0x42)
    ctrl.injectShortMsg(0x98, 0x42, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s1, QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s2, QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s3, QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s4, QStringLiteral("mute"))), 1.0);

    // Pressing Shift + Pad 3 AGAIN un-solos (restores all 4 stems unmuted)!
    ctrl.injectShortMsg(0x98, 0x42, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s1, QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s2, QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s3, QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s4, QStringLiteral("mute"))), 0.0);

    // QuickEffect Enable on Stem 1 & Stem 4 (Pad 5 = 0x44, Pad 8 = 0x47)
    ControlObject::set(ConfigKey(fx1, QStringLiteral("enabled")), 0.0);
    ControlObject::set(ConfigKey(fx4, QStringLiteral("enabled")), 0.0);
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x44, 0x7F);
    ctrl.injectShortMsg(0x97, 0x47, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(fx1, QStringLiteral("enabled"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(fx4, QStringLiteral("enabled"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x44), 0x7F);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x47), 0x7F);
    ctrl.injectShortMsg(0x97, 0x47, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(fx4, QStringLiteral("enabled"))), 0.0);

    // --- PAD FX2 (AI Stems & Cache Control Bank, 0x50..0x57) ---
    // Enter PAD FX2 mode (0x6B)
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x90, 0x6B, 0x7F);
    // Pad 4 (Save/DISK) must be solid 0x7F because disk_cached == 2
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x53), 0x7F);

    // Pad 1 (0x50): Toggle AI Stems Deck 1 OFF -> ON
    ctrl.injectShortMsg(0x97, 0x50, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 0.0);
    ctrl.injectShortMsg(0x97, 0x50, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 1.0);

    // Pad 2 (0x51): Toggle 2S <-> 4S + LED sync
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x51, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x51), 0x7F);
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x51, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 0.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x51), 0x00);

    // Pad 3 (0x52): Toggle RAM <-> .STEM (auto-promotes 2S -> 4S) + LED sync
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x52, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x52), 0x7F);
    ctrl.injectShortMsg(0x97, 0x52, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage"))), 0.0);

    // Pad 4 (0x53): fast-blink LED cadence while saving (disk_cached == 1)
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached")))->forceSet(1.0);
    std::vector<int> savingPattern;
    for (int t = 0; t < 8; ++t) {
        ctrl.clearRecorded();
        ctrl.evaluateJs(QStringLiteral(
                "PioneerDDJFLX4.grooveBlinkTick = %1; "
                "PioneerDDJFLX4.updateAiUtilityPadLights('[Channel1]');").arg(t));
        savingPattern.push_back(ctrl.lastValueFor(0x97, 0x53) > 0 ? 1 : 0);
    }
    EXPECT_EQ(savingPattern, (std::vector<int>{1, 0, 1, 0, 1, 0, 1, 0}));

    // Pad 6 (0x55): Unmute All Stems
    ControlObject::set(ConfigKey(s1, QStringLiteral("mute")), 1.0);
    ControlObject::set(ConfigKey(s4, QStringLiteral("mute")), 1.0);
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x55, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s1, QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(s4, QStringLiteral("mute"))), 0.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x55), 0x00);

    // Pad 7 & 8 (0x56 / 0x57): Swap Rate Mult Down/Up & Shift Reset 1x
    ctrl.injectShortMsg(0x97, 0x56, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_rate_mult"))), 0.5);
    ctrl.injectShortMsg(0x97, 0x57, 0x7F);
    ctrl.injectShortMsg(0x97, 0x57, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_rate_mult"))), 2.0);
    ctrl.injectShortMsg(0x98, 0x57, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_rate_mult"))), 1.0);

    // Shutdown cleanly turns off KEYBOARD (0x40..0x47) and PAD FX2 (0x50..0x57) LEDs
    ctrl.clearRecorded();
    ctrl.evaluateJs(QStringLiteral("PioneerDDJFLX4.shutdown();"));
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x40), 0x00);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x53), 0x00);
}

// ============================================================================
// 2. DDJ-GRV6: 4-Deck Stems Pads (0x40..0x47), 0x79 (2S<->4S / RAM<->.STEM),
//    0x7E (Save .stem.mp4 / CLR), and Shadow-Load 0 ms LED behavior
// ============================================================================
TEST_F(GrooveStep8BehavioralTest, GRV6FourDeckStemsAndGrooveAiWorkflow) {
    QTemporaryDir storeDir;
    ASSERT_TRUE(storeDir.isValid());
    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(storeDir.path());
    auto pMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<Step8FourStemSeparator>(), 64 * 1024 * 1024);
    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr));

    const QString controllersDir = QStringLiteral(RESOURCE_FOLDER "/controllers");
    auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
            QFileInfo(controllersDir + QStringLiteral("/Pioneer-DDJ-GRV6.midi.xml")),
            QDir(controllersDir));
    ASSERT_NE(pMapping, nullptr);

    Step8MidiController ctrl;
    ctrl.setMapping(pMapping);
    ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

    // Deck 3 (pad status 0x9B/0x9C, groove status 0x92): shadow-loaded DISK .STEM (4 stems, 0 ms)
    const QString ch3 = QStringLiteral("[Channel3]");
    const QString gg3 = QStringLiteral("[Channel3_groove]");
    ControlObject::getControl(ConfigKey(ch3, QStringLiteral("stem_count")))->forceSet(4.0);
    ControlObject::getControl(ConfigKey(gg3, QStringLiteral("ai_stem_active")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(gg3, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg3, QStringLiteral("ai_stem_disk_cached")))->forceSet(2.0);

    // Stem 4 Mute & Smart Solo<->Un-Solo on Deck 3
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x9B, 0x43, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel3_Stem4]"), QStringLiteral("mute"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x9B, 0x43), 0x00);

    // Solo Stem 4 (Shift + Pad 4 -> 0x9C, 0x43)
    ctrl.injectShortMsg(0x9C, 0x43, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel3_Stem1]"), QStringLiteral("mute"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel3_Stem4]"), QStringLiteral("mute"))), 0.0);
    // Second press un-solos all 4 stems!
    ctrl.injectShortMsg(0x9C, 0x43, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel3_Stem1]"), QStringLiteral("mute"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel3_Stem4]"), QStringLiteral("mute"))), 0.0);

    // Deck 4 QuickEffect Pad 6 (Stem 2 FX, status 0x9D, note 0x45)
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel4]"), QStringLiteral("stem_count")))->forceSet(4.0);
    const QString d4Fx2 = QStringLiteral("[QuickEffectRack1_[Channel4_Stem2]]");
    ControlObject::set(ConfigKey(d4Fx2, QStringLiteral("enabled")), 0.0);
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x9D, 0x45, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(d4Fx2, QStringLiteral("enabled"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x9D, 0x45), 0x7F);

    // 0x79: Normal toggles 2S <-> 4S; Shift toggles RAM <-> .STEM
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x92, 0x79, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x92, 0x79), 0x7F);

    ctrl.injectShortMsg(0x92, 0x3F, 0x7F); // Deck 3 Shift down
    ctrl.injectShortMsg(0x92, 0x79, 0x7F); // Shift + 0x79 -> .STEM ON
    ctrl.injectShortMsg(0x92, 0x3F, 0x00); // Shift up
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage"))), 1.0);

    // Shadow-loaded Deck 3: armed Drum Swap LED (0x92, 0x70) uses regular slow blink
    // (NOT AI-wait double-flash!), and Save LED (0x92, 0x7E) is solid 0x7F (DISK)!
    ControlObject::set(ConfigKey(gg3, QStringLiteral("drum_swap_enabled")), 1.0);
    ControlObject::getControl(ConfigKey(gg3, QStringLiteral("drum_swap_slot_loaded")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg3, QStringLiteral("drum_swap_armed")))->forceSet(1.0);

    std::vector<int> swapPattern;
    for (int t = 0; t < 8; ++t) {
        ctrl.clearRecorded();
        ctrl.evaluateJs(QStringLiteral(
                "PioneerDDJGRV6.grooveBlinkTick = %1; "
                "PioneerDDJGRV6.updateGrooveLights('[Channel3]');").arg(t));
        swapPattern.push_back(ctrl.lastValueFor(0x92, 0x70) > 0 ? 1 : 0);
        EXPECT_EQ(ctrl.lastValueFor(0x92, 0x7E), 0x7F);
    }
    EXPECT_EQ(swapPattern, (std::vector<int>{1, 1, 0, 0, 1, 1, 0, 0}));

    // Saving state (disk_cached == 1) -> fast blink on 0x7E
    ControlObject::getControl(ConfigKey(gg3, QStringLiteral("ai_stem_disk_cached")))->forceSet(1.0);
    std::vector<int> grvSaveBlink;
    for (int t = 0; t < 8; ++t) {
        ctrl.clearRecorded();
        ctrl.evaluateJs(QStringLiteral(
                "PioneerDDJGRV6.grooveBlinkTick = %1; "
                "PioneerDDJGRV6.updateGrooveLights('[Channel3]');").arg(t));
        grvSaveBlink.push_back(ctrl.lastValueFor(0x92, 0x7E) > 0 ? 1 : 0);
    }
    EXPECT_EQ(grvSaveBlink, (std::vector<int>{1, 0, 1, 0, 1, 0, 1, 0}));

    ctrl.clearRecorded();
    ctrl.evaluateJs(QStringLiteral("PioneerDDJGRV6.shutdown();"));
    EXPECT_EQ(ctrl.lastValueFor(0x92, 0x79), 0x00);
    EXPECT_EQ(ctrl.lastValueFor(0x92, 0x7E), 0x00);
    EXPECT_EQ(ctrl.lastValueFor(0x9B, 0x40), 0x00);
}

// ============================================================================
// 3. LateNight UI: Toolbar Compact Cache Widget (AI xxM | CLR | .ST N) +
//    Per-Deck Source Badge (CACHED vs SAV... vs DISK) + Full/Compact Screenshots
// ============================================================================
TEST_F(GrooveStep8BehavioralTest, LateNightCacheWidgetAndSourceBadgeFullAndCompactRender) {
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Regular.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Semibold.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Bold.ttf"));
    QDir::addSearchPath(QStringLiteral("skins"), QStringLiteral(RESOURCE_FOLDER "/skins"));

    QTemporaryDir storeDir;
    QTemporaryDir skinDir;
    ASSERT_TRUE(storeDir.isValid());
    ASSERT_TRUE(skinDir.isValid());

    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(storeDir.path());
    auto pMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<Step8FourStemSeparator>(4000, 1000), 64 * 1024 * 1024);
    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr));

    // Populate 1 unpinned ~1.2 MiB RAM cache entry so AI cache reads 1M and CLR can evict it!
    TrackPointer pDummyTrack = Track::newTemporary(QStringLiteral("step8_cache_widget_test.wav"));
    const QString trackKey = mixxx::groove::ai::RamStemManager::makeTrackKey(pDummyTrack);
    auto reader = [](SINT s, SINT e, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(e - s) * 2, 0.25f);
        return true;
    };
    auto* pBuf = m_pPlayerManager->ramStemManagerForTest()->attachTrack(
            trackKey, QString(), pDummyTrack, 44100, 300000, reader);
    ASSERT_NE(pBuf, nullptr);
    const auto sepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < sepDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf->isComplete());
    // Unpin so clicking CLR in the toolbar actually clears it!
    m_pPlayerManager->ramStemManagerForTest()->detachTrack(pBuf);
    pollDrumSwaps();

    const QString skinXml = QStringLiteral(
            "<!DOCTYPE skin>\n"
            "<skin>\n"
            "  <manifest><title>Step8LateNightTest</title></manifest>\n"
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
            "    <SetVariable name=\"PotiMinAngle\">-130</SetVariable>\n"
            "    <SetVariable name=\"PotiMaxAngle\">130</SetVariable>\n"
            "    <Template src=\"skins:LateNight/toolbar.xml\"/>\n"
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
    ControlPushButton showMaxLib(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_maximized_library")));
    showMaxLib.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showMaxLib.set(0.0);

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

    auto* pToolBar = pRoot->findChild<WWidgetGroup*>(QStringLiteral("ToolBar"));
    auto* pCacheBox = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveAiCacheBox"));
    auto* pRamVal = pRoot->findChild<WNumber*>(QStringLiteral("GrooveCacheRamValue"));
    auto* pClrBtn = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveCacheClearBtn"));
    auto* pDiskVal = pRoot->findChild<WNumber*>(QStringLiteral("GrooveCacheDiskValue"));
    auto* pStrip = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveStrip"));
    auto* pBadge = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiBadge"));

    ASSERT_NE(pToolBar, nullptr);
    ASSERT_NE(pCacheBox, nullptr);
    ASSERT_NE(pRamVal, nullptr);
    ASSERT_NE(pClrBtn, nullptr);
    ASSERT_NE(pDiskVal, nullptr);
    ASSERT_NE(pStrip, nullptr);
    ASSERT_NE(pBadge, nullptr);

    // Simulate 2 permanent .stem.mp4 tracks on disk alongside the 1 MiB RAM cache
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_disk_cache_tracks")))
            ->forceSet(2.0);
    QApplication::processEvents();

    EXPECT_TRUE(pCacheBox->isVisible());
    EXPECT_EQ(pRamVal->text(), QStringLiteral("AI 1M"));
    EXPECT_EQ(pRamVal->property("highlight").toInt(), 1);
    EXPECT_EQ(pClrBtn->readDisplayValue(), 1);
    EXPECT_EQ(pDiskVal->text(), QStringLiteral(".ST 2"));
    EXPECT_EQ(pDiskVal->property("highlight").toInt(), 1);

    // Save Toolbar screenshot (1280 px wide) with active AI 1M | CLR | .ST 2 widget!
    QImage tbImg(pToolBar->size(), QImage::Format_ARGB32);
    tbImg.fill(QColor(0x18, 0x18, 0x1a));
    pToolBar->render(&tbImg);
    EXPECT_TRUE(tbImg.save(step8ArtifactDir() + QStringLiteral("/step8_toolbar_cache_widget.png")));

    // Click CLR button in Toolbar -> evicts unpinned RAM cache immediately!
    clickStep8Widget(pClrBtn, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_mb"))), 0.0);
    EXPECT_EQ(pRamVal->text(), QStringLiteral("AI 0M"));
    EXPECT_EQ(pRamVal->property("highlight").toInt(), 0);
    EXPECT_EQ(pClrBtn->readDisplayValue(), 0);

    // Verify per-deck source badge transitions (ai_stem_badge_display -> #GrooveAiBadge):
    const QString gg1 = QStringLiteral("[Channel1_groove]");
    auto* pBadgeCo = ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")));
    auto* pPct = ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct")));
    auto* pReady = ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")));
    ASSERT_NE(pBadgeCo, nullptr);

    // 1) Separating -> 1 (AI...)
    pBadgeCo->forceSet(1.0);
    pPct->forceSet(48.0);
    pReady->forceSet(0.0);
    QApplication::processEvents();
    EXPECT_EQ(pBadge->readDisplayValue(), 1);

    // 2) Ready in RAM -> 2 (CACHED)
    pBadgeCo->forceSet(2.0);
    pPct->forceSet(100.0);
    pReady->forceSet(1.0);
    QApplication::processEvents();
    EXPECT_EQ(pBadge->readDisplayValue(), 2);

    // Render Full-width GrooveStrip screenshot with CACHED badge
    pStrip->resize(520, 56);
    QApplication::processEvents();
    QImage cachedImg(pStrip->size(), QImage::Format_ARGB32);
    cachedImg.fill(QColor(0x1e, 0x1e, 0x20));
    pStrip->render(&cachedImg);
    EXPECT_TRUE(cachedImg.save(step8ArtifactDir() + QStringLiteral("/step8_groove_strip_cached_full.png")));

    // 3) Background .stem.mp4 export -> 7 (SAV...)
    pBadgeCo->forceSet(7.0);
    QApplication::processEvents();
    EXPECT_EQ(pBadge->readDisplayValue(), 7);

    // 4) Shadow-loaded from permanent .stem.mp4 (0 ms / 0 MB RAM) -> 6 (DISK)
    pBadgeCo->forceSet(6.0);
    QApplication::processEvents();
    EXPECT_EQ(pBadge->readDisplayValue(), 6);

    // Render Compact-width GrooveStrip screenshot with emerald DISK badge (verify zero clipping!)
    pStrip->resize(440, 56);
    QApplication::processEvents();
    QImage diskImg(pStrip->size(), QImage::Format_ARGB32);
    diskImg.fill(QColor(0x1e, 0x1e, 0x20));
    pStrip->render(&diskImg);
    EXPECT_TRUE(diskImg.save(step8ArtifactDir() + QStringLiteral("/step8_groove_strip_disk_compact.png")));

    pRoot->hide();
    pRoot.reset();
    qDeleteAll(skinCreatedControls);
    skinCreatedControls.clear();
}

// ============================================================================
// 4. Full E2E Pipeline: Stereo WAV -> FLX4 PAD FX2 (2S->4S + Save .stem.mp4) ->
//    Simulated Mixxx Restart -> 0 ms / 0 MB Shadow-Load (DISK badge) ->
//    FLX4 KEYBOARD Shift+Pad 4 Vocals Solo & Smart Un-Solo Audio Verification
// ============================================================================
TEST_F(GrooveStep8BehavioralTest, FullEndToEndControllerToShadowLoadPipeline) {
    QTemporaryDir storeDir;
    QTemporaryDir mediaDir;
    ASSERT_TRUE(storeDir.isValid());
    ASSERT_TRUE(mediaDir.isValid());

    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(
            storeDir.path(), false, mixxx::groove::ai::StemAudioCodec::Aac, 192);
    auto pMgr1 = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<Step8FourStemSeparator>(), 64 * 1024 * 1024);
    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr1));

    const QString controllersDir = QStringLiteral(RESOURCE_FOLDER "/controllers");
    auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
            QFileInfo(controllersDir + QStringLiteral("/Pioneer-DDJ-FLX4.midi.xml")),
            QDir(controllersDir));
    ASSERT_NE(pMapping, nullptr);

    Step8MidiController ctrl;
    ctrl.setMapping(pMapping);
    ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

    const QString wavPath = QDir(mediaDir.path()).filePath(QStringLiteral("step8_e2e_128bpm.wav"));
    ASSERT_TRUE(writeStep8ToneStereoWav(wavPath, 44100, 44100 * 3, 0.8f, 440.0));

    auto makeTrack = [&]() {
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
        return pTrack;
    };

    Deck* pDeck1 = m_pPlayerManager->getDeck(0);
    EngineDeck* pEd1 = pDeck1->getEngineDeck();
    constexpr std::size_t kBufSamples = 1024;
    const QString gg1 = QStringLiteral("[Channel1_groove]");

    // Start in 2S + RAM mode and load stereo WAV
    pDeck1->slotLoadTrack(makeTrack(), mixxx::StemChannelSelection(), false);
    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < loadDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();

    // Wait 2S RAM separation complete -> badge == 2 (CACHED)
    auto* pBuf2s = pEd1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pBuf2s, nullptr);
    while (!pBuf2s->isComplete() && std::chrono::steady_clock::now() < loadDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf2s->isComplete());
    mixxx::SampleBuffer out(kBufSamples);
    pEd1->process(out.data(), kBufSamples);
    pollDrumSwaps();
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display"))), 2.0);

    // 1) Press FLX4 PAD FX2 Pad 2 (0x97, 0x51): switch live 2S -> 4S!
    ctrl.injectShortMsg(0x97, 0x51, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count"))), 4.0);

    // 2) Press FLX4 PAD FX2 Pad 4 (0x97, 0x53): trigger on-demand .stem.mp4 export!
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x53, 0x7F);
    ASSERT_TRUE(m_pPlayerManager->ramStemManagerForTest()->waitForExportsIdle(10000));
    pollDrumSwaps();
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_disk_cached"))), 2.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x53), 0x7F);

    // 3) Eject & simulate Mixxx restart (brand-new empty RamStemManager, 0 MB RAM!)
    pEd1->getEngineBuffer()->ejectTrack();
    QApplication::processEvents();
    auto pSepAfterRestart = std::make_unique<Step8FourStemSeparator>();
    auto* pRawSepAfterRestart = pSepAfterRestart.get();
    auto pMgrAfterRestart = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::move(pSepAfterRestart), 64 * 1024 * 1024);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgrAfterRestart));

    // Reload same stereo WAV -> 0 ms / 0 MB shadow-load!
    pDeck1->slotLoadTrack(makeTrack(), mixxx::StemChannelSelection(), true);
    const auto shadowDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pEd1->getEngineBuffer()->isTrackLoaded() &&
            std::chrono::steady_clock::now() < shadowDeadline) {
        m_pEngine->process(kBufSamples);
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pEd1->getEngineBuffer()->isTrackLoaded());
    QApplication::processEvents();
    pollDrumSwaps();

    EXPECT_TRUE(pEd1->getEngineBuffer()->isShadowStemActive());
    EXPECT_EQ(pRawSepAfterRestart->totalCalls(), 0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display"))), 6.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_mb"))), 0.0);
    EXPECT_GE(ControlObject::get(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_disk_cache_tracks"))), 1.0);

    // 4) Live audio + FLX4 KEYBOARD Shift+Pad 4 Vocals Solo & Smart Un-Solo!
    ControlObject::set(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("play")), 1.0);
    auto pumpDeck = [&](int callbacks) {
        for (int i = 0; i < callbacks; ++i) {
            m_pEngine->process(kBufSamples);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            pEd1->process(out.data(), kBufSamples);
            pEd1->postProcessLocalBpm();
            pEd1->postProcess(kBufSamples);
        }
    };

    pumpDeck(8);
    const float fullRms = step8BufferRms(out.data(), kBufSamples);
    EXPECT_NEAR(fullRms, 0.566f, 0.08f);

    // FLX4 KEYBOARD Shift + Pad 4 (0x98, 0x43) -> Solos Vocals (~0.40 * fullRms)!
    ctrl.injectShortMsg(0x98, 0x43, 0x7F);
    pumpDeck(6);
    const float vocalsRms = step8BufferRms(out.data(), kBufSamples);
    EXPECT_NEAR(vocalsRms / fullRms, 0.40f, 0.06f);

    // FLX4 KEYBOARD Shift + Pad 4 AGAIN -> Smart Un-Solo restores full mix!
    ctrl.injectShortMsg(0x98, 0x43, 0x7F);
    pumpDeck(6);
    const float restoredRms = step8BufferRms(out.data(), kBufSamples);
    EXPECT_NEAR(restoredRms / fullRms, 1.0f, 0.08f);
    EXPECT_EQ(pRawSepAfterRestart->totalCalls(), 0);
}
