#include "engine/groove/grooveloopplayer.h"

#include <cmath>

#include "util/sample.h"

namespace mixxx::groove {

double GrooveLoopPlayer::positiveMod(double value, double modulus) noexcept {
    if (modulus <= 0.0) {
        return 0.0;
    }
    double r = std::fmod(value, modulus);
    if (r < 0.0) {
        r += modulus;
    }
    // Guard against floating-point rounding producing r == modulus
    if (r >= modulus) {
        r = 0.0;
    }
    return r;
}

void GrooveLoopPlayer::render(const GrooveSlot& slot,
        double beatPosStart,
        double dBeatPerFrame,
        double rateMult,
        CSAMPLE* pOutStereo,
        std::size_t numFrames) noexcept {
    if (!slot.isValid() || pOutStereo == nullptr || numFrames == 0) {
        if (pOutStereo != nullptr && numFrames > 0) {
            SampleUtil::clear(pOutStereo, numFrames * 2);
        }
        return;
    }

    const std::size_t slotFrames = slot.numFrames();
    const double loopBeats = slot.numBeats;
    const double framesPerBeat = static_cast<double>(slotFrames) / loopBeats;
    const CSAMPLE* pSrc = slot.pcmStereo.data();

    const double effectiveRateMult = (rateMult > 0.0) ? rateMult : 1.0;

    for (std::size_t f = 0; f < numFrames; ++f) {
        const double beatPos = (beatPosStart + static_cast<double>(f) * dBeatPerFrame) *
                effectiveRateMult;
        const double loopPosBeats = positiveMod(beatPos, loopBeats);
        const double frameFloat = loopPosBeats * framesPerBeat;

        auto idx0 = static_cast<std::size_t>(frameFloat);
        if (idx0 >= slotFrames) {
            idx0 = slotFrames - 1;
        }
        const std::size_t idx1 = (idx0 + 1 < slotFrames) ? (idx0 + 1) : 0;
        const auto frac = static_cast<CSAMPLE>(frameFloat - static_cast<double>(idx0));
        const CSAMPLE oneMinusFrac = 1.0f - frac;

        const std::size_t s0 = idx0 * 2;
        const std::size_t s1 = idx1 * 2;
        pOutStereo[f * 2] = pSrc[s0] * oneMinusFrac + pSrc[s1] * frac;
        pOutStereo[f * 2 + 1] = pSrc[s0 + 1] * oneMinusFrac + pSrc[s1 + 1] * frac;
    }
}

} // namespace mixxx::groove
