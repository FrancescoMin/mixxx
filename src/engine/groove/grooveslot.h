#pragma once

#include <QString>
#include <cstddef>
#include <vector>

#include "util/types.h"

namespace mixxx::groove {

constexpr int kNumGrooveSlots = 8;

/// Immutable stereo PCM drum loop held in session RAM.
/// Instances are published to the audio thread via atomic pointer swaps in
/// GrooveBank and retired/deleted exclusively on non-RT threads.
struct GrooveSlot {
    QString name;
    QString sourceFilePath;
    std::vector<CSAMPLE> pcmStereo; // interleaved L,R resampled to engine sampleRate
    double sampleRate = 0.0;
    double bpm = 0.0;
    double numBeats = 4.0; // e.g. 4, 8, 16 (1, 2, 4 bars)
    bool isCaptured = false;

    std::size_t numFrames() const noexcept {
        return pcmStereo.size() / 2;
    }

    bool isValid() const noexcept {
        return numFrames() > 0 && sampleRate > 0.0 && numBeats > 0.0;
    }
};

} // namespace mixxx::groove
