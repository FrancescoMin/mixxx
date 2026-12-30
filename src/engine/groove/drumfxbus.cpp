#include "engine/groove/drumfxbus.h"

#include <algorithm>
#include <cmath>

#include "engine/groove/grooveloopplayer.h"

namespace mixxx::groove {

DrumFXBus::DrumFXBus(double maxSampleRate) {
    const double sr = std::clamp(maxSampleRate, 44100.0, 192000.0);
    const double allocSr = std::max(48000.0, sr);

    m_rollCapacityFrames = std::max<std::size_t>(
            1024, static_cast<std::size_t>(std::ceil(kRollRingDurationSeconds * allocSr)));
    m_releaseCapacityFrames = std::max<std::size_t>(
            1024, static_cast<std::size_t>(std::ceil(kReleaseRingDurationSeconds * allocSr)));
    m_echoCapacityFrames = std::max<std::size_t>(
            1024, static_cast<std::size_t>(std::ceil(kEchoDelayDurationSeconds * allocSr)));

    m_rollRing.assign(m_rollCapacityFrames * 2, 0.0f);
    m_releaseRing.assign(m_releaseCapacityFrames * 2, 0.0f);
    m_echoBuf.assign(m_echoCapacityFrames * 2, 0.0f);
}

void DrumFXBus::reset() noexcept {
    std::fill(m_rollRing.begin(), m_rollRing.end(), 0.0f);
    m_rollWritePos = 0;
    m_rollFilledFrames = 0;
    m_rollState = RollState::Off;
    m_rollFrozenEndPos = 0;
    m_rollStartPos = 0;
    m_rollLengthFrames = 1;
    m_rollReadOffset = 0;
    m_rollPreAvailable = 0;
    m_rollMixAlpha = 0.0f;

    m_transEnv = 1.0f;

    std::fill(m_releaseRing.begin(), m_releaseRing.end(), 0.0f);
    m_releaseWritePos = 0;

    std::fill(m_echoBuf.begin(), m_echoBuf.end(), 0.0f);
    m_echoWritePos = 0;
    m_echoDelayFrames = 1;

    m_releaseState = ReleaseState::Off;
    m_activeReleaseMode = 0;
    m_releaseDryGain = 1.0f;
    m_brakeReadPos = 0.0;
    m_brakeDurationFrames = 1.0;
    m_brakeElapsedFrames = 0.0;
    m_backspinReadPos = 0.0;
    m_backspinDurationFrames = 1.0;
    m_backspinElapsedFrames = 0.0;
}

double DrumFXBus::sanitizeRollSize(double raw) noexcept {
    static constexpr double kAllowed[] = {0.0625, 0.125, 0.25, 0.5, 1.0};
    double best = 0.25;
    double bestDiff = std::abs(raw - best);
    for (double c : kAllowed) {
        const double diff = std::abs(raw - c);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = c;
        }
    }
    return best;
}

double DrumFXBus::sanitizeTransSize(double raw) noexcept {
    static constexpr double kAllowed[] = {0.0625, 0.125, 0.25};
    double best = 0.25;
    double bestDiff = std::abs(raw - best);
    for (double c : kAllowed) {
        const double diff = std::abs(raw - c);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = c;
        }
    }
    return best;
}

double DrumFXBus::sanitizeTransDuty(double raw) noexcept {
    return std::clamp(raw, 0.1, 0.9);
}

int DrumFXBus::sanitizeReleaseMode(double raw) noexcept {
    const int mode = static_cast<int>(std::lround(raw));
    return std::clamp(mode, 0, 2);
}

CSAMPLE DrumFXBus::flushDenormal(CSAMPLE x) noexcept {
    return (std::abs(x) < 1e-15f) ? 0.0f : x;
}

double DrumFXBus::computeFramesPerBeat(const DrumFXParams& params) noexcept {
    const double sr = (params.sampleRate > 0.0) ? params.sampleRate : 44100.0;
    const double absDBeat = std::abs(params.dBeatPerFrame);
    if (absDBeat > 1e-9) {
        const double fpb = 1.0 / absDBeat;
        // Clamp to sensible musical range (~30 BPM .. ~300 BPM).
        return std::clamp(fpb, sr * 0.2, sr * 2.0);
    }
    const double bpm = std::clamp(params.localBpm > 0.0 ? params.localBpm : 128.0, 30.0, 300.0);
    const double speed = std::clamp(
            std::abs(params.actualSpeed) > 0.05 ? std::abs(params.actualSpeed) : 1.0,
            0.25,
            4.0);
    return (sr * 60.0) / (bpm * speed);
}

bool DrumFXBus::findDownbeatCrossingFrame(double beatPosStart,
        double dBeatPerFrame,
        std::size_t numFrames,
        std::size_t* pOutTriggerFrame) noexcept {
    if (numFrames == 0 || std::abs(dBeatPerFrame) < 1e-12) {
        return false;
    }
    const double barLen = static_cast<double>(kBeatsPerBar);
    const double beatPosEnd = beatPosStart + dBeatPerFrame * static_cast<double>(numFrames);

    const double barPhaseStart = GrooveLoopPlayer::positiveMod(beatPosStart, barLen);
    if (barPhaseStart <= std::abs(dBeatPerFrame) * 0.5) {
        if (pOutTriggerFrame != nullptr) {
            *pOutTriggerFrame = 0;
        }
        return true;
    }

    const double startBar = std::floor(beatPosStart / barLen);
    const double endBar = std::floor(beatPosEnd / barLen);
    if (startBar == endBar) {
        return false;
    }

    const double targetBeat = (dBeatPerFrame > 0.0)
            ? (startBar + 1.0) * barLen
            : startBar * barLen;
    const double framesToTarget = (targetBeat - beatPosStart) / dBeatPerFrame;
    const auto triggerFrame = static_cast<std::size_t>(
            std::clamp<double>(std::round(framesToTarget), 0.0, static_cast<double>(numFrames - 1)));
    if (pOutTriggerFrame != nullptr) {
        *pOutTriggerFrame = triggerFrame;
    }
    return true;
}

void DrumFXBus::readRingLinear(const std::vector<CSAMPLE>& ringStereo,
        std::size_t capacityFrames,
        double posFrames,
        CSAMPLE* pOutL,
        CSAMPLE* pOutR) noexcept {
    if (capacityFrames == 0) {
        *pOutL = 0.0f;
        *pOutR = 0.0f;
        return;
    }
    const double wrapped = GrooveLoopPlayer::positiveMod(
            posFrames, static_cast<double>(capacityFrames));
    auto idx0 = static_cast<std::size_t>(wrapped);
    if (idx0 >= capacityFrames) {
        idx0 = capacityFrames - 1;
    }
    const std::size_t idx1 = (idx0 + 1 < capacityFrames) ? (idx0 + 1) : 0;
    const auto frac = static_cast<CSAMPLE>(wrapped - static_cast<double>(idx0));
    const CSAMPLE oneMinusFrac = 1.0f - frac;

    const std::size_t s0 = idx0 * 2;
    const std::size_t s1 = idx1 * 2;
    *pOutL = ringStereo[s0] * oneMinusFrac + ringStereo[s1] * frac;
    *pOutR = ringStereo[s0 + 1] * oneMinusFrac + ringStereo[s1 + 1] * frac;
}

void DrumFXBus::process(CSAMPLE* pStereo,
        std::size_t numFrames,
        const DrumFXParams& params) noexcept {
    if (pStereo == nullptr || numFrames == 0) {
        return;
    }
    processRoll(pStereo, numFrames, params);
    processTrans(pStereo, numFrames, params);
    processRelease(pStereo, numFrames, params);
}

void DrumFXBus::processRoll(CSAMPLE* pStereo,
        std::size_t numFrames,
        const DrumFXParams& params) noexcept {
    const std::size_t cap = m_rollCapacityFrames;
    if (cap < 8) {
        return;
    }

    const double sr = (params.sampleRate > 0.0) ? params.sampleRate : 44100.0;
    const double rollSize = sanitizeRollSize(params.rollSizeBeats);
    const double framesPerBeat = computeFramesPerBeat(params);
    const std::size_t desiredLen = std::clamp<std::size_t>(
            static_cast<std::size_t>(std::llround(rollSize * framesPerBeat)),
            16,
            cap - 1);

    if (params.rollEnabled) {
        if (m_rollState == RollState::Off) {
            m_rollFrozenEndPos = m_rollWritePos;
            m_rollLengthFrames = desiredLen;
            m_rollStartPos = (m_rollFrozenEndPos + cap - m_rollLengthFrames) % cap;
            m_rollReadOffset = 0;
            m_rollPreAvailable = (m_rollFilledFrames > m_rollLengthFrames)
                    ? std::min(m_rollFilledFrames - m_rollLengthFrames, cap - m_rollLengthFrames)
                    : 0;
            m_rollMixAlpha = 0.0f;
            m_rollState = RollState::Active;
        } else {
            if (m_rollState == RollState::Exiting) {
                m_rollState = RollState::Active;
            }
            if (desiredLen != m_rollLengthFrames) {
                m_rollLengthFrames = desiredLen;
                m_rollStartPos = (m_rollFrozenEndPos + cap - m_rollLengthFrames) % cap;
                m_rollReadOffset %= m_rollLengthFrames;
                m_rollPreAvailable = (m_rollFilledFrames > m_rollLengthFrames)
                        ? std::min(m_rollFilledFrames - m_rollLengthFrames,
                                  cap - m_rollLengthFrames)
                        : 0;
            }
        }
    } else if (m_rollState == RollState::Active) {
        m_rollState = RollState::Exiting;
    }

    if (m_rollState == RollState::Off) {
        for (std::size_t f = 0; f < numFrames; ++f) {
            const std::size_t wIdx = m_rollWritePos * 2;
            m_rollRing[wIdx] = pStereo[f * 2];
            m_rollRing[wIdx + 1] = pStereo[f * 2 + 1];
            m_rollWritePos = (m_rollWritePos + 1 < cap) ? (m_rollWritePos + 1) : 0;
            if (m_rollFilledFrames < cap) {
                ++m_rollFilledFrames;
            }
        }
        return;
    }

    const std::size_t microFadeFrames = std::min<std::size_t>(
            static_cast<std::size_t>(std::max(1.0, std::round(kRollMicroFadeSeconds * sr))),
            m_rollLengthFrames / 4);
    const float entryStep = 1.0f /
            static_cast<float>(std::max(1.0, std::round(kRollMicroFadeSeconds * sr)));
    const float exitStep = 1.0f /
            static_cast<float>(std::max(1.0, std::round(kRollExitFadeSeconds * sr)));

    for (std::size_t f = 0; f < numFrames; ++f) {
        const CSAMPLE inL = pStereo[f * 2];
        const CSAMPLE inR = pStereo[f * 2 + 1];

        if (m_rollState == RollState::Off) {
            const std::size_t wIdx = m_rollWritePos * 2;
            m_rollRing[wIdx] = inL;
            m_rollRing[wIdx + 1] = inR;
            m_rollWritePos = (m_rollWritePos + 1 < cap) ? (m_rollWritePos + 1) : 0;
            if (m_rollFilledFrames < cap) {
                ++m_rollFilledFrames;
            }
            continue;
        }

        const std::size_t pos = (m_rollStartPos + m_rollReadOffset) % cap;
        CSAMPLE rollL = m_rollRing[pos * 2];
        CSAMPLE rollR = m_rollRing[pos * 2 + 1];

        // Micro-fade across the loop seam using pre-loop overlap frames so both
        // seam entry and wrap to offset 0 are C0 continuous without volume dips.
        if (microFadeFrames > 0 && m_rollReadOffset >= m_rollLengthFrames - microFadeFrames) {
            const std::size_t k = m_rollReadOffset - (m_rollLengthFrames - microFadeFrames);
            const float t = static_cast<float>(k + 1) / static_cast<float>(microFadeFrames + 1);
            if (m_rollPreAvailable >= microFadeFrames) {
                const std::size_t prePos = (m_rollStartPos + cap - microFadeFrames + k) % cap;
                rollL = rollL * (1.0f - t) + m_rollRing[prePos * 2] * t;
                rollR = rollR * (1.0f - t) + m_rollRing[prePos * 2 + 1] * t;
            } else {
                rollL *= (1.0f - t);
                rollR *= (1.0f - t);
            }
        }

        m_rollReadOffset = (m_rollReadOffset + 1 < m_rollLengthFrames)
                ? (m_rollReadOffset + 1)
                : 0;

        if (m_rollState == RollState::Active) {
            m_rollMixAlpha = std::min(1.0f, m_rollMixAlpha + entryStep);
        } else {
            m_rollMixAlpha = std::max(0.0f, m_rollMixAlpha - exitStep);
        }

        const float dryMix = 1.0f - m_rollMixAlpha;
        pStereo[f * 2] = inL * dryMix + rollL * m_rollMixAlpha;
        pStereo[f * 2 + 1] = inR * dryMix + rollR * m_rollMixAlpha;

        if (m_rollState == RollState::Exiting && m_rollMixAlpha <= 0.0f) {
            m_rollMixAlpha = 0.0f;
            m_rollState = RollState::Off;
        }
    }
}

void DrumFXBus::processTrans(CSAMPLE* pStereo,
        std::size_t numFrames,
        const DrumFXParams& params) noexcept {
    if (!params.transEnabled && m_transEnv >= 1.0f) {
        return;
    }

    const double sr = (params.sampleRate > 0.0) ? params.sampleRate : 44100.0;
    const double transSize = sanitizeTransSize(params.transSizeBeats);
    const double duty = sanitizeTransDuty(params.transDuty);
    const float envStep = 1.0f /
            static_cast<float>(std::max(1.0, std::round(kTransEnvSeconds * sr)));

    for (std::size_t f = 0; f < numFrames; ++f) {
        float target = 1.0f;
        if (params.transEnabled) {
            const double beatPos = params.beatPosStart +
                    static_cast<double>(f) * params.dBeatPerFrame;
            const double subPhase = GrooveLoopPlayer::positiveMod(beatPos / transSize, 1.0);
            target = (subPhase < duty) ? 1.0f : 0.0f;
        }

        if (m_transEnv < target) {
            m_transEnv = std::min(target, m_transEnv + envStep);
        } else if (m_transEnv > target) {
            m_transEnv = std::max(target, m_transEnv - envStep);
        }

        pStereo[f * 2] *= m_transEnv;
        pStereo[f * 2 + 1] *= m_transEnv;
    }
}

void DrumFXBus::processRelease(CSAMPLE* pStereo,
        std::size_t numFrames,
        const DrumFXParams& params) noexcept {
    const std::size_t releaseCap = m_releaseCapacityFrames;
    const std::size_t echoCap = m_echoCapacityFrames;
    if (releaseCap < 8 || echoCap < 8) {
        return;
    }

    const double sr = (params.sampleRate > 0.0) ? params.sampleRate : 44100.0;
    const double framesPerBeat = computeFramesPerBeat(params);
    const bool canWaitForDownbeat = params.quantizeEnabled && !params.isPaused &&
            params.hasValidBeatGrid && std::abs(params.dBeatPerFrame) > 1e-12;

    std::size_t returnTriggerFrame = 0;

    if (params.releaseEnabled) {
        if (m_releaseState != ReleaseState::Active) {
            m_releaseState = ReleaseState::Active;
            m_activeReleaseMode = sanitizeReleaseMode(params.releaseMode);

            // Echo delay time = 0.5 beat
            m_echoDelayFrames = std::clamp<std::size_t>(
                    static_cast<std::size_t>(std::llround(kEchoDelayBeats * framesPerBeat)),
                    1,
                    echoCap - 1);

            // Vinyl Brake: start at exact live write position, decelerate 1.0 -> 0.0
            m_brakeDurationFrames = std::max(1.0, kBrakeDurationBeats * framesPerBeat);
            m_brakeElapsedFrames = 0.0;
            m_brakeReadPos = static_cast<double>(m_releaseWritePos);

            // Backspin: start at most recent recorded frame, accelerate -1.5 -> -3.5
            m_backspinDurationFrames = std::max(1.0, kBackspinDurationBeats * framesPerBeat);
            m_backspinElapsedFrames = 0.0;
            m_backspinReadPos = static_cast<double>(
                    (m_releaseWritePos + releaseCap - 1) % releaseCap);
        }
    } else {
        if (m_releaseState == ReleaseState::Active) {
            if (canWaitForDownbeat) {
                if (findDownbeatCrossingFrame(params.beatPosStart,
                            params.dBeatPerFrame,
                            numFrames,
                            &returnTriggerFrame)) {
                    m_releaseState = ReleaseState::CrossfadingIn;
                } else {
                    m_releaseState = ReleaseState::ArmedReturn;
                }
            } else {
                m_releaseState = ReleaseState::CrossfadingIn;
                returnTriggerFrame = 0;
            }
        } else if (m_releaseState == ReleaseState::ArmedReturn) {
            if (!canWaitForDownbeat) {
                m_releaseState = ReleaseState::CrossfadingIn;
                returnTriggerFrame = 0;
            } else if (findDownbeatCrossingFrame(params.beatPosStart,
                               params.dBeatPerFrame,
                               numFrames,
                               &returnTriggerFrame)) {
                m_releaseState = ReleaseState::CrossfadingIn;
            }
        }
    }

    const float dryFadeOutStep = 1.0f /
            static_cast<float>(std::max(1.0, std::round(kReleaseDryFadeOutSeconds * sr)));
    const float dryFadeInStep = 1.0f /
            static_cast<float>(std::max(1.0, std::round(kReleaseDryFadeInSeconds * sr)));

    for (std::size_t f = 0; f < numFrames; ++f) {
        const CSAMPLE inL = pStereo[f * 2];
        const CSAMPLE inR = pStereo[f * 2 + 1];

        // Continuously record live post-Trans audio into the Release ring buffer
        // so Vinyl Brake decelerates real live drums and Backspin has fresh history.
        const std::size_t rWriteIdx = m_releaseWritePos * 2;
        m_releaseRing[rWriteIdx] = inL;
        m_releaseRing[rWriteIdx + 1] = inR;
        m_releaseWritePos = (m_releaseWritePos + 1 < releaseCap) ? (m_releaseWritePos + 1) : 0;

        if (m_releaseState == ReleaseState::Off) {
            const std::size_t eWriteIdx = m_echoWritePos * 2;
            m_echoBuf[eWriteIdx] = inL;
            m_echoBuf[eWriteIdx + 1] = inR;
            m_echoWritePos = (m_echoWritePos + 1 < echoCap) ? (m_echoWritePos + 1) : 0;
            m_releaseDryGain = 1.0f;
            continue;
        }

        const bool fadingIn =
                (m_releaseState == ReleaseState::CrossfadingIn) && (f >= returnTriggerFrame);
        if (fadingIn) {
            m_releaseDryGain = std::min(1.0f, m_releaseDryGain + dryFadeInStep);
        } else {
            m_releaseDryGain = std::max(0.0f, m_releaseDryGain - dryFadeOutStep);
        }
        const float wetMix = 1.0f - m_releaseDryGain;

        CSAMPLE wetL = 0.0f;
        CSAMPLE wetR = 0.0f;

        if (m_activeReleaseMode == static_cast<int>(DrumReleaseMode::Echo)) {
            const std::size_t readPos = (m_echoWritePos + echoCap - m_echoDelayFrames) % echoCap;
            const CSAMPLE delL = m_echoBuf[readPos * 2];
            const CSAMPLE delR = m_echoBuf[readPos * 2 + 1];
            const CSAMPLE fbL = flushDenormal(delL * kEchoFeedback);
            const CSAMPLE fbR = flushDenormal(delR * kEchoFeedback);

            const std::size_t eWriteIdx = m_echoWritePos * 2;
            if (fadingIn) {
                m_echoBuf[eWriteIdx] = inL * m_releaseDryGain + fbL * wetMix;
                m_echoBuf[eWriteIdx + 1] = inR * m_releaseDryGain + fbR * wetMix;
            } else {
                // Close live input over the 5 ms dry fade-out so only the echo tail recirculates.
                m_echoBuf[eWriteIdx] = inL * m_releaseDryGain + fbL;
                m_echoBuf[eWriteIdx + 1] = inR * m_releaseDryGain + fbR;
            }
            m_echoWritePos = (m_echoWritePos + 1 < echoCap) ? (m_echoWritePos + 1) : 0;

            wetL = fbL;
            wetR = fbR;
        } else {
            // Keep Echo delay buffer fresh even while using Brake/Backspin.
            const std::size_t eWriteIdx = m_echoWritePos * 2;
            m_echoBuf[eWriteIdx] = inL;
            m_echoBuf[eWriteIdx + 1] = inR;
            m_echoWritePos = (m_echoWritePos + 1 < echoCap) ? (m_echoWritePos + 1) : 0;

            if (m_activeReleaseMode == static_cast<int>(DrumReleaseMode::VinylBrake)) {
                if (m_brakeElapsedFrames < m_brakeDurationFrames) {
                    const double u = m_brakeElapsedFrames / m_brakeDurationFrames;
                    const double speed = std::max(0.0, 1.0 - u);
                    readRingLinear(m_releaseRing, releaseCap, m_brakeReadPos, &wetL, &wetR);
                    const float tailEnv = (u > 0.8)
                            ? static_cast<float>((1.0 - u) / 0.2)
                            : 1.0f;
                    wetL *= tailEnv;
                    wetR *= tailEnv;
                    m_brakeReadPos = GrooveLoopPlayer::positiveMod(
                            m_brakeReadPos + speed, static_cast<double>(releaseCap));
                    m_brakeElapsedFrames += 1.0;
                }
            } else {
                // Backspin (Mode 2)
                if (m_backspinElapsedFrames < m_backspinDurationFrames) {
                    const double u = m_backspinElapsedFrames / m_backspinDurationFrames;
                    const double speed = kBackspinStartSpeed +
                            (kBackspinEndSpeed - kBackspinStartSpeed) * u;
                    readRingLinear(m_releaseRing, releaseCap, m_backspinReadPos, &wetL, &wetR);
                    const float tailEnv = (u > 0.7)
                            ? static_cast<float>((1.0 - u) / 0.3)
                            : 1.0f;
                    wetL *= tailEnv;
                    wetR *= tailEnv;
                    m_backspinReadPos = GrooveLoopPlayer::positiveMod(
                            m_backspinReadPos - speed, static_cast<double>(releaseCap));
                    m_backspinElapsedFrames += 1.0;
                }
            }
        }

        pStereo[f * 2] = inL * m_releaseDryGain + wetL * wetMix;
        pStereo[f * 2 + 1] = inR * m_releaseDryGain + wetR * wetMix;

        if (fadingIn && m_releaseDryGain >= 1.0f) {
            m_releaseDryGain = 1.0f;
            m_releaseState = ReleaseState::Off;
        }
    }
}

} // namespace mixxx::groove
