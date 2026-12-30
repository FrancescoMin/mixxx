#include "engine/channels/enginedeck.h"

#include <QStringView>

#include "control/controlpushbutton.h"
#include "effects/effectsmanager.h"
#include "engine/controls/bpmcontrol.h"
#include "engine/effects/engineeffectsmanager.h"
#include "engine/effects/groupfeaturestate.h"
#include "engine/enginebuffer.h"
#include "engine/enginepregain.h"
#ifdef __STEM__
#include <algorithm>
#include <cmath>
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/ramstemtrackbuffer.h"
#include "engine/groove/groovebank.h"
#include "engine/groove/drumswap.h"
#endif
#include "moc_enginedeck.cpp"
#include "track/track.h"
#include "util/assert.h"
#include "util/sample.h"

EngineDeck::EngineDeck(
        const ChannelHandleAndGroup& handleGroup,
        UserSettingsPointer pConfig,
        EngineMixer* pMixingEngine,
        EffectsManager* pEffectsManager,
        EngineChannel::ChannelOrientation defaultOrientation,
        bool primaryDeck)
        : EngineChannel(handleGroup, defaultOrientation, pEffectsManager,
                  /*isTalkoverChannel*/ false,
                  primaryDeck),
          m_pConfig(pConfig),
#ifdef __STEM__
          m_stemClonedState(false),
          m_activeStemCount(0),
#endif
          m_pInputConfigured(new ControlObject(ConfigKey(getGroup(), "input_configured"))),
          m_pPassing(new ControlPushButton(ConfigKey(getGroup(), "passthrough"))) {
    m_pInputConfigured->setReadOnly();
    // Set up passthrough utilities and fields
    m_pPassing->setButtonMode(mixxx::control::ButtonMode::PowerWindow);
    m_bPassthroughIsActive = false;
    m_bPassthroughWasActive = false;

    // Ensure that input is configured before enabling passthrough
    m_pPassing->connectValueChangeRequest(
            this,
            &EngineDeck::slotPassthroughChangeRequest,
            Qt::DirectConnection);

    m_pPregain = new EnginePregain(getGroup());
    m_pBuffer = new EngineBuffer(getGroup(),
            pConfig,
            this,
            pMixingEngine,
#ifdef __STEM__
            primaryDeck ? mixxx::audio::ChannelCount::stem()
                        : mixxx::audio::ChannelCount::stereo()

#else
            mixxx::audio::ChannelCount::stereo()
#endif
    );

#ifdef __STEM__
    if (!primaryDeck) {
        return;
    }

    connect(m_pBuffer, &EngineBuffer::trackLoaded, this, &EngineDeck::slotTrackLoaded);
    connect(m_pBuffer,
            &EngineBuffer::trackBeatsUpdated,
            this,
            &EngineDeck::slotTrackBeatsUpdated);

    const double initialSampleRate = m_sampleRate.get();
    const QString grooveGroup = getGroupForGroove(getGroup());
    m_pDrumSwap = std::make_unique<mixxx::groove::DrumSwap>(
            grooveGroup,
            initialSampleRate > 0.0 ? initialSampleRate : 48000.0);
    m_grooveDrumsBuffer = mixxx::SampleBuffer(8192 * mixxx::kEngineChannelOutputCount);
    // Pre-allocate m_stemBuffer for up to 4 stereo stems (8 channels) so virtual
    // 4-channel AI mode and native .stem.mp4 never allocate on the audio thread.
    m_stemBuffer = mixxx::SampleBuffer(8192 * mixxx::audio::ChannelCount::stem());

    // Modulo B — [ChannelN_groove] AI Stem status & toggle controls
    m_pAiStemStatus = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_status")));
    m_pAiStemStatus->setReadOnly();
    m_pAiStemStatus->forceSet(0.0);

    m_pAiStemProgress = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_progress")));
    m_pAiStemProgress->setReadOnly();
    m_pAiStemProgress->forceSet(0.0);

    m_pAiStemProgressPct = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_progress_pct")));
    m_pAiStemProgressPct->setReadOnly();
    m_pAiStemProgressPct->forceSet(0.0);

    m_pAiStemChunkReady = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_chunk_ready")));
    m_pAiStemChunkReady->setReadOnly();
    m_pAiStemChunkReady->forceSet(0.0);

    m_pAiStemActive = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_active")));
    m_pAiStemActive->setReadOnly();
    m_pAiStemActive->forceSet(0.0);

    m_pDrumSwapDisplay = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("drum_swap_display")));
    m_pDrumSwapDisplay->setReadOnly();
    m_pDrumSwapDisplay->forceSet(0.0);

    m_pAiStemEnabled = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_enabled")));
    m_pAiStemEnabled->setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_pAiStemEnabled->set(1.0);
    connect(m_pAiStemEnabled.get(),
            &ControlObject::valueChanged,
            this,
            &EngineDeck::slotAiStemEnabledChanged,
            Qt::DirectConnection);

    m_pAiStemDiskCached = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_disk_cached")));
    m_pAiStemDiskCached->setReadOnly();
    m_pAiStemDiskCached->forceSet(0.0);

    m_pAiStemBadgeDisplay = std::make_unique<ControlObject>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_badge_display")));
    m_pAiStemBadgeDisplay->setReadOnly();
    m_pAiStemBadgeDisplay->forceSet(0.0);
    m_reportedAiStemBadgeDisplay = 0;

    m_pAiStemBadgeClick = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_badge_click")));
    m_pAiStemBadgeClick->setButtonMode(mixxx::control::ButtonMode::Trigger);
    connect(m_pAiStemBadgeClick.get(),
            &ControlObject::valueChanged,
            this,
            &EngineDeck::slotAiStemBadgeClicked,
            Qt::DirectConnection);

    m_pAiStemSavePermanent = std::make_unique<ControlPushButton>(
            ConfigKey(grooveGroup, QStringLiteral("ai_stem_save_permanent")));
    m_pAiStemSavePermanent->setButtonMode(mixxx::control::ButtonMode::Trigger);
    connect(m_pAiStemSavePermanent.get(),
            &ControlObject::valueChanged,
            this,
            &EngineDeck::slotAiStemSavePermanent,
            Qt::DirectConnection);

    m_pStemCount = std::make_unique<ControlObject>(ConfigKey(getGroup(), "stem_count"));
    m_pStemCount->setReadOnly();

    m_stemsGainCache.assign(mixxx::kMaxSupportedStems, CSAMPLE_GAIN_ONE);
    m_stemGain.reserve(mixxx::kMaxSupportedStems);
    m_stemMute.reserve(mixxx::kMaxSupportedStems);
    m_stemSolo.reserve(mixxx::kMaxSupportedStems);
    m_stemVuMeter.reserve(mixxx::kMaxSupportedStems);
    for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
        m_stemGain.emplace_back(std::make_unique<ControlPotmeter>(
                ConfigKey(getGroupForStem(getGroup(), stemIdx), QStringLiteral("volume"))));
        // The default value is ignored and override with the medium value by
        // ControlPotmeter. This is likely a bug but fixing might have a
        // disruptive impact, so setting the default explicitly
        m_stemGain.back()->set(1.0);
        m_stemGain.back()->setDefaultValue(1.0);
        auto pMuteButton = std::make_unique<ControlPushButton>(
                ConfigKey(getGroupForStem(getGroup(), stemIdx), QStringLiteral("mute")));
        pMuteButton->setButtonMode(mixxx::control::ButtonMode::PowerWindow);
        m_stemMute.push_back(std::move(pMuteButton));

        auto pSoloButton = std::make_unique<ControlPushButton>(
                ConfigKey(getGroupForStem(getGroup(), stemIdx), QStringLiteral("solo_toggle")));
        pSoloButton->setButtonMode(mixxx::control::ButtonMode::Trigger);
        connect(pSoloButton.get(),
                &ControlObject::valueChanged,
                this,
                [this, stemIdx](double v) { slotStemSoloToggle(stemIdx, v); },
                Qt::DirectConnection);
        m_stemSolo.push_back(std::move(pSoloButton));

        m_stemVuMeter.emplace_back(std::make_unique<EngineVuMeter>(
                getGroupForStem(getGroup(), stemIdx), QString(), false));
    }
#endif
}

#ifdef __STEM__
void EngineDeck::slotTrackLoaded(TrackPointer pNewTrack,
        TrackPointer) {
    VERIFY_OR_DEBUG_ASSERT(m_pStemCount) {
        return;
    }
    if (m_pConfig->getValue(
                ConfigKey("[Mixer Profile]", "stem_auto_reset"), true) &&
            !m_stemClonedState) {
        for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
            m_stemGain[stemIdx]->set(1.0);
            m_stemMute[stemIdx]->set(0.0);
        }
    }
    m_stemClonedState = false;
    if (pNewTrack) {
        const auto stemInfo = pNewTrack->getStemInfo();
        const int stemCount = stemInfo.size();
        m_hasTrackLoaded = true;
        m_nativeStemCount = stemCount;
        m_shadowStemLoaded = (stemCount == 0 && m_pBuffer && m_pBuffer->isShadowStemActive());
        m_loadedTrackKey = mixxx::groove::ai::RamStemManager::makeTrackKey(pNewTrack);

        int drumsIdx = 0;
        for (int i = 0; i < stemCount; ++i) {
            if (stemInfo[i].getLabel().compare(QStringLiteral("drums"), Qt::CaseInsensitive) == 0) {
                drumsIdx = i;
                break;
            }
        }
        m_drumsStemIndex.store(drumsIdx, std::memory_order_release);
        if (m_pDrumSwap) {
            m_pDrumSwap->updateBeatGrid(pNewTrack->getBeats());
        }
    } else {
        m_hasTrackLoaded = false;
        m_nativeStemCount = 0;
        m_shadowStemLoaded = false;
        m_loadedTrackKey.clear();
        m_drumsStemIndex.store(0, std::memory_order_release);
        if (m_pDrumSwap) {
            m_pDrumSwap->updateBeatGrid(nullptr);
        }
    }
    if (m_shadowStemLoaded) {
        m_lastAiStemStatus.store(
                static_cast<int>(mixxx::groove::ai::AiStemStatus::Ready),
                std::memory_order_relaxed);
        m_lastAiStemProgress.store(1.0, std::memory_order_relaxed);
        m_lastAiStemChunkReady.store(true, std::memory_order_relaxed);
        if (m_pAiStemStatus) {
            m_pAiStemStatus->forceSet(
                    static_cast<double>(mixxx::groove::ai::AiStemStatus::Ready));
            m_reportedAiStemStatus =
                    static_cast<int>(mixxx::groove::ai::AiStemStatus::Ready);
        }
        if (m_pAiStemProgress) {
            m_pAiStemProgress->forceSet(1.0);
            m_reportedAiStemProgress = 1.0;
        }
        if (m_pAiStemProgressPct) {
            m_pAiStemProgressPct->forceSet(100.0);
            m_reportedAiStemProgressPct = 100;
        }
        if (m_pAiStemChunkReady) {
            m_pAiStemChunkReady->forceSet(1.0);
            m_reportedAiStemChunkReady = 1;
        }
    }
    const int initialDiskCached = m_shadowStemLoaded
            ? static_cast<int>(mixxx::groove::ai::DiskStemState::Saved)
            : ((m_hasTrackLoaded && m_nativeStemCount == 0 && m_pRamStemManager != nullptr)
                              ? static_cast<int>(m_pRamStemManager->diskStateForTrack(m_loadedTrackKey))
                              : 0);
    if (m_pAiStemDiskCached) {
        m_pAiStemDiskCached->forceSet(static_cast<double>(initialDiskCached));
        m_reportedAiStemDiskCached = initialDiskCached;
    }
    updateEffectiveStemCount();
}

void EngineDeck::updateEffectiveStemCount() {
    int effectiveStemCount = 0;
    bool aiActive = false;
    if (m_hasTrackLoaded) {
        if (m_nativeStemCount > 0) {
            effectiveStemCount = m_nativeStemCount;
            aiActive = false;
        } else if (m_shadowStemLoaded) {
            // Transparently shadow-loaded permanent 4-stem .stem.mp4 (0 ms / 0 MB RAM).
            // Keep ai_stem_active == 0 so WOverview does not render RAM chunk progress
            // bars while WStemLabel renders the 4 native-style Drums/Bass/Other/Vocals rows.
            effectiveStemCount = mixxx::kMaxSupportedStems;
            aiActive = false;
        } else if (m_pBuffer && m_pBuffer->isAiStemActive() &&
                m_pAiStemEnabled && m_pAiStemEnabled->toBool()) {
            effectiveStemCount = m_pBuffer->aiStemPairCount();
            aiActive = (effectiveStemCount > 0);
        }
    }
    if (m_pStemCount) {
        m_pStemCount->forceSet(static_cast<double>(effectiveStemCount));
    }
    if (m_pAiStemActive) {
        m_pAiStemActive->forceSet(aiActive ? 1.0 : 0.0);
    }
    updateAiStemBadgeDisplay();
}

void EngineDeck::updateAiStemBadgeDisplay() {
    if (!m_pAiStemBadgeDisplay) {
        return;
    }
    const int status = m_pAiStemStatus
            ? static_cast<int>(std::lround(m_pAiStemStatus->get()))
            : 0;
    const int diskState = m_pAiStemDiskCached
            ? static_cast<int>(std::lround(m_pAiStemDiskCached->get()))
            : 0;
    const bool aiActive = m_pAiStemActive && m_pAiStemActive->toBool();

    int badge = status; // 0=AI, 1=AI..., 2=CACHED (RAM), 3=CPU, 4=NO AI, 5=AI OFF
    if (diskState == static_cast<int>(mixxx::groove::ai::DiskStemState::Saving)) {
        badge = 7; // SAV... (background .stem.mp4 export in progress)
    } else if (diskState == static_cast<int>(mixxx::groove::ai::DiskStemState::Saved) &&
            !aiActive &&
            status == static_cast<int>(mixxx::groove::ai::AiStemStatus::Ready)) {
        badge = 6; // DISK (transparently shadow-loaded .stem.mp4, 0 ms / 0 MB RAM)
    }
    if (badge != m_reportedAiStemBadgeDisplay) {
        m_reportedAiStemBadgeDisplay = badge;
        m_pAiStemBadgeDisplay->forceSet(static_cast<double>(badge));
    }
}

void EngineDeck::slotTrackBeatsUpdated(mixxx::BeatsPointer pBeats) {
    if (m_pDrumSwap) {
        m_pDrumSwap->updateBeatGrid(std::move(pBeats));
    }
}

void EngineDeck::setGrooveBank(mixxx::groove::GrooveBank* pGrooveBank) {
    if (m_pDrumSwap) {
        m_pDrumSwap->setGrooveBank(pGrooveBank);
    }
}

void EngineDeck::setRamStemManager(mixxx::groove::ai::RamStemManager* pRamStemManager) {
    m_pRamStemManager = pRamStemManager;
    if (m_pBuffer) {
        m_pBuffer->setRamStemManager(pRamStemManager);
        if (m_pAiStemEnabled) {
            m_pBuffer->setAiStemEnabled(m_pAiStemEnabled->toBool());
        }
    }
    updateEffectiveStemCount();
}

void EngineDeck::setPermanentStemStore(mixxx::groove::ai::PermanentStemStore* pStore) {
    if (m_pBuffer) {
        m_pBuffer->setPermanentStemStore(pStore);
    }
}

void EngineDeck::slotAiStemSavePermanent(double v) {
    if (v <= 0.0 || !m_hasTrackLoaded || m_nativeStemCount > 0 || m_shadowStemLoaded ||
            !m_pBuffer || !m_pRamStemManager) {
        return;
    }
    TrackPointer pTrack = m_pBuffer->getLoadedTrack();
    if (!pTrack) {
        return;
    }
    const int sr = m_pBuffer->loadedTrackSampleRate();
    const SINT totalFrames = m_pBuffer->loadedTrackTotalFrames();
    if (sr <= 0 || totalFrames <= 0) {
        return;
    }
    const QString trackKey = mixxx::groove::ai::RamStemManager::makeTrackKey(pTrack);
    if (m_pRamStemManager->requestPermanentSave(
                trackKey,
                pTrack->getLocation(),
                pTrack,
                sr,
                totalFrames)) {
        const int state = static_cast<int>(m_pRamStemManager->diskStateForTrack(trackKey));
        if (m_pAiStemDiskCached && state != m_reportedAiStemDiskCached) {
            m_reportedAiStemDiskCached = state;
            m_pAiStemDiskCached->forceSet(static_cast<double>(state));
        }
        updateAiStemBadgeDisplay();
    }
}

void EngineDeck::slotAiStemEnabledChanged(double v) {
    const bool enabled = (v > 0.0);
    if (m_pBuffer) {
        m_pBuffer->setAiStemEnabled(enabled);
    }
    updateEffectiveStemCount();
    if (m_pRamStemManager != nullptr) {
        m_pRamStemManager->wakeWorker();
    }
}

void EngineDeck::slotAiStemBadgeClicked(double v) {
    if (v <= 0.5) {
        return;
    }
    const int badge = m_pAiStemBadgeDisplay
            ? static_cast<int>(std::lround(m_pAiStemBadgeDisplay->get()))
            : m_reportedAiStemBadgeDisplay;
    // If badge is NO AI (state 4, missing model) or DISK (state 6, shadow-loaded
    // .stem.mp4 where toggling ai_stem_enabled has no effect on this deck), or a
    // native .stem.mp4 track is loaded, open Groove & AI Stems Preferences instead
    // of silently flipping ai_stem_enabled behind the user's back.
    if (badge == 4 || badge == 6 || m_nativeStemCount > 0) {
        // Use the static overload (pSender = nullptr) so PlayerManager's slot
        // connected to open_groove_preferences::valueChanged is NOT self-suppressed.
        ControlObject::set(
                ConfigKey(QStringLiteral("[DrumSwap]"),
                        QStringLiteral("open_groove_preferences")),
                1.0);
        return;
    }
    if (m_pAiStemEnabled) {
        m_pAiStemEnabled->set(m_pAiStemEnabled->toBool() ? 0.0 : 1.0);
    }
}

void EngineDeck::slotStemSoloToggle(int stemIdx, double v) {
    if (v <= 0.5 || stemIdx < 0 || stemIdx >= static_cast<int>(m_stemMute.size())) {
        return;
    }
    const int activeCount = std::clamp(
            m_pStemCount ? static_cast<int>(std::lround(m_pStemCount->get())) : 4,
            2,
            static_cast<int>(m_stemMute.size()));
    if (stemIdx >= activeCount) {
        return;
    }

    // Smart Solo / Un-Solo (100% parity with DDJ-FLX4 / DDJ-GRV6):
    // If `stemIdx` is already the ONLY unmuted stem among [0..activeCount-1],
    // unmute all active stems to restore the full mix; otherwise isolate `stemIdx`.
    bool alreadySoloed = true;
    for (int i = 0; i < activeCount; ++i) {
        const bool isMuted = m_stemMute[static_cast<std::size_t>(i)]->get() > 0.5;
        if (i == stemIdx ? isMuted : !isMuted) {
            alreadySoloed = false;
            break;
        }
    }
    for (int i = 0; i < activeCount; ++i) {
        const double targetMute = alreadySoloed ? 0.0 : (i == stemIdx ? 0.0 : 1.0);
        m_stemMute[static_cast<std::size_t>(i)]->set(targetMute);
        // Keep any third-party skin's synthetic `mute_toggle` control in sync.
        if (ControlObject* pMuteToggle = ControlObject::getControl(
                    ConfigKey(getGroupForStem(getGroup(), i), QStringLiteral("mute_toggle")),
                    ControlFlag::NoWarnIfMissing)) {
            pMuteToggle->set(targetMute);
        }
    }
}

void EngineDeck::refreshAiStemMode() {
    if (!m_pBuffer) {
        return;
    }
    const int prevPairs = m_pBuffer->aiStemPairCount();
    const bool changed = m_pBuffer->refreshAiStemMode();
    const int newPairs = m_pBuffer->aiStemPairCount();
    if (changed && prevPairs > 0 && newPairs > 0 && prevPairs != newPairs) {
        // Preserve Stem 0 (Drums mute/gain + active Drum Swap),
        // reset Stems 1..3 so a muted Bass in 4S doesn't unexpectedly silence
        // all of Residual in 2S (and vice versa).
        for (int stemIdx = 1; stemIdx < mixxx::kMaxSupportedStems; ++stemIdx) {
            if (stemIdx < static_cast<int>(m_stemGain.size()) && m_stemGain[stemIdx]) {
                m_stemGain[stemIdx]->set(1.0);
            }
            if (stemIdx < static_cast<int>(m_stemMute.size()) && m_stemMute[stemIdx]) {
                m_stemMute[stemIdx]->set(0.0);
            }
        }
    }
    updateEffectiveStemCount();
    if (m_pRamStemManager != nullptr) {
        m_pRamStemManager->wakeWorker();
    }
}

int EngineDeck::pollDrumSwap() {
    int published = 0;
    if (m_pDrumSwap) {
        published = m_pDrumSwap->publishPendingCaptures();
    }

    if (m_pAiStemStatus && m_pAiStemProgress && m_pAiStemChunkReady) {
        const int status = m_lastAiStemStatus.load(std::memory_order_relaxed);
        const double progress = m_lastAiStemProgress.load(std::memory_order_relaxed);
        const int progressPct = std::clamp(
                static_cast<int>(std::lround(progress * 100.0)), 0, 100);
        const int chunkReady = m_lastAiStemChunkReady.load(std::memory_order_relaxed) ? 1 : 0;

        if (status != m_reportedAiStemStatus) {
            m_reportedAiStemStatus = status;
            m_pAiStemStatus->forceSet(static_cast<double>(status));
        }
        if (std::abs(progress - m_reportedAiStemProgress) > 1e-4) {
            m_reportedAiStemProgress = progress;
            m_pAiStemProgress->forceSet(progress);
        }
        if (chunkReady != m_reportedAiStemChunkReady) {
            m_reportedAiStemChunkReady = chunkReady;
            m_pAiStemChunkReady->forceSet(static_cast<double>(chunkReady));
        }

        int diskCached = 0;
        int exportPct = -1;
        if (m_pAiStemDiskCached) {
            if (m_hasTrackLoaded && m_nativeStemCount == 0) {
                if (m_shadowStemLoaded) {
                    diskCached = static_cast<int>(mixxx::groove::ai::DiskStemState::Saved);
                } else if (m_pRamStemManager != nullptr && !m_loadedTrackKey.isEmpty()) {
                    const uint64_t rev = m_pRamStemManager->diskStateRevision();
                    if (rev != m_lastDiskStateRevision ||
                            m_loadedTrackKey != m_lastDiskStateTrackKey) {
                        m_lastDiskStateRevision = rev;
                        m_lastDiskStateTrackKey = m_loadedTrackKey;
                        m_cachedDiskState = static_cast<int>(
                                m_pRamStemManager->diskStateForTrack(m_loadedTrackKey));
                        m_cachedExportPct =
                                (m_cachedDiskState ==
                                        static_cast<int>(mixxx::groove::ai::DiskStemState::Saving))
                                ? m_pRamStemManager->exportProgressPctForTrack(m_loadedTrackKey)
                                : -1;
                    }
                    diskCached = m_cachedDiskState;
                    exportPct = m_cachedExportPct;
                }
            }
            if (diskCached != m_reportedAiStemDiskCached) {
                m_reportedAiStemDiskCached = diskCached;
                m_pAiStemDiskCached->forceSet(static_cast<double>(diskCached));
            }
        }
        const int effectiveProgressPct = (exportPct >= 0) ? exportPct : progressPct;
        if (m_pAiStemProgressPct && effectiveProgressPct != m_reportedAiStemProgressPct) {
            m_reportedAiStemProgressPct = effectiveProgressPct;
            m_pAiStemProgressPct->forceSet(static_cast<double>(effectiveProgressPct));
        }
        updateAiStemBadgeDisplay();

        if (m_pDrumSwapDisplay && m_pDrumSwap) {
            const bool swapEnabled = m_pDrumSwap->isSwapEnabled();
            const bool swapArmed = m_pDrumSwap->isSwapArmed();
            // If the user explicitly engages Drum Swap on a stereo track while
            // per-deck AI was turned OFF, automatically re-enable AI so SWAP
            // never gets mysteriously stuck in ARM forever.
            if ((swapEnabled || swapArmed) && m_hasTrackLoaded && m_nativeStemCount == 0 &&
                    !m_shadowStemLoaded &&
                    m_pAiStemEnabled && !m_pAiStemEnabled->toBool() &&
                    m_pRamStemManager != nullptr && m_pRamStemManager->isAvailable()) {
                m_pAiStemEnabled->set(1.0);
            }
            int displayState = 0;
            if (swapArmed) {
                ++m_grooveBlinkCounter;
                const bool hasDirectStems = (m_nativeStemCount > 0) || m_shadowStemLoaded;
                const bool waitingAi = !hasDirectStems && chunkReady == 0;
                // 20 ms timer: waiting AI = fast 120 ms blink; downbeat = 240 ms blink
                const int halfPeriodTicks = waitingAi ? 6 : 12;
                const bool blinkOn = ((m_grooveBlinkCounter / halfPeriodTicks) % 2) == 0;
                displayState = blinkOn ? 2 : 3;
            } else {
                m_grooveBlinkCounter = 0;
                displayState = swapEnabled ? 1 : 0;
            }
            if (displayState != m_reportedDrumSwapDisplay) {
                m_reportedDrumSwapDisplay = displayState;
                m_pDrumSwapDisplay->forceSet(static_cast<double>(displayState));
            }
        }
    }
    return published;
}
#endif

EngineDeck::~EngineDeck() {
    delete m_pPassing;
    delete m_pBuffer;
    delete m_pPregain;
}

#ifdef __STEM__
void EngineDeck::addStemHandle(const ChannelHandleAndGroup& stemHandleGroup) {
    m_stems.emplace_back(ChannelHandleAndGroup(stemHandleGroup.handle(), stemHandleGroup.name()));
    if (m_stemsGainCache.size() < m_stems.size()) {
        m_stemsGainCache.push_back(CSAMPLE_GAIN_ONE);
    }
    if (m_pEffectsManager != nullptr) {
        m_pEffectsManager->registerInputChannel(stemHandleGroup);
    }
}

void EngineDeck::processStem(CSAMPLE* pOut, const std::size_t bufferSize) {
    mixxx::audio::ChannelCount chCount = m_pBuffer->getChannelCount();
    unsigned int stemCount = chCount / mixxx::kEngineChannelOutputCount;
    VERIFY_OR_DEBUG_ASSERT(stemCount <= m_stems.size() &&
            stemCount <= m_stemVuMeter.size() && stemCount <= m_stemMute.size() &&
            stemCount <= m_stemGain.size()) {
        // Cannot mix the stems without their controls, output silence.
        m_activeStemCount = 0;
        SampleUtil::clear(pOut, bufferSize);
        return;
    };
    SINT numFrames = bufferSize / mixxx::kEngineChannelOutputCount;
    std::size_t allChannelBufferSize = bufferSize * stemCount;
    if (m_stemBuffer.size() < static_cast<SINT>(allChannelBufferSize)) {
        m_stemBuffer = mixxx::SampleBuffer(allChannelBufferSize);
    }
    const mixxx::audio::FramePos playPosStart = m_pBuffer->getPlayPos();
    m_pBuffer->processForChannelCount(m_stemBuffer.data(), allChannelBufferSize, chCount);
    const mixxx::audio::FramePos playPosEnd = m_pBuffer->getPlayPos();

    // Apply the pregain before any per-stem processing. Its speed dependent
    // gain (vinyl sound emulation) drops to 0 while the deck is paused and must
    // not silence the effect tails that are generated later in ChannelMixer,
    // after the fader gains (see issue #16718).
    m_pPregain->setSpeedAndScratching(m_pBuffer->getSpeed(), m_pBuffer->getScratching());
    m_pPregain->process(m_stemBuffer.data(), allChannelBufferSize);

    CSAMPLE* pIn = m_stemBuffer.data();

    // Drum Swap (Modulo A): process Drums stem in-place
    if (m_pDrumSwap) {
        const unsigned int drumsIdx = static_cast<unsigned int>(
                m_drumsStemIndex.load(std::memory_order_acquire));
        if (drumsIdx < stemCount) {
            if (m_grooveDrumsBuffer.size() < static_cast<SINT>(bufferSize)) {
                m_grooveDrumsBuffer = mixxx::SampleBuffer(bufferSize);
            }
            const int chOffset = static_cast<int>(drumsIdx) *
                    mixxx::audio::ChannelCount::stereo();
            SampleUtil::copyOneStereoFromMulti(
                    m_grooveDrumsBuffer.data(),
                    pIn,
                    numFrames,
                    chCount,
                    chOffset);

            mixxx::groove::GrooveProcessContext grooveCtx;
            grooveCtx.playPosStartFrames = playPosStart.isValid() ? playPosStart.value() : 0.0;
            grooveCtx.playPosEndFrames = playPosEnd.isValid() ? playPosEnd.value() : 0.0;
            grooveCtx.actualSpeed = m_pBuffer->getSpeed();
            const mixxx::Bpm localBpm = m_pBuffer->getLocalBpm();
            grooveCtx.localBpm = localBpm.isValid() ? localBpm.value() : 128.0;
            grooveCtx.engineSampleRate = m_sampleRate.get();
            grooveCtx.quantizeEnabled = m_pBuffer->isQuantizeEnabled();
            grooveCtx.didSeek = m_pBuffer->didPreviousBufferSeek();
            grooveCtx.isPaused = m_pBuffer->isPaused();

            m_pDrumSwap->processDrums(
                    m_grooveDrumsBuffer.data(),
                    static_cast<std::size_t>(numFrames),
                    grooveCtx);

            SampleUtil::insertStereoToMulti(
                    pIn,
                    m_grooveDrumsBuffer.data(),
                    numFrames,
                    chCount,
                    chOffset);
        }
    }

    // Apply the stem volume and mute (the stems' own fader) to each stem and
    // write the results back into m_stemBuffer. ChannelMixer picks up these
    // per-stem buffers via copySubChannel() and applies the Postfader effect
    // chains registered for the stem handles (the stem QuickEffect and
    // effects assigned to a stem) once the deck's volume, crossfader and
    // orientation gains have been applied as well. This keeps the effect tails
    // audible when the deck is faded out or paused (post-fader, issue #16718).
    for (unsigned int stemIdx = 0; stemIdx < stemCount; stemIdx++) {
        int chOffset = stemIdx * mixxx::audio::ChannelCount::stereo();
        float stemGain = m_stemMute[stemIdx]->toBool()
                ? 0.0f
                : static_cast<float>(m_stemGain[stemIdx]->get());
        // Extract the stem frames into the output buffer (LR......LR...... -> LRLR)
        SampleUtil::copyOneStereoFromMulti(
                pOut,
                pIn,
                numFrames,
                chCount,
                chOffset);
        // Ramp the gain to avoid clicks when stem volume or mute is changed.
        SampleUtil::applyRampingGain(
                pOut, m_stemsGainCache[stemIdx], stemGain, bufferSize);
        // We cache the current gain so we can use it to fade the frame on
        // next iteration. Without this, (e.g using a static "previous"
        // gain) gain changes will yield to audio cracks.
        m_stemsGainCache[stemIdx] = stemGain;

        m_stemVuMeter[stemIdx]->process(pOut, bufferSize);

        // Put back the stem frames into the steam buffer (LRLR -> LR......LR......)
        SampleUtil::insertStereoToMulti(
                pIn,
                pOut,
                numFrames,
                chCount,
                chOffset);
    }

    // Mixxx all the stem tracks together into the dry deck output. This is
    // used for the VU meter, the deck output and as a fallback in the mixing
    // passes; ChannelMixer rebuilds the post-fader mix from the single stems.
    SampleUtil::mixMultichannelToStereo(pOut, pIn, numFrames, chCount);

    m_activeStemCount = static_cast<int>(stemCount);
}

void EngineDeck::processAiStems(CSAMPLE* pOut, const std::size_t bufferSize) {
    const auto chCount = m_pBuffer->getChannelCount();
    const unsigned int aiStemPairs = chCount / mixxx::kEngineChannelOutputCount;
    VERIFY_OR_DEBUG_ASSERT(aiStemPairs >= 2 &&
            aiStemPairs <= m_stemVuMeter.size() &&
            aiStemPairs <= m_stemMute.size() &&
            aiStemPairs <= m_stemGain.size() &&
            aiStemPairs <= m_stemsGainCache.size()) {
        m_activeStemCount = 0;
        SampleUtil::clear(pOut, bufferSize);
        return;
    }

    const SINT numFrames = static_cast<SINT>(bufferSize / mixxx::kEngineChannelOutputCount);
    const std::size_t allChannelBufferSize = bufferSize * aiStemPairs;

    if (m_stemBuffer.size() < static_cast<SINT>(allChannelBufferSize)) {
        m_stemBuffer = mixxx::SampleBuffer(allChannelBufferSize);
    }

    const mixxx::audio::FramePos playPosStart = m_pBuffer->getPlayPos();
    m_pBuffer->processForChannelCount(m_stemBuffer.data(), allChannelBufferSize, chCount);
    const mixxx::audio::FramePos playPosEnd = m_pBuffer->getPlayPos();

    m_pPregain->setSpeedAndScratching(m_pBuffer->getSpeed(), m_pBuffer->getScratching());
    m_pPregain->process(m_stemBuffer.data(), allChannelBufferSize);

    const bool aiEnabled = m_pAiStemEnabled && m_pAiStemEnabled->toBool();
    bool chunkReady = false;
    double progress = 0.0;
    int status = static_cast<int>(mixxx::groove::ai::AiStemStatus::IdleOrNativeStem);

    if (m_pRamStemManager != nullptr) {
        m_pRamStemManager->enterAudioRead();
        auto* pAiBuf = m_pBuffer->getAiStemBuffer();
        if (pAiBuf != nullptr) {
            const SINT hintFrame = playPosEnd.isValid()
                    ? std::max<SINT>(0, static_cast<SINT>(std::llround(playPosEnd.value())))
                    : 0;
            pAiBuf->setPlayheadFrameHint(hintFrame);
            const SINT checkFrame = playPosStart.isValid()
                    ? std::max<SINT>(0, static_cast<SINT>(std::llround(playPosStart.value())))
                    : hintFrame;
            chunkReady = aiEnabled && pAiBuf->isFrameReady(checkFrame);
            progress = pAiBuf->progress();
        }
        status = static_cast<int>(
                m_pRamStemManager->computeStatusForBuffer(pAiBuf, aiEnabled));
        m_pRamStemManager->leaveAudioRead();
    }

    m_lastAiStemStatus.store(status, std::memory_order_relaxed);
    m_lastAiStemProgress.store(progress, std::memory_order_relaxed);
    m_lastAiStemChunkReady.store(chunkReady, std::memory_order_relaxed);

    CSAMPLE* pIn = m_stemBuffer.data();
    if (chunkReady) {
        // 1. DrumSwap processes Drums stem (stem 0, channels 0..1) in-place.
        if (m_pDrumSwap) {
            if (m_grooveDrumsBuffer.size() < static_cast<SINT>(bufferSize)) {
                m_grooveDrumsBuffer = mixxx::SampleBuffer(bufferSize);
            }
            SampleUtil::copyOneStereoFromMulti(
                    m_grooveDrumsBuffer.data(),
                    pIn,
                    numFrames,
                    chCount,
                    0);

            mixxx::groove::GrooveProcessContext grooveCtx;
            grooveCtx.playPosStartFrames = playPosStart.isValid() ? playPosStart.value() : 0.0;
            grooveCtx.playPosEndFrames = playPosEnd.isValid() ? playPosEnd.value() : 0.0;
            grooveCtx.actualSpeed = m_pBuffer->getSpeed();
            const mixxx::Bpm localBpm = m_pBuffer->getLocalBpm();
            grooveCtx.localBpm = localBpm.isValid() ? localBpm.value() : 128.0;
            grooveCtx.engineSampleRate = m_sampleRate.get();
            grooveCtx.quantizeEnabled = m_pBuffer->isQuantizeEnabled();
            grooveCtx.didSeek = m_pBuffer->didPreviousBufferSeek();
            grooveCtx.isPaused = m_pBuffer->isPaused();

            m_pDrumSwap->processDrums(
                    m_grooveDrumsBuffer.data(),
                    static_cast<std::size_t>(numFrames),
                    grooveCtx);

            SampleUtil::insertStereoToMulti(
                    pIn,
                    m_grooveDrumsBuffer.data(),
                    numFrames,
                    chCount,
                    0);
        }

        // 2. Apply native per-stem Mute, Volume (click-free ramping), and VU Meter.
        for (unsigned int stemIdx = 0; stemIdx < aiStemPairs; ++stemIdx) {
            const int chOffset = static_cast<int>(stemIdx) *
                    mixxx::audio::ChannelCount::stereo();
            const float stemGain = m_stemMute[stemIdx]->toBool()
                    ? 0.0f
                    : static_cast<float>(m_stemGain[stemIdx]->get());
            SampleUtil::copyOneStereoFromMulti(
                    pOut,
                    pIn,
                    numFrames,
                    chCount,
                    chOffset);
            SampleUtil::applyRampingGain(
                    pOut, m_stemsGainCache[stemIdx], stemGain, bufferSize);
            m_stemsGainCache[stemIdx] = stemGain;
            m_stemVuMeter[stemIdx]->process(pOut, bufferSize);
            SampleUtil::insertStereoToMulti(
                    pIn,
                    pOut,
                    numFrames,
                    chCount,
                    chOffset);
        }

        // 3. Dry downmix for deck VU meter & fallback; expose sub-channels to
        // ChannelMixer so QuickEffectRack1_[ChannelN_Stem1..k] runs post-fader.
        SampleUtil::mixMultichannelToStereo(pOut, pIn, numFrames, chCount);
        if (aiStemPairs <= m_stems.size()) {
            m_activeStemCount = static_cast<int>(aiStemPairs);
        } else {
            m_activeStemCount = 0;
        }
        m_prevAiChunkReady = true;
    } else {
        // Chunk not ready yet (or AI disabled): keep Swap Armed cleanly and
        // pass through the original mix with zero clicks/silence.
        if (m_pDrumSwap) {
            m_pDrumSwap->processNoStems();
        }
        for (unsigned int stemIdx = 0; stemIdx < aiStemPairs; ++stemIdx) {
            m_stemsGainCache[stemIdx] = CSAMPLE_GAIN_ONE;
            if (m_prevAiChunkReady) {
                m_stemVuMeter[stemIdx]->reset();
            }
        }
        m_prevAiChunkReady = false;
        m_activeStemCount = 0;
        SampleUtil::mixMultichannelToStereo(pOut, pIn, numFrames, chCount);
    }
}

void EngineDeck::cloneStemState(const EngineDeck* deckToClone) {
    VERIFY_OR_DEBUG_ASSERT(deckToClone) {
        return;
    }
    // Sampler and preview decks don't have stem controls
    if (!isPrimaryDeck() || !deckToClone->isPrimaryDeck()) {
        return;
    }
    VERIFY_OR_DEBUG_ASSERT(m_stemGain.size() == mixxx::kMaxSupportedStems &&
            m_stemMute.size() == mixxx::kMaxSupportedStems &&
            deckToClone->m_stemGain.size() == mixxx::kMaxSupportedStems &&
            deckToClone->m_stemMute.size() == mixxx::kMaxSupportedStems) {
        return;
    }
    for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
        m_stemGain[stemIdx]->set(deckToClone->m_stemGain[stemIdx]->get());
        m_stemMute[stemIdx]->set(deckToClone->m_stemMute[stemIdx]->get());
    }
    m_stemClonedState = true;
}

ChannelHandle EngineDeck::subChannelHandle(int index) const {
    VERIFY_OR_DEBUG_ASSERT(index >= 0 && index < static_cast<int>(m_stems.size())) {
        return m_group.handle();
    }
    return m_stems[index].handle();
}

void EngineDeck::copySubChannel(CSAMPLE* pDest, int index, std::size_t numSamples) const {
    VERIFY_OR_DEBUG_ASSERT(index >= 0 && index < m_activeStemCount) {
        return;
    }
    const auto numFrames = static_cast<SINT>(numSamples / mixxx::kEngineChannelOutputCount);
    SampleUtil::copyOneStereoFromMulti(pDest,
            m_stemBuffer.data(),
            numFrames,
            m_pBuffer->getChannelCount(),
            index * mixxx::audio::ChannelCount::stereo());
}
#endif

void EngineDeck::process(CSAMPLE* pOut, const std::size_t bufferSize) {
#ifdef __STEM__
    // processStem() sets this to the number of stems it has prepared for
    // ChannelMixer. Reset it here so that ChannelMixer does not pick up stale
    // sub-channel data when the stem path is not used this callback, e.g. while
    // passthrough is active or when playing a regular stereo track.
    m_activeStemCount = 0;
#endif
    // Feed the incoming audio through if passthrough is active
    const CSAMPLE* sampleBuffer = m_sampleBuffer; // save pointer on stack
    if (isPassthroughActive() && sampleBuffer) {
        SampleUtil::copy(pOut, sampleBuffer, bufferSize);
        m_bPassthroughWasActive = true;
        m_sampleBuffer = nullptr;
        m_pPregain->setSpeedAndScratching(1, false);
        // Apply pregain
        m_pPregain->process(pOut, bufferSize);
    } else {
        // If passthrough is no longer enabled, zero out the buffer
        if (m_bPassthroughWasActive) {
            SampleUtil::clear(pOut, bufferSize);
            m_bPassthroughWasActive = false;
            return;
        }

#ifdef __STEM__
        // Process the raw audio
        const auto chCount = m_pBuffer->getChannelCount();
        if (chCount <= mixxx::kEngineChannelOutputCount) {
            // Process a single mono or stereo channel
            m_pBuffer->process(pOut, bufferSize);
            m_pPregain->setSpeedAndScratching(
                    m_pBuffer->getSpeed(), m_pBuffer->getScratching());
            // Apply pregain
            m_pPregain->process(pOut, bufferSize);
            if (m_pDrumSwap) {
                m_pDrumSwap->processNoStems();
            }
            const bool aiEnabled = m_pAiStemEnabled && m_pAiStemEnabled->toBool();
            int status = static_cast<int>(mixxx::groove::ai::AiStemStatus::IdleOrNativeStem);
            if (m_pBuffer->isTrackLoaded() && m_nativeStemCount == 0) {
                if (!aiEnabled) {
                    status = static_cast<int>(mixxx::groove::ai::AiStemStatus::Disabled);
                } else if (m_pRamStemManager != nullptr && !m_pRamStemManager->isAvailable()) {
                    status = static_cast<int>(mixxx::groove::ai::AiStemStatus::ErrorOrMissingModel);
                }
            }
            m_lastAiStemStatus.store(status, std::memory_order_relaxed);
            m_lastAiStemProgress.store(0.0, std::memory_order_relaxed);
            m_lastAiStemChunkReady.store(false, std::memory_order_relaxed);
        } else if ((chCount == 4 || chCount == 8) && m_pBuffer->isAiStemActive()) {
            // Virtual 4-channel (2S) or 8-channel (4S) phase-coherent AI stem stream
            processAiStems(pOut, bufferSize);
        } else {
            // Process multiple stereo channels (stems), mix them together and
            // apply the pregain. The per-stem effects are applied later by
            // ChannelMixer, after the fader gains (see processStem()).
            if (m_pBuffer->isShadowStemActive()) {
                m_lastAiStemStatus.store(
                        static_cast<int>(mixxx::groove::ai::AiStemStatus::Ready),
                        std::memory_order_relaxed);
                m_lastAiStemProgress.store(1.0, std::memory_order_relaxed);
                m_lastAiStemChunkReady.store(true, std::memory_order_relaxed);
            } else {
                m_lastAiStemStatus.store(
                        static_cast<int>(mixxx::groove::ai::AiStemStatus::IdleOrNativeStem),
                        std::memory_order_relaxed);
                m_lastAiStemProgress.store(0.0, std::memory_order_relaxed);
                m_lastAiStemChunkReady.store(false, std::memory_order_relaxed);
            }
            processStem(pOut, bufferSize);
        }
#else
        m_pBuffer->process(pOut, bufferSize);
        m_pPregain->setSpeedAndScratching(m_pBuffer->getSpeed(), m_pBuffer->getScratching());
        // Apply pregain
        m_pPregain->process(pOut, bufferSize);
#endif
        m_bPassthroughWasActive = false;
    }

    EngineEffectsManager* pEngineEffectsManager = m_pEffectsManager->getEngineEffectsManager();
    if (pEngineEffectsManager != nullptr) {
#ifdef __STEM__
        // The equalizer of a stem deck is applied by ChannelMixer on the
        // post-fader mix together with the other deck effects, because the
        // downmix produced here is rebuilt there from the single stems
        // (see issue #16718).
        if (m_activeStemCount == 0)
#endif
        {
            pEngineEffectsManager->processPreFaderInPlace(m_group.handle(),
                    m_pEffectsManager->getMainHandle(),
                    pOut,
                    bufferSize,
                    mixxx::audio::SampleRate::fromDouble(m_sampleRate.get()));
        }
    }

    // Update VU meter
    m_vuMeter.process(pOut, bufferSize);
}

void EngineDeck::collectFeatures(GroupFeatureState* pGroupFeatures) const {
    m_pBuffer->collectFeatures(pGroupFeatures);
    m_vuMeter.collectFeatures(pGroupFeatures);
    m_pPregain->collectFeatures(pGroupFeatures);
}

void EngineDeck::postProcessLocalBpm() {
    m_pBuffer->postProcessLocalBpm();
}

void EngineDeck::postProcess(const std::size_t bufferSize) {
    m_pBuffer->postProcess(bufferSize);
}

EngineBuffer* EngineDeck::getEngineBuffer() {
    return m_pBuffer;
}

EngineChannel::ActiveState EngineDeck::updateActiveState() {
    bool active = false;
    if (m_bPassthroughWasActive && !m_bPassthroughIsActive) {
        active = true;
    } else {
        active = m_pBuffer->isTrackLoaded() || isPassthroughActive();
    }

    if (active) {
        m_active = true;
        return ActiveState::Active;
    }
    if (m_active) {
        m_vuMeter.reset();
#ifdef __STEM__
        for (auto& stemVuMeter : m_stemVuMeter) {
            stemVuMeter->reset();
        }
#endif
        m_active = false;
        return ActiveState::WasActive;
    }
    return ActiveState::Inactive;
}

void EngineDeck::receiveBuffer(
        const AudioInput&, const CSAMPLE* pBuffer, unsigned int) {
    // Skip receiving audio input if passthrough is not active
    if (!m_bPassthroughIsActive) {
        m_sampleBuffer = nullptr;
        return;
    } else {
        m_sampleBuffer = pBuffer;
    }
}

void EngineDeck::onInputConfigured(const AudioInput& input) {
    if (input.getType() != AudioPathType::VinylControl) {
        // This is an error!
        qDebug() << "WARNING: EngineDeck connected to AudioInput for a non-vinylcontrol type!";
        return;
    }
    m_pInputConfigured->forceSet(1.0);
    m_sampleBuffer = nullptr;
}

void EngineDeck::onInputUnconfigured(const AudioInput& input) {
    if (input.getType() != AudioPathType::VinylControl) {
        // This is an error!
        qDebug() << "WARNING: EngineDeck connected to AudioInput for a non-vinylcontrol type!";
        return;
    }
    m_pInputConfigured->forceSet(0.0);
    m_sampleBuffer = nullptr;
}

bool EngineDeck::isPassthroughActive() const {
    return (m_bPassthroughIsActive && m_sampleBuffer);
}

void EngineDeck::slotPassthroughToggle(double v) {
    m_bPassthroughIsActive = v > 0;
}

void EngineDeck::slotPassthroughChangeRequest(double v) {
    if (v <= 0 || m_pInputConfigured->get() > 0) {
        m_pPassing->setAndConfirm(v);

        // Pass confirmed value to slotPassthroughToggle. We cannot use the
        // valueChanged signal for this, because the change originates from the
        // same ControlObject instance.
        slotPassthroughToggle(v);
    } else {
        emit noPassthroughInputConfigured();
    }
}

#ifdef __STEM__
// static
QString EngineDeck::getGroupForStem(QStringView deckGroup, int stemIdx) {
    DEBUG_ASSERT(deckGroup.endsWith(QChar(']')) && stemIdx < 4);
    return deckGroup.chopped(1) + QStringLiteral("_Stem") + QChar('1' + stemIdx) + QChar(']');
}

// static
QString EngineDeck::getGroupForGroove(QStringView deckGroup) {
    DEBUG_ASSERT(deckGroup.endsWith(QChar(']')));
    return deckGroup.chopped(1) + QStringLiteral("_groove]");
}
#endif
