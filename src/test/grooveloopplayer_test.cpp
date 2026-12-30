#include <gtest/gtest.h>

#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>
#include <cmath>
#include <memory>
#include <vector>

#include "control/controlobject.h"
#include "engine/groove/groovebank.h"
#include "engine/groove/drumswap.h"
#include "engine/groove/grooveloopplayer.h"
#include "engine/groove/grooveslot.h"
#include "test/mixxxtest.h"
#include "track/beats.h"

namespace {

using mixxx::groove::GrooveBank;
using mixxx::groove::DrumSwap;
using mixxx::groove::GrooveLoopPlayer;
using mixxx::groove::GrooveProcessContext;
using mixxx::groove::GrooveSlot;

std::unique_ptr<GrooveSlot> makeRampSlot(
        std::size_t numFrames, double sampleRate, double numBeats) {
    auto pSlot = std::make_unique<GrooveSlot>();
    pSlot->name = QStringLiteral("TestRamp");
    pSlot->sampleRate = sampleRate;
    pSlot->bpm = 120.0;
    pSlot->numBeats = numBeats;
    pSlot->pcmStereo.resize(numFrames * 2);
    for (std::size_t f = 0; f < numFrames; ++f) {
        const auto val = static_cast<CSAMPLE>(f) / static_cast<CSAMPLE>(numFrames);
        pSlot->pcmStereo[f * 2] = val;
        pSlot->pcmStereo[f * 2 + 1] = -val;
    }
    return pSlot;
}

std::unique_ptr<GrooveSlot> makeConstantSlot(
        std::size_t numFrames, double sampleRate, double numBeats, CSAMPLE leftVal, CSAMPLE rightVal) {
    auto pSlot = std::make_unique<GrooveSlot>();
    pSlot->name = QStringLiteral("TestConst");
    pSlot->sampleRate = sampleRate;
    pSlot->bpm = 120.0;
    pSlot->numBeats = numBeats;
    pSlot->pcmStereo.resize(numFrames * 2);
    for (std::size_t f = 0; f < numFrames; ++f) {
        pSlot->pcmStereo[f * 2] = leftVal;
        pSlot->pcmStereo[f * 2 + 1] = rightVal;
    }
    return pSlot;
}

class GrooveLoopPlayerTest : public MixxxTest {};

TEST_F(GrooveLoopPlayerTest, PhaseLockConstantTempoAndRateMult) {
    // 4-beat loop with 400 frames -> 100 frames per beat.
    auto pSlot = makeRampSlot(400, 44100.0, 4.0);
    std::vector<CSAMPLE> out(4 * 2, 0.0f);

    // At beat 1.0, rateMult = 1.0 -> loopPos = 1.0 beat -> frame 100 -> val = 100/400 = 0.25.
    GrooveLoopPlayer::render(*pSlot, 1.0, 0.01, 1.0, out.data(), 4);
    EXPECT_NEAR(out[0], 0.25f, 1e-5f);
    EXPECT_NEAR(out[1], -0.25f, 1e-5f);
    EXPECT_NEAR(out[2], 0.2525f, 1e-5f);

    // At beat 1.0, rateMult = 2.0 -> loopPos = 2.0 beats -> frame 200 -> val = 0.50.
    GrooveLoopPlayer::render(*pSlot, 1.0, 0.0, 2.0, out.data(), 1);
    EXPECT_NEAR(out[0], 0.50f, 1e-5f);
    EXPECT_NEAR(out[1], -0.50f, 1e-5f);

    // At beat 1.0, rateMult = 0.5 -> loopPos = 0.5 beats -> frame 50 -> val = 0.125.
    GrooveLoopPlayer::render(*pSlot, 1.0, 0.0, 0.5, out.data(), 1);
    EXPECT_NEAR(out[0], 0.125f, 1e-5f);
}

TEST_F(GrooveLoopPlayerTest, WrapAroundAndNegativeBeats) {
    auto pSlot = makeRampSlot(400, 44100.0, 4.0);
    std::vector<CSAMPLE> out(2, 0.0f);

    // Negative beat -1.0 mod 4.0 == 3.0 -> frame 300 -> val = 0.75.
    GrooveLoopPlayer::render(*pSlot, -1.0, 0.0, 1.0, out.data(), 1);
    EXPECT_NEAR(out[0], 0.75f, 1e-5f);
    EXPECT_NEAR(out[1], -0.75f, 1e-5f);

    // Beat 5.0 mod 4.0 == 1.0 -> frame 100 -> val = 0.25.
    GrooveLoopPlayer::render(*pSlot, 5.0, 0.0, 1.0, out.data(), 1);
    EXPECT_NEAR(out[0], 0.25f, 1e-5f);

    // Reverse playback (dBeatPerFrame < 0) crossing 0.0 wraps smoothly to end of loop.
    std::vector<CSAMPLE> revOut(4 * 2, 0.0f);
    GrooveLoopPlayer::render(*pSlot, 0.01, -0.01, 1.0, revOut.data(), 4);
    EXPECT_NEAR(revOut[0], 1.0f / 400.0f, 1e-5f); // beat 0.01 -> frame 1
    EXPECT_NEAR(revOut[2], 0.0f, 1e-5f);          // beat 0.00 -> frame 0
    EXPECT_NEAR(revOut[4], 399.0f / 400.0f, 1e-5f); // beat -0.01 -> frame 399
}

TEST_F(GrooveLoopPlayerTest, CrossfadeNoClickDryToWetAndBack) {
    GrooveBank bank;
    bank.setSlot(0, makeConstantSlot(400, 44100.0, 4.0, 1.0f, -1.0f));

    const QString group = QStringLiteral("[TestChannel1_groove]");
    DrumSwap drumSwap(group);
    drumSwap.setGrooveBank(&bank);

    // 120 BPM @ 44100 Hz -> 22050 frames per beat.
    auto pBeats = mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(44100),
            mixxx::audio::FramePos(0.0),
            mixxx::Bpm(120.0));
    drumSwap.updateBeatGrid(pBeats);

    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_gain")), 1.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_enabled")), 1.0);

    // 8 ms @ 44100 Hz = 353 frames; use a 512-frame block so crossfade completes in-block.
    constexpr std::size_t kFrames = 512;
    std::vector<CSAMPLE> drums(kFrames * 2, 0.0f); // dry = 0.0, wet = +1.0 / -1.0

    GrooveProcessContext ctx;
    ctx.playPosStartFrames = 0.0;
    ctx.playPosEndFrames = static_cast<double>(kFrames);
    ctx.actualSpeed = 1.0;
    ctx.localBpm = 120.0;
    ctx.engineSampleRate = 44100.0;
    ctx.quantizeEnabled = false;

    drumSwap.processDrums(drums.data(), kFrames, ctx);

    // Check monotonic ramp without step clicks (max delta per frame <= 1/350).
    for (std::size_t f = 1; f < kFrames; ++f) {
        const float delta = drums[f * 2] - drums[(f - 1) * 2];
        EXPECT_GE(delta, -1e-5f);
        EXPECT_LE(delta, 0.004f);
    }
    EXPECT_NEAR(drums[(kFrames - 1) * 2], 1.0f, 1e-5f);
    EXPECT_NEAR(drums[(kFrames - 1) * 2 + 1], -1.0f, 1e-5f);

    // Now disable Swap and verify smooth fade-out back to dry (0.0).
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_enabled")), 0.0);
    std::fill(drums.begin(), drums.end(), 0.0f);
    ctx.playPosStartFrames = static_cast<double>(kFrames);
    ctx.playPosEndFrames = static_cast<double>(kFrames * 2);
    drumSwap.processDrums(drums.data(), kFrames, ctx);

    for (std::size_t f = 1; f < kFrames; ++f) {
        const float delta = drums[(f - 1) * 2] - drums[f * 2];
        EXPECT_GE(delta, -1e-5f);
        EXPECT_LE(delta, 0.004f);
    }
    EXPECT_NEAR(drums[(kFrames - 1) * 2], 0.0f, 1e-5f);
}

TEST_F(GrooveLoopPlayerTest, QuantizeArmsUntilDownbeat) {
    GrooveBank bank;
    bank.setSlot(0, makeConstantSlot(400, 44100.0, 4.0, 1.0f, 1.0f));

    const QString group = QStringLiteral("[TestChannel2_groove]");
    DrumSwap drumSwap(group);
    drumSwap.setGrooveBank(&bank);

    // 120 BPM @ 44100 Hz -> 22050 frames per beat -> bar (4 beats) = 88200 frames.
    auto pBeats = mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(44100),
            mixxx::audio::FramePos(0.0),
            mixxx::Bpm(120.0));
    drumSwap.updateBeatGrid(pBeats);

    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_enabled")), 1.0);

    // Block 1: beat ~2.0 (mid-bar, no downbeat crossing) -> must stay Armed and dry!
    constexpr std::size_t kFrames = 512;
    std::vector<CSAMPLE> drums(kFrames * 2, 0.0f);
    GrooveProcessContext ctx;
    ctx.playPosStartFrames = 44100.0; // beat 2.0
    ctx.playPosEndFrames = 44100.0 + static_cast<double>(kFrames);
    ctx.actualSpeed = 1.0;
    ctx.localBpm = 120.0;
    ctx.engineSampleRate = 44100.0;
    ctx.quantizeEnabled = true;

    drumSwap.processDrums(drums.data(), kFrames, ctx);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(group, QStringLiteral("drum_swap_armed"))), 1.0);
    EXPECT_NEAR(drums[(kFrames - 1) * 2], 0.0f, 1e-6f);

    // Block 2: crosses beat 4.0 (frame 88200) at frame 100 -> must disarm and start fading in at frame 100!
    std::fill(drums.begin(), drums.end(), 0.0f);
    ctx.playPosStartFrames = 88200.0 - 100.0;
    ctx.playPosEndFrames = ctx.playPosStartFrames + static_cast<double>(kFrames);

    drumSwap.processDrums(drums.data(), kFrames, ctx);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(group, QStringLiteral("drum_swap_armed"))), 0.0);
    EXPECT_NEAR(drums[99 * 2], 0.0f, 1e-6f);
    EXPECT_GT(drums[100 * 2], 0.0f);
    EXPECT_NEAR(drums[(kFrames - 1) * 2], 1.0f, 1e-5f);
}

TEST_F(GrooveLoopPlayerTest, LockFreeSlotSwapAndReclaim) {
    GrooveBank bank;
    bank.setSlot(0, makeConstantSlot(100, 44100.0, 4.0, 0.25f, 0.25f));
    EXPECT_TRUE(bank.isSlotLoaded(0));

    // Simulate audio callback reading slot 0 while background thread replaces slot 0.
    bank.enterAudioRead();
    const GrooveSlot* pRead = bank.getSlotForAudio(0);
    ASSERT_NE(pRead, nullptr);
    EXPECT_NEAR(pRead->pcmStereo[0], 0.25f, 1e-6f);

    // Background thread swaps slot 0 while audio callback is still inside epoch.
    bank.setSlot(0, makeConstantSlot(100, 44100.0, 4.0, 0.75f, 0.75f));

    // Old pointer must still be valid until leaveAudioRead().
    EXPECT_NEAR(pRead->pcmStereo[0], 0.25f, 1e-6f);
    bank.leaveAudioRead();

    // Reclaim after audio callback exits.
    bank.reclaimRetired();

    // Next audio callback sees the new slot.
    bank.enterAudioRead();
    const GrooveSlot* pRead2 = bank.getSlotForAudio(0);
    ASSERT_NE(pRead2, nullptr);
    EXPECT_NEAR(pRead2->pcmStereo[0], 0.75f, 1e-6f);
    bank.leaveAudioRead();
}

TEST_F(GrooveLoopPlayerTest, MetadataInferenceFromFilename) {
    QString name;
    double bpm = 0.0;
    double numBeats = 0.0;
    GrooveBank::inferSlotMetadata(
            QStringLiteral("C:/loops/01_house_126bpm_16beats.wav"),
            7.619,
            &name,
            &bpm,
            &numBeats);
    EXPECT_EQ(name, QStringLiteral("01_house_126bpm_16beats"));
    EXPECT_DOUBLE_EQ(bpm, 126.0);
    EXPECT_DOUBLE_EQ(numBeats, 16.0);

    GrooveBank::inferSlotMetadata(
            QStringLiteral("C:/loops/02_techno_132bpm_2bars.wav"),
            3.636,
            &name,
            &bpm,
            &numBeats);
    EXPECT_DOUBLE_EQ(bpm, 132.0);
    EXPECT_DOUBLE_EQ(numBeats, 8.0);
}

TEST_F(GrooveLoopPlayerTest, DrumCaptureBeatAlignedAndPublish) {
    GrooveBank bank;
    // Preload slot 0 with +0.9f so we can verify Capture records pre-Swap dry audio
    // even while Drum Swap is active on slot 0.
    bank.setSlot(0, makeConstantSlot(400, 44100.0, 4.0, 0.9f, 0.9f));

    const QString group = QStringLiteral("[TestChannelCapture1_groove]");
    DrumSwap drumSwap(group, 44100.0);
    drumSwap.setGrooveBank(&bank);

    // 120 BPM @ 44100 Hz -> 22050 frames/beat -> 1 bar (4 beats) = 88200 frames.
    auto pBeats = mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(44100),
            mixxx::audio::FramePos(0.0),
            mixxx::Bpm(120.0));
    drumSwap.updateBeatGrid(pBeats);

    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_enabled")), 1.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_bars")), 1.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_target_slot")), 3.0);

    constexpr std::size_t kBlock = 1024;
    std::vector<CSAMPLE> drums(kBlock * 2, 0.0f);

    // Trigger mid-bar (beat 2.0 = frame 44100) with quantize ON -> must arm until beat 4.0 (frame 88200).
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_trigger")), 1.0);

    GrooveProcessContext ctx;
    ctx.actualSpeed = 1.0;
    ctx.localBpm = 120.0;
    ctx.engineSampleRate = 44100.0;
    ctx.quantizeEnabled = true;

    double pos = 44100.0;
    const double endPos = 88200.0 + 88200.0 + static_cast<double>(kBlock); // past beat 8.0
    bool sawActiveMidBar = false;

    while (pos < endPos) {
        // Distinctive dry Drums signal: ramp starting at frame 88200 (beat 4.0).
        for (std::size_t f = 0; f < kBlock; ++f) {
            const double absFrame = pos + static_cast<double>(f);
            const float val = (absFrame >= 88200.0)
                    ? static_cast<float>((absFrame - 88200.0) / 88200.0) * 0.5f + 0.1f
                    : -0.25f;
            drums[f * 2] = val;
            drums[f * 2 + 1] = -val;
        }

        ctx.playPosStartFrames = pos;
        ctx.playPosEndFrames = pos + static_cast<double>(kBlock);
        drumSwap.processDrums(drums.data(), kBlock, ctx);

        if (pos == 44100.0) {
            sawActiveMidBar =
                    ControlObject::get(ConfigKey(group, QStringLiteral("drum_capture_active"))) > 0.5;
            // Still armed before beat 4.0: nothing published yet.
            EXPECT_EQ(drumSwap.publishPendingCaptures(), 0);
            EXPECT_FALSE(bank.isSlotLoaded(3));
        }
        pos += static_cast<double>(kBlock);
    }

    EXPECT_TRUE(sawActiveMidBar);
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(group, QStringLiteral("drum_capture_active"))), 0.0);

    // Non-RT publish drains SPSC staging buffer into GrooveBank slot 3.
    EXPECT_EQ(drumSwap.publishPendingCaptures(), 1);
    EXPECT_TRUE(bank.isSlotLoaded(3));

    bank.enterAudioRead();
    const GrooveSlot* pCaptured = bank.getSlotForAudio(3);
    ASSERT_NE(pCaptured, nullptr);
    EXPECT_TRUE(pCaptured->isCaptured);
    EXPECT_DOUBLE_EQ(pCaptured->numBeats, 4.0);
    EXPECT_DOUBLE_EQ(pCaptured->sampleRate, 44100.0);
    EXPECT_NEAR(pCaptured->bpm, 120.0, 0.05);
    EXPECT_EQ(pCaptured->numFrames(), 88200U);
    // First captured sample must be dry ramp start (+0.1f / -0.1f), NOT swapped +0.9f!
    EXPECT_NEAR(pCaptured->pcmStereo[0], 0.1f, 1e-4f);
    EXPECT_NEAR(pCaptured->pcmStereo[1], -0.1f, 1e-4f);
    // Mid-bar sample (~frame 44100) must be ~0.35f / -0.35f.
    EXPECT_NEAR(pCaptured->pcmStereo[44100 * 2], 0.35f, 1e-3f);
    EXPECT_NEAR(pCaptured->pcmStereo[44100 * 2 + 1], -0.35f, 1e-3f);
    bank.leaveAudioRead();
}

TEST_F(GrooveLoopPlayerTest, DrumCaptureUnquantizedAndAbortOnSeek) {
    GrooveBank bank;
    const QString group = QStringLiteral("[TestChannelCapture2_groove]");
    DrumSwap drumSwap(group, 44100.0);
    drumSwap.setGrooveBank(&bank);

    auto pBeats = mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(44100),
            mixxx::audio::FramePos(0.0),
            mixxx::Bpm(120.0));
    drumSwap.updateBeatGrid(pBeats);

    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_bars")), 1.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_target_slot")), 5.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_trigger")), 1.0);

    constexpr std::size_t kBlock = 512;
    std::vector<CSAMPLE> drums(kBlock * 2, 0.3f);

    GrooveProcessContext ctx;
    ctx.playPosStartFrames = 10000.0;
    ctx.playPosEndFrames = 10000.0 + static_cast<double>(kBlock);
    ctx.actualSpeed = 1.0;
    ctx.localBpm = 120.0;
    ctx.engineSampleRate = 44100.0;
    ctx.quantizeEnabled = false;

    // Starts immediately when quantize is OFF.
    drumSwap.processDrums(drums.data(), kBlock, ctx);
    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(group, QStringLiteral("drum_capture_active"))), 1.0);

    // Seek mid-capture must abort cleanly without publishing corrupted data.
    ctx.playPosStartFrames = 50000.0;
    ctx.playPosEndFrames = 50000.0 + static_cast<double>(kBlock);
    ctx.didSeek = true;
    drumSwap.processDrums(drums.data(), kBlock, ctx);

    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(group, QStringLiteral("drum_capture_active"))), 0.0);
    EXPECT_EQ(drumSwap.publishPendingCaptures(), 0);
    EXPECT_FALSE(bank.isSlotLoaded(5));
}

TEST_F(GrooveLoopPlayerTest, GrooveBankSlotStateControls) {
    const QString group = QStringLiteral("[TestGrooveBankState]");
    GrooveBank bank(group);

    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(group, QStringLiteral("slot_0_state"))), 0.0);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(group, QStringLiteral("slot_3_state"))), 0.0);

    // Preset slot -> state 1
    auto pPreset = makeConstantSlot(400, 44100.0, 4.0, 0.5f, -0.5f);
    pPreset->isCaptured = false;
    bank.setSlot(0, std::move(pPreset));
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(group, QStringLiteral("slot_0_state"))), 1.0);

    // Captured slot -> state 2
    auto pCaptured = makeConstantSlot(400, 44100.0, 8.0, 0.25f, 0.75f);
    pCaptured->isCaptured = true;
    bank.setSlot(3, std::move(pCaptured));
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(group, QStringLiteral("slot_3_state"))), 2.0);

    // Clear slot -> back to state 0
    bank.clearSlot(3);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(group, QStringLiteral("slot_3_state"))), 0.0);
}

TEST_F(GrooveLoopPlayerTest, GrooveBankCapturedPersistenceRoundTrip) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());

    auto pOrig = makeRampSlot(4410, 44100.0, 8.0);
    pOrig->name = QStringLiteral("Capture Slot 3 (2 bar)");
    pOrig->bpm = 126.5;
    pOrig->isCaptured = true;

    ASSERT_TRUE(GrooveBank::saveSlotToWavAndJson(2, *pOrig, tmpDir.path()));

    const QString wavPath = QDir(tmpDir.path()).filePath(QStringLiteral("captured_slot_2.wav"));
    const QString jsonPath = QDir(tmpDir.path()).filePath(QStringLiteral("captured_slot_2.json"));
    EXPECT_TRUE(QFileInfo::exists(wavPath));
    EXPECT_TRUE(QFileInfo::exists(jsonPath));

    const QString reloadGroup = QStringLiteral("[TestGrooveBankReload]");
    GrooveBank reloadedBank(reloadGroup);
    ASSERT_TRUE(reloadedBank.loadSlotFromFile(2, wavPath, 44100.0));

    EXPECT_DOUBLE_EQ(
            ControlObject::get(ConfigKey(reloadGroup, QStringLiteral("slot_2_state"))), 2.0);

    reloadedBank.enterAudioRead();
    const GrooveSlot* pLoaded = reloadedBank.getSlotForAudio(2);
    ASSERT_NE(pLoaded, nullptr);
    EXPECT_TRUE(pLoaded->isCaptured);
    EXPECT_EQ(pLoaded->name, QStringLiteral("Capture Slot 3 (2 bar)"));
    EXPECT_NEAR(pLoaded->bpm, 126.5, 1e-4);
    EXPECT_NEAR(pLoaded->numBeats, 8.0, 1e-4);
    ASSERT_EQ(pLoaded->numFrames(), pOrig->numFrames());
    for (std::size_t i = 0; i < pOrig->pcmStereo.size(); i += 17) {
        EXPECT_NEAR(pLoaded->pcmStereo[i], pOrig->pcmStereo[i], 1e-5f);
    }
    reloadedBank.leaveAudioRead();

    EXPECT_TRUE(GrooveBank::removePersistedSlotFiles(2, tmpDir.path()));
    EXPECT_FALSE(QFileInfo::exists(wavPath));
    EXPECT_FALSE(QFileInfo::exists(jsonPath));
}

} // namespace
