#include <gtest/gtest.h>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QSet>
#include <QSpinBox>
#include <QTableWidget>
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
#include "engine/channels/enginedeck.h"
#include "engine/enginebuffer.h"
#include "engine/enginemixer.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/stemmp4writer.h"
#include "engine/groove/groovebank.h"
#include "mixer/deck.h"
#include "mixer/playermanager.h"
#include "preferences/dialog/dlgprefgroove.h"
#include "skin/legacy/legacyskinparser.h"
#include "soundio/soundmanager.h"
#include "test/mixxxtest.h"
#include "test/soundsourceproviderregistration.h"
#include "track/beats.h"
#include "track/track.h"
#include "util/samplebuffer.h"
#include "util/time.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wgrooveslotlabel.h"
#include "widget/wnumber.h"
#include "widget/wpushbutton.h"
#include "widget/wwidgetgroup.h"

namespace {

constexpr double kStep9TwoPi = 6.283185307179586476925286766559;

bool writeStep9ToneWav(
        const QString& path,
        int sampleRate,
        int numFrames,
        float amplitude = 0.7f,
        double freqHz = 330.0) {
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
        const float s = amplitude *
                static_cast<float>(std::sin(
                        kStep9TwoPi * freqHz * static_cast<double>(i) /
                        static_cast<double>(sampleRate)));
        const int16_t s16 = static_cast<int16_t>(
                std::lround(std::clamp(s, -1.0f, 1.0f) * 32767.0f));
        pcm[static_cast<std::size_t>(i) * 2] = s16;
        pcm[static_cast<std::size_t>(i) * 2 + 1] = s16;
    }
    f.write(reinterpret_cast<const char*>(pcm.data()), static_cast<qint64>(dataBytes));
    f.close();
    return true;
}

bool writeValidDummyStemMp4(const QString& targetPath, int sampleRate = 44100, SINT frames = 8192) {
    mixxx::groove::ai::StemMp4WriteOptions opts;
    opts.sampleRate = sampleRate;
    opts.totalFrames = frames;
    opts.codec = mixxx::groove::ai::StemAudioCodec::Aac;
    opts.bitrateKbps = 128;
    std::atomic<bool> cancel{false};
    return mixxx::groove::ai::StemMp4Writer::writeAtomic(
            targetPath,
            opts,
            [](SINT, SINT n, const std::array<float*, 5>& out5) {
                for (int s = 0; s < 5; ++s) {
                    std::fill_n(out5[static_cast<std::size_t>(s)], static_cast<std::size_t>(n) * 2, 0.05f);
                }
                return true;
            },
            cancel);
}

class Step9BatchMockSeparator final : public mixxx::groove::ai::IDrumsSeparator {
  public:
    explicit Step9BatchMockSeparator(int delayMs = 2)
            : m_delayMs(delayMs) {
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
        return 16000;
    }
    SINT modelOverlapFrames() const override {
        return 4000;
    }
    QString twoStemModelPath() const override {
        return QStringLiteral("mock_2s.onnx");
    }
    QString fourStemModelPath() const override {
        return QStringLiteral("mock_4s.onnx");
    }
    int totalCalls() const noexcept {
        return m_calls.load(std::memory_order_acquire);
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
            int,
            mixxx::groove::ai::AiStemMode mode,
            const std::atomic<bool>& cancelFlag) override {
        mixxx::groove::ai::SeparatorChunkResult res;
        res.mode = mode;
        if (m_delayMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(m_delayMs));
        }
        if (cancelFlag.load(std::memory_order_acquire) || pMixStereo == nullptr || numFrames <= 0) {
            return res;
        }
        m_calls.fetch_add(1, std::memory_order_acq_rel);
        const std::size_t n = static_cast<std::size_t>(numFrames) * 2;
        if (mode == mixxx::groove::ai::AiStemMode::FourStem) {
            constexpr float kWeights[4] = {0.25f, 0.20f, 0.15f, 0.40f};
            for (int s = 0; s < 4; ++s) {
                res.stemsStereo[static_cast<std::size_t>(s)].resize(n);
                for (std::size_t i = 0; i < n; ++i) {
                    res.stemsStereo[static_cast<std::size_t>(s)][i] = pMixStereo[i] * kWeights[s];
                }
            }
        } else {
            res.drumsStereo.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                res.drumsStereo[i] = pMixStereo[i] * 0.25f;
            }
        }
        res.ok = true;
        return res;
    }

  private:
    int m_delayMs;
    std::atomic<int> m_calls{0};
};

struct Step9MidiMsg {
    unsigned char status;
    unsigned char control;
    unsigned char value;
};

class Step9MidiController final : public MidiController {
  public:
    Step9MidiController()
            : MidiController(QStringLiteral("Step9TestMidiController")) {
        startEngine();
        getScriptEngine()->setTesting(true);
    }
    ~Step9MidiController() override {
        stopEngine();
    }

    using MidiController::applyMapping;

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

    QJSValue evaluateJs(const QString& code) {
        return getScriptEngine()->jsEngine()->evaluate(code);
    }

    int lastValueFor(unsigned char status, unsigned char control) const {
        for (auto it = m_sent.rbegin(); it != m_sent.rend(); ++it) {
            if (it->status == status && it->control == control) {
                return static_cast<int>(it->value);
            }
        }
        return -1;
    }

    std::size_t countFor(unsigned char status, unsigned char control) const {
        std::size_t count = 0;
        for (const auto& m : m_sent) {
            if (m.status == status && m.control == control) {
                ++count;
            }
        }
        return count;
    }

    void clearRecorded() {
        m_sent.clear();
    }

  protected:
    void sendShortMsg(unsigned char status, unsigned char byte1, unsigned char byte2) override {
        m_sent.push_back(Step9MidiMsg{status, byte1, byte2});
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
    std::vector<Step9MidiMsg> m_sent;
};

QString step9ArtifactDir() {
    return QDir::tempPath();
}

} // namespace

class GrooveStep9PolishTest : public MixxxTest, SoundSourceProviderRegistration {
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
        mixxx::Time::setTestMode(false);
        MixxxTest::TearDown();
    }

    std::shared_ptr<ChannelHandleFactory> m_pChannelHandleFactory;
    std::shared_ptr<EffectsManager> m_pEffectsManager;
    std::shared_ptr<EngineMixer> m_pEngine;
    std::shared_ptr<SoundManager> m_pSoundManager;
    std::shared_ptr<PlayerManager> m_pPlayerManager;
};

// ============================================================================
// 1. Hardware Profile, DirectML Fallback Fingerprint Persistence & Resampler Cache
// ============================================================================
TEST_F(GrooveStep9PolishTest, HardwareProfileDirectMlFallbackPersistenceAndResamplerCache) {
    const auto hw = mixxx::groove::ai::OnnxDrumsSeparator::detectHardwareAiProfile();
    EXPECT_GE(hw.logicalCpuCores, 1);
    EXPECT_FALSE(hw.gpuFingerprint.isEmpty());
    EXPECT_GE(hw.recommendedCacheMb, 512);
    EXPECT_LE(hw.recommendedCacheMb, 4096);
    EXPECT_GE(hw.recommendedCpuThreads, 1);

    // Auto CPU threads heuristic: 8 GB vs 16 GB+
    EXPECT_EQ(mixxx::groove::ai::OnnxDrumsSeparator::computeAutoCpuThreads(8, 8192), 4);
    EXPECT_EQ(mixxx::groove::ai::OnnxDrumsSeparator::computeAutoCpuThreads(12, 16384), 6);

    // Persisted DirectML fallback fingerprint skips DirectML immediately in Auto mode
    QTemporaryDir emptyModelsDir;
    ASSERT_TRUE(emptyModelsDir.isValid());
    mixxx::groove::ai::OnnxDrumsSeparator sep(
            {emptyModelsDir.path()},
            mixxx::groove::ai::BackendPreference::Auto,
            QString(),
            QString(),
            2,
            hw.gpuFingerprint);
    EXPECT_TRUE(sep.wasDirectMlSkippedByCache());
    EXPECT_EQ(sep.cpuThreads(), 2);
    EXPECT_EQ(sep.detectedGpuFingerprint(), hw.gpuFingerprint);

    // Manual reset clears persisted fallback flag
    sep.reconfigureBackend(mixxx::groove::ai::BackendPreference::Auto, 0, true);
    EXPECT_FALSE(sep.wasDirectMlSkippedByCache());
    EXPECT_EQ(sep.cpuThreads(), 0);

    // Zero-phase resampler delay cache produces identical phase-aligned results
    mixxx::groove::ai::OnnxDrumsSeparator::clearResamplerDelayCache();
    constexpr SINT kSrcFrames = 2048;
    std::vector<float> src(static_cast<std::size_t>(kSrcFrames) * 2, 0.0f);
    for (SINT i = 0; i < kSrcFrames; ++i) {
        const float v = std::sin(static_cast<float>(kStep9TwoPi * 440.0 * i / 48000.0));
        src[static_cast<std::size_t>(i) * 2] = v;
        src[static_cast<std::size_t>(i) * 2 + 1] = v;
    }
    const SINT dstFrames = static_cast<SINT>(std::llround(kSrcFrames * 44100.0 / 48000.0));
    const auto out1 = mixxx::groove::ai::OnnxDrumsSeparator::resampleStereoZeroPhase(
            src.data(), kSrcFrames, 48000, 44100, dstFrames);
    const auto out2 = mixxx::groove::ai::OnnxDrumsSeparator::resampleStereoZeroPhase(
            src.data(), kSrcFrames, 48000, 44100, dstFrames);
    ASSERT_EQ(out1.size(), out2.size());
    EXPECT_EQ(out1, out2);
}

// ============================================================================
// 2. PermanentStemStore: Quota LRU, Cleanup Stale/Corrupt, Fast Index & Remove
// ============================================================================
TEST_F(GrooveStep9PolishTest, PermanentStemStoreQuotaCleanupAndFastLookup) {
    QTemporaryDir cacheDir;
    QTemporaryDir mediaDir;
    ASSERT_TRUE(cacheDir.isValid());
    ASSERT_TRUE(mediaDir.isValid());

    mixxx::groove::ai::PermanentStemStore store(
            cacheDir.path(),
            false,
            mixxx::groove::ai::StemAudioCodec::Aac,
            192,
            0);

    // Create 2 source WAVs and write valid .stem.mp4 files for them
    const QString wavA = QDir(mediaDir.path()).filePath(QStringLiteral("alpha_track.wav"));
    const QString wavB = QDir(mediaDir.path()).filePath(QStringLiteral("beta_track.wav"));
    ASSERT_TRUE(writeStep9ToneWav(wavA, 44100, 4096));
    ASSERT_TRUE(writeStep9ToneWav(wavB, 44100, 4096));

    TrackPointer pTrackA = Track::newTemporary(wavA);
    TrackPointer pTrackB = Track::newTemporary(wavB);
    const QString keyA = mixxx::groove::ai::RamStemManager::makeTrackKey(pTrackA);
    const QString keyB = mixxx::groove::ai::RamStemManager::makeTrackKey(pTrackB);
    const QString stemA = store.stemPathForTrack(keyA, wavA);
    const QString stemB = store.stemPathForTrack(keyB, wavB);

    ASSERT_TRUE(writeValidDummyStemMp4(stemA));
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    ASSERT_TRUE(writeValidDummyStemMp4(stemB));

    // Also drop a corrupt .stem.mp4 and an orphan .tmp file
    const QString corruptPath = QDir(cacheDir.path()).filePath(QStringLiteral("corrupt_0000000000000000.stem.mp4"));
    {
        QFile cf(corruptPath);
        ASSERT_TRUE(cf.open(QIODevice::WriteOnly));
        cf.write("NOT_AN_MP4_FILE");
    }
    const QString orphanTmp = QDir(cacheDir.path()).filePath(QStringLiteral("orphan.stem.mp4.tmp.123.1"));
    {
        QFile tf(orphanTmp);
        ASSERT_TRUE(tf.open(QIODevice::WriteOnly));
        tf.write("partial");
    }

    store.refreshDiskMetrics();
    EXPECT_TRUE(store.hasCachedStemForLocationFast(wavA));
    EXPECT_TRUE(store.hasCachedStemForLocationFast(wavB));

    // Cleanup removes corrupt .stem.mp4 and .tmp.* while keeping valid A & B
    const auto cleaned = store.cleanupInvalidAndStaleFiles();
    EXPECT_EQ(cleaned.removedFiles, 2);
    EXPECT_FALSE(QFile::exists(corruptPath));
    EXPECT_FALSE(QFile::exists(orphanTmp));
    EXPECT_EQ(store.cachedTrackCount(), 2);

    // Enforce tight quota matching only 1 file -> evicts oldest (stemA), keeps newest (stemB)
    const uint64_t sizeB = static_cast<uint64_t>(QFileInfo(stemB).size());
    store.reconfigure(
            cacheDir.path(),
            false,
            mixxx::groove::ai::StemAudioCodec::Aac,
            192,
            sizeB + 1024);
    EXPECT_EQ(store.cachedTrackCount(), 1);
    EXPECT_FALSE(QFile::exists(stemA));
    EXPECT_TRUE(QFile::exists(stemB));
    EXPECT_FALSE(store.hasCachedStemForLocationFast(wavA));
    EXPECT_TRUE(store.hasCachedStemForLocationFast(wavB));

    // Explicit per-track remove
    EXPECT_TRUE(store.removeStemForTrack(pTrackB));
    EXPECT_EQ(store.cachedTrackCount(), 0);
    EXPECT_FALSE(store.hasCachedStemForLocationFast(wavB));
}

// ============================================================================
// 3. Library Batch Pre-Analysis Queue (1-at-a-time, Cancel, Shadow-Load Ready)
// ============================================================================
TEST_F(GrooveStep9PolishTest, LibraryBatchPreAnalysisSequentialAndCancellable) {
    QTemporaryDir storeDir;
    QTemporaryDir mediaDir;
    ASSERT_TRUE(storeDir.isValid());
    ASSERT_TRUE(mediaDir.isValid());

    auto pStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(
            storeDir.path(), false, mixxx::groove::ai::StemAudioCodec::Aac, 192);
    auto pMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<Step9BatchMockSeparator>(2), 64 * 1024 * 1024);
    m_pPlayerManager->setPermanentStemStoreForTest(std::move(pStore));
    m_pPlayerManager->setRamStemManagerForTest(std::move(pMgr));

    TrackPointerList tracks;
    for (int i = 0; i < 3; ++i) {
        const QString p = QDir(mediaDir.path()).filePath(QStringLiteral("batch_%1.wav").arg(i));
        ASSERT_TRUE(writeStep9ToneWav(p, 44100, 44100)); // 1 second each
        tracks.append(Track::newTemporary(p));
    }

    const int enqueued = m_pPlayerManager->preGenerateAiStems(tracks);
    EXPECT_EQ(enqueued, 3);
    ASSERT_TRUE(m_pPlayerManager->ramStemManager()->waitForExportsIdle(15000));

    // All 3 tracks must be exported to disk AND temporary RAM buffers must be released (0 tracks in RAM!)
    EXPECT_EQ(m_pPlayerManager->permanentStemStore()->cachedTrackCount(), 3);
    EXPECT_EQ(m_pPlayerManager->ramStemManager()->cachedTrackCount(), 0u);
    for (const auto& pT : tracks) {
        EXPECT_TRUE(m_pPlayerManager->hasCachedAiStemForLocationFast(pT->getLocation()));
    }

    // Removing 1 track invalidates both disk store and RamStemManager saved state
    EXPECT_EQ(m_pPlayerManager->removeAiStemsFromCache({tracks[0]}), 1);
    EXPECT_EQ(m_pPlayerManager->permanentStemStore()->cachedTrackCount(), 2);
    EXPECT_FALSE(m_pPlayerManager->hasCachedAiStemForLocationFast(tracks[0]->getLocation()));
    EXPECT_EQ(
            m_pPlayerManager->ramStemManager()->diskStateForTrack(
                    mixxx::groove::ai::RamStemManager::makeTrackKey(tracks[0])),
            mixxx::groove::ai::DiskStemState::None);

    // Test cancellation on a slow batch queue
    auto pSlowMgr = std::make_unique<mixxx::groove::ai::RamStemManager>(
            std::make_unique<Step9BatchMockSeparator>(40), 64 * 1024 * 1024);
    m_pPlayerManager->setRamStemManagerForTest(std::move(pSlowMgr));
    m_pPlayerManager->clearAiDiskCache();
    EXPECT_EQ(m_pPlayerManager->permanentStemStore()->cachedTrackCount(), 0);

    EXPECT_EQ(m_pPlayerManager->preGenerateAiStems(tracks), 3);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    m_pPlayerManager->cancelAiStemBatch();
    ASSERT_TRUE(m_pPlayerManager->ramStemManager()->waitForExportsIdle(5000));
    EXPECT_FALSE(m_pPlayerManager->ramStemManager()->batchStats().active);
    EXPECT_LT(m_pPlayerManager->permanentStemStore()->cachedTrackCount(), 3);
}

// ============================================================================
// 4. DlgPrefGroove: Live Apply, Persistence, Reset to Defaults & 8-Slot Table
// ============================================================================
TEST_F(GrooveStep9PolishTest, DlgPrefGrooveLiveApplyAndResetDefaults) {
    QTemporaryDir customDiskDir;
    ASSERT_TRUE(customDiskDir.isValid());

    // Populate 2 GrooveBank slots (1 preset + 1 captured) so table overview is verified
    auto pSlot0 = std::make_unique<mixxx::groove::GrooveSlot>();
    pSlot0->name = QStringLiteral("01_house_128bpm_16beats");
    pSlot0->bpm = 128.0;
    pSlot0->numBeats = 16.0;
    pSlot0->sampleRate = 44100.0;
    pSlot0->isCaptured = false;
    pSlot0->pcmStereo.assign(1024 * 2, 0.1f);
    m_pPlayerManager->grooveBank()->setSlot(0, std::move(pSlot0));

    auto pSlot2 = std::make_unique<mixxx::groove::GrooveSlot>();
    pSlot2->name = QStringLiteral("Captured 4B");
    pSlot2->bpm = 126.0;
    pSlot2->numBeats = 16.0;
    pSlot2->sampleRate = 44100.0;
    pSlot2->isCaptured = true;
    pSlot2->pcmStereo.assign(1024 * 2, 0.1f);
    m_pPlayerManager->grooveBank()->setSlot(2, std::move(pSlot2));

    DlgPrefGroove prefPage(nullptr, config(), m_pPlayerManager);
    prefPage.slotUpdate();

    auto* pBackend = prefPage.findChild<QComboBox*>(QStringLiteral("grooveBackendCombo"));
    auto* pThreads = prefPage.findChild<QSpinBox*>(QStringLiteral("grooveCpuThreadsSpin"));
    auto* pRamSpin = prefPage.findChild<QSpinBox*>(QStringLiteral("grooveRamCacheSpin"));
    auto* pFinishCheck = prefPage.findChild<QCheckBox*>(QStringLiteral("grooveFinishUnloadedCheck"));
    auto* pDiskDir = prefPage.findChild<QLineEdit*>(QStringLiteral("grooveDiskDirEdit"));
    auto* pSidecar = prefPage.findChild<QCheckBox*>(QStringLiteral("grooveSidecarCheck"));
    auto* pCodec = prefPage.findChild<QComboBox*>(QStringLiteral("grooveCodecCombo"));
    auto* pBitrate = prefPage.findChild<QComboBox*>(QStringLiteral("grooveBitrateCombo"));
    auto* pQuota = prefPage.findChild<QSpinBox*>(QStringLiteral("grooveDiskQuotaSpin"));
    auto* pPersistCap = prefPage.findChild<QCheckBox*>(QStringLiteral("groovePersistCapturedCheck"));
    auto* pTable = prefPage.findChild<QTableWidget*>(QStringLiteral("grooveSlotsTable"));

    ASSERT_NE(pBackend, nullptr);
    ASSERT_NE(pThreads, nullptr);
    ASSERT_NE(pRamSpin, nullptr);
    ASSERT_NE(pFinishCheck, nullptr);
    ASSERT_NE(pDiskDir, nullptr);
    ASSERT_NE(pSidecar, nullptr);
    ASSERT_NE(pCodec, nullptr);
    ASSERT_NE(pBitrate, nullptr);
    ASSERT_NE(pQuota, nullptr);
    ASSERT_NE(pPersistCap, nullptr);
    ASSERT_NE(pTable, nullptr);

    // Verify 8-slot overview table content
    EXPECT_EQ(pTable->rowCount(), mixxx::groove::kNumGrooveSlots);
    EXPECT_EQ(pTable->item(0, 1)->text(), QStringLiteral("Preset"));
    EXPECT_EQ(pTable->item(0, 2)->text(), QStringLiteral("01_house_128bpm_16beats"));
    EXPECT_EQ(pTable->item(2, 1)->text(), QStringLiteral("Captured"));
    EXPECT_EQ(pTable->item(1, 1)->text(), QStringLiteral("Empty"));

    // Modify settings in UI and apply live
    pBackend->setCurrentIndex(pBackend->findData(QStringLiteral("cpu")));
    pThreads->setValue(2);
    pRamSpin->setValue(512);
    pFinishCheck->setChecked(true);
    pDiskDir->setText(customDiskDir.path());
    pSidecar->setChecked(true);
    pCodec->setCurrentIndex(pCodec->findData(QStringLiteral("alac")));
    EXPECT_FALSE(pBitrate->isEnabled()); // Bitrate disabled for lossless ALAC
    pQuota->setValue(2048);
    pPersistCap->setChecked(true);

    prefPage.slotApply();

    // Verify mixxx.cfg persistence AND live engine updates
    const QString kGroup = QStringLiteral("[DrumSwap]");
    EXPECT_EQ(config()->getValue<QString>(ConfigKey(kGroup, QStringLiteral("ai_stem_backend"))),
            QStringLiteral("cpu"));
    EXPECT_EQ(config()->getValue(ConfigKey(kGroup, QStringLiteral("ai_stem_cpu_threads")), 0), 2);
    EXPECT_EQ(config()->getValue(ConfigKey(kGroup, QStringLiteral("ai_stem_cache_mb")), 0), 512);
    EXPECT_TRUE(config()->getValue(ConfigKey(kGroup, QStringLiteral("ai_stem_finish_unloaded")), false));
    EXPECT_TRUE(config()->getValue(ConfigKey(kGroup, QStringLiteral("ai_stem_sidecar")), false));
    EXPECT_EQ(config()->getValue<QString>(ConfigKey(kGroup, QStringLiteral("ai_stem_codec"))),
            QStringLiteral("alac"));
    EXPECT_EQ(config()->getValue(ConfigKey(kGroup, QStringLiteral("ai_stem_disk_quota_mb")), 0), 2048);
    EXPECT_TRUE(config()->getValue(ConfigKey(kGroup, QStringLiteral("persist_captured_loops")), false));

    EXPECT_EQ(m_pPlayerManager->ramStemManager()->maxCacheBytes(), 512ULL * 1024ULL * 1024ULL);
    EXPECT_TRUE(m_pPlayerManager->ramStemManager()->finishUnloaded());
    EXPECT_TRUE(m_pPlayerManager->permanentStemStore()->sidecarMode());
    EXPECT_EQ(m_pPlayerManager->permanentStemStore()->codec(),
            mixxx::groove::ai::StemAudioCodec::Alac);
    EXPECT_EQ(m_pPlayerManager->permanentStemStore()->maxDiskQuotaBytes(),
            2048ULL * 1024ULL * 1024ULL);
    EXPECT_TRUE(m_pPlayerManager->grooveBank()->isCapturedPersistenceEnabled());

    // Reset to defaults restores canonical values
    prefPage.slotResetToDefaults();
    prefPage.slotApply();
    EXPECT_EQ(m_pPlayerManager->ramStemManager()->maxCacheBytes(), 1024ULL * 1024ULL * 1024ULL);
    EXPECT_FALSE(m_pPlayerManager->ramStemManager()->finishUnloaded());
    EXPECT_FALSE(m_pPlayerManager->permanentStemStore()->sidecarMode());
    EXPECT_EQ(m_pPlayerManager->permanentStemStore()->codec(),
            mixxx::groove::ai::StemAudioCodec::Aac);
    EXPECT_TRUE(pBitrate->isEnabled());
}

// ============================================================================
// 5. LateNight Visual & Tooltip Matrix: PaleMoon & Classic (Full & Compact)
// ============================================================================
TEST_F(GrooveStep9PolishTest, LateNightPaleMoonAndClassicTooltipsSlotLabelAndScreenshots) {
    QFontDatabase::addApplicationFont(
            QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Regular.ttf"));
    QFontDatabase::addApplicationFont(
            QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Semibold.ttf"));
    QFontDatabase::addApplicationFont(
            QStringLiteral(RESOURCE_FOLDER "/fonts/OpenSans-Bold.ttf"));

    // Populate preset slot 0 and captured slot 2 so WGrooveSlotLabel & slot borders show rich state
    auto pSlot0 = std::make_unique<mixxx::groove::GrooveSlot>();
    pSlot0->name = QStringLiteral("01_house_128bpm_16beats");
    pSlot0->bpm = 128.0;
    pSlot0->numBeats = 16.0;
    pSlot0->sampleRate = 44100.0;
    pSlot0->isCaptured = false;
    pSlot0->pcmStereo.assign(512 * 2, 0.1f);
    m_pPlayerManager->grooveBank()->setSlot(0, std::move(pSlot0));

    auto pSlot2 = std::make_unique<mixxx::groove::GrooveSlot>();
    pSlot2->name = QStringLiteral("Cap Break 130bpm");
    pSlot2->bpm = 130.0;
    pSlot2->numBeats = 16.0;
    pSlot2->sampleRate = 44100.0;
    pSlot2->isCaptured = true;
    pSlot2->pcmStereo.assign(512 * 2, 0.1f);
    m_pPlayerManager->grooveBank()->setSlot(2, std::move(pSlot2));

    ControlPushButton touchShift(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("touch_shift")));
    ControlPushButton showGroove(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_drum_swap")));
    showGroove.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showGroove.set(1.0);
    ControlPushButton showMaxLib(ConfigKey(QStringLiteral("[Skin]"), QStringLiteral("show_maximized_library")));
    showMaxLib.setButtonMode(mixxx::control::ButtonMode::Toggle);
    showMaxLib.set(0.0);

    const QString gg1 = QStringLiteral("[Channel1_groove]");
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")))->forceSet(6.0); // DISK
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct")))->forceSet(100.0);
    ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_cache_mb")))
            ->forceSet(128.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_disk_cache_tracks")))
            ->forceSet(5.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_batch_queued")))
            ->forceSet(3.0);
    ControlObject::getControl(ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_batch_active")))
            ->forceSet(1.0);

    struct ThemeCase {
        QString schemeName;
        QString schemeKey;
        QString styleQss;
        QColor bgFill;
    };
    const std::vector<ThemeCase> themes = {
            {QStringLiteral("PaleMoon"), QStringLiteral("palemoon"), QStringLiteral("skins:LateNight/style_palemoon.qss"), QColor(0x1e, 0x1e, 0x20)},
            {QStringLiteral("Classic"), QStringLiteral("classic"), QStringLiteral("skins:LateNight/style_classic.qss"), QColor(0x1e, 0x1e, 0x1e)},
    };

    for (const auto& theme : themes) {
        QTemporaryDir skinDir;
        ASSERT_TRUE(skinDir.isValid());
        const QString skinXml = QStringLiteral(
                "<!DOCTYPE skin>\n"
                "<skin>\n"
                "  <manifest><title>Step9LateNight_%1</title></manifest>\n"
                "  <Schemes>\n"
                "    <Scheme>\n"
                "      <Name>%1</Name>\n"
                "      <Style src=\"%2\"/>\n"
                "    </Scheme>\n"
                "  </Schemes>\n"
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
                                        .arg(theme.schemeName, theme.styleQss, theme.schemeKey);
        {
            QFile f(QDir(skinDir.path()).filePath(QStringLiteral("skin.xml")));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(skinXml.toUtf8());
        }

        config()->set(ConfigKey(QStringLiteral("[Config]"), QStringLiteral("Scheme")),
                ConfigValue(theme.schemeName));
        config()->set(ConfigKey(QStringLiteral("[Controls]"), QStringLiteral("Tooltips")),
                ConfigValue(1)); // Tooltips::On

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

        auto* pStrip = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveStrip"));
        auto* pSlotLabel = pRoot->findChild<WGrooveSlotLabel*>(QStringLiteral("GrooveSlotNameLabel"));
        auto* pBatchBox = pRoot->findChild<WWidgetGroup*>(QStringLiteral("GrooveCacheBatchBox"));
        auto* pBatchVal = pRoot->findChild<WNumber*>(QStringLiteral("GrooveCacheBatchValue"));
        ASSERT_NE(pStrip, nullptr);
        ASSERT_NE(pSlotLabel, nullptr);
        ASSERT_NE(pBatchBox, nullptr);
        ASSERT_NE(pBatchVal, nullptr);

        // Verify WGrooveSlotLabel shows preset slot 0 name & BPM, then updates to captured slot 2!
        EXPECT_TRUE(pSlotLabel->text().contains(QStringLiteral("S1")));
        EXPECT_TRUE(pSlotLabel->text().contains(QStringLiteral("128")));
        EXPECT_EQ(pSlotLabel->property("slotState").toInt(), 1);
        EXPECT_FALSE(pSlotLabel->toolTip().isEmpty());

        EXPECT_TRUE(pBatchBox->isVisible());
        EXPECT_EQ(pBatchVal->text(), QStringLiteral("Q 3"));

        // Verify every GrooveStrip & GrooveAiCacheBox interactive widget has a non-empty tooltip
        const QStringList requiredTooltipWidgets = {
                QStringLiteral("GrooveAiBadge"),
                QStringLiteral("GrooveAiPct"),
                QStringLiteral("GrooveAiMode2sBtn"),
                QStringLiteral("GrooveAiMode4sBtn"),
                QStringLiteral("GrooveAiStorageOverlay"),
                QStringLiteral("GrooveSwapOverlay"),
                QStringLiteral("GrooveCapBtn"),
                QStringLiteral("GrooveCacheRamValue"),
                QStringLiteral("GrooveCacheClearBtn"),
                QStringLiteral("GrooveCacheDiskValue"),
                QStringLiteral("GrooveCacheBatchCancelBtn"),
        };
        for (const QString& objName : requiredTooltipWidgets) {
            auto* pW = pRoot->findChild<QWidget*>(objName);
            ASSERT_NE(pW, nullptr) << "Missing widget " << objName.toStdString();
            EXPECT_FALSE(pW->toolTip().trimmed().isEmpty())
                    << "Missing tooltip on " << objName.toStdString();
        }
        const auto slotButtons = pStrip->findChildren<WPushButton*>(QStringLiteral("GrooveSlotBtn"));
        EXPECT_EQ(slotButtons.size(), 8);
        for (auto* pSlotBtn : slotButtons) {
            EXPECT_TRUE(pSlotBtn->toolTip().contains(QStringLiteral("Right-click"), Qt::CaseInsensitive))
                    << "Slot button tooltip missing Right-click capture hint";
        }

        // Render Full-width (580px) screenshot with Preset Slot 1 & DISK 100%
        ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")))->forceSet(6.0);
        ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct")))->forceSet(100.0);
        ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
        pStrip->resize(580, 56);
        QApplication::processEvents();
        QImage fullImg(pStrip->size(), QImage::Format_ARGB32);
        fullImg.fill(theme.bgFill);
        pStrip->render(&fullImg);
        EXPECT_TRUE(fullImg.save(
                step9ArtifactDir() +
                QStringLiteral("/step9_%1_full.png").arg(theme.schemeKey)));

        // Switch to Captured Slot 3 -> amber readout & render Compact-width (480px) screenshot
        ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 2.0);
        ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_badge_display")))->forceSet(2.0); // CACHED
        ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_progress_pct")))->forceSet(100.0);
        ControlObject::getControl(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")))->forceSet(1.0);
        QApplication::processEvents();
        EXPECT_EQ(pSlotLabel->property("slotState").toInt(), 2);
        EXPECT_TRUE(pSlotLabel->text().contains(QStringLiteral("S3")));

        pStrip->resize(480, 56);
        QApplication::processEvents();
        QImage compactImg(pStrip->size(), QImage::Format_ARGB32);
        compactImg.fill(theme.bgFill);
        pStrip->render(&compactImg);
        EXPECT_TRUE(compactImg.save(
                step9ArtifactDir() +
                QStringLiteral("/step9_%1_compact.png").arg(theme.schemeKey)));

        // Also save ToolBar screenshot showing AI 128M | CLR | .ST 5 | Q 3
        auto* pToolBar = pRoot->findChild<WWidgetGroup*>(QStringLiteral("ToolBar"));
        ASSERT_NE(pToolBar, nullptr);
        QImage tbImg(pToolBar->size(), QImage::Format_ARGB32);
        tbImg.fill(theme.bgFill);
        pToolBar->render(&tbImg);
        EXPECT_TRUE(tbImg.save(
                step9ArtifactDir() +
                QStringLiteral("/step9_%1_toolbar.png").arg(theme.schemeKey)));

        // Reset slot back to 0 for next theme iteration
        ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 0.0);

        pRoot->hide();
        pRoot.reset();
        qDeleteAll(skinCreatedControls);
        skinCreatedControls.clear();
    }
}

// ============================================================================
// 6. DDJ-GRV6 Storage Fallback LED Blink Regression Check
// ============================================================================
TEST_F(GrooveStep9PolishTest, DdjGrv6StorageFallbackTriggersBlinkUpdate) {
    const QString controllersDir = QStringLiteral(RESOURCE_FOLDER "/controllers");
    auto pMapping = LegacyControllerMappingFileHandler::loadMapping(
            QFileInfo(controllersDir + QStringLiteral("/Pioneer-DDJ-GRV6.midi.xml")),
            QDir(controllersDir));
    ASSERT_NE(pMapping, nullptr);

    Step9MidiController ctrl;
    ctrl.setMapping(pMapping);
    ASSERT_TRUE(ctrl.applyMapping(QStringLiteral(RESOURCE_FOLDER)));

    // Put storage into fallback display state (2 = .STM*) and verify LED update + blink toggle
    auto* pStorageDisp = ControlObject::getControl(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_stem_storage_display")));
    ASSERT_NE(pStorageDisp, nullptr);
    ctrl.clearRecorded();
    pStorageDisp->forceSet(2.0);
    QApplication::processEvents();

    // Tick 0 -> slowBlinkOn = true -> LED 0x7F; Tick 2 -> slowBlinkOn = false -> LED 0x00
    ctrl.evaluateJs(QStringLiteral(
            "PioneerDDJGRV6.grooveBlinkTick = 0; PioneerDDJGRV6.updateGrooveLights('[Channel1]');"));
    EXPECT_EQ(ctrl.lastValueFor(0x90, 0x79), 0x7F);

    ctrl.evaluateJs(QStringLiteral(
            "PioneerDDJGRV6.grooveBlinkTick = 2; PioneerDDJGRV6.updateGrooveLights('[Channel1]');"));
    EXPECT_EQ(ctrl.lastValueFor(0x90, 0x79), 0x00);
    EXPECT_GE(ctrl.countFor(0x90, 0x79), 2u);
}
