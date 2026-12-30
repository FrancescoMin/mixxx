#pragma once

#include <QString>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "engine/groove/ai/drumsseparator.h"
#include "util/types.h"

namespace mixxx::groove::ai {

/// Atomic per-chunk separation lifecycle state.
enum class ChunkState : uint8_t {
    Empty = 0,
    Processing = 1,
    Ready = 2,
    Failed = 3,
};

/// Immutable-storage per-track RAM buffer holding separated stereo stems PCM
/// (`int16_t` interleaved per frame) and an atomic per-chunk readiness table.
///
/// Storage layout (optimized for 8 GB RAM systems):
/// - `TwoStem`: 1 stereo stem (`2 × int16_t / frame`): `[D_L, D_R]` (~50.5 MiB / 5 min)
///   and `Residual = Mix - Drums` is computed on the fly in ReadAheadManager.
/// - `FourStem`: 3 stereo stems (`6 × int16_t / frame`): `[D_L, D_R, B_L, B_R, V_L, V_R]`
///   (~151.4 MiB / 5 min, -25% RAM) and `Other = Mix - (Drums + Bass + Vocals)` is
///   computed on the fly in ReadAheadManager for bit-perfect `sum == Mix`.
/// - Because channels `[0, 1]` are always `[D_L, D_R]` in both layouts, `readDrumsFrame()`
///   works transparently on a `FourStem` buffer (free `4S -> 2S` cache hit at 0 ms / 0 B).
///
/// Audio thread contract:
/// - Calls `isFrameReady()`, `readDrumsFrame()`, `readFourStemsFrame()`, and
///   `setPlayheadFrameHint()`.
/// - 100% lock-free, zero allocations, zero data races (published chunks are
///   strictly disjoint and immutable once transitioned to `ChunkState::Ready`).
///
/// Worker thread contract:
/// - Writes only into `[chunkStart, chunkEnd)` while `chunkState == Processing`,
///   applies optional boundary seam blending against already-ready neighbors
///   using worker-only overhang buffers, validates finite samples, quantizes to
///   `int16_t`, and publishes via `memory_order_release`.
class RamStemTrackBuffer {
  public:
    static constexpr SINT kDefaultSeamBlendFrames = 1024; // ~23 ms @ 44.1 kHz
    static constexpr float kInt16Scale = 32767.0f;
    static constexpr float kInt16InvScale = 1.0f / 32767.0f;

    RamStemTrackBuffer(
            QString trackKey,
            int trackSampleRate,
            SINT totalFrames,
            SINT chunkFrames,
            SINT padFrames,
            AiStemMode mode = AiStemMode::TwoStem);

    ~RamStemTrackBuffer() = default;

    RamStemTrackBuffer(const RamStemTrackBuffer&) = delete;
    RamStemTrackBuffer& operator=(const RamStemTrackBuffer&) = delete;

    const QString& trackKey() const noexcept {
        return m_trackKey;
    }

    AiStemMode mode() const noexcept {
        return m_mode;
    }

    int sampleRate() const noexcept {
        return m_sampleRate;
    }

    SINT totalFrames() const noexcept {
        return m_totalFrames;
    }

    SINT chunkFrames() const noexcept {
        return m_chunkFrames;
    }

    SINT padFrames() const noexcept {
        return m_padFrames;
    }

    SINT numChunks() const noexcept {
        return m_numChunks;
    }

    int storedStemCount() const noexcept {
        return m_storedStemCount;
    }

    int channelsPerFrame() const noexcept {
        return m_channelsPerFrame;
    }

    /// Actual lazily-allocated PCM RAM footprint in bytes (grows chunk-by-chunk
    /// as chunks are committed, keeping zapping/preview footprint minimal).
    std::size_t memoryBytes() const noexcept {
        return m_allocatedBytes.load(std::memory_order_acquire);
    }

    /// Theoretical full-track PCM RAM footprint in bytes once 100% of chunks are committed.
    std::size_t maxMemoryBytes() const noexcept {
        return static_cast<std::size_t>(m_totalFrames) *
                static_cast<std::size_t>(m_channelsPerFrame) * sizeof(int16_t);
    }

    /// Worker-only seam overhang memory currently retained (for diagnostics/tests).
    std::size_t seamOverhangBytes() const noexcept;

    /// Frame range `[outStart, outEnd)` owned exclusively by logical chunk `chunkIdx`.
    void chunkFrameRange(SINT chunkIdx, SINT* pOutStart, SINT* pOutEnd) const noexcept;

    /// Padded context window `[outWinStart, outWinEnd)` (clamped to `[0, totalFrames]`)
    /// needed to separate `chunkIdx` with guard-band context on both sides.
    void chunkContextWindow(SINT chunkIdx, SINT* pOutWinStart, SINT* pOutWinEnd) const noexcept;

    /// Map a track frame index to its owning chunk index (`-1` if out of range).
    SINT chunkIndexForFrame(SINT frame) const noexcept;

    /// Lock-free chunk state read.
    ChunkState chunkState(SINT chunkIdx) const noexcept;

    /// Audio-thread lock-free span accessor: performs a single `memory_order_acquire`
    /// check on `chunkIdx` and returns the contiguous interleaved `int16_t` buffer
    /// starting at frame `outChunkStart` (or `nullptr` if out of range or not Ready).
    const int16_t* chunkDataIfReady(
            SINT chunkIdx,
            SINT* pOutChunkStart = nullptr,
            SINT* pOutChunkEnd = nullptr) const noexcept;

    /// Non-RT lock-free snapshot of all chunk states (`uint8_t` values matching
    /// `ChunkState`) plus track/chunk frame geometry for overview UI rendering.
    void copyChunkStatesSnapshot(
            std::vector<uint8_t>* pOutStates,
            SINT* pOutTotalFrames = nullptr,
            SINT* pOutChunkFrames = nullptr) const;

    /// Lock-free check whether `frame` belongs to a `Ready` chunk.
    bool isFrameReady(SINT frame) const noexcept;

    /// Audio-thread lock-free read of a single stereo Drums frame (`[-1, 1]`).
    /// Works identically on both `TwoStem` and `FourStem` buffers (enabling free
    /// `4S -> 2S` reuse). Returns false without modifying outputs if `frame` is
    /// out of range or its chunk is not `Ready`.
    bool readDrumsFrame(SINT frame, float* pOutL, float* pOutR) const noexcept;

    /// Audio-thread lock-free read of a 4-stem buffer's 3 stored stereo stems
    /// `[D_L, D_R, B_L, B_R, V_L, V_R]` (`[-1, 1]`), from which ReadAheadManager
    /// reconstructs `Other = Mix - (Drums + Bass + Vocals)`.
    /// Returns false without modifying outputs if `mode() != FourStem`, `frame`
    /// is out of range, or its chunk is not `Ready`.
    bool readFourStemsFrame(SINT frame, float outDbv6[6]) const noexcept;

    /// Audio-thread hint: current playhead position in track frames.
    void setPlayheadFrameHint(SINT frame) noexcept {
        m_playheadFrameHint.store(frame, std::memory_order_relaxed);
    }

    SINT playheadFrameHint() const noexcept {
        return m_playheadFrameHint.load(std::memory_order_relaxed);
    }

    /// Cooperative cancellation flag checked before/after every chunk inference.
    void setCancelRequested(bool cancel) noexcept {
        m_cancelRequested.store(cancel, std::memory_order_release);
    }

    bool isCancelRequested() const noexcept {
        return m_cancelRequested.load(std::memory_order_acquire);
    }

    const std::atomic<bool>& cancelFlag() const noexcept {
        return m_cancelRequested;
    }

    void setUsedCpuFallback(bool usedCpu) noexcept {
        m_usedCpuFallback.store(usedCpu, std::memory_order_release);
    }

    bool usedCpuFallback() const noexcept {
        return m_usedCpuFallback.load(std::memory_order_acquire);
    }

    SINT readyChunkCount() const noexcept {
        return m_readyChunkCount.load(std::memory_order_acquire);
    }

    SINT failedChunkCount() const noexcept {
        return m_failedChunkCount.load(std::memory_order_acquire);
    }

    /// Fraction of chunks currently in `Ready` state (`[0.0, 1.0]`).
    double progress() const noexcept;

    /// True if all chunks have been processed (`Ready` or `Failed`).
    bool isComplete() const noexcept;

    /// Non-RT: register priority frame positions (e.g. Hotcues/Loops) whose owning
    /// chunks should be separated right after `[playhead, playhead+1]` (Pass 1.5).
    /// Safe to call from GUI/loader threads; never touched by the RT audio thread.
    void setPriorityFrames(const std::vector<SINT>& framePositions);

    /// Worker-only: pick the first `Empty` chunk from the registered priority list
    /// (in Hotcue / frame order). Returns `-1` if no priority `Empty` chunks remain.
    SINT pickNextPriorityEmptyChunk() const;

    /// Worker-only: pick the highest-priority `Empty` chunk index starting from
    /// `playheadFrameHint` forward to end of track, then wrapping around `0..hint-1`.
    /// Returns `-1` if no `Empty` chunks remain.
    SINT pickNextEmptyChunkPlayheadFirst() const noexcept;

    /// Worker-only: attempt atomic transition `Empty -> Processing`.
    bool tryClaimChunk(SINT chunkIdx) noexcept;

    /// Worker-only: revert `Processing -> Empty` (used when cancelled mid-chunk).
    void releaseClaimedChunk(SINT chunkIdx) noexcept;

    /// Worker-only: mark a `Processing` chunk as `Failed` (never committed to audio).
    void markChunkFailed(SINT chunkIdx) noexcept;

    /// Worker-only: validate anti-NaN, apply data-race-free boundary seam blend
    /// against already-ready neighbors, quantize to `int16_t`, and publish chunk
    /// `chunkIdx` (`Processing -> Ready`) for a `TwoStem` buffer.
    /// `pWindowDrumsStereo` covers `[winStartFrame, winStartFrame + winFrameCount)`.
    /// Returns false (and marks chunk `Failed`) if any interior sample is non-finite.
    bool commitChunk(
            SINT chunkIdx,
            const float* pWindowDrumsStereo,
            SINT winStartFrame,
            SINT winFrameCount);

    /// Worker-only: validate anti-NaN across Drums, Bass and Vocals, apply
    /// boundary seam blend, quantize interleaved `[D_L, D_R, B_L, B_R, V_L, V_R]`
    /// to `int16_t`, and publish chunk `chunkIdx` (`Processing -> Ready`) for a
    /// `FourStem` buffer. Returns false (and marks chunk `Failed`) on any error.
    bool commitFourStemsChunk(
            SINT chunkIdx,
            const float* pWindowDrumsStereo,
            const float* pWindowBassStereo,
            const float* pWindowVocalsStereo,
            SINT winStartFrame,
            SINT winFrameCount);

  private:
    bool commitStemsInternal(
            SINT chunkIdx,
            const float* const* ppStemWindows,
            int numStems,
            SINT winStartFrame,
            SINT winFrameCount);

    struct SeamOverhang {
        bool hasLeft = false;
        bool hasRight = false;
        std::vector<float> leftInterleaved;  // [chunkStart - seam, chunkStart) * m_channelsPerFrame
        std::vector<float> rightInterleaved; // [chunkEnd, chunkEnd + seam) * m_channelsPerFrame
    };

    QString m_trackKey;
    AiStemMode m_mode;
    int m_storedStemCount;
    int m_channelsPerFrame;
    int m_sampleRate;
    SINT m_totalFrames;
    SINT m_chunkFrames;
    SINT m_padFrames;
    SINT m_seamFrames;
    SINT m_numChunks;

    // Lazily-allocated per-chunk interleaved int16 PCM storage. Each slot is
    // written once by the worker before publishing ChunkState::Ready with
    // release semantics, and read by the audio thread only after acquire-loading
    // ChunkState::Ready (strict happens-before, 100% lock-free).
    std::unique_ptr<std::unique_ptr<int16_t[]>[]> m_chunkPcm;
    std::unique_ptr<std::atomic<uint8_t>[]> m_chunkStates;
    std::atomic<std::size_t> m_allocatedBytes{0};

    // Worker-only seam overhang buffers (never read by the audio thread; freed
    // automatically once both chunks sharing a boundary are Ready).
    std::vector<SeamOverhang> m_seams;

    // Non-RT + worker priority chunk queue (e.g. Hotcue/Loop positions).
    // Never accessed by the lock-free RT audio thread.
    mutable std::mutex m_priorityMutex;
    std::vector<SINT> m_priorityChunks;

    std::atomic<SINT> m_readyChunkCount{0};
    std::atomic<SINT> m_failedChunkCount{0};
    std::atomic<SINT> m_playheadFrameHint{0};
    std::atomic<bool> m_cancelRequested{false};
    std::atomic<bool> m_usedCpuFallback{false};
};

} // namespace mixxx::groove::ai
