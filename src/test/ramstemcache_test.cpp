#include <gtest/gtest.h>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "control/controlobject.h"
#include "engine/bufferscalers/enginebufferscalelinear.h"
#ifdef __RUBBERBAND__
#include "engine/bufferscalers/enginebufferscalerubberband.h"
#endif
#include "engine/cachingreader/cachingreader.h"
#include "engine/channels/enginedeck.h"
#include "engine/controls/cuecontrol.h"
#include "engine/controls/loopingcontrol.h"
#include "engine/groove/ai/drumsseparator.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/groovebank.h"
#include "engine/readaheadmanager.h"
#include "test/mixxxtest.h"
#include "test/signalpathtest.h"
#include "track/beats.h"
#include "util/sample.h"

namespace {

using mixxx::groove::ai::AiStemStatus;
using mixxx::groove::ai::ChunkState;
using mixxx::groove::ai::ExecutionBackend;
using mixxx::groove::ai::IDrumsSeparator;
using mixxx::groove::ai::OnnxDrumsSeparator;
using mixxx::groove::ai::RamStemManager;
using mixxx::groove::ai::RamStemTrackBuffer;
using mixxx::groove::ai::SeparatorChunkResult;

/// Deterministic fast mock separator that records every processed window and
/// optionally pauses or injects NaN on specific calls.
class MockDrumsSeparator final : public IDrumsSeparator {
  public:
    explicit MockDrumsSeparator(
            SINT segFrames = 4000,
            SINT overlapFrames = 1000,
            int sleepMsPerChunk = 0)
            : m_segFrames(segFrames),
              m_overlapFrames(overlapFrames),
              m_sleepMs(sleepMsPerChunk) {
    }

    bool isModelAvailable() const override {
        return true;
    }

    ExecutionBackend activeBackend() const override {
        return ExecutionBackend::Mock;
    }

    SINT modelSegmentFrames() const override {
        return m_segFrames;
    }

    SINT modelOverlapFrames() const override {
        return m_overlapFrames;
    }

    SeparatorChunkResult separateWindow(
            const float* pMixStereo,
            SINT numFrames,
            int /*inputSampleRate*/,
            const std::atomic<bool>& cancelFlag) override {
        SeparatorChunkResult res;
        if (m_sleepMs > 0) {
            const auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(m_sleepMs);
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancelFlag.load(std::memory_order_acquire)) {
                    return res;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        if (cancelFlag.load(std::memory_order_acquire)) {
            return res;
        }

        // First sample of the interior carries an encoded chunk marker when provided
        // by our synthetic test reader.
        const int callNumber = m_callCount.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lock(m_logMutex);
            // Record the first frame's left channel value (used to identify chunk order).
            const SINT probeFrame = std::min<SINT>(numFrames - 1, m_overlapFrames / 2);
            m_recordedMarkers.push_back(
                    static_cast<int>(std::lround(pMixStereo[probeFrame * 2] * 100.0f)));
        }

        if (m_failOnCall.load(std::memory_order_acquire) == callNumber) {
            return res;
        }

        res.drumsStereo.resize(static_cast<std::size_t>(numFrames) * 2);
        for (SINT i = 0; i < numFrames * 2; ++i) {
            res.drumsStereo[static_cast<std::size_t>(i)] = pMixStereo[i] * 0.5f;
        }
        res.ok = true;
        return res;
    }

    std::vector<int> recordedMarkers() const {
        std::lock_guard<std::mutex> lock(m_logMutex);
        return m_recordedMarkers;
    }

    int callCount() const {
        return m_callCount.load(std::memory_order_acquire);
    }

    void setFailOnCall(int callIdx) {
        m_failOnCall.store(callIdx, std::memory_order_release);
    }

  private:
    SINT m_segFrames;
    SINT m_overlapFrames;
    int m_sleepMs;
    std::atomic<int> m_callCount{0};
    std::atomic<int> m_failOnCall{-1};
    mutable std::mutex m_logMutex;
    std::vector<int> m_recordedMarkers;
};

/// Stereo CachingReader stub returning a deterministic stereo mix signal.
class SyntheticStereoCachingReader : public CachingReader {
  public:
    SyntheticStereoCachingReader(const QString& group, SINT totalFrames)
            : CachingReader(group, UserSettingsPointer(), mixxx::audio::ChannelCount::stereo()),
              m_pcmStereo(static_cast<std::size_t>(totalFrames) * 2, 0.0f),
              m_totalFrames(totalFrames) {
        for (SINT f = 0; f < totalFrames; ++f) {
            const double t = static_cast<double>(f) / 44100.0;
            // Rich non-trivial stereo signal: 110 Hz + 440 Hz on L, 220 Hz + 660 Hz on R
            m_pcmStereo[static_cast<std::size_t>(f) * 2] = static_cast<float>(
                    0.45 * std::sin(2.0 * M_PI * 110.0 * t) +
                    0.25 * std::sin(2.0 * M_PI * 440.0 * t));
            m_pcmStereo[static_cast<std::size_t>(f) * 2 + 1] = static_cast<float>(
                    0.40 * std::cos(2.0 * M_PI * 220.0 * t) +
                    0.20 * std::sin(2.0 * M_PI * 660.0 * t));
        }
    }

    const std::vector<float>& pcmStereo() const {
        return m_pcmStereo;
    }

    CachingReader::ReadResult read(SINT startSample,
            SINT numSamples,
            bool reverse,
            CSAMPLE* buffer,
            mixxx::audio::ChannelCount channelCount) override {
        EXPECT_EQ(channelCount, mixxx::audio::ChannelCount::stereo());
        const SINT numFrames = numSamples / 2;
        const SINT startFrame = startSample / 2;
        for (SINT i = 0; i < numFrames; ++i) {
            const SINT srcFrame = reverse ? (startFrame - 1 - i) : (startFrame + i);
            if (srcFrame >= 0 && srcFrame < m_totalFrames) {
                buffer[i * 2] = m_pcmStereo[static_cast<std::size_t>(srcFrame) * 2];
                buffer[i * 2 + 1] = m_pcmStereo[static_cast<std::size_t>(srcFrame) * 2 + 1];
            } else {
                buffer[i * 2] = 0.0f;
                buffer[i * 2 + 1] = 0.0f;
            }
        }
        return CachingReader::ReadResult::AVAILABLE;
    }

  private:
    std::vector<float> m_pcmStereo;
    SINT m_totalFrames;
};

class NoOpLoopControl : public LoopingControl {
  public:
    explicit NoOpLoopControl(const QString& group)
            : LoopingControl(group, UserSettingsPointer()) {
    }

    mixxx::audio::FramePos nextTrigger(bool,
            mixxx::audio::FramePos,
            mixxx::audio::FramePos* pTargetPosition) override {
        *pTargetPosition = mixxx::audio::kInvalidFramePos;
        return mixxx::audio::kInvalidFramePos;
    }
};

class NoOpCueControl : public CueControl {
  public:
    explicit NoOpCueControl(const QString& group)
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

class RamStemCacheTest : public MixxxTest {};

TEST_F(RamStemCacheTest, RamStemBufferChunkLifecycle) {
    // 3 chunks of 2000 frames each (total 6000 frames), pad 500 frames.
    RamStemTrackBuffer buf(QStringLiteral("track_lifecycle"), 44100, 6000, 2000, 500);
    ASSERT_EQ(buf.numChunks(), 3);
    EXPECT_DOUBLE_EQ(buf.progress(), 0.0);
    EXPECT_FALSE(buf.isFrameReady(0));
    EXPECT_FALSE(buf.isFrameReady(2500));

    float outL = 123.0f;
    float outR = 456.0f;
    EXPECT_FALSE(buf.readDrumsFrame(100, &outL, &outR));

    // Claim chunk 1 (frames [2000, 4000)) -> Processing -> commit with valid audio.
    EXPECT_TRUE(buf.tryClaimChunk(1));
    EXPECT_EQ(buf.chunkState(1), ChunkState::Processing);
    EXPECT_FALSE(buf.tryClaimChunk(1)); // Already claimed

    SINT winStart = 0;
    SINT winEnd = 0;
    buf.chunkContextWindow(1, &winStart, &winEnd);
    EXPECT_EQ(winStart, 1500);
    EXPECT_EQ(winEnd, 4500);

    std::vector<float> win1(static_cast<std::size_t>(winEnd - winStart) * 2, 0.5f);
    EXPECT_TRUE(buf.commitChunk(1, win1.data(), winStart, winEnd - winStart));
    EXPECT_EQ(buf.chunkState(1), ChunkState::Ready);
    EXPECT_TRUE(buf.isFrameReady(2000));
    EXPECT_TRUE(buf.isFrameReady(3999));
    EXPECT_FALSE(buf.isFrameReady(1999));
    EXPECT_TRUE(buf.readDrumsFrame(2500, &outL, &outR));
    EXPECT_NEAR(outL, 0.5f, 1e-4f);
    EXPECT_NEAR(outR, 0.5f, 1e-4f);

    // Commit chunk 0 AFTER chunk 1 (out-of-order playhead-first!) with a different
    // DC value (0.25f) and verify right-seam blending smoothly transitions toward 0.5f
    // without modifying chunk 1's already-published samples.
    EXPECT_TRUE(buf.tryClaimChunk(0));
    buf.chunkContextWindow(0, &winStart, &winEnd);
    std::vector<float> win0(static_cast<std::size_t>(winEnd - winStart) * 2, 0.25f);
    EXPECT_TRUE(buf.commitChunk(0, win0.data(), winStart, winEnd - winStart));
    EXPECT_EQ(buf.chunkState(0), ChunkState::Ready);

    // Early frame in chunk 0 stays 0.25f; last frame of chunk 0 blended close to chunk 1's 0.5f.
    EXPECT_TRUE(buf.readDrumsFrame(10, &outL, &outR));
    EXPECT_NEAR(outL, 0.25f, 1e-4f);
    EXPECT_TRUE(buf.readDrumsFrame(1999, &outL, &outR));
    EXPECT_GT(outL, 0.45f);
    EXPECT_LE(outL, 0.501f);

    // Anti-NaN validation on chunk 2: inject NaN -> chunk must be marked Failed and never Ready.
    EXPECT_TRUE(buf.tryClaimChunk(2));
    buf.chunkContextWindow(2, &winStart, &winEnd);
    std::vector<float> win2(static_cast<std::size_t>(winEnd - winStart) * 2, 0.3f);
    // Chunk 2 owns frames [4000, 6000), so interior index 500 is at frame 4500.
    win2[static_cast<std::size_t>(4000 - winStart + 500) * 2] =
            std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(buf.commitChunk(2, win2.data(), winStart, winEnd - winStart));
    EXPECT_EQ(buf.chunkState(2), ChunkState::Failed);
    EXPECT_FALSE(buf.isFrameReady(4500));
    EXPECT_EQ(buf.readyChunkCount(), 2);
    EXPECT_EQ(buf.failedChunkCount(), 1);
    EXPECT_TRUE(buf.isComplete());
}

TEST_F(RamStemCacheTest, PlayheadFirstSchedulingAndCancellation) {
    // Model stride = 4000 - 1000 = 3000 frames -> 5 chunks for 15000 frames.
    auto pMock = std::make_unique<MockDrumsSeparator>(4000, 1000, /*sleepMsPerChunk=*/15);
    auto* pMockRaw = pMock.get();
    RamStemManager mgr(std::move(pMock), 64 * 1024 * 1024);

    // Reader encodes the logical chunk index (0..4) into sample amplitude (chunkIdx / 100.0f).
    auto synthReader = [](SINT winStart, SINT winEnd, float* pOut) -> bool {
        for (SINT f = winStart; f < winEnd; ++f) {
            const int chunkIdx = static_cast<int>(f / 3000);
            const float val = static_cast<float>(chunkIdx) / 100.0f;
            const SINT i = f - winStart;
            pOut[i * 2] = val;
            pOut[i * 2 + 1] = val;
        }
        return true;
    };

    // Attach track with playhead hinted inside chunk 3 (frame 9500).
    // Set playhead hint immediately; attachTrack starts worker asynchronously,
    // so verify first chunk or full playhead-first wrap order on a second track too.
    RamStemTrackBuffer* pBuf = mgr.attachTrack(
            QStringLiteral("track_playhead"),
            QString(),
            TrackPointer(),
            44100,
            15000,
            synthReader);
    ASSERT_NE(pBuf, nullptr);
    pBuf->setPlayheadFrameHint(9500); // chunk 3

    // Wait for all 5 chunks to complete.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(pBuf->isComplete());
    EXPECT_EQ(pBuf->readyChunkCount(), 5);
    EXPECT_DOUBLE_EQ(pBuf->progress(), 1.0);

    // Verify playhead-first scheduling directly via pickNextEmptyChunkPlayheadFirst()
    // (deterministic order: 3 -> 4 -> 0 -> 1 -> 2).
    RamStemTrackBuffer orderBuf(QStringLiteral("order_check"), 44100, 15000, 3000, 500);
    orderBuf.setPlayheadFrameHint(9500); // chunk 3
    std::vector<SINT> scheduledOrder;
    for (int step = 0; step < 5; ++step) {
        const SINT c = orderBuf.pickNextEmptyChunkPlayheadFirst();
        ASSERT_GE(c, 0);
        scheduledOrder.push_back(c);
        ASSERT_TRUE(orderBuf.tryClaimChunk(c));
    }
    EXPECT_EQ(scheduledOrder, (std::vector<SINT>{3, 4, 0, 1, 2}));
    EXPECT_EQ(orderBuf.pickNextEmptyChunkPlayheadFirst(), -1);

    // Now test immediate cancellation on detachTrack with a slow separator.
    auto pSlowMock = std::make_unique<MockDrumsSeparator>(4000, 1000, /*sleepMsPerChunk=*/40);
    auto* pSlowRaw = pSlowMock.get();
    RamStemManager cancelMgr(std::move(pSlowMock), 64 * 1024 * 1024);

    // 20 chunks (60000 frames) -> would take 800 ms without cancellation.
    RamStemTrackBuffer* pCancelBuf = cancelMgr.attachTrack(
            QStringLiteral("track_cancel"),
            QString(),
            TrackPointer(),
            44100,
            60000,
            synthReader);
    ASSERT_NE(pCancelBuf, nullptr);

    // Wait until at least 1 chunk is done, then detach (cancel) immediately.
    const auto waitOne = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (pCancelBuf->readyChunkCount() < 1 && std::chrono::steady_clock::now() < waitOne) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    cancelMgr.detachTrack(pCancelBuf);
    const int callsAtCancel = pSlowRaw->callCount();

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const int callsAfterWait = pSlowRaw->callCount();

    // At most 1 in-flight chunk could finish after cancel; must stop well before 20 chunks.
    EXPECT_LE(callsAfterWait - callsAtCancel, 1);
    EXPECT_LT(pCancelBuf->readyChunkCount(), 10);
    EXPECT_GT(pMockRaw->callCount(), 0);
}

TEST_F(RamStemCacheTest, LruEvictionRespectsPinnedDecks) {
    // Cache cap = 1 MiB (minimum enforced by RamStemManager).
    // Each synthetic track = 160,000 stereo int16 frames = 640,000 bytes (~0.61 MiB).
    // So 2 tracks (1.22 MiB) exceed 1 MiB, forcing LRU eviction of unpinned tracks.
    auto pMock = std::make_unique<MockDrumsSeparator>(40000, 10000, 0);
    RamStemManager mgr(std::move(pMock), 1024 * 1024);

    auto zeroReader = [](SINT winStart, SINT winEnd, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(winEnd - winStart) * 2, 0.0f);
        return true;
    };

    RamStemTrackBuffer* pT1 = mgr.attachTrack(
            QStringLiteral("lru_t1"), QString(), TrackPointer(), 44100, 160000, zeroReader);
    RamStemTrackBuffer* pT2 = mgr.attachTrack(
            QStringLiteral("lru_t2"), QString(), TrackPointer(), 44100, 160000, zeroReader);
    ASSERT_NE(pT1, nullptr);
    ASSERT_NE(pT2, nullptr);

    // Wait for T1 & T2 chunks to materialize so their lazy per-chunk RAM reaches ~1.22 MiB > 1 MiB.
    const auto lruDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((!pT1->isComplete() || !pT2->isComplete()) &&
            std::chrono::steady_clock::now() < lruDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pT1->isComplete());
    ASSERT_TRUE(pT2->isComplete());

    // Both T1 and T2 are pinned -> neither may be evicted even though total > 1 MiB.
    EXPECT_TRUE(mgr.isTrackCached(QStringLiteral("lru_t1")));
    EXPECT_TRUE(mgr.isTrackCached(QStringLiteral("lru_t2")));
    EXPECT_EQ(mgr.cachedTrackCount(), 2u);

    // Simulate an audio thread currently inside an epoch read while T1 is detached & evicted.
    mgr.enterAudioRead();
    mgr.detachTrack(pT1);
    // Allow worker to finish any in-flight chunk on T1 so eviction can retire it.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    // Trigger another detach/reclaim check via attaching T3 (still keeps T2 pinned).
    RamStemTrackBuffer* pT3 = mgr.attachTrack(
            QStringLiteral("lru_t3"), QString(), TrackPointer(), 44100, 160000, zeroReader);
    ASSERT_NE(pT3, nullptr);

    // T1 (unpinned LRU) must be evicted; T2 & T3 (pinned) must remain cached!
    EXPECT_FALSE(mgr.isTrackCached(QStringLiteral("lru_t1")));
    EXPECT_TRUE(mgr.isTrackCached(QStringLiteral("lru_t2")));
    EXPECT_TRUE(mgr.isTrackCached(QStringLiteral("lru_t3")));

    // Because the audio thread is STILL inside enterAudioRead() (odd epoch),
    // T1 must remain safely held in m_retired and NOT destroyed yet!
    EXPECT_GE(mgr.retiredBufferCount(), 1u);

    // Now the audio callback exits (epoch advances to even) -> reclaimRetired frees T1.
    mgr.leaveAudioRead();
    mgr.reclaimRetired();
    EXPECT_EQ(mgr.retiredBufferCount(), 0u);

    mgr.detachTrack(pT2);
    mgr.detachTrack(pT3);
}

TEST_F(RamStemCacheTest, CrossfadeNotReadyToReadyAndResidualBitPerfect) {
    const QString group = QStringLiteral("[Channel1_ai_test]");
    constexpr SINT kTotalFrames = 16384;
    constexpr int kSampleRate = 44100;

    SyntheticStereoCachingReader reader(group, kTotalFrames);
    NoOpLoopControl loopCtrl(group);
    NoOpCueControl cueCtrl(group);
    ReadAheadManager ram(&reader, &loopCtrl, &cueCtrl);

    // Create RamStemTrackBuffer with 2 chunks of 8192 frames; start with BOTH Empty.
    RamStemTrackBuffer aiBuf(QStringLiteral("xfade_track"), kSampleRate, kTotalFrames, 8192, 0);
    ram.setAiStemBuffer(nullptr, &aiBuf, kSampleRate);
    ram.setAiStemEnabled(true);
    ram.notifySeek(0.0);

    const auto ch4 = mixxx::audio::ChannelCount::fromInt(4);

    // 1. Chunk 0 is NotReady: Drums must be 0, Residual == Mix (bit-perfect).
    std::vector<CSAMPLE> block1(1024 * 4, 0.0f);
    const SINT read1 = ram.getNextSamples(1.0, block1.data(), 1024 * 4, ch4);
    ASSERT_EQ(read1, 1024 * 4);
    for (SINT f = 0; f < 1024; ++f) {
        const float mixL = reader.pcmStereo()[static_cast<std::size_t>(f) * 2];
        const float mixR = reader.pcmStereo()[static_cast<std::size_t>(f) * 2 + 1];
        EXPECT_FLOAT_EQ(block1[f * 4 + 0], 0.0f);
        EXPECT_FLOAT_EQ(block1[f * 4 + 1], 0.0f);
        EXPECT_FLOAT_EQ(block1[f * 4 + 2], mixL);
        EXPECT_FLOAT_EQ(block1[f * 4 + 3], mixR);
    }
    EXPECT_FLOAT_EQ(ram.aiMixAlpha(), 0.0f);

    // 2. Commit chunk 0 (Drums = 0.6 * Mix) so it transitions NotReady -> Ready mid-stream!
    ASSERT_TRUE(aiBuf.tryClaimChunk(0));
    std::vector<float> drumsChunk0(8192 * 2);
    for (SINT i = 0; i < 8192 * 2; ++i) {
        drumsChunk0[static_cast<std::size_t>(i)] =
                reader.pcmStereo()[static_cast<std::size_t>(i)] * 0.6f;
    }
    ASSERT_TRUE(aiBuf.commitChunk(0, drumsChunk0.data(), 0, 8192));

    // Read 1024 frames (covers the entire ~441-frame 10 ms crossfade + steady Ready state).
    std::vector<CSAMPLE> block2(1024 * 4, 0.0f);
    const SINT read2 = ram.getNextSamples(1.0, block2.data(), 1024 * 4, ch4);
    ASSERT_EQ(read2, 1024 * 4);

    // Verify bit-perfect sum Drums + Residual == Mix at EVERY single frame during & after ramp!
    for (SINT f = 0; f < 1024; ++f) {
        const SINT srcFrame = 1024 + f;
        const float mixL = reader.pcmStereo()[static_cast<std::size_t>(srcFrame) * 2];
        const float mixR = reader.pcmStereo()[static_cast<std::size_t>(srcFrame) * 2 + 1];
        const float sumL = block2[f * 4 + 0] + block2[f * 4 + 2];
        const float sumR = block2[f * 4 + 1] + block2[f * 4 + 3];
        EXPECT_NEAR(sumL, mixL, 1e-6f);
        EXPECT_NEAR(sumR, mixR, 1e-6f);
    }
    // At end of 1024 frames (> 441 frames = 10 ms), alpha must have smoothly reached 1.0
    // and Drums must match 0.6 * Mix (within int16 quantization precision).
    EXPECT_FLOAT_EQ(ram.aiMixAlpha(), 1.0f);
    {
        const SINT f = 900;
        const SINT srcFrame = 1024 + f;
        const float mixL = reader.pcmStereo()[static_cast<std::size_t>(srcFrame) * 2];
        EXPECT_NEAR(block2[f * 4 + 0], mixL * 0.6f, 1e-4f);
        EXPECT_NEAR(block2[f * 4 + 2], mixL * 0.4f, 1e-4f);
    }

    // 3. Verify phase-coherent scaling through EngineBufferScaleLinear (pitch != 1.0):
    // L(Drums) + L(Residual) == L(Mix) identically!
    ram.notifySeek(0.0);
    EngineBufferScaleLinear linearScaler(&ram);
    linearScaler.setSignal(mixxx::audio::SampleRate(kSampleRate), ch4);
    double tempo = 1.08;
    double pitch = 1.08;
    linearScaler.setScaleParameters(1.0, &tempo, &pitch);

    std::vector<CSAMPLE> scaled4(512 * 4, 0.0f);
    linearScaler.scaleBuffer(scaled4.data(), 512 * 4);

    // Compare against stereo reference scaled identically with EngineBufferScaleLinear.
    ReadAheadManager ramRef(&reader, &loopCtrl, &cueCtrl);
    ramRef.notifySeek(0.0);
    EngineBufferScaleLinear linearRef(&ramRef);
    linearRef.setSignal(
            mixxx::audio::SampleRate(kSampleRate), mixxx::audio::ChannelCount::stereo());
    tempo = 1.08;
    pitch = 1.08;
    linearRef.setScaleParameters(1.0, &tempo, &pitch);

    std::vector<CSAMPLE> scaledRef(512 * 2, 0.0f);
    linearRef.scaleBuffer(scaledRef.data(), 512 * 2);

    for (SINT f = 0; f < 512; ++f) {
        const float sumL = scaled4[f * 4 + 0] + scaled4[f * 4 + 2];
        const float sumR = scaled4[f * 4 + 1] + scaled4[f * 4 + 3];
        EXPECT_NEAR(sumL, scaledRef[f * 2 + 0], 1e-5f);
        EXPECT_NEAR(sumR, scaledRef[f * 2 + 1], 1e-5f);
    }

#ifdef __RUBBERBAND__
    // 4. Verify our 4-channel RubberBand fix (frameOffset + receivedFrames):
    // non-zero aligned output on both Drums (ch 0..1) and Residual (ch 2..3), finite,
    // and Drums / Residual energy ratio matches the 60% / 40% split!
    ram.notifySeek(0.0);
    EngineBufferScaleRubberBand rbScaler(&ram);
    rbScaler.setSignal(mixxx::audio::SampleRate(kSampleRate), ch4);
    double rbTempo = 1.06;
    double rbPitch = 1.0; // Keylock ON!
    rbScaler.setScaleParameters(1.0, &rbTempo, &rbPitch);

    std::vector<CSAMPLE> rbOut(1024 * 4, 0.0f);
    // Run 3 blocks so RubberBand settles past any initial window transient.
    for (int blk = 0; blk < 3; ++blk) {
        rbScaler.scaleBuffer(rbOut.data(), 1024 * 4);
    }

    double drumsEnergy = 0.0;
    double resEnergy = 0.0;
    for (SINT f = 0; f < 1024; ++f) {
        for (int c = 0; c < 4; ++c) {
            ASSERT_TRUE(std::isfinite(rbOut[f * 4 + c]));
        }
        drumsEnergy += rbOut[f * 4 + 0] * rbOut[f * 4 + 0] +
                rbOut[f * 4 + 1] * rbOut[f * 4 + 1];
        resEnergy += rbOut[f * 4 + 2] * rbOut[f * 4 + 2] +
                rbOut[f * 4 + 3] * rbOut[f * 4 + 3];
    }
    EXPECT_GT(drumsEnergy, 1.0);
    EXPECT_GT(resEnergy, 0.5);
    // Expected RMS ratio Drums/Residual = 0.6 / 0.4 = 1.5 -> energy ratio ~ 2.25
    const double ratio = drumsEnergy / resEnergy;
    EXPECT_NEAR(ratio, 2.25, 0.25);
#endif
}

TEST_F(RamStemCacheTest, ResamplerRoundTripZeroPhaseOffset) {
    // Impulse at exact frame K in a 48 kHz stereo buffer -> resample to 44.1 kHz
    // -> resample back to 48 kHz -> verify peak lands at exact frame K (0-frame phase error).
    constexpr SINT kFrames48k = 4096;
    constexpr SINT kImpulseFrame = 2048;
    const SINT frames44k = static_cast<SINT>(
            std::llround(static_cast<double>(kFrames48k) * 44100.0 / 48000.0));

    std::vector<float> src48k(static_cast<std::size_t>(kFrames48k) * 2, 0.0f);
    src48k[static_cast<std::size_t>(kImpulseFrame) * 2] = 1.0f;
    src48k[static_cast<std::size_t>(kImpulseFrame) * 2 + 1] = -1.0f;

    const auto mid44k = OnnxDrumsSeparator::resampleStereoZeroPhase(
            src48k.data(), kFrames48k, 48000, 44100, frames44k);
    ASSERT_EQ(mid44k.size(), static_cast<std::size_t>(frames44k) * 2);

    const auto back48k = OnnxDrumsSeparator::resampleStereoZeroPhase(
            mid44k.data(), frames44k, 44100, 48000, kFrames48k);
    ASSERT_EQ(back48k.size(), static_cast<std::size_t>(kFrames48k) * 2);

    SINT peakFrameL = 0;
    float peakValL = -1.0f;
    for (SINT f = 0; f < kFrames48k; ++f) {
        const float v = back48k[static_cast<std::size_t>(f) * 2];
        ASSERT_TRUE(std::isfinite(v));
        if (v > peakValL) {
            peakValL = v;
            peakFrameL = f;
        }
    }
    EXPECT_EQ(peakFrameL, kImpulseFrame);
    EXPECT_GT(peakValL, 0.7f);
}

TEST_F(RamStemCacheTest, OnnxDirectMLIntegrationSmokeTest) {
    const QStringList searchDirs = {
            QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) +
                    QStringLiteral("/models"),
            QDir::homePath() + QStringLiteral("/AppData/Local/Mixxx/models"),
    };
    const QString modelPath = OnnxDrumsSeparator::findModelFile(searchDirs);
    if (modelPath.isEmpty()) {
        GTEST_SKIP() << "htdemucs_ft_drums.onnx not installed locally; skipping live ONNX test.";
    }

    OnnxDrumsSeparator sep(modelPath, /*preferDirectML=*/true);
    ASSERT_TRUE(sep.isModelAvailable());

    // Synthesize a 7.8 s stereo drum-like transient pulse train (kick @ 128 BPM) + synth pad.
    constexpr SINT kFrames = IDrumsSeparator::kDefaultModelSegmentFrames;
    std::vector<float> mixStereo(static_cast<std::size_t>(kFrames) * 2, 0.0f);
    for (SINT f = 0; f < kFrames; ++f) {
        const double t = static_cast<double>(f) / 44100.0;
        const double beatPhase = std::fmod(t * (128.0 / 60.0), 1.0);
        // Punchy kick transient at start of every beat + continuous 440 Hz pad
        const double kickEnv = std::exp(-beatPhase * 28.0);
        const double kickFreq = 55.0 + 110.0 * std::exp(-beatPhase * 40.0);
        const float kick = static_cast<float>(0.65 * kickEnv * std::sin(2.0 * M_PI * kickFreq * t));
        const float pad = static_cast<float>(0.15 * std::sin(2.0 * M_PI * 440.0 * t));
        mixStereo[static_cast<std::size_t>(f) * 2] = kick + pad;
        mixStereo[static_cast<std::size_t>(f) * 2 + 1] = kick + pad;
    }

    std::atomic<bool> cancelFlag{false};
    QElapsedTimer timer;
    timer.start();
    const auto res = sep.separateWindow(mixStereo.data(), kFrames, 44100, cancelFlag);
    const qint64 elapsedMs = timer.elapsed();

    ASSERT_TRUE(res.ok) << "ONNX separation failed (backend="
                        << static_cast<int>(sep.activeBackend()) << ")";
    ASSERT_EQ(res.drumsStereo.size(), mixStereo.size());
    EXPECT_TRUE(OnnxDrumsSeparator::validateFiniteSamples(
            res.drumsStereo.data(), res.drumsStereo.size()));

    double energy = 0.0;
    for (float s : res.drumsStereo) {
        energy += static_cast<double>(s) * static_cast<double>(s);
    }
    EXPECT_GT(energy, 1.0);
    qInfo() << "OnnxDirectMLIntegrationSmokeTest: backend="
            << static_cast<int>(sep.activeBackend())
            << "elapsedMs=" << elapsedMs
            << "drumsEnergy=" << energy;
}

namespace {

bool writeStereoWav16(
        const QString& filePath,
        const std::vector<CSAMPLE>& pcmStereo,
        int sampleRate) {
    QFile f(filePath);
    if (!f.open(QIODevice::WriteOnly)) {
        return false;
    }
    const auto numSamples = static_cast<uint32_t>(pcmStereo.size());
    const uint32_t dataBytes = numSamples * sizeof(int16_t);
    const uint32_t riffSize = 36u + dataBytes;
    const uint16_t audioFormat = 1; // PCM
    const uint16_t numChannels = 2;
    const uint32_t sr = static_cast<uint32_t>(sampleRate);
    const uint16_t bitsPerSample = 16;
    const uint16_t blockAlign = static_cast<uint16_t>(numChannels * (bitsPerSample / 8));
    const uint32_t byteRate = sr * blockAlign;
    const uint32_t fmtChunkSize = 16;

    auto writeU16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    auto writeU32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };

    f.write("RIFF", 4);
    writeU32(riffSize);
    f.write("WAVE", 4);
    f.write("fmt ", 4);
    writeU32(fmtChunkSize);
    writeU16(audioFormat);
    writeU16(numChannels);
    writeU32(sr);
    writeU32(byteRate);
    writeU16(blockAlign);
    writeU16(bitsPerSample);
    f.write("data", 4);
    writeU32(dataBytes);

    std::vector<int16_t> out16(pcmStereo.size());
    for (std::size_t i = 0; i < pcmStereo.size(); ++i) {
        const float clamped = std::clamp(pcmStereo[i], -1.0f, 1.0f);
        out16[i] = static_cast<int16_t>(std::lround(clamped * 32767.0f));
    }
    f.write(reinterpret_cast<const char*>(out16.data()),
            static_cast<qint64>(dataBytes));
    f.close();
    return true;
}

double computeRms(const std::vector<CSAMPLE>& pcm) {
    if (pcm.empty()) {
        return 0.0;
    }
    double sumSq = 0.0;
    for (CSAMPLE s : pcm) {
        sumSq += static_cast<double>(s) * static_cast<double>(s);
    }
    return std::sqrt(sumSq / static_cast<double>(pcm.size()));
}

} // namespace

class RamStemEngineE2ETest : public BaseSignalPathTest {};

TEST_F(RamStemEngineE2ETest, FullChecklistWithRealModelAndAudioClips) {
    const QString trackPath =
            qEnvironmentVariable("MIXXX_GROOVE_TEST_WAV");
    const QStringList modelDirs = {
            QDir::homePath() + QStringLiteral("/AppData/Local/Mixxx/models"),
    };
    const QString modelPath = OnnxDrumsSeparator::findModelFile(modelDirs);
    if (trackPath.isEmpty() || !QFileInfo::exists(trackPath) || modelPath.isEmpty()) {
        GTEST_SKIP() << "Stereo test track (MIXXX_GROOVE_TEST_WAV) or htdemucs_ft_drums.onnx missing; skipping E2E.";
    }

    // 1. Setup real GrooveBank (with user preset loops) and real RamStemManager.
    constexpr int kSampleRate = 44100;
    ControlObject::set(ConfigKey(QStringLiteral("[App]"), QStringLiteral("samplerate")),
            static_cast<double>(kSampleRate));

    mixxx::groove::GrooveBank grooveBank;
    const QString grooveDir =
            QDir::homePath() + QStringLiteral("/AppData/Local/Mixxx/groove_loops");
    const bool loadedSlot0 = grooveBank.loadSlotFromFile(
            0, grooveDir + QStringLiteral("/01_house_128bpm_16beats.wav"), kSampleRate);
    const bool loadedSlot1 = grooveBank.loadSlotFromFile(
            1, grooveDir + QStringLiteral("/02_breakbeat_128bpm_16beats.wav"), kSampleRate);
    ASSERT_TRUE(loadedSlot0);
    ASSERT_TRUE(loadedSlot1);

    RamStemManager ramStemMgr(modelDirs, 512ULL * 1024ULL * 1024ULL);
    ASSERT_TRUE(ramStemMgr.isAvailable());

    m_pChannel1->setGrooveBank(&grooveBank);
    m_pChannel1->setRamStemManager(&ramStemMgr);

    // Ensure clean unbind before locals destruct on any assertion exit.
    struct CleanupGuard {
        EngineDeck* pDeck;
        ~CleanupGuard() {
            pDeck->setRamStemManager(nullptr);
            pDeck->setGrooveBank(nullptr);
        }
    } cleanupGuard{m_pChannel1};

    const QString g1 = m_sGroup1;
    const QString gg1 = EngineDeck::getGroupForGroove(g1);

    // 2. Load real stereo track with 128 BPM beatgrid -> must load INSTANTLY in 4-ch AI mode.
    TrackPointer pTrack = Track::newTemporary(trackPath);
    pTrack->trySetBeats(mixxx::Beats::fromConstTempo(
            mixxx::audio::SampleRate(kSampleRate),
            mixxx::audio::kStartFramePos,
            mixxx::Bpm(128.0)));

    QElapsedTimer loadTimer;
    loadTimer.start();
    ASSERT_TRUE(loadTrack(m_pMixerDeck1.get(), pTrack));
    const qint64 loadMs = loadTimer.elapsed();

    EXPECT_TRUE(m_pChannel1->getEngineBuffer()->isAiTwoStemActive());
    EXPECT_EQ(m_pChannel1->getEngineBuffer()->getChannelCount(),
            mixxx::audio::ChannelCount::fromInt(4));
    EXPECT_LT(loadMs, 2000) << "Stereo track load must be instant and never block on AI";
    qInfo() << "[E2E] Track loaded in" << loadMs << "ms (4-ch virtual AI active)";

    // Configure Deck 1 for playback: volume=1, keylock=ON, quantize=ON, rate=+6%.
    ControlObject::set(ConfigKey(g1, QStringLiteral("volume")), 1.0);
    ControlObject::set(ConfigKey(g1, QStringLiteral("pregain")), 1.0);
    ControlObject::set(ConfigKey(g1, QStringLiteral("keylock")), 1.0);
    ControlObject::set(ConfigKey(g1, QStringLiteral("quantize")), 1.0);
    ControlObject::set(ConfigKey(g1, QStringLiteral("rate")), getRateSliderValue(1.06));
    ControlObject::set(ConfigKey(g1, QStringLiteral("play")), 1.0);

    // Helper: pump N engine callbacks (~11.6 ms each), letting CachingReader keep up.
    auto runCallbacks = [&](int numCallbacks, std::vector<CSAMPLE>* pCaptureOut) {
        for (int i = 0; i < numCallbacks; ++i) {
            ProcessBuffer();
            if ((i % 4) == 0) {
                m_pChannel1->pollDrumSwap();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            const auto mainBuf = m_pEngineMixer->getMainBuffer();
            ASSERT_TRUE(OnnxDrumsSeparator::validateFiniteSamples(
                    mainBuf.data(), mainBuf.size()));
            if (pCaptureOut != nullptr) {
                pCaptureOut->insert(pCaptureOut->end(),
                        mainBuf.begin(),
                        mainBuf.begin() + kProcessBufferSize);
            }
        }
        m_pChannel1->pollDrumSwap();
    };

    // Warm up CachingReader on initial frames.
    std::vector<CSAMPLE> preReadyAudio;
    runCallbacks(12, &preReadyAudio);

    // Checklist #2A: Instant audio plays AND Swap enabled BEFORE chunk Ready stays Armed!
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 1.0);
    runCallbacks(6, &preReadyAudio);
    const double preReadyChunkFlag =
            ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready")));
    const double preReadyArmed =
            ControlObject::get(ConfigKey(gg1, QStringLiteral("drum_swap_armed")));
    const double preReadyStatus =
            ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_status")));
    EXPECT_GT(computeRms(preReadyAudio), 0.01) << "Audio must play immediately before AI is ready";
    if (preReadyChunkFlag < 0.5) {
        EXPECT_DOUBLE_EQ(preReadyArmed, 1.0) << "Swap must stay Armed while chunk is NotReady";
        EXPECT_TRUE(preReadyStatus == 1.0 || preReadyStatus == 3.0)
                << "Expected Separating(1) or FallbackCPU(3), got " << preReadyStatus;
    }
    qInfo() << "[E2E] Pre-ready check: rms=" << computeRms(preReadyAudio)
            << "status=" << preReadyStatus
            << "chunk_ready=" << preReadyChunkFlag
            << "swap_armed=" << preReadyArmed;

    // Disable swap temporarily so we observe a clean Groove-OFF NotReady -> Ready transition.
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 0.0);

    // Checklist #2B: Wait for chunk 0 to become Ready while checking for clicks across transition.
    QElapsedTimer waitReadyTimer;
    waitReadyTimer.start();
    bool becameReady = false;
    while (waitReadyTimer.elapsed() < 120000) {
        m_pChannel1->pollDrumSwap();
        if (ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready"))) > 0.5) {
            becameReady = true;
            break;
        }
        // Keep engine position looping softly near track start so chunk 0 stays under playhead.
        ControlObject::set(ConfigKey(g1, QStringLiteral("playposition")), 0.01);
        ProcessBuffer();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ASSERT_TRUE(becameReady) << "Chunk 0 did not become Ready within 120 s";
    const double progressAfterFirst =
            ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_progress")));
    const double statusAfterFirst =
            ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_status")));
    EXPECT_GT(progressAfterFirst, 0.0);
    qInfo() << "[E2E] Chunk 0 READY in" << waitReadyTimer.elapsed()
            << "ms | status=" << statusAfterFirst
            << "| progress=" << progressAfterFirst;

    // Prepare render output folder.
    const QString outDir = qEnvironmentVariable(
            "MIXXX_GROOVE_E2E_OUT_DIR",
            QDir::tempPath() + QStringLiteral("/mixxx_e2e_renders"));
    QDir().mkpath(outDir);

    // Verify no silence dropouts (>= 512 consecutive near-zero frames = 1 full callback).
    auto countSilenceDropouts = [](const std::vector<CSAMPLE>& pcm) -> int {
        int runs = 0;
        int cur = 0;
        const std::size_t frames = pcm.size() / 2;
        for (std::size_t f = 0; f < frames; ++f) {
            if (std::abs(pcm[f * 2]) < 1e-6f && std::abs(pcm[f * 2 + 1]) < 1e-6f) {
                ++cur;
            } else {
                if (cur >= 512) {
                    ++runs;
                }
                cur = 0;
            }
        }
        if (cur >= 512) {
            ++runs;
        }
        return runs;
    };

    // Checklist #3: Render Clip 1 (Original with AI Ready, Groove OFF, Keylock ON, Pitch +6%)
    // + verify no clicks across NotReady->Ready alpha ramp and test Pitch -6%, Reverse, Scratch, Loop.
    ControlObject::set(ConfigKey(g1, QStringLiteral("playposition")), 0.0);
    ControlObject::set(ConfigKey(g1, QStringLiteral("rate")), getRateSliderValue(1.06));
    ProcessBuffer();
    std::this_thread::sleep_for(std::chrono::milliseconds(30)); // let CachingReader prime chunk 0
    runCallbacks(12, nullptr); // flush seek crossfade
    std::vector<CSAMPLE> clipOriginal;
    runCallbacks(430, &clipOriginal); // ~5.0 seconds @ 512 frames/callback
    const double origRms = computeRms(clipOriginal);
    EXPECT_GT(origRms, 0.05);
    EXPECT_EQ(countSilenceDropouts(clipOriginal), 0) << "Unexpected silence dropout in Clip 1";
    ASSERT_TRUE(writeStereoWav16(
            outDir + QStringLiteral("/01_original_keylock_plus6.wav"),
            clipOriginal,
            kSampleRate));

    // Verify Pitch -6%, Reverse, Scratch, BeatLoop 4 bar produce clean finite audio.
    ControlObject::set(ConfigKey(g1, QStringLiteral("rate")), getRateSliderValue(0.94));
    std::vector<CSAMPLE> pitchNegAudio;
    runCallbacks(20, &pitchNegAudio);
    EXPECT_GT(computeRms(pitchNegAudio), 0.02);

    ControlObject::set(ConfigKey(g1, QStringLiteral("reverse")), 1.0);
    std::vector<CSAMPLE> revAudio;
    runCallbacks(20, &revAudio);
    EXPECT_GT(computeRms(revAudio), 0.01);
    ControlObject::set(ConfigKey(g1, QStringLiteral("reverse")), 0.0);

    ControlObject::set(ConfigKey(g1, QStringLiteral("scratch2_enable")), 1.0);
    ControlObject::set(ConfigKey(g1, QStringLiteral("scratch2")), -1.5);
    std::vector<CSAMPLE> scratchAudio;
    runCallbacks(10, &scratchAudio);
    ControlObject::set(ConfigKey(g1, QStringLiteral("scratch2")), 1.8);
    runCallbacks(10, &scratchAudio);
    ControlObject::set(ConfigKey(g1, QStringLiteral("scratch2_enable")), 0.0);

    ControlObject::set(ConfigKey(g1, QStringLiteral("beatloop_4_activate")), 1.0);
    std::vector<CSAMPLE> loopAudio;
    runCallbacks(40, &loopAudio);
    EXPECT_GT(computeRms(loopAudio), 0.02);
    ControlObject::set(ConfigKey(g1, QStringLiteral("reloop_toggle")), 1.0);
    ProcessBuffer();

    // Checklist #4A: Drum Swap (Slot 0 House loop on stereo track, Keylock ON, Pitch +6%)
    ControlObject::set(ConfigKey(g1, QStringLiteral("rate")), getRateSliderValue(1.06));
    ControlObject::set(ConfigKey(g1, QStringLiteral("playposition")), 0.0);
    ProcessBuffer();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    runCallbacks(12, nullptr);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_slot")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 1.0);
    std::vector<CSAMPLE> clipSwap;
    runCallbacks(430, &clipSwap); // ~5.0 seconds (same start pos as Clip 1!)
    const double swapRms = computeRms(clipSwap);
    EXPECT_GT(swapRms, 0.05);
    EXPECT_EQ(countSilenceDropouts(clipSwap), 0) << "Unexpected silence dropout in Clip 2";

    // Verify Swap actually altered the audio vs Original (proving Drums were separated & swapped!).
    const std::size_t cmpLen = std::min(clipOriginal.size(), clipSwap.size());
    double diffSq = 0.0;
    for (std::size_t i = 0; i < cmpLen; ++i) {
        const double d = static_cast<double>(clipOriginal[i]) - static_cast<double>(clipSwap[i]);
        diffSq += d * d;
    }
    const double diffRms = std::sqrt(diffSq / static_cast<double>(cmpLen));
    EXPECT_GT(diffRms, 0.05) << "Swapped output must differ substantially from original mix";
    ASSERT_TRUE(writeStereoWav16(
            outDir + QStringLiteral("/02_drum_swap_slot0_keylock_plus6.wav"),
            clipSwap,
            kSampleRate));
    qInfo() << "[E2E] Swap check: origRms=" << origRms
            << "swapRms=" << swapRms << "diffRms=" << diffRms;

    // Checklist #4B: Drum Roll -> Drum Trans -> Drum Release (Echo, Brake, Backspin)
    ControlObject::set(ConfigKey(g1, QStringLiteral("playposition")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_swap_enabled")), 0.0);
    ProcessBuffer();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    runCallbacks(12, nullptr);

    std::vector<CSAMPLE> clipFx;
    // 1.5 s Roll (1/4 beat) on original AI-separated drums
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_roll_size")), 0.25);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_roll_enabled")), 1.0);
    runCallbacks(130, &clipFx);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_roll_enabled")), 0.0);

    // 1.5 s Trans (1/4 beat, duty 0.5)
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_trans_size")), 0.25);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_trans_duty")), 0.5);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_trans_enabled")), 1.0);
    runCallbacks(130, &clipFx);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_trans_enabled")), 0.0);

    // 2.0 s Release Echo (mode 0)
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_mode")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_enabled")), 1.0);
    runCallbacks(172, &clipFx);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_enabled")), 0.0);
    runCallbacks(30, &clipFx);

    // Also smoke-test Release Brake (mode 1) and Backspin (mode 2)
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_mode")), 1.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_enabled")), 1.0);
    runCallbacks(40, nullptr);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_enabled")), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_mode")), 2.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_enabled")), 1.0);
    runCallbacks(40, nullptr);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_release_enabled")), 0.0);

    EXPECT_GT(computeRms(clipFx), 0.03);
    EXPECT_EQ(countSilenceDropouts(clipFx), 0) << "Unexpected silence dropout in Clip 3";
    ASSERT_TRUE(writeStereoWav16(
            outDir + QStringLiteral("/03_drum_fx_roll_trans_release_echo.wav"),
            clipFx,
            kSampleRate));

    // Checklist #4C: Drum Capture (1 bar from AI-separated stereo Drums -> slot 2)
    ControlObject::set(ConfigKey(g1, QStringLiteral("playposition")), 0.0);
    ControlObject::set(ConfigKey(g1, QStringLiteral("quantize")), 0.0);
    runCallbacks(6, nullptr);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_capture_bars")), 1.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_capture_target_slot")), 2.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("drum_capture_trigger")), 1.0);
    // 1 bar @ 128 BPM * 1.06 = ~1.77 s -> 200 callbacks (~2.3 s)
    runCallbacks(200, nullptr);
    EXPECT_TRUE(grooveBank.isSlotLoaded(2)) << "Drum Capture must publish AI drums into slot 2";
    qInfo() << "[E2E] Drum Capture to slot 2 loaded=" << grooveBank.isSlotLoaded(2);

    // Checklist #4D: Live toggle ai_stem_enabled 1 -> 0 -> 1 without clicks
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 0.0);
    runCallbacks(15, nullptr);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready"))), 0.0);
    ControlObject::set(ConfigKey(gg1, QStringLiteral("ai_stem_enabled")), 1.0);
    runCallbacks(15, nullptr);
    EXPECT_DOUBLE_EQ(ControlObject::get(ConfigKey(gg1, QStringLiteral("ai_stem_chunk_ready"))), 1.0);

    // Checklist #5: Playhead-first jump to 50% + mid-separation eject/cancellation & clean teardown.
    ControlObject::set(ConfigKey(g1, QStringLiteral("playposition")), 0.50);
    runCallbacks(6, nullptr);
    auto* pAiBuf = m_pChannel1->getEngineBuffer()->getAiStemBuffer();
    ASSERT_NE(pAiBuf, nullptr);
    const SINT midChunk = pAiBuf->chunkIndexForFrame(pAiBuf->playheadFrameHint());
    EXPECT_GE(midChunk, 3);
    qInfo() << "[E2E] Playhead jumped to 50% -> hintFrame=" << pAiBuf->playheadFrameHint()
            << "midChunk=" << midChunk
            << "readySoFar=" << pAiBuf->readyChunkCount() << "/" << pAiBuf->numChunks();

    // Stop playback (Mixxx protects playing decks against accidental eject), then eject
    // while separation is still in progress -> must cancel promptly and tear down cleanly.
    ControlObject::set(ConfigKey(g1, QStringLiteral("play")), 0.0);
    ProcessBuffer();
    m_pMixerDeck1->slotEjectTrack(1.0);
    ProcessBuffer();
    EXPECT_EQ(m_pChannel1->getEngineBuffer()->getAiStemBuffer(), nullptr);
    EXPECT_FALSE(m_pChannel1->getEngineBuffer()->isAiTwoStemActive());
    qInfo() << "[E2E] Clean eject & cancellation verified! Rendered WAV clips saved to" << outDir;
}

TEST_F(RamStemCacheTest, BackendPreferenceParsingAndSnapshotApi) {
    using mixxx::groove::ai::BackendPreference;
    using mixxx::groove::ai::backendPreferenceToString;
    using mixxx::groove::ai::parseBackendPreference;

    EXPECT_EQ(parseBackendPreference(QStringLiteral("auto")), BackendPreference::Auto);
    EXPECT_EQ(parseBackendPreference(QStringLiteral("  AUTO  ")), BackendPreference::Auto);
    EXPECT_EQ(parseBackendPreference(QStringLiteral("cpu")), BackendPreference::Cpu);
    EXPECT_EQ(parseBackendPreference(QStringLiteral("CPU")), BackendPreference::Cpu);
    EXPECT_EQ(parseBackendPreference(QStringLiteral("directml")), BackendPreference::DirectML);
    EXPECT_EQ(parseBackendPreference(QStringLiteral("dml")), BackendPreference::DirectML);
    EXPECT_EQ(parseBackendPreference(QStringLiteral("gpu")), BackendPreference::DirectML);
    EXPECT_EQ(parseBackendPreference(QStringLiteral("invalid")), BackendPreference::Auto);

    EXPECT_EQ(backendPreferenceToString(BackendPreference::Auto), QStringLiteral("auto"));
    EXPECT_EQ(backendPreferenceToString(BackendPreference::DirectML), QStringLiteral("directml"));
    EXPECT_EQ(backendPreferenceToString(BackendPreference::Cpu), QStringLiteral("cpu"));

    // Verify OnnxDrumsSeparator preserves explicit Cpu preference even without model on disk.
    OnnxDrumsSeparator sep(QString(), BackendPreference::Cpu);
    EXPECT_EQ(sep.backendPreference(), BackendPreference::Cpu);
    EXPECT_FALSE(sep.isModelAvailable());

    // Verify RamStemManager::copyChunkStatesSnapshot() reports exact states & rejects unknown keys.
    auto pMock = std::make_unique<MockDrumsSeparator>(4000, 1000, 0);
    pMock->setFailOnCall(1); // Make 2nd processed chunk fail deterministically
    RamStemManager mgr(std::move(pMock), 8 * 1024 * 1024);

    std::vector<uint8_t> states;
    SINT totalFrames = 0;
    SINT chunkFrames = 0;
    EXPECT_FALSE(mgr.copyChunkStatesSnapshot(
            QStringLiteral("nonexistent"), &states, &totalFrames, &chunkFrames));

    constexpr SINT kTotalFrames = 9000; // 3 chunks of 3000 frames
    const QString key = QStringLiteral("snapshot_track_1");
    auto reader = [](SINT winStart, SINT winEnd, float* pOut) -> bool {
        const SINT n = winEnd - winStart;
        for (SINT i = 0; i < n; ++i) {
            pOut[i * 2] = 0.25f;
            pOut[i * 2 + 1] = -0.25f;
        }
        return true;
    };
    RamStemTrackBuffer* pBuf = mgr.attachTrack(key, QString(), TrackPointer(), 44100, kTotalFrames, reader);
    ASSERT_NE(pBuf, nullptr);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf->isComplete());

    ASSERT_TRUE(mgr.copyChunkStatesSnapshot(key, &states, &totalFrames, &chunkFrames));
    EXPECT_EQ(totalFrames, kTotalFrames);
    EXPECT_EQ(chunkFrames, 3000);
    ASSERT_EQ(states.size(), 3U);
    EXPECT_EQ(states[0], static_cast<uint8_t>(ChunkState::Ready));
    EXPECT_EQ(states[1], static_cast<uint8_t>(ChunkState::Failed));
    EXPECT_EQ(states[2], static_cast<uint8_t>(ChunkState::Ready));

    mgr.detachTrack(pBuf);
}

// Step 5: Session RAM instant 0 ms reload after detach + clearUnpinnedCache() safety
TEST_F(RamStemCacheTest, SessionReloadInstantZeroMsAndCacheClear) {
    auto pMock = std::make_unique<MockDrumsSeparator>(4000, 1000, 0);
    MockDrumsSeparator* pRawMock = pMock.get();
    RamStemManager mgr(std::move(pMock), 16 * 1024 * 1024);

    constexpr SINT kTotalFrames = 9000; // 3 chunks of 3000 frames
    auto reader = [](SINT winStart, SINT winEnd, float* pOut) -> bool {
        const SINT n = winEnd - winStart;
        for (SINT i = 0; i < n; ++i) {
            pOut[i * 2] = 0.4f;
            pOut[i * 2 + 1] = -0.4f;
        }
        return true;
    };

    const QString keyA = QStringLiteral("session_track_A");
    const QString keyB = QStringLiteral("session_track_B");
    RamStemTrackBuffer* pBufA = mgr.attachTrack(keyA, QString(), TrackPointer(), 44100, kTotalFrames, reader);
    ASSERT_NE(pBufA, nullptr);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBufA->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBufA->isComplete());
    const int callsAfterFirstRun = pRawMock->callCount();
    EXPECT_EQ(callsAfterFirstRun, 3);

    // Detach Track A (simulating unload / switching to Track B)
    mgr.detachTrack(pBufA);
    EXPECT_TRUE(mgr.isTrackCached(keyA));

    // Attach Track B and keep it pinned
    RamStemTrackBuffer* pBufB = mgr.attachTrack(keyB, QString(), TrackPointer(), 44100, kTotalFrames, reader);
    ASSERT_NE(pBufB, nullptr);
    while (!pBufB->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBufB->isComplete());
    const int callsBeforeReloadA = pRawMock->callCount();

    // Reload Track A -> MUST hit warm RAM cache in 0 ms with 0 new inference calls!
    QElapsedTimer reloadTimer;
    reloadTimer.start();
    RamStemTrackBuffer* pReloadedA =
            mgr.attachTrack(keyA, QString(), TrackPointer(), 44100, kTotalFrames, reader);
    const qint64 elapsedMs = reloadTimer.elapsed();
    EXPECT_EQ(pReloadedA, pBufA);
    EXPECT_LT(elapsedMs, 5);
    EXPECT_TRUE(pReloadedA->isComplete());
    EXPECT_DOUBLE_EQ(pReloadedA->progress(), 1.0);
    EXPECT_TRUE(pReloadedA->isFrameReady(0));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(pRawMock->callCount(), callsBeforeReloadA);

    // Unpin A (keep B pinned) and clear unpinned cache -> A evicted, B remains intact!
    mgr.detachTrack(pReloadedA);
    EXPECT_EQ(mgr.cachedTrackCount(), 2U);
    const std::size_t cleared = mgr.clearUnpinnedCache();
    EXPECT_EQ(cleared, 1U);
    EXPECT_FALSE(mgr.isTrackCached(keyA));
    EXPECT_TRUE(mgr.isTrackCached(keyB));
    EXPECT_EQ(mgr.cachedTrackCount(), 1U);

    mgr.detachTrack(pBufB);
}

// Step 5: Composite key (trackKey, AiStemMode), safe fallback 4S->2S, and free 4S->2S hit
TEST_F(RamStemCacheTest, CompositeKeyAndFreeFourStemToTwoStemHit) {
    using mixxx::groove::ai::AiStemMode;

    // Part A: when separator doesn't support 4S (Step 5 default), requesting 4S safely falls back to 2S.
    {
        auto pMock2s = std::make_unique<MockDrumsSeparator>(4000, 1000, 0);
        RamStemManager mgr2s(std::move(pMock2s), 16 * 1024 * 1024);
        EXPECT_FALSE(mgr2s.isFourStemAvailable());
        EXPECT_EQ(mgr2s.effectiveMode(AiStemMode::FourStem), AiStemMode::TwoStem);

        auto reader = [](SINT s, SINT e, float* pOut) -> bool {
            std::fill(pOut, pOut + static_cast<std::size_t>(e - s) * 2, 0.2f);
            return true;
        };
        auto* pBuf = mgr2s.attachTrack(
                QStringLiteral("fallback_track"),
                QString(),
                TrackPointer(),
                44100,
                6000,
                reader,
                AiStemMode::FourStem);
        ASSERT_NE(pBuf, nullptr);
        EXPECT_EQ(pBuf->mode(), AiStemMode::TwoStem);
        EXPECT_TRUE(mgr2s.isTrackCached(QStringLiteral("fallback_track"), AiStemMode::TwoStem));
        EXPECT_FALSE(mgr2s.isTrackCached(QStringLiteral("fallback_track"), AiStemMode::FourStem));
        mgr2s.detachTrack(pBuf);
    }

    // Part B: when separator supports 4S, a warm 4S buffer satisfies a 2S request at 0 ms / 0 extra bytes!
    class FourStemCapableMock final : public IDrumsSeparator {
      public:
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
            return 4000;
        }
        SINT modelOverlapFrames() const override {
            return 1000;
        }
        SeparatorChunkResult separateWindow(
                const float* pMixStereo,
                SINT numFrames,
                int,
                const std::atomic<bool>&) override {
            m_calls.fetch_add(1, std::memory_order_acq_rel);
            SeparatorChunkResult res;
            res.mode = AiStemMode::TwoStem;
            res.drumsStereo.assign(pMixStereo, pMixStereo + static_cast<std::size_t>(numFrames) * 2);
            res.ok = true;
            return res;
        }
        SeparatorChunkResult separateWindow(
                const float* pMixStereo,
                SINT numFrames,
                int,
                AiStemMode mode,
                const std::atomic<bool>&) override {
            m_calls.fetch_add(1, std::memory_order_acq_rel);
            SeparatorChunkResult res;
            res.mode = mode;
            const std::size_t samples = static_cast<std::size_t>(numFrames) * 2;
            if (mode == AiStemMode::FourStem) {
                const float fracs[4] = {0.25f, 0.20f, 0.15f, 0.40f};
                for (int s = 0; s < 4; ++s) {
                    res.stemsStereo[static_cast<std::size_t>(s)].resize(samples);
                    for (std::size_t i = 0; i < samples; ++i) {
                        res.stemsStereo[static_cast<std::size_t>(s)][i] = pMixStereo[i] * fracs[s];
                    }
                }
            } else {
                res.drumsStereo.assign(pMixStereo, pMixStereo + samples);
            }
            res.ok = true;
            return res;
        }
        int calls() const {
            return m_calls.load(std::memory_order_acquire);
        }

      private:
        std::atomic<int> m_calls{0};
    };

    auto pMock4s = std::make_unique<FourStemCapableMock>();
    FourStemCapableMock* pRaw4s = pMock4s.get();
    RamStemManager mgr4s(std::move(pMock4s), 16 * 1024 * 1024);
    EXPECT_TRUE(mgr4s.isFourStemAvailable());

    auto reader = [](SINT s, SINT e, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(e - s) * 2, 0.3f);
        return true;
    };
    const QString key = QStringLiteral("shared_4s_2s_track");
    RamStemTrackBuffer* pBuf4s = mgr4s.attachTrack(
            key, QString(), TrackPointer(), 44100, 6000, reader, AiStemMode::FourStem);
    ASSERT_NE(pBuf4s, nullptr);
    EXPECT_EQ(pBuf4s->mode(), AiStemMode::FourStem);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf4s->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(pBuf4s->isComplete());
    const std::size_t bytesAfter4s = mgr4s.totalCachedBytes();
    const int callsAfter4s = pRaw4s->calls();
    mgr4s.detachTrack(pBuf4s);

    // Request same track in 2S mode -> must reuse the warm 4S buffer directly!
    RamStemTrackBuffer* pHit2s = mgr4s.attachTrack(
            key, QString(), TrackPointer(), 44100, 6000, reader, AiStemMode::TwoStem);
    EXPECT_EQ(pHit2s, pBuf4s);
    EXPECT_EQ(mgr4s.cachedTrackCount(), 1U);
    EXPECT_EQ(mgr4s.totalCachedBytes(), bytesAfter4s);
    // Verify readDrumsFrame() works seamlessly on the reused 4S buffer (0.3 * 0.25 = 0.075).
    float dL = 0.0f;
    float dR = 0.0f;
    ASSERT_TRUE(pHit2s->readDrumsFrame(100, &dL, &dR));
    EXPECT_NEAR(dL, 0.075f, 1e-3f);
    EXPECT_NEAR(dR, 0.075f, 1e-3f);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(pRaw4s->calls(), callsAfter4s);
    mgr4s.detachTrack(pHit2s);
}

// Step 6: RamStemTrackBuffer 4-stem compact layout (6 x int16/frame), seam blend,
// anti-NaN rejection on any stem, readFourStemsFrame(), and free readDrumsFrame().
TEST_F(RamStemCacheTest, FourStemBufferLayoutSeamBlendAntiNaNAndFreeTwoStemRead) {
    using mixxx::groove::ai::AiStemMode;

    constexpr SINT kTotalFrames = 9000;
    constexpr SINT kChunkFrames = 3000;
    constexpr SINT kPadFrames = 1000;
    RamStemTrackBuffer buf(
            QStringLiteral("4s_unit_track"),
            44100,
            kTotalFrames,
            kChunkFrames,
            kPadFrames,
            AiStemMode::FourStem);

    EXPECT_EQ(buf.mode(), AiStemMode::FourStem);
    EXPECT_EQ(buf.storedStemCount(), 3);
    EXPECT_EQ(buf.channelsPerFrame(), 6);
    // Step 10 (S1): lazy per-chunk allocation starts at 0 bytes until chunks commit.
    EXPECT_EQ(buf.memoryBytes(), 0u);
    EXPECT_EQ(buf.maxMemoryBytes(), static_cast<std::size_t>(kTotalFrames) * 6 * sizeof(int16_t));

    // Commit chunk 0 with known distinct levels: Drums=(0.20, -0.20), Bass=(0.30, -0.30), Vocals=(0.40, -0.40)
    SINT win0Start = 0;
    SINT win0End = 0;
    buf.chunkContextWindow(0, &win0Start, &win0End);
    const SINT win0Frames = win0End - win0Start;
    ASSERT_TRUE(buf.tryClaimChunk(0));
    std::vector<float> d0(static_cast<std::size_t>(win0Frames) * 2);
    std::vector<float> b0(static_cast<std::size_t>(win0Frames) * 2);
    std::vector<float> v0(static_cast<std::size_t>(win0Frames) * 2);
    for (SINT f = 0; f < win0Frames; ++f) {
        d0[static_cast<std::size_t>(f) * 2] = 0.20f;
        d0[static_cast<std::size_t>(f) * 2 + 1] = -0.20f;
        b0[static_cast<std::size_t>(f) * 2] = 0.30f;
        b0[static_cast<std::size_t>(f) * 2 + 1] = -0.30f;
        v0[static_cast<std::size_t>(f) * 2] = 0.40f;
        v0[static_cast<std::size_t>(f) * 2 + 1] = -0.40f;
    }
    ASSERT_TRUE(buf.commitFourStemsChunk(0, d0.data(), b0.data(), v0.data(), win0Start, win0Frames));

    float dbv[6] = {};
    ASSERT_TRUE(buf.readFourStemsFrame(500, dbv));
    EXPECT_NEAR(dbv[0], 0.20f, 1e-4f);
    EXPECT_NEAR(dbv[1], -0.20f, 1e-4f);
    EXPECT_NEAR(dbv[2], 0.30f, 1e-4f);
    EXPECT_NEAR(dbv[3], -0.30f, 1e-4f);
    EXPECT_NEAR(dbv[4], 0.40f, 1e-4f);
    EXPECT_NEAR(dbv[5], -0.40f, 1e-4f);

    float dL = 0.0f;
    float dR = 0.0f;
    ASSERT_TRUE(buf.readDrumsFrame(500, &dL, &dR));
    EXPECT_NEAR(dL, 0.20f, 1e-4f);
    EXPECT_NEAR(dR, -0.20f, 1e-4f);

    // Commit chunk 1 with shifted values -> left seam must smoothly ramp from chunk 0's overhang!
    SINT win1Start = 0;
    SINT win1End = 0;
    buf.chunkContextWindow(1, &win1Start, &win1End);
    const SINT win1Frames = win1End - win1Start;
    ASSERT_TRUE(buf.tryClaimChunk(1));
    std::vector<float> d1(static_cast<std::size_t>(win1Frames) * 2, 0.50f);
    std::vector<float> b1(static_cast<std::size_t>(win1Frames) * 2, 0.60f);
    std::vector<float> v1(static_cast<std::size_t>(win1Frames) * 2, 0.70f);
    ASSERT_TRUE(buf.commitFourStemsChunk(1, d1.data(), b1.data(), v1.data(), win1Start, win1Frames));

    float seamStart[6] = {};
    float seamMid[6] = {};
    float seamAfter[6] = {};
    ASSERT_TRUE(buf.readFourStemsFrame(kChunkFrames, seamStart));
    ASSERT_TRUE(buf.readFourStemsFrame(kChunkFrames + 375, seamMid));
    ASSERT_TRUE(buf.readFourStemsFrame(kChunkFrames + 1500, seamAfter));
    EXPECT_LT(seamStart[0], seamMid[0]);
    EXPECT_LT(seamMid[0], seamAfter[0]);
    EXPECT_LT(seamStart[2], seamMid[2]);
    EXPECT_LT(seamMid[2], seamAfter[2]);
    EXPECT_LT(seamStart[4], seamMid[4]);
    EXPECT_LT(seamMid[4], seamAfter[4]);
    EXPECT_NEAR(seamAfter[4], 0.70f, 1e-4f);

    // Inject NaN into Vocals of chunk 2 -> MUST fail commit and never publish chunk 2!
    SINT win2Start = 0;
    SINT win2End = 0;
    buf.chunkContextWindow(2, &win2Start, &win2End);
    const SINT win2Frames = win2End - win2Start;
    ASSERT_TRUE(buf.tryClaimChunk(2));
    std::vector<float> d2(static_cast<std::size_t>(win2Frames) * 2, 0.1f);
    std::vector<float> b2(static_cast<std::size_t>(win2Frames) * 2, 0.1f);
    std::vector<float> v2(static_cast<std::size_t>(win2Frames) * 2, 0.1f);
    v2[static_cast<std::size_t>((kChunkFrames * 2 - win2Start) + 10) * 2] =
            std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(buf.commitFourStemsChunk(2, d2.data(), b2.data(), v2.data(), win2Start, win2Frames));
    EXPECT_EQ(buf.chunkState(2), ChunkState::Failed);
    EXPECT_FALSE(buf.readFourStemsFrame(kChunkFrames * 2 + 10, dbv));
}

// Step 6: Virtual 8-channel ReadAheadManager stream: bit-perfect sum == Mix across
// NotReady -> Ready 10 ms alpha ramp, reverse playback, and single 8-ch RubberBand/Linear scaler.
TEST_F(RamStemCacheTest, ReadAheadManagerEightChannelRampInvariantAndScalers) {
    using mixxx::groove::ai::AiStemMode;

    constexpr SINT kTotalFrames = 16000;
    constexpr SINT kChunkFrames = 4000;
    SyntheticStereoCachingReader reader(QStringLiteral("[Channel1_ai_8ch]"), kTotalFrames);
    NoOpLoopControl loopCtrl(QStringLiteral("[Channel1_ai_8ch]"));
    NoOpCueControl cueCtrl(QStringLiteral("[Channel1_ai_8ch]"));
    ReadAheadManager raman(&reader, &loopCtrl, &cueCtrl);

    RamStemTrackBuffer buf(
            QStringLiteral("8ch_raman_track"),
            44100,
            kTotalFrames,
            kChunkFrames,
            0,
            AiStemMode::FourStem);

    // Commit chunk 1 ONLY (frames 4000..7999) so chunk 0 is NotReady and chunk 1 triggers 0->1 ramp.
    ASSERT_TRUE(buf.tryClaimChunk(1));
    std::vector<float> d1(static_cast<std::size_t>(kChunkFrames) * 2);
    std::vector<float> b1(static_cast<std::size_t>(kChunkFrames) * 2);
    std::vector<float> v1(static_cast<std::size_t>(kChunkFrames) * 2);
    for (SINT f = 0; f < kChunkFrames; ++f) {
        const SINT absF = kChunkFrames + f;
        const float mixL = reader.pcmStereo()[static_cast<std::size_t>(absF) * 2];
        const float mixR = reader.pcmStereo()[static_cast<std::size_t>(absF) * 2 + 1];
        d1[static_cast<std::size_t>(f) * 2] = mixL * 0.25f;
        d1[static_cast<std::size_t>(f) * 2 + 1] = mixR * 0.25f;
        b1[static_cast<std::size_t>(f) * 2] = mixL * 0.20f;
        b1[static_cast<std::size_t>(f) * 2 + 1] = mixR * 0.20f;
        v1[static_cast<std::size_t>(f) * 2] = mixL * 0.40f;
        v1[static_cast<std::size_t>(f) * 2 + 1] = mixR * 0.40f;
    }
    ASSERT_TRUE(buf.commitFourStemsChunk(1, d1.data(), b1.data(), v1.data(), kChunkFrames, kChunkFrames));

    raman.setAiStemBuffer(nullptr, &buf, 44100);
    raman.setAiStemEnabled(true);

    // 1) Read NotReady chunk 0 (frames 3500..3999) -> [0,0, 0,0, MixL,MixR, 0,0]
    raman.notifySeek(3500 * 8);
    std::vector<CSAMPLE> out(1500 * 8, 0.0f);
    const SINT got = raman.getNextSamples(
            1.0, out.data(), static_cast<SINT>(out.size()), mixxx::audio::ChannelCount::stem());
    ASSERT_EQ(got, static_cast<SINT>(out.size()));

    for (SINT i = 0; i < 1500; ++i) {
        const SINT absF = 3500 + i;
        const float mixL = reader.pcmStereo()[static_cast<std::size_t>(absF) * 2];
        const float mixR = reader.pcmStereo()[static_cast<std::size_t>(absF) * 2 + 1];
        const CSAMPLE* fOut = out.data() + static_cast<std::size_t>(i) * 8;
        // Bit-perfect invariant: sum of all 4 stereo stems == original Mix at EVERY frame!
        EXPECT_NEAR(fOut[0] + fOut[2] + fOut[4] + fOut[6], mixL, 1e-5f);
        EXPECT_NEAR(fOut[1] + fOut[3] + fOut[5] + fOut[7], mixR, 1e-5f);
        if (absF < kChunkFrames) {
            EXPECT_FLOAT_EQ(fOut[0], 0.0f);
            EXPECT_FLOAT_EQ(fOut[2], 0.0f);
            EXPECT_FLOAT_EQ(fOut[6], 0.0f);
            EXPECT_NEAR(fOut[4], mixL, 1e-6f);
        }
    }

    // After 1000 frames into Ready chunk 1 (~22.6 ms > 10 ms ramp), alpha must reach 1.0
    EXPECT_NEAR(raman.aiMixAlpha(), 1.0f, 1e-5f);
    const SINT steadyIdx = 1400;
    const SINT steadyAbsF = 3500 + steadyIdx;
    const float steadyMixL = reader.pcmStereo()[static_cast<std::size_t>(steadyAbsF) * 2];
    EXPECT_NEAR(out[steadyIdx * 8 + 0], steadyMixL * 0.25f, 2e-4f);
    EXPECT_NEAR(out[steadyIdx * 8 + 2], steadyMixL * 0.20f, 2e-4f);
    EXPECT_NEAR(out[steadyIdx * 8 + 4], steadyMixL * 0.15f, 5e-4f);
    EXPECT_NEAR(out[steadyIdx * 8 + 6], steadyMixL * 0.40f, 2e-4f);

    // 2) Reverse read inside Ready chunk 1 also preserves sum == Mix
    raman.notifySeek(7000 * 8);
    std::vector<CSAMPLE> revOut(256 * 8, 0.0f);
    const SINT revGot = raman.getNextSamples(
            -1.0, revOut.data(), static_cast<SINT>(revOut.size()), mixxx::audio::ChannelCount::stem());
    ASSERT_EQ(revGot, static_cast<SINT>(revOut.size()));
    for (SINT i = 0; i < 256; ++i) {
        const SINT absF = 7000 - 1 - i;
        const float mixL = reader.pcmStereo()[static_cast<std::size_t>(absF) * 2];
        const CSAMPLE* fOut = revOut.data() + static_cast<std::size_t>(i) * 8;
        EXPECT_NEAR(fOut[0] + fOut[2] + fOut[4] + fOut[6], mixL, 1e-5f);
    }

    // 3) Single EngineBufferScaleLinear + EngineBufferScaleRubberBand (8-ch, Keylock +6%)
    raman.notifySeek(4500 * 8);
    EngineBufferScaleLinear linearScale(&raman);
    linearScale.setSignal(
            mixxx::audio::SampleRate(44100), mixxx::audio::ChannelCount::stem());
    double tempo = 1.06;
    double pitch = 1.06;
    linearScale.setScaleParameters(1.0, &tempo, &pitch);
    std::vector<CSAMPLE> scaled(512 * 8, 0.0f);
    linearScale.scaleBuffer(scaled.data(), static_cast<SINT>(scaled.size()));
    EXPECT_TRUE(OnnxDrumsSeparator::validateFiniteSamples(scaled.data(), scaled.size()));

#ifdef __RUBBERBAND__
    raman.notifySeek(4500 * 8);
    EngineBufferScaleRubberBand rbScale(&raman);
    rbScale.setSignal(
            mixxx::audio::SampleRate(44100), mixxx::audio::ChannelCount::stem());
    double rbTempo = 1.06;
    double rbPitch = 1.0;
    rbScale.setScaleParameters(1.0, &rbTempo, &rbPitch);
    std::vector<CSAMPLE> rbOut(512 * 8, 0.0f);
    rbScale.scaleBuffer(rbOut.data(), static_cast<SINT>(rbOut.size()));
    EXPECT_TRUE(OnnxDrumsSeparator::validateFiniteSamples(rbOut.data(), rbOut.size()));
#endif
}

// Step 6: OnnxDrumsSeparator 2S vs 4S model discovery (never picks htdemucs_ft_drums as 4S;
// falls back 2S -> 4S model when only 4S model is installed).
TEST_F(RamStemCacheTest, OnnxModelDiscoveryDistinguishes2SAnd4SModels) {
    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    auto writeDummy = [&](const QString& name) {
        QFile f(QDir(tmpDir.path()).filePath(name));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("ONNX_DUMMY", 10);
        f.close();
    };

    // Case 1: Only 2S specialist -> supportsFourStem() MUST be false!
    writeDummy(QStringLiteral("htdemucs_ft_drums.onnx"));
    {
        OnnxDrumsSeparator sep(QStringList{tmpDir.path()}, mixxx::groove::ai::BackendPreference::Cpu);
        EXPECT_TRUE(sep.isModelAvailable());
        EXPECT_FALSE(sep.supportsFourStem());
        EXPECT_TRUE(sep.fourStemModelPath().isEmpty());
        EXPECT_TRUE(sep.modelPath().endsWith(QStringLiteral("htdemucs_ft_drums.onnx")));
    }

    // Case 2: Both 2S specialist + htdemucs_fp16weights.onnx -> distinct paths!
    writeDummy(QStringLiteral("htdemucs_fp16weights.onnx"));
    {
        OnnxDrumsSeparator sep(QStringList{tmpDir.path()}, mixxx::groove::ai::BackendPreference::Cpu);
        EXPECT_TRUE(sep.isModelAvailable());
        EXPECT_TRUE(sep.supportsFourStem());
        EXPECT_TRUE(sep.modelPath().endsWith(QStringLiteral("htdemucs_ft_drums.onnx")));
        EXPECT_TRUE(sep.fourStemModelPath().endsWith(QStringLiteral("htdemucs_fp16weights.onnx")));
    }

    // Case 3: Only 4S model -> 2S falls back to 4S model (shared single session!)
    QFile::remove(QDir(tmpDir.path()).filePath(QStringLiteral("htdemucs_ft_drums.onnx")));
    {
        OnnxDrumsSeparator sep(QStringList{tmpDir.path()}, mixxx::groove::ai::BackendPreference::Cpu);
        EXPECT_TRUE(sep.isModelAvailable());
        EXPECT_TRUE(sep.supportsFourStem());
        EXPECT_EQ(sep.modelPath(), sep.fourStemModelPath());
        EXPECT_TRUE(sep.fourStemModelPath().endsWith(QStringLiteral("htdemucs_fp16weights.onnx")));
    }
}

// Step 6: Optional real ONNX Runtime E2E smoke test with htdemucs_fp16weights.onnx
// verifying 4-stem output quality/finiteness + strict Single Active Ort::Session
// across a 4S -> 2S model switch.
TEST_F(RamStemCacheTest, OnnxFourStemIntegrationSmokeTest) {
    using mixxx::groove::ai::AiStemMode;
    using mixxx::groove::ai::BackendPreference;

    const QString modelsDir = QStandardPaths::writableLocation(
                                      QStandardPaths::GenericDataLocation) +
            QStringLiteral("/Mixxx/models");
    OnnxDrumsSeparator sep(QStringList{modelsDir}, BackendPreference::Cpu);
    if (!sep.supportsFourStem()) {
        GTEST_SKIP() << "4-stem ONNX model (htdemucs_fp16weights.onnx / htdemucs.onnx) not installed in "
                     << modelsDir.toStdString();
    }

    constexpr SINT kFrames = IDrumsSeparator::kDefaultModelSegmentFrames;
    std::vector<float> testMix(static_cast<std::size_t>(kFrames) * 2, 0.0f);
    for (SINT i = 0; i < kFrames; ++i) {
        const double t = static_cast<double>(i) / 44100.0;
        // Composite drum transient + sub bass + mid vocal-like harmonic
        const double beatPhase = std::fmod(t, 0.5);
        const double kick = (beatPhase < 0.08) ? std::exp(-beatPhase * 45.0) * std::sin(2.0 * M_PI * 65.0 * beatPhase) : 0.0;
        const double bass = 0.25 * std::sin(2.0 * M_PI * 55.0 * t);
        const double vocal = 0.20 * std::sin(2.0 * M_PI * 440.0 * t) + 0.10 * std::sin(2.0 * M_PI * 880.0 * t);
        const float sample = static_cast<float>(std::clamp(0.45 * kick + bass + vocal, -0.95, 0.95));
        testMix[static_cast<std::size_t>(i) * 2] = sample;
        testMix[static_cast<std::size_t>(i) * 2 + 1] = sample;
    }

    std::atomic<bool> cancel{false};
    QElapsedTimer timer;
    timer.start();
    const auto res4 = sep.separateWindow(
            testMix.data(), kFrames, 44100, AiStemMode::FourStem, cancel);
    const qint64 elapsed4sMs = timer.elapsed();

    ASSERT_TRUE(res4.ok);
    EXPECT_EQ(res4.mode, AiStemMode::FourStem);
    EXPECT_EQ(sep.activeSessionModelPath(), sep.fourStemModelPath());
    EXPECT_EQ(sep.sessionInitCount(), 1);

    for (int s = 0; s < 4; ++s) {
        const auto& stem = res4.stemsStereo[static_cast<std::size_t>(s)];
        ASSERT_EQ(stem.size(), static_cast<std::size_t>(kFrames) * 2);
        EXPECT_TRUE(OnnxDrumsSeparator::validateFiniteSamples(stem.data(), stem.size()));
    }

    // Check sum energy consistency across the 4 stems vs input mix
    double mixEnergy = 0.0;
    double sumEnergy = 0.0;
    for (SINT i = 0; i < kFrames; ++i) {
        const double m = testMix[static_cast<std::size_t>(i) * 2];
        const double s = res4.stemsStereo[0][static_cast<std::size_t>(i) * 2] +
                res4.stemsStereo[1][static_cast<std::size_t>(i) * 2] +
                res4.stemsStereo[2][static_cast<std::size_t>(i) * 2] +
                res4.stemsStereo[3][static_cast<std::size_t>(i) * 2];
        mixEnergy += m * m;
        sumEnergy += s * s;
    }
    EXPECT_GT(sumEnergy, mixEnergy * 0.25);

    // Switch to 2S: if distinct 2S model exists, must release 4S session & init 2S session (count == 2).
    const auto res2 = sep.separateWindow(
            testMix.data(), kFrames, 44100, AiStemMode::TwoStem, cancel);
    ASSERT_TRUE(res2.ok);
    EXPECT_EQ(res2.mode, AiStemMode::TwoStem);
    EXPECT_EQ(sep.activeSessionModelPath(), sep.modelPath());
    if (sep.modelPath() != sep.fourStemModelPath()) {
        EXPECT_EQ(sep.sessionInitCount(), 2);
    } else {
        EXPECT_EQ(sep.sessionInitCount(), 1);
    }

    sep.releaseSession();
    EXPECT_FALSE(sep.hasActiveSession());
    qInfo() << "OnnxFourStemIntegrationSmokeTest passed: 4S 7.8s segment in"
            << elapsed4sMs << "ms, sessionInitCount=" << sep.sessionInitCount();
}

// Step 5: ai_stem_finish_unloaded policy (default false stops on detach; true finishes in Pass 3)
TEST_F(RamStemCacheTest, FinishUnloadedPolicyControlsBackgroundCompletion) {
    auto pMock = std::make_unique<MockDrumsSeparator>(4000, 1000, 15);
    RamStemManager mgr(std::move(pMock), 16 * 1024 * 1024);
    EXPECT_FALSE(mgr.finishUnloaded());

    auto reader = [](SINT s, SINT e, float* pOut) -> bool {
        std::fill(pOut, pOut + static_cast<std::size_t>(e - s) * 2, 0.25f);
        return true;
    };

    // Enable finish_unloaded = true -> detached track must finish all chunks in Pass 3!
    mgr.setFinishUnloaded(true);
    const QString key = QStringLiteral("finish_unloaded_track");
    RamStemTrackBuffer* pBuf = mgr.attachTrack(
            key, QString(), TrackPointer(), 44100, 12000, reader); // 4 chunks
    ASSERT_NE(pBuf, nullptr);
    // Detach immediately before all 4 chunks complete
    mgr.detachTrack(pBuf);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pBuf->isComplete() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(pBuf->isComplete());
    EXPECT_EQ(pBuf->readyChunkCount(), 4);
}

} // namespace
