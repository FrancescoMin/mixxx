#include "engine/groove/ai/ramstemtrackbuffer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "engine/groove/ai/onnxdrumsseparator.h"

namespace mixxx::groove::ai {

RamStemTrackBuffer::RamStemTrackBuffer(
        QString trackKey,
        int trackSampleRate,
        SINT totalFrames,
        SINT chunkFrames,
        SINT padFrames,
        AiStemMode mode)
        : m_trackKey(std::move(trackKey)),
          m_mode(mode),
          m_storedStemCount(mode == AiStemMode::FourStem ? 3 : 1),
          m_channelsPerFrame(m_storedStemCount * 2),
          m_sampleRate(std::max(1, trackSampleRate)),
          m_totalFrames(std::max<SINT>(0, totalFrames)),
          m_chunkFrames(std::max<SINT>(1, chunkFrames)),
          m_padFrames(std::max<SINT>(0, padFrames)),
          m_seamFrames(std::min<SINT>(kDefaultSeamBlendFrames, std::max<SINT>(1, chunkFrames / 4))),
          m_numChunks(m_totalFrames > 0 ? ((m_totalFrames + m_chunkFrames - 1) / m_chunkFrames) : 0),
          m_chunkPcm(m_numChunks > 0
                          ? std::make_unique<std::unique_ptr<int16_t[]>[]>(
                                    static_cast<std::size_t>(m_numChunks))
                          : nullptr),
          m_chunkStates(m_numChunks > 0
                          ? std::make_unique<std::atomic<uint8_t>[]>(
                                    static_cast<std::size_t>(m_numChunks))
                          : nullptr),
          m_seams(static_cast<std::size_t>(m_numChunks)) {
    for (SINT i = 0; i < m_numChunks; ++i) {
        m_chunkStates[static_cast<std::size_t>(i)].store(
                static_cast<uint8_t>(ChunkState::Empty),
                std::memory_order_relaxed);
    }
}

void RamStemTrackBuffer::chunkFrameRange(
        SINT chunkIdx, SINT* pOutStart, SINT* pOutEnd) const noexcept {
    if (chunkIdx < 0 || chunkIdx >= m_numChunks) {
        if (pOutStart != nullptr) {
            *pOutStart = 0;
        }
        if (pOutEnd != nullptr) {
            *pOutEnd = 0;
        }
        return;
    }
    const SINT start = chunkIdx * m_chunkFrames;
    const SINT end = std::min<SINT>(m_totalFrames, start + m_chunkFrames);
    if (pOutStart != nullptr) {
        *pOutStart = start;
    }
    if (pOutEnd != nullptr) {
        *pOutEnd = end;
    }
}

void RamStemTrackBuffer::chunkContextWindow(
        SINT chunkIdx, SINT* pOutWinStart, SINT* pOutWinEnd) const noexcept {
    SINT start = 0;
    SINT end = 0;
    chunkFrameRange(chunkIdx, &start, &end);
    const SINT winStart = std::max<SINT>(0, start - m_padFrames);
    const SINT winEnd = std::min<SINT>(m_totalFrames, end + m_padFrames);
    if (pOutWinStart != nullptr) {
        *pOutWinStart = winStart;
    }
    if (pOutWinEnd != nullptr) {
        *pOutWinEnd = winEnd;
    }
}

SINT RamStemTrackBuffer::chunkIndexForFrame(SINT frame) const noexcept {
    if (frame < 0 || frame >= m_totalFrames || m_numChunks <= 0) {
        return -1;
    }
    const SINT idx = frame / m_chunkFrames;
    return (idx >= 0 && idx < m_numChunks) ? idx : -1;
}

ChunkState RamStemTrackBuffer::chunkState(SINT chunkIdx) const noexcept {
    if (chunkIdx < 0 || chunkIdx >= m_numChunks || !m_chunkStates) {
        return ChunkState::Empty;
    }
    return static_cast<ChunkState>(
            m_chunkStates[static_cast<std::size_t>(chunkIdx)].load(
                    std::memory_order_acquire));
}

const int16_t* RamStemTrackBuffer::chunkDataIfReady(
        SINT chunkIdx,
        SINT* pOutChunkStart,
        SINT* pOutChunkEnd) const noexcept {
    if (chunkIdx < 0 || chunkIdx >= m_numChunks || !m_chunkStates || !m_chunkPcm) {
        return nullptr;
    }
    if (static_cast<ChunkState>(
                m_chunkStates[static_cast<std::size_t>(chunkIdx)].load(
                        std::memory_order_acquire)) != ChunkState::Ready) {
        return nullptr;
    }
    if (pOutChunkStart != nullptr || pOutChunkEnd != nullptr) {
        chunkFrameRange(chunkIdx, pOutChunkStart, pOutChunkEnd);
    }
    return m_chunkPcm[static_cast<std::size_t>(chunkIdx)].get();
}

std::size_t RamStemTrackBuffer::seamOverhangBytes() const noexcept {
    std::size_t bytes = 0;
    for (const auto& s : m_seams) {
        bytes += (s.leftInterleaved.size() + s.rightInterleaved.size()) * sizeof(float);
    }
    return bytes;
}

void RamStemTrackBuffer::copyChunkStatesSnapshot(
        std::vector<uint8_t>* pOutStates,
        SINT* pOutTotalFrames,
        SINT* pOutChunkFrames) const {
    if (pOutTotalFrames != nullptr) {
        *pOutTotalFrames = m_totalFrames;
    }
    if (pOutChunkFrames != nullptr) {
        *pOutChunkFrames = m_chunkFrames;
    }
    if (pOutStates == nullptr) {
        return;
    }
    if (m_numChunks <= 0 || !m_chunkStates) {
        pOutStates->clear();
        return;
    }
    pOutStates->resize(static_cast<std::size_t>(m_numChunks));
    for (SINT i = 0; i < m_numChunks; ++i) {
        (*pOutStates)[static_cast<std::size_t>(i)] =
                m_chunkStates[static_cast<std::size_t>(i)].load(std::memory_order_acquire);
    }
}

bool RamStemTrackBuffer::isFrameReady(SINT frame) const noexcept {
    const SINT c = chunkIndexForFrame(frame);
    if (c < 0) {
        return false;
    }
    return chunkState(c) == ChunkState::Ready;
}

bool RamStemTrackBuffer::readDrumsFrame(
        SINT frame, float* pOutL, float* pOutR) const noexcept {
    if (pOutL == nullptr || pOutR == nullptr) {
        return false;
    }
    const SINT c = chunkIndexForFrame(frame);
    SINT chunkStart = 0;
    const int16_t* pChunk = chunkDataIfReady(c, &chunkStart, nullptr);
    if (pChunk == nullptr) {
        return false;
    }
    const std::size_t idx =
            static_cast<std::size_t>(frame - chunkStart) *
            static_cast<std::size_t>(m_channelsPerFrame);
    *pOutL = static_cast<float>(pChunk[idx]) * kInt16InvScale;
    *pOutR = static_cast<float>(pChunk[idx + 1]) * kInt16InvScale;
    return true;
}

bool RamStemTrackBuffer::readFourStemsFrame(
        SINT frame, float outDbv6[6]) const noexcept {
    if (outDbv6 == nullptr || m_mode != AiStemMode::FourStem || m_channelsPerFrame != 6) {
        return false;
    }
    const SINT c = chunkIndexForFrame(frame);
    SINT chunkStart = 0;
    const int16_t* pChunk = chunkDataIfReady(c, &chunkStart, nullptr);
    if (pChunk == nullptr) {
        return false;
    }
    const std::size_t idx = static_cast<std::size_t>(frame - chunkStart) * 6;
    for (std::size_t ch = 0; ch < 6; ++ch) {
        outDbv6[ch] = static_cast<float>(pChunk[idx + ch]) * kInt16InvScale;
    }
    return true;
}

double RamStemTrackBuffer::progress() const noexcept {
    if (m_numChunks <= 0) {
        return 0.0;
    }
    return std::clamp(
            static_cast<double>(readyChunkCount()) / static_cast<double>(m_numChunks),
            0.0,
            1.0);
}

bool RamStemTrackBuffer::isComplete() const noexcept {
    if (m_numChunks <= 0) {
        return true;
    }
    return (readyChunkCount() + failedChunkCount()) >= m_numChunks;
}

void RamStemTrackBuffer::setPriorityFrames(const std::vector<SINT>& framePositions) {
    std::vector<SINT> chunks;
    chunks.reserve(framePositions.size());
    for (const SINT frame : framePositions) {
        const SINT c = chunkIndexForFrame(frame);
        if (c < 0 || c >= m_numChunks) {
            continue;
        }
        if (std::find(chunks.begin(), chunks.end(), c) == chunks.end()) {
            chunks.push_back(c);
        }
    }
    std::lock_guard<std::mutex> lock(m_priorityMutex);
    m_priorityChunks = std::move(chunks);
}

SINT RamStemTrackBuffer::pickNextPriorityEmptyChunk() const {
    std::lock_guard<std::mutex> lock(m_priorityMutex);
    for (const SINT c : m_priorityChunks) {
        if (c >= 0 && c < m_numChunks && chunkState(c) == ChunkState::Empty) {
            return c;
        }
    }
    return -1;
}

SINT RamStemTrackBuffer::pickNextEmptyChunkPlayheadFirst() const noexcept {
    if (m_numChunks <= 0) {
        return -1;
    }
    const SINT hintFrame = std::clamp<SINT>(
            m_playheadFrameHint.load(std::memory_order_relaxed),
            0,
            std::max<SINT>(0, m_totalFrames - 1));
    const SINT startChunk = std::clamp<SINT>(hintFrame / m_chunkFrames, 0, m_numChunks - 1);

    // 1. Forward from playhead chunk to end of track.
    for (SINT c = startChunk; c < m_numChunks; ++c) {
        if (chunkState(c) == ChunkState::Empty) {
            return c;
        }
    }
    // 2. Wrap around to prefix [0 .. startChunk - 1].
    for (SINT c = 0; c < startChunk; ++c) {
        if (chunkState(c) == ChunkState::Empty) {
            return c;
        }
    }
    return -1;
}

bool RamStemTrackBuffer::tryClaimChunk(SINT chunkIdx) noexcept {
    if (chunkIdx < 0 || chunkIdx >= m_numChunks || !m_chunkStates) {
        return false;
    }
    uint8_t expected = static_cast<uint8_t>(ChunkState::Empty);
    return m_chunkStates[static_cast<std::size_t>(chunkIdx)].compare_exchange_strong(
            expected,
            static_cast<uint8_t>(ChunkState::Processing),
            std::memory_order_acq_rel,
            std::memory_order_acquire);
}

void RamStemTrackBuffer::releaseClaimedChunk(SINT chunkIdx) noexcept {
    if (chunkIdx < 0 || chunkIdx >= m_numChunks || !m_chunkStates) {
        return;
    }
    uint8_t expected = static_cast<uint8_t>(ChunkState::Processing);
    m_chunkStates[static_cast<std::size_t>(chunkIdx)].compare_exchange_strong(
            expected,
            static_cast<uint8_t>(ChunkState::Empty),
            std::memory_order_release,
            std::memory_order_relaxed);
}

void RamStemTrackBuffer::markChunkFailed(SINT chunkIdx) noexcept {
    if (chunkIdx < 0 || chunkIdx >= m_numChunks || !m_chunkStates) {
        return;
    }
    const uint8_t prev = m_chunkStates[static_cast<std::size_t>(chunkIdx)].exchange(
            static_cast<uint8_t>(ChunkState::Failed),
            std::memory_order_release);
    if (prev != static_cast<uint8_t>(ChunkState::Failed)) {
        m_failedChunkCount.fetch_add(1, std::memory_order_release);
    }
}

bool RamStemTrackBuffer::commitChunk(
        SINT chunkIdx,
        const float* pWindowDrumsStereo,
        SINT winStartFrame,
        SINT winFrameCount) {
    const float* stemPtrs[1] = {pWindowDrumsStereo};
    return commitStemsInternal(chunkIdx, stemPtrs, 1, winStartFrame, winFrameCount);
}

bool RamStemTrackBuffer::commitFourStemsChunk(
        SINT chunkIdx,
        const float* pWindowDrumsStereo,
        const float* pWindowBassStereo,
        const float* pWindowVocalsStereo,
        SINT winStartFrame,
        SINT winFrameCount) {
    const float* stemPtrs[3] = {
            pWindowDrumsStereo, pWindowBassStereo, pWindowVocalsStereo};
    return commitStemsInternal(chunkIdx, stemPtrs, 3, winStartFrame, winFrameCount);
}

bool RamStemTrackBuffer::commitStemsInternal(
        SINT chunkIdx,
        const float* const* ppStemWindows,
        int numStems,
        SINT winStartFrame,
        SINT winFrameCount) {
    if (chunkIdx < 0 || chunkIdx >= m_numChunks || ppStemWindows == nullptr ||
            numStems != m_storedStemCount || winFrameCount <= 0) {
        markChunkFailed(chunkIdx);
        return false;
    }
    // Defensive invariant: published chunks are strictly immutable once Ready so
    // the lock-free audio thread can never observe a overwritten/freed chunk array
    // and m_allocatedBytes can never double-count.
    if (chunkState(chunkIdx) == ChunkState::Ready) {
        return false;
    }
    for (int s = 0; s < numStems; ++s) {
        if (ppStemWindows[s] == nullptr) {
            markChunkFailed(chunkIdx);
            return false;
        }
    }

    SINT chunkStart = 0;
    SINT chunkEnd = 0;
    chunkFrameRange(chunkIdx, &chunkStart, &chunkEnd);
    const SINT chunkLen = chunkEnd - chunkStart;
    if (chunkLen <= 0) {
        markChunkFailed(chunkIdx);
        return false;
    }

    const SINT innerOffset = chunkStart - winStartFrame;
    if (innerOffset < 0 || innerOffset + chunkLen > winFrameCount) {
        markChunkFailed(chunkIdx);
        return false;
    }

    // Validate finite samples across ALL stems before writing or updating seams.
    for (int s = 0; s < numStems; ++s) {
        const float* pInner = ppStemWindows[s] + static_cast<std::size_t>(innerOffset) * 2;
        if (!OnnxDrumsSeparator::validateFiniteSamples(
                    pInner, static_cast<std::size_t>(chunkLen) * 2)) {
            markChunkFailed(chunkIdx);
            return false;
        }
    }

    const std::size_t chPerFrame = static_cast<std::size_t>(m_channelsPerFrame);

    // Pack interior frames interleaved `[stem0_L, stem0_R, stem1_L, stem1_R, ...]`
    // into a local working vector so we can apply seam crossfades without touching
    // any already-published neighbor region in m_stemsPcmInt16.
    std::vector<float> interior(static_cast<std::size_t>(chunkLen) * chPerFrame, 0.0f);
    for (int s = 0; s < numStems; ++s) {
        const float* pInner = ppStemWindows[s] + static_cast<std::size_t>(innerOffset) * 2;
        const std::size_t stemChBase = static_cast<std::size_t>(s) * 2;
        for (SINT f = 0; f < chunkLen; ++f) {
            const std::size_t dstBase = static_cast<std::size_t>(f) * chPerFrame + stemChBase;
            const std::size_t srcBase = static_cast<std::size_t>(f) * 2;
            interior[dstBase] = pInner[srcBase];
            interior[dstBase + 1] = pInner[srcBase + 1];
        }
    }

    const SINT seam = std::min<SINT>(m_seamFrames, chunkLen);
    auto& mySeam = m_seams[static_cast<std::size_t>(chunkIdx)];

    // Save worker-only overhangs from our padded context window for future neighbors.
    if (innerOffset >= seam) {
        bool allFinite = true;
        for (int s = 0; s < numStems; ++s) {
            const float* pLeftOh =
                    ppStemWindows[s] + static_cast<std::size_t>(innerOffset - seam) * 2;
            if (!OnnxDrumsSeparator::validateFiniteSamples(
                        pLeftOh, static_cast<std::size_t>(seam) * 2)) {
                allFinite = false;
                break;
            }
        }
        if (allFinite) {
            mySeam.leftInterleaved.assign(static_cast<std::size_t>(seam) * chPerFrame, 0.0f);
            for (int s = 0; s < numStems; ++s) {
                const float* pLeftOh =
                        ppStemWindows[s] + static_cast<std::size_t>(innerOffset - seam) * 2;
                const std::size_t stemChBase = static_cast<std::size_t>(s) * 2;
                for (SINT f = 0; f < seam; ++f) {
                    const std::size_t dstBase = static_cast<std::size_t>(f) * chPerFrame + stemChBase;
                    mySeam.leftInterleaved[dstBase] = pLeftOh[static_cast<std::size_t>(f) * 2];
                    mySeam.leftInterleaved[dstBase + 1] =
                            pLeftOh[static_cast<std::size_t>(f) * 2 + 1];
                }
            }
            mySeam.hasLeft = true;
        }
    }
    if (innerOffset + chunkLen + seam <= winFrameCount) {
        bool allFinite = true;
        for (int s = 0; s < numStems; ++s) {
            const float* pRightOh =
                    ppStemWindows[s] + static_cast<std::size_t>(innerOffset + chunkLen) * 2;
            if (!OnnxDrumsSeparator::validateFiniteSamples(
                        pRightOh, static_cast<std::size_t>(seam) * 2)) {
                allFinite = false;
                break;
            }
        }
        if (allFinite) {
            mySeam.rightInterleaved.assign(static_cast<std::size_t>(seam) * chPerFrame, 0.0f);
            for (int s = 0; s < numStems; ++s) {
                const float* pRightOh =
                        ppStemWindows[s] + static_cast<std::size_t>(innerOffset + chunkLen) * 2;
                const std::size_t stemChBase = static_cast<std::size_t>(s) * 2;
                for (SINT f = 0; f < seam; ++f) {
                    const std::size_t dstBase = static_cast<std::size_t>(f) * chPerFrame + stemChBase;
                    mySeam.rightInterleaved[dstBase] = pRightOh[static_cast<std::size_t>(f) * 2];
                    mySeam.rightInterleaved[dstBase + 1] =
                            pRightOh[static_cast<std::size_t>(f) * 2 + 1];
                }
            }
            mySeam.hasRight = true;
        }
    }

    // Blend left seam with neighbor (chunkIdx - 1)'s saved right overhang if already Ready.
    if (chunkIdx > 0 && chunkState(chunkIdx - 1) == ChunkState::Ready) {
        const auto& prevSeam = m_seams[static_cast<std::size_t>(chunkIdx - 1)];
        if (prevSeam.hasRight && !prevSeam.rightInterleaved.empty()) {
            const SINT blendLen = std::min<SINT>(
                    chunkLen,
                    static_cast<SINT>(prevSeam.rightInterleaved.size() / chPerFrame));
            for (SINT i = 0; i < blendLen; ++i) {
                const float alpha = (static_cast<float>(i) + 0.5f) / static_cast<float>(blendLen);
                const float invAlpha = 1.0f - alpha;
                const std::size_t base = static_cast<std::size_t>(i) * chPerFrame;
                for (std::size_t ch = 0; ch < chPerFrame; ++ch) {
                    interior[base + ch] =
                            prevSeam.rightInterleaved[base + ch] * invAlpha +
                            interior[base + ch] * alpha;
                }
            }
        }
    }

    // Blend right seam with neighbor (chunkIdx + 1)'s saved left overhang if already Ready.
    if (chunkIdx + 1 < m_numChunks && chunkState(chunkIdx + 1) == ChunkState::Ready) {
        const auto& nextSeam = m_seams[static_cast<std::size_t>(chunkIdx + 1)];
        if (nextSeam.hasLeft && !nextSeam.leftInterleaved.empty()) {
            const SINT blendLen = std::min<SINT>(
                    chunkLen,
                    static_cast<SINT>(nextSeam.leftInterleaved.size() / chPerFrame));
            const SINT dstBaseFrame = chunkLen - blendLen;
            const SINT ohBaseFrame =
                    static_cast<SINT>(nextSeam.leftInterleaved.size() / chPerFrame) - blendLen;
            for (SINT i = 0; i < blendLen; ++i) {
                const float alpha = (static_cast<float>(i) + 0.5f) / static_cast<float>(blendLen);
                const float invAlpha = 1.0f - alpha;
                const std::size_t dstBase =
                        static_cast<std::size_t>(dstBaseFrame + i) * chPerFrame;
                const std::size_t ohBase =
                        static_cast<std::size_t>(ohBaseFrame + i) * chPerFrame;
                for (std::size_t ch = 0; ch < chPerFrame; ++ch) {
                    interior[dstBase + ch] =
                            interior[dstBase + ch] * invAlpha +
                            nextSeam.leftInterleaved[ohBase + ch] * alpha;
                }
            }
        }
    }

    // Lazily allocate this chunk's int16_t storage only upon commit (S1).
    const std::size_t numSamples = static_cast<std::size_t>(chunkLen) * chPerFrame;
    auto pChunkPcm = std::make_unique<int16_t[]>(numSamples);
    int16_t* pDst = pChunkPcm.get();
    for (std::size_t i = 0; i < numSamples; ++i) {
        const float clamped = std::clamp(interior[i], -1.0f, 1.0f);
        pDst[i] = static_cast<int16_t>(std::lround(clamped * kInt16Scale));
    }

    const std::size_t chunkBytes = numSamples * sizeof(int16_t);
    m_chunkPcm[static_cast<std::size_t>(chunkIdx)] = std::move(pChunkPcm);
    m_allocatedBytes.fetch_add(chunkBytes, std::memory_order_release);

    // Publish with release semantics so the audio thread's acquire read sees
    // both the chunk pointer and all quantized PCM samples.
    const uint8_t prev = m_chunkStates[static_cast<std::size_t>(chunkIdx)].exchange(
            static_cast<uint8_t>(ChunkState::Ready),
            std::memory_order_release);
    if (prev != static_cast<uint8_t>(ChunkState::Ready)) {
        m_readyChunkCount.fetch_add(1, std::memory_order_release);
    }

    // Release seam overhangs that will never be needed again (both chunks on
    // a shared boundary are now Ready).
    if (chunkIdx > 0 && chunkState(chunkIdx - 1) == ChunkState::Ready) {
        auto& prevSeam = m_seams[static_cast<std::size_t>(chunkIdx - 1)];
        prevSeam.hasRight = false;
        prevSeam.rightInterleaved.clear();
        prevSeam.rightInterleaved.shrink_to_fit();
        mySeam.hasLeft = false;
        mySeam.leftInterleaved.clear();
        mySeam.leftInterleaved.shrink_to_fit();
    }
    if (chunkIdx + 1 < m_numChunks && chunkState(chunkIdx + 1) == ChunkState::Ready) {
        auto& nextSeam = m_seams[static_cast<std::size_t>(chunkIdx + 1)];
        nextSeam.hasLeft = false;
        nextSeam.leftInterleaved.clear();
        nextSeam.leftInterleaved.shrink_to_fit();
        mySeam.hasRight = false;
        mySeam.rightInterleaved.clear();
        mySeam.rightInterleaved.shrink_to_fit();
    }
    return true;
}

} // namespace mixxx::groove::ai
