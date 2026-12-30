#include <gtest/gtest.h>

#include <QApplication>
#include <QDir>
#include <QDomDocument>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QImage>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QSet>
#include <QTemporaryDir>
#include <QTestEventList>
#include <QThreadPool>
#include <QTimer>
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
#include "control/controlpotmeter.h"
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
#include "engine/enginemixer.h"
#include "engine/groove/ai/drumsseparator.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/groovebank.h"
#include "engine/groove/drumswap.h"
#include "mixer/deck.h"
#include "mixer/playermanager.h"
#include "skin/legacy/legacyskinparser.h"
#include "skin/legacy/skincontext.h"
#include "soundio/soundmanager.h"
#include "test/mixxxtest.h"
#include "test/soundsourceproviderregistration.h"
#include "track/track.h"
#include "util/time.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wnumber.h"
#include "widget/woverview.h"
#include "widget/wpushbutton.h"
#include "widget/wwidgetgroup.h"

namespace {

struct RecordedMidiMsg {
    unsigned char status;
    unsigned char control;
    unsigned char value;
};

/// Real MidiController subclass that records all outgoing short MIDI LED messages
/// and allows injecting incoming MIDI messages directly into XML/JS bindings.
class RecordingMidiController : public MidiController {
  public:
    RecordingMidiController()
            : MidiController(QStringLiteral("GrooveBehavioralTestController")) {
        startEngine();
        getScriptEngine()->setTesting(true);
    }

    ~RecordingMidiController() override {
        stopEngine();
    }

    using MidiController::applyMapping;

    void injectShortMsg(unsigned char status, unsigned char control, unsigned char value) {
        receivedShortMessage(status, control, value, mixxx::Time::elapsed());
    }

    void clearRecorded() {
        m_sent.clear();
    }

    const std::vector<RecordedMidiMsg>& sentMessages() const {
        return m_sent;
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
        m_sent.push_back(RecordedMidiMsg{status, byte1, byte2});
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

    std::vector<RecordedMidiMsg> m_sent;
};

/// Deterministic mock separator that can produce:
/// - chunk 0: Ready
/// - chunk 1: Failed
/// - chunk 2: stays Processing (blocks until released!)
/// - chunk 3: stays Empty while chunk 2 is Processing
class ControlledChunkStateSeparator final : public mixxx::groove::ai::IDrumsSeparator {
  public:
    ControlledChunkStateSeparator(SINT segFrames, SINT overlapFrames)
            : m_segFrames(segFrames),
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

    void waitUntilChunk2Processing() {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::seconds(5), [this]() { return m_inChunk2; });
    }

    void releaseChunk2() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_releaseChunk2 = true;
        }
        m_cv.notify_all();
    }

    mixxx::groove::ai::SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int /*inputSampleRate*/,
            const std::atomic<bool>& cancelFlag) override {
        mixxx::groove::ai::SeparatorChunkResult res;
        const int callIdx = m_callCount.fetch_add(1, std::memory_order_acq_rel);
        if (callIdx == 1) {
            // Chunk 1 -> deterministic Failed
            return res;
        }
        if (callIdx == 2) {
            // Chunk 2 -> hold in Processing state until test captures pixels!
            std::unique_lock<std::mutex> lock(m_mutex);
            m_inChunk2 = true;
            m_cv.notify_all();
            m_cv.wait_for(lock, std::chrono::seconds(5), [&]() {
                return m_releaseChunk2 || cancelFlag.load(std::memory_order_acquire);
            });
            if (cancelFlag.load(std::memory_order_acquire)) {
                return res;
            }
        }
        res.drumsStereo.assign(pMixStereo, pMixStereo + static_cast<std::size_t>(numFrames) * 2);
        res.ok = true;
        return res;
    }

  private:
    SINT m_segFrames;
    SINT m_overlapFrames;
    std::atomic<int> m_callCount{0};
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_inChunk2 = false;
    bool m_releaseChunk2 = false;
};

QString artifactOutputDir() {
    return QDir::tempPath();
}

void clickWidget(QWidget* pWidget, Qt::MouseButton button = Qt::LeftButton) {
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

class GrooveStep4BehavioralTest : public MixxxTest, SoundSourceProviderRegistration {
  protected:
    GrooveStep4BehavioralTest() = default;

    void SetUp() override {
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
        // Ensure 4 decks exist so both FLX4 (2 decks) and GRV6 (4 decks) have all [Channel1..4_groove] COs.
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
    }

    std::shared_ptr<ChannelHandleFactory> m_pChannelHandleFactory;
    std::shared_ptr<EffectsManager> m_pEffectsManager;
    std::shared_ptr<EngineMixer> m_pEngine;
    std::shared_ptr<SoundManager> m_pSoundManager;
    std::shared_ptr<PlayerManager> m_pPlayerManager;
};

// ============================================================================
// 1. Behavioral MIDI + LED cadence verification for Pioneer DDJ-FLX4
// ============================================================================
TEST_F(GrooveStep4BehavioralTest, FLX4GrooveMidiAndLedCadences) {
    const QString controllersDir = QStringLiteral(RESOURCE_FOLDER "/controllers");
    const QString mappingPath = controllersDir + QStringLiteral("/Pioneer-DDJ-FLX4.midi.xml");
    auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
            QFileInfo(mappingPath), QDir(controllersDir));
    ASSERT_NE(pMapping, nullptr);

    RecordingMidiController ctrl;
    ctrl.setMapping(pMapping);
    ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

    const QString gg1 = QStringLiteral("[Channel1_groove]");
    const QString ch1 = QStringLiteral("[Channel1]");

    // --- Input behavior: Pad 2 (0x97, 0x11) selects slot 1 & enables Swap ---
    ctrl.injectShortMsg(0x97, 0x11, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_slot"))), 1.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_enabled"))), 1.0);

    // Pressing same active Pad 2 again toggles Swap OFF
    ctrl.injectShortMsg(0x97, 0x11, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_enabled"))), 0.0);

    // Shift + Pad 3 (0x98, 0x12) selects slot 6 & enables Swap
    ctrl.injectShortMsg(0x98, 0x12, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_slot"))), 6.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_enabled"))), 1.0);
    ctrl.injectShortMsg(0x98, 0x12, 0x7F); // toggle back off

    // Shift + Pad 5 (0x98, 0x14) cycles capture bars: 4 -> 1 -> 2 -> 4
    ctrl.injectShortMsg(0x98, 0x14, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_bars"))), 1.0);
    ctrl.injectShortMsg(0x98, 0x14, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_bars"))), 2.0);
    ctrl.injectShortMsg(0x98, 0x14, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_bars"))), 4.0);

    // Pad 6 (0x97, 0x15): momentary Drum Roll hold/release + instant LED check
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x15, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_roll_enabled"))), 1.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x15), 0x7F);
    ctrl.clearRecorded();
    ctrl.injectShortMsg(0x97, 0x15, 0x00);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_roll_enabled"))), 0.0);
    EXPECT_EQ(ctrl.lastValueFor(0x97, 0x15), 0x00);

    // Shift + Pad 7 (0x98, 0x16): latched Drum Trans toggle
    ctrl.injectShortMsg(0x98, 0x16, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_trans_enabled"))), 1.0);
    ctrl.injectShortMsg(0x98, 0x16, 0x00);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_trans_enabled"))), 1.0);
    ctrl.injectShortMsg(0x98, 0x16, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_trans_enabled"))), 0.0);

    // Shift + Pad 8 (0x98, 0x17): cycles drum_release_mode 0 -> 1 -> 2 -> 0
    ctrl.injectShortMsg(0x98, 0x17, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_release_mode"))), 1.0);
    ctrl.injectShortMsg(0x98, 0x17, 0x7F);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_release_mode"))), 2.0);

    // --- Outgoing LED cadence checks ---
    // Helper to sample Pad 1 (0x97, 0x10) LED across 8 ticks (0..7).
    auto samplePad1Pattern = [&]() -> std::vector<int> {
        std::vector<int> pattern;
        for (int t = 0; t < 8; ++t) {
            ctrl.clearRecorded();
            ctrl.evaluateJs(QStringLiteral(
                    "PioneerDDJFLX4.grooveBlinkTick = %1; "
                    "PioneerDDJFLX4.updateGroovePadLights('[Channel1]');")
                                    .arg(t));
            pattern.push_back(ctrl.lastValueFor(0x97, 0x10) > 0 ? 1 : 0);
        }
        return pattern;
    };

    // Setup slot 0 active & loaded
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_slot_loaded")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(ch1, QStringLiteral("stem_count")))->forceSet(0.0);

    // Case 1: Active (not armed) -> solid ON across all 8 ticks
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_armed")))->forceSet(0.0);
    EXPECT_EQ(samplePad1Pattern(), (std::vector<int>{1, 1, 1, 1, 1, 1, 1, 1}));

    // Case 2: Armed waiting for downbeat (ai_stem_chunk_ready == 1) -> slow regular blink [1,1,0,0,1,1,0,0]
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_armed")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
    EXPECT_EQ(samplePad1Pattern(), (std::vector<int>{1, 1, 0, 0, 1, 1, 0, 0}));

    // Case 3: Armed waiting for AI chunk (ai_stem_chunk_ready == 0) -> distinctive double-flash [1,0,1,0,0,0,0,0]
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(0.0);
    EXPECT_EQ(samplePad1Pattern(), (std::vector<int>{1, 0, 1, 0, 0, 0, 0, 0}));

    // Case 4: Inactive Swap + slot 0 captured ([GrooveBank],slot_0_state == 2) -> heartbeat [1,0,0,0,0,0,0,0]
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_armed")))->forceSet(0.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[GrooveBank]"), QStringLiteral("slot_0_state")))
            ->forceSet(2.0);
    EXPECT_EQ(samplePad1Pattern(), (std::vector<int>{1, 0, 0, 0, 0, 0, 0, 0}));

    // Case 5: Capture active -> Pad 5 (0x97, 0x14) fast blink [1,0,1,0,...]
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_capture_active")))->forceSet(1.0);
    std::vector<int> capPattern;
    for (int t = 0; t < 4; ++t) {
        ctrl.clearRecorded();
        ctrl.evaluateJs(QStringLiteral(
                "PioneerDDJFLX4.grooveBlinkTick = %1; "
                "PioneerDDJFLX4.updateGroovePadLights('[Channel1]');")
                                .arg(t));
        capPattern.push_back(ctrl.lastValueFor(0x97, 0x14) > 0 ? 1 : 0);
    }
    EXPECT_EQ(capPattern, (std::vector<int>{1, 0, 1, 0}));
}

// ============================================================================
// 2. Behavioral 4-deck MIDI + LED verification for Pioneer DDJ-GRV6
// ============================================================================
TEST_F(GrooveStep4BehavioralTest, GRV6GrooveMidiAndLedAllFourDecks) {
    const QString controllersDir = QStringLiteral(RESOURCE_FOLDER "/controllers");
    const QString mappingPath = controllersDir + QStringLiteral("/Pioneer-DDJ-GRV6.midi.xml");
    auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
            QFileInfo(mappingPath), QDir(controllersDir));
    ASSERT_NE(pMapping, nullptr);

    RecordingMidiController ctrl;
    ctrl.setMapping(pMapping);
    ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

    // Test across all 4 decks (channels 0..3 -> 0x90..0x93)
    for (int d = 0; d < 4; ++d) {
        const auto st = static_cast<unsigned char>(0x90 + d);
        const QString gg = QStringLiteral("[Channel%1_groove]").arg(d + 1);

        // DRUM SWAP toggle (0x70)
        ctrl.injectShortMsg(st, 0x70, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_enabled"))), 1.0);

        // NEXT slot (0x72) -> slot 0 -> 1, PREV slot (0x71) -> 0
        ctrl.injectShortMsg(st, 0x72, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_slot"))), 1.0);
        ctrl.injectShortMsg(st, 0x71, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_slot"))), 0.0);

        // Direct Slot 3 (0x7C) -> slot 2 + syncs capture target slot to 2
        ctrl.injectShortMsg(st, 0x7C, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_slot"))), 2.0);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_capture_target_slot"))), 2.0);

        // Hold SHIFT (0x3F) on this deck
        ctrl.injectShortMsg(st, 0x3F, 0x7F);

        // Shift + DRUM SWAP -> toggles ai_stem_enabled (1 -> 0 -> 1)
        ctrl.injectShortMsg(st, 0x70, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("ai_stem_enabled"))), 0.0);
        ctrl.injectShortMsg(st, 0x70, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("ai_stem_enabled"))), 1.0);

        // Shift + NEXT (0x72) -> rate mult 1.0 -> 2.0; Shift + PREV (0x71) -> 1.0 -> 0.5
        ctrl.injectShortMsg(st, 0x72, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_rate_mult"))), 2.0);
        ctrl.injectShortMsg(st, 0x71, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_rate_mult"))), 1.0);
        ctrl.injectShortMsg(st, 0x71, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_rate_mult"))), 0.5);

        // Shift + CAPTURE (0x73) -> cycles 4 -> 1 -> 2
        ctrl.injectShortMsg(st, 0x73, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_capture_bars"))), 1.0);
        ctrl.injectShortMsg(st, 0x73, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_capture_bars"))), 2.0);

        // Shift + Slot 2 (0x7B) -> selects Slot 5 (index 5)
        ctrl.injectShortMsg(st, 0x7B, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_swap_slot"))), 5.0);

        // Shift + RELEASE FX (0x78) -> cycles Echo(0) -> Brake(1) -> Backspin(2)
        ctrl.injectShortMsg(st, 0x78, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_release_mode"))), 1.0);
        ctrl.injectShortMsg(st, 0x78, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_release_mode"))), 2.0);

        // Release SHIFT
        ctrl.injectShortMsg(st, 0x3F, 0x00);

        // Momentary DRUM ROLL 1/8 (0x75) + LED check
        ctrl.clearRecorded();
        ctrl.injectShortMsg(st, 0x75, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_roll_enabled"))), 1.0);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_roll_size"))), 0.125);
        QApplication::processEvents();
        EXPECT_EQ(ctrl.lastValueFor(st, 0x75), 0x7F);
        EXPECT_EQ(ctrl.lastValueFor(st, 0x74), 0x00);

        ctrl.clearRecorded();
        ctrl.injectShortMsg(st, 0x75, 0x00);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_roll_enabled"))), 0.0);
        QApplication::processEvents();
        EXPECT_EQ(ctrl.lastValueFor(st, 0x75), 0x00);

        // Momentary DRUM TRANS 1/4 (0x76) + LED check
        ctrl.clearRecorded();
        ctrl.injectShortMsg(st, 0x76, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_trans_enabled"))), 1.0);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_trans_size"))), 0.25);
        QApplication::processEvents();
        EXPECT_EQ(ctrl.lastValueFor(st, 0x76), 0x7F);
        ctrl.injectShortMsg(st, 0x76, 0x00);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_trans_enabled"))), 0.0);

        // Momentary DRUM RELEASE FX (0x78) + LED check
        ctrl.clearRecorded();
        ctrl.injectShortMsg(st, 0x78, 0x7F);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_release_enabled"))), 1.0);
        QApplication::processEvents();
        EXPECT_EQ(ctrl.lastValueFor(st, 0x78), 0x7F);
        ctrl.injectShortMsg(st, 0x78, 0x00);
        EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg, QStringLiteral("drum_release_enabled"))), 0.0);
    }
}

// ============================================================================
// 3. Pixel-level headless WOverview AI chunk readiness bar verification
// ============================================================================
TEST_F(GrooveStep4BehavioralTest, WOverviewDrawsAiChunkReadinessPixels) {
    // Initialize WaveformWidgetFactory singleton required by WOverview ctor.
    WaveformWidgetFactory::createInstance();
    WaveformWidgetFactory::instance()->setConfig(config());

    // Inject a controlled mock RamStemManager into PlayerManager (via FRIEND_TEST).
    // 4 chunks of 3000 frames (seg=4000, overlap=1000 -> stride=3000), totalFrames=12000:
    // Chunk 0 -> Ready (cyan)
    // Chunk 1 -> Failed (red)
    // Chunk 2 -> Processing (amber, held until pixel render completes)
    // Chunk 3 -> Empty (grey)
    auto pSep = std::make_unique<ControlledChunkStateSeparator>(4000, 1000);
    auto* pSepRaw = pSep.get();
    m_pPlayerManager->setRamStemManagerForTest(
            std::make_unique<mixxx::groove::ai::RamStemManager>(
                    std::move(pSep), 16 * 1024 * 1024));

    // Create a tiny temporary file so Track::newTemporary() gets a valid trackKey.
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    const QString dummyTrackPath = QDir(tmpDir.path()).filePath(QStringLiteral("overview_test.wav"));
    {
        QFile f(dummyTrackPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("RIFF0000WAVE");
    }
    TrackPointer pTrack = Track::newTemporary(dummyTrackPath);
    ASSERT_NE(pTrack, nullptr);

    const QString trackKey = mixxx::groove::ai::RamStemManager::makeTrackKey(pTrack);
    auto reader = [](SINT winStart, SINT winEnd, float* pOut) -> bool {
        const SINT n = winEnd - winStart;
        for (SINT i = 0; i < n * 2; ++i) {
            pOut[i] = 0.1f;
        }
        return true;
    };
    auto* pBuf = m_pPlayerManager->m_pRamStemManager->attachTrack(
            trackKey, dummyTrackPath, pTrack, 44100, 12000, reader);
    ASSERT_NE(pBuf, nullptr);

    // Wait until chunk 0 is Ready, chunk 1 is Failed, chunk 2 is Processing, chunk 3 is Empty.
    pSepRaw->waitUntilChunk2Processing();

    // Verify snapshot directly via PlayerManager
    std::vector<uint8_t> snap;
    SINT totalFrames = 0;
    SINT chunkFrames = 0;
    ASSERT_TRUE(m_pPlayerManager->copyAiStemChunkStatesForTrack(
            pTrack, &snap, &totalFrames, &chunkFrames));
    ASSERT_EQ(snap.size(), 4U);
    EXPECT_EQ(snap[0], static_cast<uint8_t>(mixxx::groove::ai::ChunkState::Ready));
    EXPECT_EQ(snap[1], static_cast<uint8_t>(mixxx::groove::ai::ChunkState::Failed));
    EXPECT_EQ(snap[2], static_cast<uint8_t>(mixxx::groove::ai::ChunkState::Processing));
    EXPECT_EQ(snap[3], static_cast<uint8_t>(mixxx::groove::ai::ChunkState::Empty));

    // Construct a real WOverview for [Channel1] with dark background (#19191a)
    QDomDocument doc;
    ASSERT_TRUE(doc.setContent(QStringLiteral(
            "<Overview>"
            "  <BgColor>#19191a</BgColor>"
            "  <SignalColor>#d9b28c</SignalColor>"
            "  <PlayPosColor>#00c6ff</PlayPosColor>"
            "</Overview>")));
    SkinContext ctx(config(), QStringLiteral(RESOURCE_FOLDER "/skins/LateNight"));

    WOverview overview(QStringLiteral("[Channel1]"), m_pPlayerManager.get(), config());
    overview.setup(doc.documentElement(), ctx);
    overview.resize(400, 48);

    const QString gg1 = QStringLiteral("[Channel1_groove]");
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_status")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count")))
            ->forceSet(0.0);

    overview.initWithTrack(pTrack);
    QApplication::processEvents();

    QImage img(400, 48, QImage::Format_ARGB32);
    img.fill(Qt::black);
    overview.render(&img);

    // Save visual verification screenshot
    const QString pngPath =
            artifactOutputDir() + QStringLiteral("/step4_woverview_ai_chunks.png");
    EXPECT_TRUE(img.save(pngPath));

    // Bottom bar is at y = 46 (within bottom 3.5 px of height 48).
    // Chunk 0 (x = 50): Ready -> cyan/green (G > 140, B > 110, R < 50)
    const QColor cReady = img.pixelColor(50, 46);
    EXPECT_GT(cReady.green(), 140) << "Ready chunk should be cyan/green, got "
                                   << cReady.name().toStdString();
    EXPECT_GT(cReady.blue(), 110);
    EXPECT_LT(cReady.red(), 50);

    // Chunk 1 (x = 150): Failed -> red (R > 150, G < 90, B < 90)
    const QColor cFailed = img.pixelColor(150, 46);
    EXPECT_GT(cFailed.red(), 150) << "Failed chunk should be red, got "
                                  << cFailed.name().toStdString();
    EXPECT_LT(cFailed.green(), 90);
    EXPECT_LT(cFailed.blue(), 90);

    // Chunk 2 (x = 250): Processing -> amber (R > 130, G > 90, B < 50)
    const QColor cProc = img.pixelColor(250, 46);
    EXPECT_GT(cProc.red(), 130) << "Processing chunk should be amber, got "
                                << cProc.name().toStdString();
    EXPECT_GT(cProc.green(), 90);
    EXPECT_LT(cProc.blue(), 50);

    // Chunk 3 (x = 350): Empty -> subtle grey (near bg #19191a + translucent grey)
    const QColor cEmpty = img.pixelColor(350, 46);
    EXPECT_LT(cEmpty.red(), 70);
    EXPECT_LT(cEmpty.green(), 70);
    EXPECT_LT(cEmpty.blue(), 75);

    // Disable AI stems -> bar must disappear completely (bottom pixel matches bg #19191a!)
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 0.0);
    QApplication::processEvents();
    QImage imgOff(400, 48, QImage::Format_ARGB32);
    imgOff.fill(Qt::black);
    overview.render(&imgOff);
    const QColor cOff = imgOff.pixelColor(50, 46);
    EXPECT_LT(std::abs(cOff.red() - 0x19), 5);
    EXPECT_LT(std::abs(cOff.green() - 0x19), 5);
    EXPECT_LT(std::abs(cOff.blue() - 0x1a), 5);

    // Re-enable AI stems, but mark native .stem.mp4 (stem_count = 4) -> bar must stay hidden!
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 1.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[Channel1]"), QStringLiteral("stem_count")))
            ->forceSet(4.0);
    QApplication::processEvents();
    QImage imgNative(400, 48, QImage::Format_ARGB32);
    imgNative.fill(Qt::black);
    overview.render(&imgNative);
    const QColor cNative = imgNative.pixelColor(50, 46);
    EXPECT_LT(std::abs(cNative.red() - 0x19), 5);
    EXPECT_LT(std::abs(cNative.green() - 0x19), 5);

    // Cleanly unblock worker thread before teardown
    pSepRaw->releaseChunk2();
    m_pPlayerManager->m_pRamStemManager->detachTrack(pBuf);
    WaveformWidgetFactory::destroy();
}

// ============================================================================
// 4. Behavioral LateNight Groove strip: real LegacySkinParser + Qt clicks + PNG
// ============================================================================
TEST_F(GrooveStep4BehavioralTest, LateNightGrooveStripClickInteractionsAndRender) {
    // Load bundled Open Sans fonts so headless offscreen rendering displays crisp labels.
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Regular.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Semibold.ttf"));
    QFontDatabase::addApplicationFont(QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Bold.ttf"));

    // Register `skins:` search path pointing at the real Mixxx skins resource folder.
    QDir::addSearchPath(QStringLiteral("skins"), QStringLiteral(RESOURCE_FOLDER "/skins"));

    // Create a minimal host skin.xml that loads the REAL LateNight style.qss
    // and REAL LateNight/decks/groove_controls.xml for Deck 1.
    QTemporaryDir skinDir;
    ASSERT_TRUE(skinDir.isValid());
    const QString skinXml = QStringLiteral(
            "<!DOCTYPE skin>\n"
            "<skin>\n"
            "  <manifest><title>TestGroove</title></manifest>\n"
            "  <ObjectName>Mixxx</ObjectName>\n"
            "  <Style src=\"skins:LateNight/style.qss\"/>\n"
            "  <Layout>vertical</Layout>\n"
            "  <Children>\n"
            "    <SetVariable name=\"ChanNum\">1</SetVariable>\n"
            "    <SetVariable name=\"KnobScheme\">palemoon</SetVariable>\n"
            "    <SetVariable name=\"PotiMinAngle\">-130</SetVariable>\n"
            "    <SetVariable name=\"PotiMaxAngle\">130</SetVariable>\n"
            "    <Template src=\"skins:LateNight/decks/groove_controls.xml\"/>\n"
            "  </Children>\n"
            "</skin>\n");
    {
        QFile f(QDir(skinDir.path()).filePath(QStringLiteral("skin.xml")));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(skinXml.toUtf8());
    }

    // Ensure touch_shift and show_drum_swap controls exist before parsing.
    ControlPushButton touchShift(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("touch_shift")));
    ControlPushButton showGroove(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_drum_swap")));
    showGroove.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showGroove.set(1.0);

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
    pRoot->resize(440, 56);
    pRoot->show();
    QApplication::processEvents();

    auto* pStrip = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveStrip"));
    ASSERT_NE(pStrip, nullptr);
    EXPECT_TRUE(pStrip->isVisible());

    // Toggle [Skin],show_drum_swap -> 0 hides strip, 1 shows strip again
    showGroove.set(0.0);
    QApplication::processEvents();
    EXPECT_FALSE(pStrip->isVisible());
    showGroove.set(1.0);
    QApplication::processEvents();
    EXPECT_TRUE(pStrip->isVisible());

    const QString gg1 = QStringLiteral("[Channel1_groove]");

    // 1. AI Status badge (Step 10 U4): left-click toggles per-deck AI Stems (1 -> 0 -> 1),
    // right-click opens Groove & AI Stems Preferences without altering ai_stem_enabled.
    auto* pAiBadge = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveAiBadge"));
    ASSERT_NE(pAiBadge, nullptr);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 1.0);
    clickWidget(pAiBadge, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 0.0);
    clickWidget(pAiBadge, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 1.0);
    clickWidget(pAiBadge, Qt::RightButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_enabled"))), 1.0);

    // 2. Slot buttons 1..8: left-click selects swap slot, right-click sets capture target slot
    const auto slotBtns = pRoot->findChildren<WPushButton*>(QStringLiteral("GrooveSlotBtn"));
    ASSERT_EQ(slotBtns.size(), 8);
    clickWidget(slotBtns[2], Qt::LeftButton); // Slot 3 (index 2)
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_slot"))), 2.0);
    clickWidget(slotBtns[4], Qt::RightButton); // Slot 5 (index 4) capture target
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_target_slot"))), 4.0);

    // Check [GrooveBank],slot_N_state highlight propagation on #GrooveSlotBox wrappers
    const auto slotBoxes = pRoot->findChildren<WWidgetGroup*>(QStringLiteral("GrooveSlotBox"));
    ASSERT_EQ(slotBoxes.size(), 8);
    ControlObject::getControl(ConfigKey(QStringLiteral("[GrooveBank]"), QStringLiteral("slot_0_state")))
            ->forceSet(1.0); // Preset
    ControlObject::getControl(ConfigKey(QStringLiteral("[GrooveBank]"), QStringLiteral("slot_2_state")))
            ->forceSet(2.0); // Captured
    QApplication::processEvents();
    EXPECT_EQ(slotBoxes[0]->property("highlight").toInt(), 1);
    EXPECT_EQ(slotBoxes[2]->property("highlight").toInt(), 2);
    EXPECT_EQ(slotBoxes[7]->property("highlight").toInt(), 0);

    // 3. Option buttons (Rate 1/2x 1x 2x | Bars 1B 2B 4B | Release Mode ECO BRK SPN)
    const auto optBtns = pRoot->findChildren<WPushButton*>(QStringLiteral("GrooveOptBtn"));
    ASSERT_EQ(optBtns.size(), 9);
    // Rate mult buttons: [0]=1/2x, [1]=1x, [2]=2x
    clickWidget(optBtns[0], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_rate_mult"))), 0.5);
    clickWidget(optBtns[2], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_rate_mult"))), 2.0);
    clickWidget(optBtns[1], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_rate_mult"))), 1.0);

    // Capture bars buttons: [3]=1B, [4]=2B, [5]=4B
    clickWidget(optBtns[3], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_bars"))), 1.0);
    clickWidget(optBtns[4], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_bars"))), 2.0);
    clickWidget(optBtns[5], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_capture_bars"))), 4.0);

    // Release mode buttons: [6]=ECO, [7]=BRK, [8]=SPN
    clickWidget(optBtns[7], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_release_mode"))), 1.0);
    clickWidget(optBtns[8], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_release_mode"))), 2.0);
    clickWidget(optBtns[6], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_release_mode"))), 0.0);

    // 4. SWAP button single-click toggle (2-state overlay) + real EngineDeck::pollDrumSwap() Armed blink display
    auto* pSwapOverlay = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveSwapOverlay"));
    auto* pSwapBtn = pRoot->findChild<WPushButton*>(QStringLiteral("GrooveSwapBtn"));
    ASSERT_NE(pSwapOverlay, nullptr);
    ASSERT_NE(pSwapBtn, nullptr);
    clickWidget(pSwapOverlay, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_enabled"))), 1.0);
    // Simulate Armed state -> pollDrumSwap() must drive drum_swap_display into 2/3 blinking!
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_armed")))->forceSet(1.0);
    bool sawBlinkOn = false;
    bool sawBlinkOff = false;
    auto* pDeck1 = m_pPlayerManager->getDeck(0)->getEngineDeck();
    for (int tick = 0; tick < 30; ++tick) {
        pDeck1->pollDrumSwap();
        const int disp = pSwapBtn->readDisplayValue();
        if (disp == 2) {
            sawBlinkOn = true;
        } else if (disp == 3) {
            sawBlinkOff = true;
        }
    }
    EXPECT_TRUE(sawBlinkOn);
    EXPECT_TRUE(sawBlinkOff);
    // Single click during Armed blink (displayValue 2 or 3) MUST turn Swap OFF immediately!
    clickWidget(pSwapOverlay, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_enabled"))), 0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("drum_swap_armed")))->forceSet(0.0);
    pDeck1->pollDrumSwap();
    EXPECT_EQ(pSwapBtn->readDisplayValue(), 0);
    // Single click ON -> steady Active (displayValue=1) -> single click OFF -> back ON for screenshot
    clickWidget(pSwapOverlay, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_enabled"))), 1.0);
    pDeck1->pollDrumSwap();
    EXPECT_EQ(pSwapBtn->readDisplayValue(), 1);
    clickWidget(pSwapOverlay, Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_enabled"))), 0.0);
    // Re-enable for clean live Active Swap screenshot
    clickWidget(pSwapOverlay, Qt::LeftButton);
    pDeck1->pollDrumSwap();
    QApplication::processEvents();
    EXPECT_EQ(pSwapBtn->readDisplayValue(), 1);

    // 5. DrumFXBus buttons: ROLL, TRNS, REL
    const auto fxBtns = pRoot->findChildren<WPushButton*>(QStringLiteral("GrooveFxBtn"));
    ASSERT_EQ(fxBtns.size(), 3);
    clickWidget(fxBtns[0], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_roll_enabled"))), 1.0);
    clickWidget(fxBtns[1], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_trans_enabled"))), 1.0);
    clickWidget(fxBtns[2], Qt::LeftButton);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_release_enabled"))), 1.0);
    // Turn TRNS and REL back off so screenshot shows clean realistic live state (AI separating 65%, Slot 3 captured+selected, SWAP armed, ROLL active)
    clickWidget(fxBtns[1], Qt::LeftButton);
    clickWidget(fxBtns[2], Qt::LeftButton);

    // 6. AI status + progress_pct + chunk_ready visual state
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_status")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct")))->forceSet(65.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
    QApplication::processEvents();

    auto* pAiPct = pRoot->findChild<WNumber*>(QStringLiteral("GrooveAiPct"));
    ASSERT_NE(pAiPct, nullptr);
    EXPECT_EQ(pAiPct->text(), QStringLiteral("65%"));
    auto* pAiBox = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveAiBox"));
    ASSERT_NE(pAiBox, nullptr);
    EXPECT_EQ(pAiBox->property("highlight").toInt(), 1);

    // Render visual PNG of the LateNight Groove strip for direct inspection!
    QImage stripImg(pRoot->size(), QImage::Format_ARGB32);
    stripImg.fill(QColor(0x1e, 0x1e, 0x20));
    pRoot->render(&stripImg);
    const QString pngPath =
            artifactOutputDir() + QStringLiteral("/step4_latenight_groove_strip.png");
    EXPECT_TRUE(stripImg.save(pngPath));

    pRoot->hide();
    pRoot.reset();
    qDeleteAll(skinCreatedControls);
    skinCreatedControls.clear();
}

// ============================================================================
// 5. Async WAV + JSON capture persistence & startup reload end-to-end
// ============================================================================
TEST_F(GrooveStep4BehavioralTest, GrooveBankAsyncPersistenceAndStartupReload) {
    QTemporaryDir tmpRoot;
    ASSERT_TRUE(tmpRoot.isValid());
    const QString presetsDir = QDir(tmpRoot.path()).filePath(QStringLiteral("presets"));
    const QString capturedDir = QDir(tmpRoot.path()).filePath(QStringLiteral("captured"));
    ASSERT_TRUE(QDir().mkpath(presetsDir));

    // Step A: Configure persistence and publish a captured loop to slot 4.
    {
        mixxx::groove::GrooveBank writerBank(QStringLiteral("[TestPersistWriter]"));
        writerBank.configureCapturedPersistence(true, capturedDir);

        auto pCap = std::make_unique<mixxx::groove::GrooveSlot>();
        pCap->name = QStringLiteral("Capture Slot 5 (2 bar)");
        pCap->sampleRate = 44100.0;
        pCap->bpm = 128.0;
        pCap->numBeats = 8.0;
        pCap->isCaptured = true;
        pCap->pcmStereo.resize(2048 * 2);
        for (std::size_t f = 0; f < 2048; ++f) {
            const float v = std::sin(static_cast<float>(f) * 0.05f) * 0.6f;
            pCap->pcmStereo[f * 2] = v;
            pCap->pcmStereo[f * 2 + 1] = -v;
        }
        writerBank.setSlot(4, std::move(pCap));
        ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(5000));
    }

    EXPECT_TRUE(QFileInfo::exists(
            QDir(capturedDir).filePath(QStringLiteral("captured_slot_4.wav"))));
    EXPECT_TRUE(QFileInfo::exists(
            QDir(capturedDir).filePath(QStringLiteral("captured_slot_4.json"))));

    // Step B: Fresh GrooveBank simulates Mixxx restart -> automatically reloads slot 4!
    {
        const QString reloadGroup = QStringLiteral("[TestPersistReload]");
        mixxx::groove::GrooveBank readerBank(reloadGroup);
        readerBank.configureCapturedPersistence(true, capturedDir);
        readerBank.loadPresetsFromDirectoriesAsync({presetsDir}, 44100.0);
        ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(5000));

        EXPECT_TRUE(readerBank.isSlotLoaded(4));
        EXPECT_DOUBLE_EQ(
                ControlObject::get(ConfigKey(reloadGroup, QStringLiteral("slot_4_state"))), 2.0);

        readerBank.enterAudioRead();
        const auto* pLoaded = readerBank.getSlotForAudio(4);
        ASSERT_NE(pLoaded, nullptr);
        EXPECT_TRUE(pLoaded->isCaptured);
        EXPECT_EQ(pLoaded->name, QStringLiteral("Capture Slot 5 (2 bar)"));
        EXPECT_NEAR(pLoaded->bpm, 128.0, 1e-4);
        EXPECT_NEAR(pLoaded->numBeats, 8.0, 1e-4);
        ASSERT_EQ(pLoaded->numFrames(), 2048U);
        EXPECT_NEAR(pLoaded->pcmStereo[100 * 2], std::sin(100.0f * 0.05f) * 0.6f, 1e-4f);
        readerBank.leaveAudioRead();

        // Step C: clearSlot(4) must also remove persisted files asynchronously.
        readerBank.clearSlot(4);
        ASSERT_TRUE(QThreadPool::globalInstance()->waitForDone(5000));
    }

    EXPECT_FALSE(QFileInfo::exists(
            QDir(capturedDir).filePath(QStringLiteral("captured_slot_4.wav"))));
    EXPECT_FALSE(QFileInfo::exists(
            QDir(capturedDir).filePath(QStringLiteral("captured_slot_4.json"))));
}
