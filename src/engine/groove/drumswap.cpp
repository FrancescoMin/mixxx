#include "engine/groove/drumswap.h"

#include <QMutexLocker>
#include <QObject>
#include <algorithm>
#include <cmath>
#include <iterator>

#include "control/controlobject.h"
#include "control/controlpotmeter.h"
#include "control/controlpushbutton.h"
#include "util/sample.h"

namespace mixxx::groove {

namespace {

constexpr std::size_t kInitialWetBufferSamples = 8192 * 2; // 8192 stereo frames

} // namespace

bool BeatGridSnapshot::frameToBeatPos(double framePos, double* pOutBeatPos) const noexcept {
    if (pOutBeatPos == nullptr) {
        return false;
    }
    if (isConstantTempo) {
        if (beatLengthFrames <= 0.0) {
            return false;
        }
        *pOutBeatPos = (framePos - firstBeatFrame) / beatLengthFrames;
        return true;
    }
    if (!pBeats) {
        return false;
    }
    const auto pos = mixxx::audio::FramePos(framePos);
    auto it = pBeats->iteratorFrom(pos);
    if (it == pBeats->cbegin() || it == pBeats->cend()) {
        return false;
    }
    if (*it > pos) {
        --it;
    }
    const double beatLen = it.beatLengthFrames();
    if (beatLen <= 0.0) {
        return false;
    }
    const int beatIdx = it - pBeats->cfirstmarker();
    const double frac = (pos - *it) / beatLen;
    *pOutBeatPos = static_cast<double>(beatIdx) + frac;
    return true;
}

DrumSwap::DrumSwap(const QString& grooveGroup, double initialSampleRate)
        : m_wetBuffer(kInitialWetBufferSamples),
          m_drumFxBus(initialSampleRate) {
    const double allocSr = std::max(48000.0, std::clamp(initialSampleRate, 44100.0, 192000.0));
    m_captureCapacityFrames = static_cast<std::size_t>(
            std::ceil(kMaxCaptureDurationSeconds * allocSr));
    for (auto& buf : m_captureBuffers) {
        buf.pcmStereo.assign(m_captureCapacityFrames * 2, 0.0f);
        buf.state.store(static_cast<uint8_t>(CaptureBufferState::Free),
                std::memory_order_relaxed);
    }

    // Drum Swap controls (Step 1)
    m_pDrumSwapEnabled = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("drum_swap_enabled")));
    m_pDrumSwapEnabled->setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_pDrumSwapEnabled->set(0.0);

    m_pDrumSwapSlot = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_swap_slot")));
    m_pDrumSwapSlot->set(0.0);

    m_pDrumSwapGain = std::make_unique<ControlPotmeter>(
            ConfigKey(grooveGroup, QStringLiteral("drum_swap_gain")),
            0.0,
            2.0);
    m_pDrumSwapGain->set(1.0);
    m_pDrumSwapGain->setDefaultValue(1.0);

    m_pDrumSwapRateMult = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_swap_rate_mult")));
    m_pDrumSwapRateMult->set(1.0);

    m_pDrumSwapArmed = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_swap_armed")));
    m_pDrumSwapArmed->setReadOnly();
    m_pDrumSwapArmed->forceSet(0.0);

    m_pDrumSwapSlotLoaded = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_swap_slot_loaded")));
    m_pDrumSwapSlotLoaded->setReadOnly();
    m_pDrumSwapSlotLoaded->forceSet(0.0);

    // Drum Capture controls (Step 2)
    m_pDrumCaptureBars = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_capture_bars")));
    m_pDrumCaptureBars->set(4.0);

    m_pDrumCaptureTrigger = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("drum_capture_trigger")));
    m_pDrumCaptureTrigger->setButtonMode(mixxx::control::ButtonMode::Trigger);
    m_pDrumCaptureTrigger->set(0.0);
    QObject::connect(m_pDrumCaptureTrigger.get(),
            &ControlObject::valueChanged,
            [this](double value) {
                if (value > 0.5) {
                    m_captureTriggerPending.store(true, std::memory_order_release);
                }
            });

    m_pDrumCaptureTargetDisplay = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_capture_target_display")));
    m_pDrumCaptureTargetDisplay->setReadOnly();
    m_pDrumCaptureTargetDisplay->forceSet(1.0);

    m_pDrumCaptureTargetSlot = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_capture_target_slot")));
    m_pDrumCaptureTargetSlot->set(0.0);

    m_captureTargetDisplayConn = QObject::connect(m_pDrumCaptureTargetSlot.get(),
            &ControlObject::valueChanged,
            [this](double value) {
                const int slot = std::clamp(
                        static_cast<int>(std::lround(value)),
                        0,
                        kNumGrooveSlots - 1);
                if (m_pDrumCaptureTargetDisplay) {
                    m_pDrumCaptureTargetDisplay->forceSet(static_cast<double>(slot + 1));
                }
            });

    m_pDrumCaptureActive = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_capture_active")));
    m_pDrumCaptureActive->setReadOnly();
    m_pDrumCaptureActive->forceSet(0.0);

    // DrumFXBus controls (Step 2)
    m_pDrumRollEnabled = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("drum_roll_enabled")));
    m_pDrumRollEnabled->setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_pDrumRollEnabled->set(0.0);

    m_pDrumRollSize = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_roll_size")));
    m_pDrumRollSize->set(0.25);

    m_pDrumTransEnabled = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("drum_trans_enabled")));
    m_pDrumTransEnabled->setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_pDrumTransEnabled->set(0.0);

    m_pDrumTransSize = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_trans_size")));
    m_pDrumTransSize->set(0.25);

    m_pDrumTransDuty = std::make_unique<ControlPotmeter>(
            ConfigKey(grooveGroup, QStringLiteral("drum_trans_duty")),
            0.1,
            0.9);
    m_pDrumTransDuty->set(0.5);
    m_pDrumTransDuty->setDefaultValue(0.5);

    m_pDrumReleaseEnabled = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("drum_release_enabled")));
    m_pDrumReleaseEnabled->setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_pDrumReleaseEnabled->set(0.0);

    m_pDrumReleaseMode = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_release_mode")));
    m_pDrumReleaseMode->set(0.0);
}

DrumSwap::~DrumSwap() {
    QObject::disconnect(m_captureTargetDisplayConn);
    QMutexLocker locker(&m_beatNonRtMutex);
    const BeatGridSnapshot* p = m_pBeatGrid.exchange(nullptr, std::memory_order_acq_rel);
    delete p;
    for (const auto& r : m_retiredBeatGrids) {
        delete r.ptr;
    }
    m_retiredBeatGrids.clear();
}

void DrumSwap::updateBeatGrid(mixxx::BeatsPointer pBeats) {
    std::unique_ptr<BeatGridSnapshot> pSnap;
    if (pBeats) {
        pSnap = std::make_unique<BeatGridSnapshot>();
        if (pBeats->hasConstantTempo()) {
            const mixxx::Bpm bpm = pBeats->getLastMarkerBpm();
            const double sr = pBeats->getSampleRate().toDouble();
            if (bpm.isValid() && bpm.value() > 0.0 && sr > 0.0) {
                pSnap->isConstantTempo = true;
                pSnap->firstBeatFrame = pBeats->getLastMarkerPosition().value();
                pSnap->beatLengthFrames = (sr * 60.0) / bpm.value();
            } else {
                pSnap.reset();
            }
        } else {
            pSnap->isConstantTempo = false;
            pSnap->pBeats = std::move(pBeats);
        }
    }

    QMutexLocker locker(&m_beatNonRtMutex);
    const BeatGridSnapshot* pNew = pSnap.release();
    const BeatGridSnapshot* pOld = m_pBeatGrid.exchange(pNew, std::memory_order_acq_rel);
    if (pOld != nullptr) {
        const uint64_t epoch = m_beatEpoch.load(std::memory_order_acquire);
        m_retiredBeatGrids.push_back(RetiredBeatGrid{pOld, epoch});
    }

    const uint64_t nowEpoch = m_beatEpoch.load(std::memory_order_acquire);
    auto it = m_retiredBeatGrids.begin();
    while (it != m_retiredBeatGrids.end()) {
        const bool wasIdle = (it->retiredAtEpoch & 1ULL) == 0ULL;
        const bool safeToFree = wasIdle
                ? (nowEpoch == it->retiredAtEpoch || nowEpoch > it->retiredAtEpoch + 1ULL)
                : (nowEpoch > it->retiredAtEpoch);
        if (safeToFree) {
            delete it->ptr;
            it = m_retiredBeatGrids.erase(it);
        } else {
            ++it;
        }
    }
}

int DrumSwap::publishPendingCaptures() {
    if (!m_hasPendingCapture.exchange(false, std::memory_order_acq_rel)) {
        return 0;
    }

    GrooveBank* pBank = m_pBank.load(std::memory_order_acquire);
    int publishedCount = 0;

    for (auto& buf : m_captureBuffers) {
        if (buf.state.load(std::memory_order_acquire) !=
                static_cast<uint8_t>(CaptureBufferState::Ready)) {
            continue;
        }

        std::unique_ptr<GrooveSlot> pSlot;
        const int targetSlot = buf.targetSlot;
        if (pBank != nullptr && buf.frameCount > 0 && buf.sampleRate > 0.0 && buf.numBeats > 0.0) {
            pSlot = std::make_unique<GrooveSlot>();
            pSlot->name = QStringLiteral("Capture Slot %1 (%2 bar)")
                                  .arg(targetSlot + 1)
                                  .arg(buf.bars);
            pSlot->sampleRate = buf.sampleRate;
            pSlot->bpm = buf.bpm;
            pSlot->numBeats = buf.numBeats;
            pSlot->isCaptured = true;
            const std::size_t sampleCount = std::min(
                    buf.frameCount * 2, buf.pcmStereo.size());
            pSlot->pcmStereo.assign(
                    buf.pcmStereo.begin(),
                    buf.pcmStereo.begin() + static_cast<std::ptrdiff_t>(sampleCount));
        }

        // Release staging buffer back to RT thread before bank publication.
        buf.state.store(static_cast<uint8_t>(CaptureBufferState::Free),
                std::memory_order_release);

        if (pBank != nullptr && pSlot && pSlot->isValid()) {
            pBank->setSlot(targetSlot, std::move(pSlot));
            ++publishedCount;
        }
    }

    return publishedCount;
}

bool DrumSwap::isSwapEnabled() const noexcept {
    return m_pDrumSwapEnabled && m_pDrumSwapEnabled->toBool();
}

bool DrumSwap::isSwapArmed() const noexcept {
    return m_pDrumSwapArmed && m_pDrumSwapArmed->toBool();
}

double DrumSwap::sanitizeRateMultiplier(double raw) noexcept {
    if (raw < 0.75) {
        return 0.5;
    }
    if (raw > 1.5) {
        return 2.0;
    }
    return 1.0;
}

int DrumSwap::sanitizeCaptureBars(double raw) noexcept {
    if (raw < 1.5) {
        return 1;
    }
    if (raw < 3.0) {
        return 2;
    }
    return 4;
}

bool DrumSwap::findDownbeatCrossingFrame(double beatPosStart,
        double dBeatPerFrame,
        std::size_t numFrames,
        std::size_t* pOutTriggerFrame) noexcept {
    if (numFrames == 0 || std::abs(dBeatPerFrame) < 1e-12) {
        return false;
    }
    const double barLen = static_cast<double>(kBeatsPerBar);
    const double beatPosEnd = beatPosStart + dBeatPerFrame * static_cast<double>(numFrames);

    // Check if we are already right on a downbeat at frame 0 (within 0.5 frame)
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

    // Forward playback crosses (startBar + 1) * barLen; reverse crosses startBar * barLen.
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

void DrumSwap::updateArmedControl(bool armed) noexcept {
    if (armed != m_lastArmedReported) {
        m_lastArmedReported = armed;
        m_pDrumSwapArmed->forceSet(armed ? 1.0 : 0.0);
    }
}

void DrumSwap::updateSlotLoadedControl(bool loaded) noexcept {
    if (loaded != m_lastSlotLoadedReported) {
        m_lastSlotLoadedReported = loaded;
        m_pDrumSwapSlotLoaded->forceSet(loaded ? 1.0 : 0.0);
    }
}

void DrumSwap::updateCaptureActiveControl(bool active) noexcept {
    if (active != m_lastCaptureActiveReported) {
        m_lastCaptureActiveReported = active;
        m_pDrumCaptureActive->forceSet(active ? 1.0 : 0.0);
    }
}

void DrumSwap::finalizeCaptureBuffer(double sr, double effectiveBpm) noexcept {
    auto& buf = m_captureBuffers[static_cast<std::size_t>(m_captureWriteBufIdx)];
    const bool hitTarget = (m_capturedBeats + 1e-6 >= m_captureTargetBeats);
    const double actualBeats = hitTarget ? m_captureTargetBeats : m_capturedBeats;

    if (m_captureWriteFrame > 0 && actualBeats > 0.0 && sr > 0.0) {
        buf.frameCount = m_captureWriteFrame;
        buf.sampleRate = sr;
        buf.numBeats = actualBeats;
        buf.bpm = (actualBeats * sr * 60.0) / static_cast<double>(m_captureWriteFrame);
        if (buf.bpm <= 0.0) {
            buf.bpm = effectiveBpm;
        }
        buf.targetSlot = m_captureTargetSlot;
        buf.bars = m_captureBars;

        buf.state.store(static_cast<uint8_t>(CaptureBufferState::Ready),
                std::memory_order_release);
        m_hasPendingCapture.store(true, std::memory_order_release);
        m_captureWriteBufIdx = 1 - m_captureWriteBufIdx;
    }

    m_captureState = CaptureState::Idle;
    m_captureWriteFrame = 0;
    m_capturedBeats = 0.0;
    updateCaptureActiveControl(false);
}

void DrumSwap::processCapture(const CSAMPLE* pDryDrumsStereo,
        std::size_t numFrames,
        double beatPosStart,
        double dBeatPerFrame,
        bool hasValidBeatGrid,
        const GrooveProcessContext& ctx) noexcept {
    bool triggered = m_captureTriggerPending.exchange(false, std::memory_order_acq_rel);
    if (m_pDrumCaptureTrigger->toBool()) {
        triggered = true;
        m_pDrumCaptureTrigger->forceSet(0.0);
    }

    const double sr = (ctx.engineSampleRate > 0.0) ? ctx.engineSampleRate : 44100.0;
    const double effectiveBpm = (ctx.localBpm > 0.0) ? ctx.localBpm : 128.0;

    if (triggered) {
        if (m_captureState != CaptureState::Idle) {
            // Re-trigger while active/armed cancels capture cleanly.
            m_captureState = CaptureState::Idle;
            m_captureWriteFrame = 0;
            m_capturedBeats = 0.0;
            updateCaptureActiveControl(false);
            return;
        }

        // Acquire a Free staging buffer without blocking.
        int chosenIdx = m_captureWriteBufIdx;
        if (m_captureBuffers[static_cast<std::size_t>(chosenIdx)].state.load(
                    std::memory_order_acquire) !=
                static_cast<uint8_t>(CaptureBufferState::Free)) {
            const int altIdx = 1 - chosenIdx;
            if (m_captureBuffers[static_cast<std::size_t>(altIdx)].state.load(
                        std::memory_order_acquire) !=
                    static_cast<uint8_t>(CaptureBufferState::Free)) {
                // Both staging buffers still waiting for non-RT drain; skip without blocking.
                return;
            }
            chosenIdx = altIdx;
        }
        m_captureWriteBufIdx = chosenIdx;
        m_captureBars = sanitizeCaptureBars(m_pDrumCaptureBars->get());
        m_captureTargetBeats = static_cast<double>(m_captureBars * kBeatsPerBar);
        m_captureTargetSlot = std::clamp(
                static_cast<int>(std::lround(m_pDrumCaptureTargetSlot->get())),
                0,
                kNumGrooveSlots - 1);
        m_captureWriteFrame = 0;
        m_capturedBeats = 0.0;

        const bool canWaitForDownbeat = ctx.quantizeEnabled && !ctx.isPaused &&
                hasValidBeatGrid && dBeatPerFrame > 1e-12;
        if (canWaitForDownbeat) {
            m_captureState = CaptureState::Armed;
        } else {
            m_captureState = CaptureState::Capturing;
        }
        updateCaptureActiveControl(true);
    }

    if (m_captureState == CaptureState::Idle) {
        return;
    }

    // Abort cleanly on seek or reverse playback during capture so we never publish
    // a non-contiguous loop.
    if (ctx.didSeek || dBeatPerFrame < -1e-12) {
        m_captureState = CaptureState::Idle;
        m_captureWriteFrame = 0;
        m_capturedBeats = 0.0;
        updateCaptureActiveControl(false);
        return;
    }

    // Hold state while paused without recording silence.
    if (ctx.isPaused || dBeatPerFrame <= 1e-12) {
        return;
    }

    std::size_t startFrame = 0;
    if (m_captureState == CaptureState::Armed) {
        if (!ctx.quantizeEnabled || !hasValidBeatGrid) {
            m_captureState = CaptureState::Capturing;
            startFrame = 0;
        } else if (findDownbeatCrossingFrame(
                           beatPosStart, dBeatPerFrame, numFrames, &startFrame)) {
            m_captureState = CaptureState::Capturing;
        } else {
            return;
        }
    }

    auto& buf = m_captureBuffers[static_cast<std::size_t>(m_captureWriteBufIdx)];
    CSAMPLE* pDst = buf.pcmStereo.data();

    for (std::size_t f = startFrame; f < numFrames; ++f) {
        if (m_captureWriteFrame >= m_captureCapacityFrames) {
            finalizeCaptureBuffer(sr, effectiveBpm);
            return;
        }

        const std::size_t dstIdx = m_captureWriteFrame * 2;
        pDst[dstIdx] = pDryDrumsStereo[f * 2];
        pDst[dstIdx + 1] = pDryDrumsStereo[f * 2 + 1];
        ++m_captureWriteFrame;
        m_capturedBeats += dBeatPerFrame;

        // Finish sample-accurately within 0.5 frame of the target beat boundary.
        if (m_capturedBeats + dBeatPerFrame * 0.5 >= m_captureTargetBeats) {
            finalizeCaptureBuffer(sr, effectiveBpm);
            return;
        }
    }
}

void DrumSwap::processNoStems() noexcept {
    const bool enabled = m_pDrumSwapEnabled->toBool();
    const int reqSlot = std::clamp(
            static_cast<int>(std::lround(m_pDrumSwapSlot->get())),
            0,
            kNumGrooveSlots - 1);

    GrooveBank* pBank = m_pBank.load(std::memory_order_acquire);
    const bool slotLoaded = (pBank != nullptr) && pBank->isSlotLoaded(reqSlot);
    updateSlotLoadedControl(slotLoaded);

    m_xfadeAlpha = 0.0f;
    m_state = enabled ? SwapState::Armed : SwapState::Off;
    updateArmedControl(enabled);

    // Abort any active capture and reset post-Swap FX tails cleanly.
    if (m_pDrumCaptureTrigger->toBool()) {
        m_pDrumCaptureTrigger->forceSet(0.0);
    }
    m_captureTriggerPending.store(false, std::memory_order_relaxed);
    m_captureState = CaptureState::Idle;
    m_captureWriteFrame = 0;
    m_capturedBeats = 0.0;
    updateCaptureActiveControl(false);
    m_drumFxBus.reset();
}

void DrumSwap::processDrums(CSAMPLE* pDrumsStereo,
        std::size_t numFrames,
        const GrooveProcessContext& ctx) noexcept {
    if (pDrumsStereo == nullptr || numFrames == 0) {
        return;
    }

    const bool enabled = m_pDrumSwapEnabled->toBool();
    const int reqSlot = std::clamp(
            static_cast<int>(std::lround(m_pDrumSwapSlot->get())),
            0,
            kNumGrooveSlots - 1);
    const auto targetGain = static_cast<CSAMPLE_GAIN>(
            std::clamp(m_pDrumSwapGain->get(), 0.0, 2.0));
    const double rateMult = sanitizeRateMultiplier(m_pDrumSwapRateMult->get());

    GrooveBank* pBank = m_pBank.load(std::memory_order_acquire);

    // Enter lock-free read epochs (audio thread never acquires any mutex).
    if (pBank != nullptr) {
        pBank->enterAudioRead();
    }
    m_beatEpoch.fetch_add(1, std::memory_order_acq_rel);

    const BeatGridSnapshot* pGrid = m_pBeatGrid.load(std::memory_order_acquire);
    const double sr = (ctx.engineSampleRate > 0.0) ? ctx.engineSampleRate : 44100.0;
    const double effectiveBpm = (ctx.localBpm > 0.0) ? ctx.localBpm : 128.0;

    // Compute continuous beat position across this audio callback.
    double beatPosStart = m_fallbackBeatPos;
    double dBeatPerFrame = (ctx.actualSpeed / sr) * (effectiveBpm / 60.0);
    bool hasValidBeatGrid = false;

    if (pGrid != nullptr) {
        double beatPosEnd = 0.0;
        if (pGrid->frameToBeatPos(ctx.playPosEndFrames, &beatPosEnd)) {
            hasValidBeatGrid = true;
            double gridStart = 0.0;
            const double expectedBeats = dBeatPerFrame * static_cast<double>(numFrames);
            const double maxContinuousDelta = std::max(0.5, std::abs(expectedBeats) * 4.0);
            if (!ctx.didSeek &&
                    pGrid->frameToBeatPos(ctx.playPosStartFrames, &gridStart) &&
                    std::abs(beatPosEnd - gridStart) <= maxContinuousDelta) {
                beatPosStart = gridStart;
                dBeatPerFrame = (beatPosEnd - gridStart) / static_cast<double>(numFrames);
            } else {
                // Seek, Hot Cue jump, or loop wrap: lock immediately to destination beat phase.
                beatPosStart = beatPosEnd - expectedBeats;
            }
            m_fallbackBeatPos = beatPosEnd;
        }
    }
    if (!hasValidBeatGrid) {
        m_fallbackBeatPos += dBeatPerFrame * static_cast<double>(numFrames);
    }

    // 1. Pre-Swap: Drum Capture from unmodified dry Drums stem.
    processCapture(pDrumsStereo, numFrames, beatPosStart, dBeatPerFrame, hasValidBeatGrid, ctx);

    // 2. Drum Swap (M1): GrooveLoopPlayer + 8 ms sample-accurate crossfade.
    if (pBank == nullptr) {
        m_xfadeAlpha = 0.0f;
        m_state = enabled ? SwapState::Armed : SwapState::Off;
        updateSlotLoadedControl(false);
        updateArmedControl(enabled);
    } else {
        const GrooveSlot* pReqSlot = pBank->getSlotForAudio(reqSlot);
        const bool reqSlotLoaded = (pReqSlot != nullptr && pReqSlot->isValid());
        updateSlotLoadedControl(reqSlotLoaded);

        std::size_t triggerFrame = 0;
        const bool canWaitForDownbeat =
                ctx.quantizeEnabled && !ctx.isPaused && hasValidBeatGrid &&
                std::abs(dBeatPerFrame) > 1e-12;

        if (enabled && reqSlotLoaded) {
            if (m_state == SwapState::Off || m_state == SwapState::CrossfadingOut) {
                if (canWaitForDownbeat) {
                    if (findDownbeatCrossingFrame(
                                beatPosStart, dBeatPerFrame, numFrames, &triggerFrame)) {
                        m_state = SwapState::Active;
                        m_activeSlotIndex = reqSlot;
                    } else {
                        m_state = SwapState::Armed;
                    }
                } else {
                    m_state = SwapState::Active;
                    m_activeSlotIndex = reqSlot;
                    triggerFrame = 0;
                }
            } else if (m_state == SwapState::Armed) {
                if (!canWaitForDownbeat) {
                    m_state = SwapState::Active;
                    m_activeSlotIndex = reqSlot;
                    triggerFrame = 0;
                } else if (findDownbeatCrossingFrame(
                                   beatPosStart, dBeatPerFrame, numFrames, &triggerFrame)) {
                    m_state = SwapState::Active;
                    m_activeSlotIndex = reqSlot;
                }
            } else if (m_state == SwapState::Active) {
                m_activeSlotIndex = reqSlot;
            }
        } else if (enabled && !reqSlotLoaded) {
            // Requested slot is empty: fade out if currently active, stay Armed until loaded.
            if (m_xfadeAlpha > 0.0f) {
                m_state = SwapState::CrossfadingOut;
            } else {
                m_state = SwapState::Armed;
            }
        } else {
            // Disabled: fade out smoothly if wet signal is audible.
            if (m_xfadeAlpha > 0.0f) {
                m_state = SwapState::CrossfadingOut;
            } else {
                m_state = SwapState::Off;
            }
        }

        updateArmedControl(m_state == SwapState::Armed || (enabled && !reqSlotLoaded));

        const bool needWet = (m_state == SwapState::Active ||
                m_state == SwapState::CrossfadingOut || m_xfadeAlpha > 0.0f);

        if (needWet) {
            const GrooveSlot* pRenderSlot = pBank->getSlotForAudio(m_activeSlotIndex);
            if (pRenderSlot != nullptr && pRenderSlot->isValid()) {
                const std::size_t stereoSamples = numFrames * 2;
                if (static_cast<std::size_t>(m_wetBuffer.size()) < stereoSamples) {
                    // Only happens if host buffer size exceeds kInitialWetBufferSamples (8192 frames).
                    m_wetBuffer = mixxx::SampleBuffer(stereoSamples);
                }

                GrooveLoopPlayer::render(*pRenderSlot,
                        beatPosStart,
                        dBeatPerFrame,
                        rateMult,
                        m_wetBuffer.data(),
                        numFrames);

                const float xfadeFrames = std::max(
                        1.0f, static_cast<float>(std::round(kCrossfadeDurationSeconds * sr)));
                const CSAMPLE_GAIN xfadeStep = 1.0f / xfadeFrames;
                const CSAMPLE_GAIN gainStep =
                        (targetGain - m_lastSwapGain) / static_cast<CSAMPLE_GAIN>(numFrames);

                CSAMPLE* pWet = m_wetBuffer.data();
                CSAMPLE_GAIN curGain = m_lastSwapGain;

                for (std::size_t f = 0; f < numFrames; ++f) {
                    const bool wantWetThisFrame =
                            (m_state == SwapState::Active) && (f >= triggerFrame);
                    if (wantWetThisFrame) {
                        m_xfadeAlpha = std::min(1.0f, m_xfadeAlpha + xfadeStep);
                    } else {
                        m_xfadeAlpha = std::max(0.0f, m_xfadeAlpha - xfadeStep);
                    }

                    const CSAMPLE_GAIN dryMix = 1.0f - m_xfadeAlpha;
                    const CSAMPLE_GAIN wetMix = m_xfadeAlpha * curGain;

                    const std::size_t idx = f * 2;
                    pDrumsStereo[idx] = pDrumsStereo[idx] * dryMix + pWet[idx] * wetMix;
                    pDrumsStereo[idx + 1] = pDrumsStereo[idx + 1] * dryMix + pWet[idx + 1] * wetMix;

                    curGain += gainStep;
                }
                m_lastSwapGain = targetGain;

                if (m_state == SwapState::CrossfadingOut && m_xfadeAlpha <= 0.0f) {
                    m_xfadeAlpha = 0.0f;
                    m_state = enabled ? SwapState::Armed : SwapState::Off;
                }
            } else {
                // Render slot vanished mid-fade: snap dry cleanly.
                m_xfadeAlpha = 0.0f;
                m_state = enabled ? SwapState::Armed : SwapState::Off;
            }
        } else {
            m_lastSwapGain = targetGain;
        }
    }

    // 3. Post-Swap: DrumFXBus (Roll -> Trans -> Release) processes either original
    // Drums or the swapped loop seamlessly.
    DrumFXParams fxParams;
    fxParams.rollEnabled = m_pDrumRollEnabled->toBool();
    fxParams.rollSizeBeats = m_pDrumRollSize->get();
    fxParams.transEnabled = m_pDrumTransEnabled->toBool();
    fxParams.transSizeBeats = m_pDrumTransSize->get();
    fxParams.transDuty = m_pDrumTransDuty->get();
    fxParams.releaseEnabled = m_pDrumReleaseEnabled->toBool();
    fxParams.releaseMode = DrumFXBus::sanitizeReleaseMode(m_pDrumReleaseMode->get());
    fxParams.beatPosStart = beatPosStart;
    fxParams.dBeatPerFrame = dBeatPerFrame;
    fxParams.localBpm = effectiveBpm;
    fxParams.actualSpeed = ctx.actualSpeed;
    fxParams.sampleRate = sr;
    fxParams.quantizeEnabled = ctx.quantizeEnabled;
    fxParams.hasValidBeatGrid = hasValidBeatGrid;
    fxParams.isPaused = ctx.isPaused;

    m_drumFxBus.process(pDrumsStereo, numFrames, fxParams);

    // Leave lock-free read epochs.
    m_beatEpoch.fetch_add(1, std::memory_order_release);
    if (pBank != nullptr) {
        pBank->leaveAudioRead();
    }
}

} // namespace mixxx::groove
