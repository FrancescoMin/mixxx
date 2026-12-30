#pragma once

#include <cstddef>

#include "engine/groove/grooveslot.h"
#include "util/types.h"

namespace mixxx::groove {

/// Pure real-time, lock-free stereo loop renderer phase-locked to the deck's
/// continuous beat position (beat_pos mod loop_beats).
///
/// Zero allocations, zero locks, safe for pitch bend, scratch, reverse,
/// Hot Cue jumps, and half/double-time multipliers (0.5x, 1.0x, 2.0x).
class GrooveLoopPlayer {
  public:
    GrooveLoopPlayer() = default;

    /// Render `numFrames` stereo frames into `pOutStereo` (2 * numFrames samples).
    /// `beatPosStart` is the deck's continuous beat position at frame 0.
    /// `dBeatPerFrame` is the beat increment per output frame (may be negative
    /// during reverse/scratch or 0 when paused).
    /// `rateMult` is typically 0.5, 1.0, or 2.0.
    static void render(const GrooveSlot& slot,
            double beatPosStart,
            double dBeatPerFrame,
            double rateMult,
            CSAMPLE* pOutStereo,
            std::size_t numFrames) noexcept;

    /// Mathematical positive modulo in [0, modulus), safe for negative values.
    static double positiveMod(double value, double modulus) noexcept;
};

} // namespace mixxx::groove
