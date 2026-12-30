#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "control/controlobject.h"
#include "engine/groove/drumfxbus.h"
#include "engine/groove/groovebank.h"
#include "engine/groove/drumswap.h"
#include "engine/groove/grooveslot.h"
#include "test/mixxxtest.h"
#include "track/beats.h"

namespace {

using mixxx::groove::DrumFXBus;
using mixxx::groove::DrumFXParams;
using mixxx::groove::DrumReleaseMode;
using mixxx::groove::GrooveBank;
using mixxx::groove::DrumSwap;
using mixxx::groove::GrooveProcessContext;
using mixxx::groove::GrooveSlot;

constexpr double kSampleRate = 44100.0;
constexpr double kBpm = 120.0;
constexpr double kFramesPerBeat = (kSampleRate * 60.0) / kBpm; // 22050.0
constexpr double kTwoPi = 6.28318530717958647692;

double computeRms(const std::vector<CSAMPLE>& stereo,
        std::size_t startFrame,
        std::size_t frameCount) {
    if (frameCount == 0) {
        return 0.0;
    }
    double sumSq = 0.0;
    const std::size_t endFrame = std::min(startFrame + frameCount, stereo.size() / 2);
    for (std::size_t f = startFrame; f < endFrame; ++f) {
        const double l = stereo[f * 2];
        const double r = stereo[f * 2 + 1];
        sumSq += 0.5 * (l * l + r * r);
    }
    return std::sqrt(sumSq / static_cast<double>(endFrame - startFrame));
}

void fillStereoSine(std::vector<CSAMPLE>& buf,
        std::size_t numFrames,
        std::size_t phaseOffsetFrames,
        double freqHz,
        float amp) {
    for (std::size_t f = 0; f < numFrames; ++f) {
        const double t = static_cast<double>(phaseOffsetFrames + f) / kSampleRate;
        const auto s = static_cast<CSAMPLE>(std::sin(kTwoPi * freqHz * t) * amp);
        buf[f * 2] = s;
        buf[f * 2 + 1] = -s;
    }
}

class DrumFXBusTest : public MixxxTest {};

TEST_F(DrumFXBusTest, DrumRollLoopsWithoutClicks) {
    DrumFXBus bus(kSampleRate);

    DrumFXParams params;
    params.sampleRate = kSampleRate;
    params.localBpm = kBpm;
    params.actualSpeed = 1.0;
    params.dBeatPerFrame = 1.0 / kFramesPerBeat;
    params.rollSizeBeats = 0.25; // 1/4 beat = 5513 frames

    // Prime ring buffer with 1 beat (22050 frames) of smooth 440 Hz stereo sine.
    constexpr std::size_t kPrimeFrames = 22050;
    std::vector<CSAMPLE> primeBuf(kPrimeFrames * 2, 0.0f);
    fillStereoSine(primeBuf, kPrimeFrames, 0, 440.0, 0.5f);
    params.rollEnabled = false;
    bus.process(primeBuf.data(), kPrimeFrames, params);
    const CSAMPLE lastPrimeL = primeBuf[(kPrimeFrames - 1) * 2];

    // Trigger Roll (1/4 beat) and feed silence as live input for ~2.5 roll periods.
    constexpr std::size_t kRollFrames = 14000;
    std::vector<CSAMPLE> rollBuf(kRollFrames * 2, 0.0f);
    params.rollEnabled = true;
    params.beatPosStart = 1.0;
    bus.process(rollBuf.data(), kRollFrames, params);

    // Verify 1st and 2nd repetitions both carry substantial looped audio energy.
    const double rmsRep1 = computeRms(rollBuf, 500, 4000);
    const double rmsRep2 = computeRms(rollBuf, 6000, 4000);
    EXPECT_GT(rmsRep1, 0.25);
    EXPECT_GT(rmsRep2, 0.25);
    EXPECT_NEAR(rmsRep1, rmsRep2, 0.03);

    // Verify click-free continuity across entry and loop boundaries (3 ms micro-fade).
    // Max step of 440 Hz @ 0.5 amp sine is ~0.0314; allow small headroom for crossfade slope.
    float maxDelta = std::abs(rollBuf[0] - lastPrimeL);
    for (std::size_t f = 1; f < kRollFrames; ++f) {
        maxDelta = std::max(maxDelta, std::abs(rollBuf[f * 2] - rollBuf[(f - 1) * 2]));
    }
    EXPECT_LT(maxDelta, 0.06f);

    // Release Roll -> 5 ms (~221 frames) smooth exit fade back to live silence (0.0).
    constexpr std::size_t kExitFrames = 512;
    std::vector<CSAMPLE> exitBuf(kExitFrames * 2, 0.0f);
    params.rollEnabled = false;
    bus.process(exitBuf.data(), kExitFrames, params);

    float maxExitDelta = std::abs(exitBuf[0] - rollBuf[(kRollFrames - 1) * 2]);
    for (std::size_t f = 1; f < kExitFrames; ++f) {
        maxExitDelta = std::max(maxExitDelta, std::abs(exitBuf[f * 2] - exitBuf[(f - 1) * 2]));
    }
    EXPECT_LT(maxExitDelta, 0.06f);
    EXPECT_NEAR(exitBuf[(kExitFrames - 1) * 2], 0.0f, 1e-5f);
}

TEST_F(DrumFXBusTest, DrumTransBeatPhaseGating) {
    DrumFXBus bus(kSampleRate);

    DrumFXParams params;
    params.sampleRate = kSampleRate;
    params.localBpm = kBpm;
    params.actualSpeed = 1.0;
    params.transEnabled = true;
    params.transSizeBeats = 0.25; // 4 cycles per beat
    params.transDuty = 0.5;       // open [0.0, 0.5), closed [0.5, 1.0)
    params.dBeatPerFrame = 1.0 / kFramesPerBeat;

    // Process 1 full beat (22050 frames) of constant +1.0 / -1.0 in 512-frame blocks.
    constexpr std::size_t kTotalFrames = 22050;
    constexpr std::size_t kBlock = 512;
    std::vector<CSAMPLE> out(kTotalFrames * 2, 0.0f);

    for (std::size_t offset = 0; offset < kTotalFrames; offset += kBlock) {
        const std::size_t n = std::min(kBlock, kTotalFrames - offset);
        std::vector<CSAMPLE> block(n * 2);
        for (std::size_t f = 0; f < n; ++f) {
            block[f * 2] = 1.0f;
            block[f * 2 + 1] = -1.0f;
        }
        params.beatPosStart = static_cast<double>(offset) * params.dBeatPerFrame;
        bus.process(block.data(), n, params);
        std::copy(block.begin(), block.end(), out.begin() + static_cast<std::ptrdiff_t>(offset * 2));
    }

    // Cycle 0: open around subPhase=0.25 (frame ~1378), closed around subPhase=0.75 (frame ~4134).
    EXPECT_NEAR(out[1378 * 2], 1.0f, 1e-4f);
    EXPECT_NEAR(out[1378 * 2 + 1], -1.0f, 1e-4f);
    EXPECT_NEAR(out[4134 * 2], 0.0f, 1e-4f);
    EXPECT_NEAR(out[4134 * 2 + 1], 0.0f, 1e-4f);

    // Cycle 2: open around beat 0.5625 (frame ~12403), closed around beat 0.6875 (frame ~15159).
    EXPECT_NEAR(out[12403 * 2], 1.0f, 1e-4f);
    EXPECT_NEAR(out[15159 * 2], 0.0f, 1e-4f);

    // Verify 2.5 ms linear envelope anti-click: max step <= 1 / (0.0025 * 44100) + epsilon.
    const float maxAllowedStep = 1.0f / std::round(0.0025f * static_cast<float>(kSampleRate)) + 1e-4f;
    for (std::size_t f = 1; f < kTotalFrames; ++f) {
        const float delta = std::abs(out[f * 2] - out[(f - 1) * 2]);
        EXPECT_LE(delta, maxAllowedStep);
    }
}

TEST_F(DrumFXBusTest, DrumReleaseEchoBrakeBackspin) {
    // 1. Echo (Mode 0)
    {
        DrumFXBus bus(kSampleRate);
        DrumFXParams params;
        params.sampleRate = kSampleRate;
        params.localBpm = kBpm;
        params.actualSpeed = 1.0;
        params.dBeatPerFrame = 1.0 / kFramesPerBeat;
        params.releaseMode = static_cast<int>(DrumReleaseMode::Echo);

        // Prime with 1 beat of 220 Hz sine so echo buffer contains drum energy.
        constexpr std::size_t kPrime = 22050;
        std::vector<CSAMPLE> prime(kPrime * 2);
        fillStereoSine(prime, kPrime, 0, 220.0, 0.8f);
        params.releaseEnabled = false;
        bus.process(prime.data(), kPrime, params);

        // Engage Release Echo while feeding DC dry (+1.0) for 5 ms check, then silence for tail decay.
        constexpr std::size_t kHoldFrames = 22050 * 6; // 6 beats
        std::vector<CSAMPLE> hold(kHoldFrames * 2, 0.0f);
        params.releaseEnabled = true;
        params.beatPosStart = 1.0;
        bus.process(hold.data(), kHoldFrames, params);

        // First echo (0..0.5 beat) must be non-zero, 2nd echo smaller, tail decays near 0 by beat 6.
        const double rmsEarly = computeRms(hold, 500, 8000);
        const double rmsMid = computeRms(hold, 11500, 8000);
        const double rmsLate = computeRms(hold, kHoldFrames - 4000, 4000);
        EXPECT_GT(rmsEarly, 0.15);
        EXPECT_LT(rmsMid, rmsEarly * 0.75);
        EXPECT_LT(rmsLate, 0.01);

        // Release Echo -> 8 ms (353 frames) smooth dry return to +1.0 without clicks.
        constexpr std::size_t kReturnFrames = 512;
        std::vector<CSAMPLE> ret(kReturnFrames * 2, 1.0f);
        params.releaseEnabled = false;
        params.quantizeEnabled = false;
        bus.process(ret.data(), kReturnFrames, params);
        for (std::size_t f = 1; f < kReturnFrames; ++f) {
            EXPECT_LE(std::abs(ret[f * 2] - ret[(f - 1) * 2]), 0.01f);
        }
        EXPECT_NEAR(ret[(kReturnFrames - 1) * 2], 1.0f, 1e-4f);
    }

    // 2. Vinyl Brake (Mode 1) + quantized downbeat return
    {
        DrumFXBus bus(kSampleRate);
        DrumFXParams params;
        params.sampleRate = kSampleRate;
        params.localBpm = kBpm;
        params.actualSpeed = 1.0;
        params.dBeatPerFrame = 1.0 / kFramesPerBeat;
        params.hasValidBeatGrid = true;
        params.releaseMode = static_cast<int>(DrumReleaseMode::VinylBrake);

        // Prime 0.5 beat.
        std::vector<CSAMPLE> prime(11025 * 2);
        fillStereoSine(prime, 11025, 0, 220.0, 0.8f);
        params.releaseEnabled = false;
        bus.process(prime.data(), 11025, params);

        // Trigger Vinyl Brake at beat 2.0 (mid-bar) with live sine continuing for 1.25 beats.
        constexpr std::size_t kBrakeTestFrames = 27562; // 1.25 beats (> 0.75 beat brake duration)
        std::vector<CSAMPLE> brakeBuf(kBrakeTestFrames * 2);
        fillStereoSine(brakeBuf, kBrakeTestFrames, 11025, 220.0, 0.8f);
        params.releaseEnabled = true;
        params.beatPosStart = 2.0;
        bus.process(brakeBuf.data(), kBrakeTestFrames, params);

        // Tail is non-zero during 0.75 beat brake, and decays to exact 0.0 afterward.
        EXPECT_GT(computeRms(brakeBuf, 500, 10000), 0.2);
        EXPECT_NEAR(computeRms(brakeBuf, 18000, 4000), 0.0, 1e-6);

        // Release with quantize ON mid-bar (beat 3.25) -> must stay muted until beat 4.0!
        constexpr std::size_t kBlock = 512;
        std::vector<CSAMPLE> waitBuf(kBlock * 2, 1.0f);
        params.releaseEnabled = false;
        params.quantizeEnabled = true;
        params.beatPosStart = 3.25;
        bus.process(waitBuf.data(), kBlock, params);
        EXPECT_NEAR(waitBuf[(kBlock - 1) * 2], 0.0f, 1e-6f);

        // Cross downbeat (beat 4.0) at frame 100 -> must fade dry back in over 8 ms!
        std::vector<CSAMPLE> returnBuf(kBlock * 2, 1.0f);
        params.beatPosStart = 4.0 - 100.0 * params.dBeatPerFrame;
        bus.process(returnBuf.data(), kBlock, params);
        EXPECT_NEAR(returnBuf[99 * 2], 0.0f, 1e-6f);
        EXPECT_GT(returnBuf[100 * 2], 0.0f);
        EXPECT_NEAR(returnBuf[(kBlock - 1) * 2], 1.0f, 1e-4f);
    }

    // 3. Backspin (Mode 2) + verify dry drops to 0 in 5 ms
    {
        DrumFXBus bus(kSampleRate);
        DrumFXParams params;
        params.sampleRate = kSampleRate;
        params.localBpm = kBpm;
        params.actualSpeed = 1.0;
        params.dBeatPerFrame = 1.0 / kFramesPerBeat;
        params.releaseMode = static_cast<int>(DrumReleaseMode::Backspin);

        // Prime 2 beats of 220 Hz sine so backspin has rich past history.
        constexpr std::size_t kPrime = 44100;
        std::vector<CSAMPLE> prime(kPrime * 2);
        fillStereoSine(prime, kPrime, 0, 220.0, 0.8f);
        params.releaseEnabled = false;
        bus.process(prime.data(), kPrime, params);

        // Trigger Backspin while feeding constant dry = +1.0 for 1 beat.
        constexpr std::size_t kSpinFrames = 22050;
        std::vector<CSAMPLE> spinBuf(kSpinFrames * 2, 1.0f);
        params.releaseEnabled = true;
        params.beatPosStart = 2.0;
        bus.process(spinBuf.data(), kSpinFrames, params);

        // First 0.5 beat (~11025 frames) carries reversed sine tail; after 0.5 beat both dry and
        // wet are 0.0 (proving dry dropped to 0 within 5 ms and backspin decayed cleanly).
        EXPECT_GT(computeRms(spinBuf, 500, 6000), 0.2);
        EXPECT_NEAR(computeRms(spinBuf, 12000, 8000), 0.0, 1e-6);
    }
}

TEST_F(DrumFXBusTest, PostSwapOrderingInDrumSwap) {
    GrooveBank bank;
    auto pSlot = std::make_unique<GrooveSlot>();
    pSlot->name = QStringLiteral("SwapConst");
    pSlot->sampleRate = kSampleRate;
    pSlot->bpm = kBpm;
    pSlot->numBeats = 4.0;
    pSlot->pcmStereo.assign(400 * 2, 0.8f);
    bank.setSlot(0, std::move(pSlot));

    const QString group = QStringLiteral("[TestChannelOrder_groove]");
    DrumSwap drumSwap(group, kSampleRate);
    drumSwap.setGrooveBank(&bank);

    auto pBeats = mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(static_cast<int>(kSampleRate)),
            mixxx::audio::FramePos(0.0),
            mixxx::Bpm(kBpm));
    drumSwap.updateBeatGrid(pBeats);

    // Enable Swap on slot 0 (+0.8f) and Trans gate (1/4 beat, 50% duty).
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_swap_enabled")), 1.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_trans_enabled")), 1.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_trans_size")), 0.25);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_trans_duty")), 0.5);

    // Also start unquantized 1-bar Capture into slot 4.
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_bars")), 1.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_target_slot")), 4.0);
    ControlObject::set(ConfigKey(group, QStringLiteral("drum_capture_trigger")), 1.0);

    // Feed 4 beats + 1 block of dry = +0.2f.
    constexpr std::size_t kBlock = 1024;
    std::vector<CSAMPLE> drums(kBlock * 2, 0.2f);
    GrooveProcessContext ctx;
    ctx.actualSpeed = 1.0;
    ctx.localBpm = kBpm;
    ctx.engineSampleRate = kSampleRate;
    ctx.quantizeEnabled = false;

    bool verifiedOpenSwapped = false;
    bool verifiedClosedGated = false;

    for (std::size_t pos = 0; pos < 90000; pos += kBlock) {
        std::fill(drums.begin(), drums.end(), 0.2f);
        ctx.playPosStartFrames = static_cast<double>(pos);
        ctx.playPosEndFrames = static_cast<double>(pos + kBlock);
        drumSwap.processDrums(drums.data(), kBlock, ctx);

        // After Swap crossfade completes (~353 frames):
        // Around frame 1024 (subPhase ~0.19, open) -> output must be swapped +0.8f.
        if (pos == 1024) {
            EXPECT_NEAR(drums[0], 0.8f, 1e-3f);
            verifiedOpenSwapped = true;
        }
        // Around frame 4096 (subPhase ~0.74, closed) -> Trans post-Swap gates swapped loop to 0.0f!
        if (pos == 4096) {
            EXPECT_NEAR(drums[0], 0.0f, 1e-3f);
            verifiedClosedGated = true;
        }
    }

    EXPECT_TRUE(verifiedOpenSwapped);
    EXPECT_TRUE(verifiedClosedGated);

    // Published capture in slot 4 must contain pre-Swap dry (+0.2f), NOT swapped/gated audio!
    EXPECT_EQ(drumSwap.publishPendingCaptures(), 1);
    bank.enterAudioRead();
    const GrooveSlot* pCaptured = bank.getSlotForAudio(4);
    ASSERT_NE(pCaptured, nullptr);
    EXPECT_TRUE(pCaptured->isCaptured);
    EXPECT_NEAR(pCaptured->pcmStereo[0], 0.2f, 1e-5f);
    EXPECT_NEAR(pCaptured->pcmStereo[4096 * 2], 0.2f, 1e-5f);
    bank.leaveAudioRead();
}

} // namespace
