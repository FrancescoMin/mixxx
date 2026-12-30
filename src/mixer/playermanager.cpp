#include "mixer/playermanager.h"

#include <QMetaObject>
#include <QMutexLocker>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>

#include "audio/types.h"
#include "control/controlobject.h"
#include "control/controlpushbutton.h"
#include "effects/effectsmanager.h"
#include "engine/channels/enginedeck.h"
#ifdef __STEM__
#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/stemmp4writer.h"
#include "engine/groove/groovebank.h"
#endif
#include "engine/enginemixer.h"
#include "library/dateformatbroadcaster.h"
#include "library/library.h"
#include "library/trackcollectionmanager.h"
#include "mixer/auxiliary.h"
#include "mixer/deck.h"
#include "mixer/microphone.h"
#include "mixer/previewdeck.h"
#include "mixer/sampler.h"
#include "mixer/samplerbank.h"
#include "moc_playermanager.cpp"
#include "preferences/dialog/dlgprefdeck.h"
#include "soundio/soundmanager.h"
#include "track/track.h"
#include "util/assert.h"
#include "util/defs.h"
#include "util/logger.h"

namespace {

const mixxx::Logger kLogger("PlayerManager");
const QString kAppGroup = QStringLiteral("[App]");
const QString kLegacyGroup = QStringLiteral("[Master]");

// Utilize half of the available cores for adhoc analysis of tracks
const int kNumberOfAnalyzerThreads = math_max(1, QThread::idealThreadCount() / 2);

const QRegularExpression kDeckRegex(QStringLiteral("^\\[Channel(\\d+)\\]$"));
const QRegularExpression kSamplerRegex(QStringLiteral("^\\[Sampler(\\d+)\\]$"));
const QRegularExpression kPreviewDeckRegex(QStringLiteral("^\\[PreviewDeck(\\d+)\\]$"));

bool extractIntFromRegex(const QRegularExpression& regex, const QString& group, int* number) {
    const QRegularExpressionMatch match = regex.match(group);
    DEBUG_ASSERT(match.isValid());
    if (!match.hasMatch()) {
        return false;
    }
    // The regex is expected to contain a single capture group with the number
    constexpr int capturedNumberIndex = 1;
    DEBUG_ASSERT(match.lastCapturedIndex() <= capturedNumberIndex);
    if (match.lastCapturedIndex() < capturedNumberIndex) {
        qWarning() << "No number found in group" << group;
        return false;
    }
    if (number) {
        const QString capturedNumber = match.captured(capturedNumberIndex);
        DEBUG_ASSERT(!capturedNumber.isNull());
        bool okay = false;
        const int numberFromMatch = capturedNumber.toInt(&okay);
        VERIFY_OR_DEBUG_ASSERT(okay) {
            return false;
        }
        *number = numberFromMatch;
    }
    return true;
}

/// Returns the first object from a list of `BaseTrackPlayer` instances where
/// the corresponding `play` CO is set to 0.
template<class T>
T* findFirstStoppedPlayerInList(const QList<T*>& players) {
    for (T* pPlayer : players) {
        VERIFY_OR_DEBUG_ASSERT(pPlayer != nullptr) {
            continue;
        }

        ControlObject* pPlayControl = ControlObject::getControl(
                ConfigKey(pPlayer->getGroup(), "play"));
        VERIFY_OR_DEBUG_ASSERT(pPlayControl != nullptr) {
            continue;
        }

        if (!pPlayControl->toBool()) {
            return pPlayer;
        }
    }

    // There is no stopped player in the list.
    return nullptr;
}

inline QString getDefaultSamplerPath(UserSettingsPointer pConfig) {
    return pConfig->getSettingsPath() + QStringLiteral("/samplers.xml");
}

} // anonymous namespace

PlayerManager::PlayerManager(UserSettingsPointer pConfig,
        SoundManager* pSoundManager,
        EffectsManager* pEffectsManager,
        EngineMixer* pEngine)
        : m_mutex(QRecursiveMutex()),
          m_pConfig(pConfig),
          m_pLibrary(nullptr),
          m_pSoundManager(pSoundManager),
          m_pEffectsManager(pEffectsManager),
          m_pEngine(pEngine),
          // NOTE(XXX) LegacySkinParser relies on these controls being Controls
          // and not ControlProxies.
          m_pCONumDecks(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_decks")), true, true)),
          m_pCONumSamplers(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_samplers")), true, true)),
          m_pCONumPreviewDecks(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_preview_decks")), true, true)),
          m_pCONumMicrophones(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_microphones")), true, true)),
          m_pCONumAuxiliaries(std::make_unique<ControlObject>(
                  ConfigKey(kAppGroup, QStringLiteral("num_auxiliaries")), true, true)),
          m_pTrackAnalysisScheduler(TrackAnalysisScheduler::NullPointer()) {
    m_pCONumDecks->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_decks")));
    m_pCONumDecks->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumDecks, Qt::DirectConnection);
    m_pCONumSamplers->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_samplers")));
    m_pCONumSamplers->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumSamplers, Qt::DirectConnection);
    m_pCONumPreviewDecks->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_preview_decks")));
    m_pCONumPreviewDecks->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumPreviewDecks, Qt::DirectConnection);
    m_pCONumMicrophones->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_microphones")));
    m_pCONumMicrophones->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumMicrophones, Qt::DirectConnection);
    m_pCONumAuxiliaries->addAlias(ConfigKey(kLegacyGroup, QStringLiteral("num_auxiliaries")));
    m_pCONumAuxiliaries->connectValueChangeRequest(this,
            &PlayerManager::slotChangeNumAuxiliaries, Qt::DirectConnection);

    // This is parented to the PlayerManager so does not need to be deleted
    m_pSamplerBank = new SamplerBank(m_pConfig, this);

#ifdef __STEM__
    m_pGrooveBank = std::make_unique<mixxx::groove::GrooveBank>();
    const bool persistCaptured = m_pConfig->getValue(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("persist_captured_loops")),
            false);
    const QString grooveLoopsDir = effectiveGrooveLoopsDir();
    const QString capturedDir = grooveLoopsDir + QStringLiteral("/captured");
    m_pGrooveBank->configureCapturedPersistence(persistCaptured, capturedDir);

    const QStringList grooveDirs = {
            grooveLoopsDir,
            m_pConfig->getSettingsPath() + QStringLiteral("/groove_loops"),
            m_pConfig->getResourcePath() + QStringLiteral("/groove_loops"),
    };
    std::array<QString, mixxx::groove::kNumGrooveSlots> explicitSlotFiles;
    for (int i = 0; i < mixxx::groove::kNumGrooveSlots; ++i) {
        explicitSlotFiles[static_cast<std::size_t>(i)] = m_pConfig->getValue<QString>(
                ConfigKey(QStringLiteral("[DrumSwap]"),
                        QStringLiteral("slot_%1_file").arg(i)),
                QString()).trimmed();
    }
    const QString slotsMetaPath = grooveLoopsDir + QStringLiteral("/slots_meta.json");
    const double initialSampleRate = ControlObject::get(
            ConfigKey(QStringLiteral("[App]"), QStringLiteral("samplerate")));
    m_pGrooveBank->loadPresetsFromDirectoriesAsync(
            grooveDirs,
            initialSampleRate > 0.0 ? initialSampleRate : 44100.0,
            false,
            explicitSlotFiles,
            slotsMetaPath);

    const QStringList aiModelDirs = {
            m_pConfig->getSettingsPath() + QStringLiteral("/models"),
            m_pConfig->getResourcePath() + QStringLiteral("/models"),
    };
    const int aiCacheMb = std::clamp(
            m_pConfig->getValue(ConfigKey(QStringLiteral("[DrumSwap]"),
                                        QStringLiteral("ai_stem_cache_mb")),
                    1024),
            256,
            4096);
    const QString aiBackendStr = m_pConfig->getValue<QString>(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_stem_backend")),
            QStringLiteral("auto"));
    const auto aiBackendPref = mixxx::groove::ai::parseBackendPreference(aiBackendStr);
    const int aiCpuThreads = std::clamp(
            m_pConfig->getValue(ConfigKey(QStringLiteral("[DrumSwap]"),
                                        QStringLiteral("ai_stem_cpu_threads")),
                    0),
            0,
            64);
    const QString aiDmlFailedFingerprint = m_pConfig->getValue<QString>(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_stem_dml_failed_fingerprint")),
            QString());
    const QString aiModelOverride = m_pConfig->getValue<QString>(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_stem_model")),
            QString());
    const QString aiFourStemModelOverride = m_pConfig->getValue<QString>(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_4stem_model")),
            QString());
    const bool aiFinishUnloaded = m_pConfig->getValue(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_stem_finish_unloaded")),
            false);
    const int savedAiStemMode = std::clamp(
            m_pConfig->getValue(ConfigKey(QStringLiteral("[DrumSwap]"),
                                        QStringLiteral("ai_stem_mode")),
                    0),
            0,
            1);
    const int savedAiStemStorage = std::clamp(
            m_pConfig->getValue(ConfigKey(QStringLiteral("[DrumSwap]"),
                                        QStringLiteral("ai_stem_storage")),
                    0),
            0,
            1);
    const QString aiStemDirOverride = m_pConfig->getValue<QString>(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_stem_dir")),
            QString());
    const QString aiStemDir = aiStemDirOverride.trimmed().isEmpty()
            ? defaultAiStemCacheDir()
            : aiStemDirOverride.trimmed();
    const bool aiStemSidecar = m_pConfig->getValue(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("ai_stem_sidecar")),
            false);
    const int aiStemBitrateKbps = std::clamp(
            m_pConfig->getValue(ConfigKey(QStringLiteral("[DrumSwap]"),
                                        QStringLiteral("ai_stem_bitrate_kbps")),
                    mixxx::groove::ai::StemMp4Writer::kDefaultBitrateKbps),
            mixxx::groove::ai::StemMp4Writer::kMinBitrateKbps,
            mixxx::groove::ai::StemMp4Writer::kMaxBitrateKbps);
    const auto aiStemCodec = mixxx::groove::ai::parseStemAudioCodec(
            m_pConfig->getValue<QString>(
                    ConfigKey(QStringLiteral("[DrumSwap]"),
                            QStringLiteral("ai_stem_codec")),
                    QStringLiteral("aac")));
    const int aiStemDiskQuotaMb = std::max(
            0,
            m_pConfig->getValue(ConfigKey(QStringLiteral("[DrumSwap]"),
                                        QStringLiteral("ai_stem_disk_quota_mb")),
                    0));

    m_pPermanentStemStore = std::make_unique<mixxx::groove::ai::PermanentStemStore>(
            aiStemDir,
            aiStemSidecar,
            aiStemCodec,
            aiStemBitrateKbps,
            static_cast<uint64_t>(aiStemDiskQuotaMb) * 1024ULL * 1024ULL);
    mixxx::groove::ai::PermanentStemStore::setActiveInstance(m_pPermanentStemStore.get());
    m_pPermanentStemStore->cleanupStaleTempFiles();
    m_pPermanentStemStore->refreshDiskMetrics();
    if (aiStemDiskQuotaMb > 0) {
        m_pPermanentStemStore->enforceDiskQuota();
    }

    kLogger.info() << "DrumSwap config: ai_stem_backend="
                   << mixxx::groove::ai::backendPreferenceToString(aiBackendPref)
                   << "ai_stem_cpu_threads=" << aiCpuThreads
                   << "ai_stem_cache_mb=" << aiCacheMb
                   << "ai_stem_mode=" << savedAiStemMode
                   << "ai_stem_storage=" << savedAiStemStorage
                   << "ai_stem_dir=" << aiStemDir
                   << "ai_stem_sidecar=" << aiStemSidecar
                   << "ai_stem_codec=" << mixxx::groove::ai::stemAudioCodecToString(aiStemCodec)
                   << "ai_stem_bitrate_kbps=" << aiStemBitrateKbps
                   << "ai_stem_disk_quota_mb=" << aiStemDiskQuotaMb
                   << "ai_stem_finish_unloaded=" << aiFinishUnloaded
                   << "persist_captured_loops=" << persistCaptured;
    m_pRamStemManager = std::make_unique<mixxx::groove::ai::RamStemManager>(
            aiModelDirs,
            static_cast<std::size_t>(aiCacheMb) * 1024ULL * 1024ULL,
            aiBackendPref,
            aiModelOverride,
            aiFourStemModelOverride,
            aiCpuThreads,
            aiDmlFailedFingerprint);
    QPointer<PlayerManager> pSelf(this);
    m_pRamStemManager->setDirectMlFallbackCallback(
            [pSelf](const QString& fingerprint, const QString& reason) {
                if (!pSelf) {
                    return;
                }
                QMetaObject::invokeMethod(
                        pSelf,
                        [pSelf, fingerprint, reason]() {
                            if (pSelf && pSelf->m_pConfig && !fingerprint.isEmpty()) {
                                pSelf->m_pConfig->setValue(
                                        ConfigKey(QStringLiteral("[DrumSwap]"),
                                                QStringLiteral("ai_stem_dml_failed_fingerprint")),
                                        fingerprint);
                                kLogger.info()
                                        << "Persisted DirectML fallback fingerprint for future startups:"
                                        << fingerprint << "reason=" << reason;
                            }
                        },
                        Qt::QueuedConnection);
            });
    m_pRamStemManager->setFinishUnloaded(aiFinishUnloaded);
    const int aiIdleReleaseSec = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(QStringLiteral("[DrumSwap]"),
                            QStringLiteral("ai_stem_idle_release_sec")),
                    mixxx::groove::ai::RamStemManager::kDefaultIdleSessionReleaseSec),
            0,
            3600);
    m_pRamStemManager->setIdleSessionReleaseSeconds(aiIdleReleaseSec);
    m_pRamStemManager->setPermanentStemStore(m_pPermanentStemStore.get());

    const bool storageAvailable =
            mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(aiStemCodec) &&
            m_pRamStemManager->isFourStemAvailable();
    // Standard NI `.stem.mp4` requires all 4 stems: promote initial mode to 4S when
    // permanent `.STEM` storage is persisted and available.
    const int effectiveInitialMode =
            (savedAiStemStorage == 1 && storageAvailable) ? 1 : savedAiStemMode;
    m_pRamStemManager->setPreferredMode(
            effectiveInitialMode == 1
                    ? mixxx::groove::ai::AiStemMode::FourStem
                    : mixxx::groove::ai::AiStemMode::TwoStem);
    m_pRamStemManager->setAutoSavePermanent(savedAiStemStorage == 1 && storageAvailable);

    const QString kGrooveCfgGroup = QStringLiteral("[DrumSwap]");
    m_pCOAiStemMode = std::make_unique<ControlPushButton>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_mode")));
    m_pCOAiStemMode->setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_pCOAiStemMode->set(static_cast<double>(effectiveInitialMode));
    connect(m_pCOAiStemMode.get(),
            &ControlObject::valueChanged,
            this,
            &PlayerManager::slotAiStemModeChanged,
            Qt::DirectConnection);

    m_pCOAiFourStemAvailable = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_4stem_available")));
    m_pCOAiFourStemAvailable->setReadOnly();
    m_pCOAiFourStemAvailable->forceSet(m_pRamStemManager->isFourStemAvailable() ? 1.0 : 0.0);

    m_pCOAiStemModeDisplay = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_mode_display")));
    m_pCOAiStemModeDisplay->setReadOnly();

    m_pCOAiStemStorage = std::make_unique<ControlPushButton>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_storage")));
    m_pCOAiStemStorage->setButtonMode(mixxx::control::ButtonMode::Toggle);
    m_pCOAiStemStorage->set(static_cast<double>(savedAiStemStorage));
    connect(m_pCOAiStemStorage.get(),
            &ControlObject::valueChanged,
            this,
            &PlayerManager::slotAiStemStorageChanged,
            Qt::DirectConnection);

    m_pCOAiStemStorageAvailable = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_storage_available")));
    m_pCOAiStemStorageAvailable->setReadOnly();
    m_pCOAiStemStorageAvailable->forceSet(storageAvailable ? 1.0 : 0.0);

    m_pCOAiStemStorageDisplay = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_storage_display")));
    m_pCOAiStemStorageDisplay->setReadOnly();

    m_pCOAiCacheTracks = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_cache_tracks")));
    m_pCOAiCacheTracks->setReadOnly();
    m_pCOAiCacheTracks->forceSet(0.0);

    m_pCOAiCacheMb = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_cache_mb")));
    m_pCOAiCacheMb->setReadOnly();
    m_pCOAiCacheMb->forceSet(0.0);

    m_pCOAiCacheLimitMb = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_cache_limit_mb")));
    m_pCOAiCacheLimitMb->setReadOnly();
    m_pCOAiCacheLimitMb->forceSet(static_cast<double>(aiCacheMb));

    m_pCOAiDiskCacheTracks = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_disk_cache_tracks")));
    m_pCOAiDiskCacheTracks->setReadOnly();
    m_pCOAiDiskCacheTracks->forceSet(0.0);

    m_pCOAiDiskCacheMb = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_disk_cache_mb")));
    m_pCOAiDiskCacheMb->setReadOnly();
    m_pCOAiDiskCacheMb->forceSet(0.0);

    m_pCOAiCacheClear = std::make_unique<ControlPushButton>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_cache_clear")));
    m_pCOAiCacheClear->setButtonMode(mixxx::control::ButtonMode::Trigger);
    connect(m_pCOAiCacheClear.get(),
            &ControlObject::valueChanged,
            this,
            &PlayerManager::slotAiCacheClear,
            Qt::DirectConnection);

    m_pCOAiBatchQueued = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_batch_queued")));
    m_pCOAiBatchQueued->setReadOnly();
    m_pCOAiBatchQueued->forceSet(0.0);

    m_pCOAiBatchActive = std::make_unique<ControlObject>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_batch_active")));
    m_pCOAiBatchActive->setReadOnly();
    m_pCOAiBatchActive->forceSet(0.0);

    m_pCOAiBatchCancel = std::make_unique<ControlPushButton>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_batch_cancel")));
    m_pCOAiBatchCancel->setButtonMode(mixxx::control::ButtonMode::Trigger);
    connect(m_pCOAiBatchCancel.get(),
            &ControlObject::valueChanged,
            this,
            &PlayerManager::slotAiBatchCancel,
            Qt::DirectConnection);

    m_pCOOpenGroovePreferences = std::make_unique<ControlPushButton>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("open_groove_preferences")));
    m_pCOOpenGroovePreferences->setButtonMode(mixxx::control::ButtonMode::Trigger);
    connect(m_pCOOpenGroovePreferences.get(),
            &ControlObject::valueChanged,
            this,
            &PlayerManager::slotOpenGroovePreferences,
            Qt::QueuedConnection);

    updateAiStemModeDisplay();
    updateAiStemStorageDisplay();
    m_reportedDiskIndexRevision =
            m_pPermanentStemStore ? m_pPermanentStemStore->indexRevision() : 0;
    updateAiCacheMetrics();

    m_pDiskStemRefreshTimer = new QTimer(this);
    m_pDiskStemRefreshTimer->setSingleShot(true);
    m_pDiskStemRefreshTimer->setInterval(400);
    connect(m_pDiskStemRefreshTimer,
            &QTimer::timeout,
            this,
            []() {
                if (StemCacheChangedBroadcaster::isCreated()) {
                    emit StemCacheChangedBroadcaster::instance()->diskStemCacheChanged();
                }
            });

    m_pGroovePollTimer = new QTimer(this);
    m_pGroovePollTimer->setInterval(20);
    connect(m_pGroovePollTimer,
            &QTimer::timeout,
            this,
            &PlayerManager::slotPollDrumSwaps);
    m_pGroovePollTimer->start();
#endif

    m_cloneTimer.start();
}

PlayerManager::~PlayerManager() {
    kLogger.debug() << "Destroying";

    const auto locker = QMutexLocker(&m_mutex);

    m_pSamplerBank->saveSamplerBankToPath(getDefaultSamplerPath(m_pConfig));
#ifdef __STEM__
    if (m_pGroovePollTimer) {
        m_pGroovePollTimer->stop();
    }
    for (Deck* pDeck : std::as_const(m_decks)) {
        if (pDeck && pDeck->getEngineDeck()) {
            pDeck->getEngineDeck()->setGrooveBank(nullptr);
            pDeck->getEngineDeck()->setRamStemManager(nullptr);
            pDeck->getEngineDeck()->setPermanentStemStore(nullptr);
        }
    }
    if (m_pRamStemManager) {
        m_pRamStemManager->setPermanentStemStore(nullptr);
    }
    if (mixxx::groove::ai::PermanentStemStore::activeInstance() == m_pPermanentStemStore.get()) {
        mixxx::groove::ai::PermanentStemStore::setActiveInstance(nullptr);
    }
#endif
    // No need to delete anything because they are all parented to us and will
    // be destroyed when we are destroyed.
    m_players.clear();
    m_decks.clear();
    m_samplers.clear();
    m_microphones.clear();
    m_auxiliaries.clear();
    // We need to delete m_pTrackAnalysisScheduler here immediately synchronously,
    // waiting for pending threads to have finished, to not kill them during exit
    delete m_pTrackAnalysisScheduler.release();
}

void PlayerManager::bindToLibrary(Library* pLibrary) {
    m_pLibrary = pLibrary;
    const auto locker = QMutexLocker(&m_mutex);
    connect(pLibrary, &Library::loadTrackToPlayer, this, &PlayerManager::slotLoadTrackToPlayer);
    connect(pLibrary,
            &Library::loadTrack,
            this,
            &PlayerManager::slotLoadTrackIntoNextAvailableDeck);
    connect(this,
            &PlayerManager::loadLocationToPlayer,
            pLibrary,
            &Library::slotLoadLocationToPlayer);
#ifdef __STEM__
    connect(pLibrary,
            &Library::preGenerateAiStems,
            this,
            &PlayerManager::slotPreGenerateAiStems);
    connect(pLibrary,
            &Library::removeAiStemsFromCache,
            this,
            &PlayerManager::slotRemoveAiStemsFromCache);
    connect(pLibrary,
            &Library::cancelAiStemBatch,
            this,
            &PlayerManager::slotCancelAiStemBatch);
#endif

    DEBUG_ASSERT(!m_pTrackAnalysisScheduler);
    m_pTrackAnalysisScheduler = pLibrary->createTrackAnalysisScheduler(
            kNumberOfAnalyzerThreads,
            AnalyzerModeFlags::WithWaveform);

    connect(m_pTrackAnalysisScheduler.get(), &TrackAnalysisScheduler::trackProgress,
            this, &PlayerManager::onTrackAnalysisProgress);
    connect(m_pTrackAnalysisScheduler.get(), &TrackAnalysisScheduler::finished,
            this, &PlayerManager::onTrackAnalysisFinished);

    // Connect the player to the analyzer queue so that loaded tracks are
    // analyzed.
    foreach(Deck* pDeck, m_decks) {
        connect(pDeck, &BaseTrackPlayer::newTrackLoaded, this, &PlayerManager::slotAnalyzeTrack);
    }

    // Connect the player to the analyzer queue so that loaded tracks are
    // analyzed.
    foreach(Sampler* pSampler, m_samplers) {
        connect(pSampler, &BaseTrackPlayer::newTrackLoaded, this, &PlayerManager::slotAnalyzeTrack);
    }

    // Connect the player to the analyzer queue so that loaded tracks are
    // analyzed.
    foreach (PreviewDeck* pPreviewDeck, m_previewDecks) {
        connect(pPreviewDeck,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }
}

QStringList PlayerManager::getVisualPlayerGroups() {
    QStringList groups;
    for (const auto& pDeck : std::as_const(m_decks)) {
        groups.append(pDeck->getGroup());
    }
    for (const auto& pPreview : std::as_const(m_previewDecks)) {
        groups.append(pPreview->getGroup());
    }
    for (const auto& pSampler : std::as_const(m_samplers)) {
        groups.append(pSampler->getGroup());
    }
    return groups;
}

// static
bool PlayerManager::isDeckGroup(const QString& group, int* number) {
    return extractIntFromRegex(kDeckRegex, group, number);
}

// static
bool PlayerManager::isSamplerGroup(const QString& group, int* number) {
    return extractIntFromRegex(kSamplerRegex, group, number);
}

// static
bool PlayerManager::isPreviewDeckGroup(const QString& group, int* number) {
    return extractIntFromRegex(kPreviewDeckRegex, group, number);
}

void PlayerManager::slotChangeNumDecks(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;

    VERIFY_OR_DEBUG_ASSERT(num <= kMaxNumberOfDecks) {
        qWarning() << "Number of decks exceeds the maximum we expect."
                   << num << "vs" << kMaxNumberOfDecks
                   << " Refusing to add another deck. Please update util/defs.h";
        return;
    }

    // Update the soundmanager config even if the number of decks has been
    // reduced.
    m_pSoundManager->setConfiguredDeckCount(num);

    if (num < m_decks.size()) {
        // The request was invalid -- reset the value.
        kLogger.debug() << "Ignoring request to reduce the number of decks to" << num;
        return;
    }

    if (m_decks.size() < num) {
        do {
            addDeckInner();
        } while (m_decks.size() < num);
        m_pCONumDecks->setAndConfirm(m_decks.size());
        emit numberOfDecksChanged(m_decks.count());
    }
}

void PlayerManager::slotChangeNumSamplers(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_samplers.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of samplers to" << num;
        return;
    }

    while (m_samplers.size() < num) {
        addSamplerInner();
    }
    m_pCONumSamplers->setAndConfirm(m_samplers.size());
    emit numberOfSamplersChanged(m_samplers.count());
}

void PlayerManager::slotChangeNumPreviewDecks(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_previewDecks.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of preview decks to" << num;
        return;
    }
    while (m_previewDecks.size() < num) {
        addPreviewDeckInner();
    }
    m_pCONumPreviewDecks->setAndConfirm(m_previewDecks.size());
}

void PlayerManager::slotChangeNumMicrophones(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_microphones.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of microphones to" << num;
        return;
    }
    while (m_microphones.size() < num) {
        addMicrophoneInner();
    }
    m_pCONumMicrophones->setAndConfirm(m_microphones.size());
}

void PlayerManager::slotChangeNumAuxiliaries(double v) {
    const auto locker = QMutexLocker(&m_mutex);
    int num = (int)v;
    if (num < m_auxiliaries.size()) {
        // The request was invalid -- don't set the value.
        kLogger.debug() << "Ignoring request to reduce the number of auxiliaries to" << num;
        return;
    }
    while (m_auxiliaries.size() < num) {
        addAuxiliaryInner();
    }
    m_pCONumAuxiliaries->setAndConfirm(m_auxiliaries.size());
}

void PlayerManager::addDeck() {
    const auto locker = QMutexLocker(&m_mutex);
    double count = m_pCONumDecks->get() + 1;
    slotChangeNumDecks(count);
}

void PlayerManager::addConfiguredDecks() {
    slotChangeNumDecks(m_pSoundManager->getConfiguredDeckCount());
}

void PlayerManager::addDeckInner() {
    // Do not lock m_mutex here.
    ChannelHandleAndGroup handleGroup =
            m_pEngine->registerChannelGroup(groupForDeck(m_decks.count()));
    VERIFY_OR_DEBUG_ASSERT(!m_players.contains(handleGroup.handle())) {
        return;
    }

    int deckIndex = m_decks.count();

    Deck* pDeck = new Deck(this,
            m_pConfig,
            m_pEngine,
            m_pEffectsManager,
            deckIndex % 2 == 1 ? EngineChannel::RIGHT : EngineChannel::LEFT,
            handleGroup);
    connect(pDeck->getEngineDeck(),
            &EngineDeck::noPassthroughInputConfigured,
            this,
            &PlayerManager::noDeckPassthroughInputConfigured);
    connect(pDeck,
            &BaseTrackPlayer::noVinylControlInputConfigured,
            this,
            &PlayerManager::noVinylControlInputConfigured);
    connect(pDeck,
            &BaseTrackPlayer::trackUnloaded,
            this,
            &PlayerManager::slotSaveEjectedTrack);

    if (m_pTrackAnalysisScheduler) {
        connect(pDeck,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }

    m_players[handleGroup.handle()] = pDeck;
    m_decks.append(pDeck);

    // Register the deck output with SoundManager.
    m_pSoundManager->registerOutput(
            AudioOutput(AudioPathType::Deck,
                    0,
                    mixxx::audio::ChannelCount::stereo(),
                    deckIndex),
            m_pEngine);

    // Register vinyl input signal with deck for passthrough support.
    EngineDeck* pEngineDeck = pDeck->getEngineDeck();
    m_pSoundManager->registerInput(AudioInput(AudioPathType::VinylControl,
                                           0,
                                           mixxx::audio::ChannelCount::stereo(),
                                           deckIndex),
            pEngineDeck);

    // Setup equalizer and QuickEffect chain for this deck.
    m_pEffectsManager->addDeck(handleGroup);

#ifdef __STEM__
    pEngineDeck->setGrooveBank(m_pGrooveBank.get());
    pEngineDeck->setRamStemManager(m_pRamStemManager.get());
    pEngineDeck->setPermanentStemStore(m_pPermanentStemStore.get());
    // Setup stem QuickEffect chain for this deck
    for (int i = 0; i < 4; i++) {
        ChannelHandleAndGroup stemHandleGroup =
                m_pEngine->registerChannelGroup(groupForDeckStem(deckIndex, i));
        pDeck->getEngineDeck()->addStemHandle(stemHandleGroup);
        m_pEffectsManager->addStem(stemHandleGroup);
    }
#endif

    // Setup EQ ControlProxies used for resetting EQs on track load
    pDeck->setupEqControls();
}

void PlayerManager::loadSamplers() {
    m_pSamplerBank->loadSamplerBankFromPath(getDefaultSamplerPath(m_pConfig));
}

void PlayerManager::addSampler() {
    const auto locker = QMutexLocker(&m_mutex);
    double count = m_pCONumSamplers->get() + 1;
    slotChangeNumSamplers(count);
}

void PlayerManager::addSamplerInner() {
    // Do not lock m_mutex here.
    ChannelHandleAndGroup handleGroup =
            m_pEngine->registerChannelGroup(groupForSampler(m_samplers.count()));
    VERIFY_OR_DEBUG_ASSERT(!m_players.contains(handleGroup.handle())) {
        return;
    }

    // All samplers are in the center
    EngineChannel::ChannelOrientation orientation = EngineChannel::CENTER;

    Sampler* pSampler = new Sampler(this,
            m_pConfig,
            m_pEngine,
            m_pEffectsManager,
            orientation,
            handleGroup);
    if (m_pTrackAnalysisScheduler) {
        connect(pSampler,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }
    connect(pSampler,
            &BaseTrackPlayer::trackUnloaded,
            this,
            &PlayerManager::slotSaveEjectedTrack);

    m_players[handleGroup.handle()] = pSampler;
    m_samplers.append(pSampler);
}

void PlayerManager::addPreviewDeck() {
    const auto locker = QMutexLocker(&m_mutex);
    slotChangeNumPreviewDecks(m_pCONumPreviewDecks->get() + 1);
}

void PlayerManager::addPreviewDeckInner() {
    // Do not lock m_mutex here.
    ChannelHandleAndGroup handleGroup = m_pEngine->registerChannelGroup(
            groupForPreviewDeck(m_previewDecks.count()));
    VERIFY_OR_DEBUG_ASSERT(!m_players.contains(handleGroup.handle())) {
        return;
    }

    // All preview decks are in the center
    EngineChannel::ChannelOrientation orientation = EngineChannel::CENTER;

    PreviewDeck* pPreviewDeck = new PreviewDeck(this,
            m_pConfig,
            m_pEngine,
            m_pEffectsManager,
            orientation,
            handleGroup);
    if (m_pTrackAnalysisScheduler) {
        connect(pPreviewDeck,
                &BaseTrackPlayer::newTrackLoaded,
                this,
                &PlayerManager::slotAnalyzeTrack);
    }

    m_players[handleGroup.handle()] = pPreviewDeck;
    m_previewDecks.append(pPreviewDeck);
}

void PlayerManager::addMicrophone() {
    const auto locker = QMutexLocker(&m_mutex);
    slotChangeNumMicrophones(m_pCONumMicrophones->get() + 1);
}

void PlayerManager::addMicrophoneInner() {
    // Do not lock m_mutex here.
    int index = m_microphones.count();
    QString group = groupForMicrophone(index);
    Microphone* pMicrophone = new Microphone(this,
            group,
            index,
            m_pSoundManager,
            m_pEngine,
            m_pEffectsManager);
    connect(pMicrophone,
            &Microphone::noMicrophoneInputConfigured,
            this,
            &PlayerManager::noMicrophoneInputConfigured);
    m_microphones.append(pMicrophone);
}

void PlayerManager::addAuxiliary() {
    const auto locker = QMutexLocker(&m_mutex);
    slotChangeNumAuxiliaries(m_pCONumAuxiliaries->get() + 1);
}

void PlayerManager::addAuxiliaryInner() {
    // Do not lock m_mutex here.
    int index = m_auxiliaries.count();
    QString group = groupForAuxiliary(index);

    auto* pAuxiliary = new Auxiliary(
            this, group, index, m_pSoundManager, m_pEngine, m_pEffectsManager);
    connect(pAuxiliary,
            &Auxiliary::noAuxiliaryInputConfigured,
            this,
            &PlayerManager::noAuxiliaryInputConfigured);
    m_auxiliaries.append(pAuxiliary);
}

BaseTrackPlayer* PlayerManager::getPlayer(const QString& group) const {
    return getPlayer(m_pEngine->registerChannelGroup(group).handle());
}

BaseTrackPlayer* PlayerManager::getPlayer(const ChannelHandle& handle) const {
    const auto locker = QMutexLocker(&m_mutex);

    if (m_players.contains(handle)) {
        return m_players[handle];
    }
    return nullptr;
}

Deck* PlayerManager::getDeck(int deckIndex) const {
    const auto locker = QMutexLocker(&m_mutex);
    VERIFY_OR_DEBUG_ASSERT(deckIndex >= 0 && deckIndex < m_decks.size()) {
        qWarning() << "getDeck() called with invalid index:" << deckIndex;
        return nullptr;
    }
    return m_decks[deckIndex];
}

BaseTrackPlayer* PlayerManager::getDeckBase(int deckIndex) const {
    return getDeck(deckIndex);
}

PreviewDeck* PlayerManager::getPreviewDeck(int previewDeckIndex) const {
    const auto locker = QMutexLocker(&m_mutex);
    VERIFY_OR_DEBUG_ASSERT(previewDeckIndex >= 0 && previewDeckIndex < m_previewDecks.size()) {
        kLogger.warning() << "Warning getPreviewDeck() called with invalid index: "
                          << previewDeckIndex;
        return nullptr;
    }
    return m_previewDecks[previewDeckIndex];
}

Sampler* PlayerManager::getSampler(int samplerIndex) const {
    const auto locker = QMutexLocker(&m_mutex);
    VERIFY_OR_DEBUG_ASSERT(samplerIndex >= 0 && samplerIndex < m_samplers.size()) {
        kLogger.warning() << "Warning getSampler() called with invalid index: "
                          << samplerIndex;
        return nullptr;
    }
    return m_samplers[samplerIndex];
}

TrackPointer PlayerManager::getLastEjectedTrack() const {
    VERIFY_OR_DEBUG_ASSERT(m_pLibrary != nullptr) {
        return nullptr;
    }
    return m_pLibrary->trackCollectionManager()->getTrackById(m_lastEjectedTrackId);
}

TrackPointer PlayerManager::getSecondLastEjectedTrack() const {
    VERIFY_OR_DEBUG_ASSERT(m_pLibrary != nullptr) {
        return nullptr;
    }
    return m_pLibrary->trackCollectionManager()->getTrackById(m_secondLastEjectedTrackId);
}

Microphone* PlayerManager::getMicrophone(unsigned int microphone) const {
    const auto locker = QMutexLocker(&m_mutex);
    if (microphone < 1 || microphone >= static_cast<unsigned int>(m_microphones.size())) {
        kLogger.warning() << "Warning getMicrophone() called with invalid index: "
                   << microphone;
        return nullptr;
    }
    return m_microphones[microphone - 1];
}

Auxiliary* PlayerManager::getAuxiliary(unsigned int auxiliary) const {
    const auto locker = QMutexLocker(&m_mutex);
    if (auxiliary < 1 || auxiliary > static_cast<unsigned int>(m_auxiliaries.size())) {
        kLogger.warning() << "Warning getAuxiliary() called with invalid index: "
                   << auxiliary;
        return nullptr;
    }
    return m_auxiliaries[auxiliary - 1];
}

void PlayerManager::slotCloneDeck(const QString& source_group, const QString& target_group) {
    BaseTrackPlayer* pPlayer = getPlayer(target_group);

    if (pPlayer == nullptr) {
        qWarning() << "Invalid group argument " << target_group << " to slotCloneDeck.";
        return;
    }

    pPlayer->slotCloneFromGroup(source_group);
}

#ifdef __STEM__
void PlayerManager::slotLoadTrackToPlayer(TrackPointer pTrack,
        const QString& group,
        mixxx::StemChannelSelection stemMask,
        bool play) {
#else
void PlayerManager::slotLoadTrackToPlayer(
        TrackPointer pTrack, const QString& group, bool play) {
#endif
    // Do not lock mutex in this method unless it is changed to access
    // PlayerManager state.
    BaseTrackPlayer* pPlayer = getPlayer(group);

    if (pPlayer == nullptr) {
        kLogger.warning() << "Invalid group argument " << group << " to slotLoadTrackToPlayer.";
        return;
    }

    bool clone = false;
    if (isDeckGroup(group)) {
        mixxx::Duration elapsed = m_cloneTimer.restart();
        // If not present in the config, use & set the default value
        bool cloneOnDoubleTap = m_pConfig->getValue(
                ConfigKey("[Controls]", "CloneDeckOnLoadDoubleTap"), kDefaultCloneDeckOnLoad);

        // If AutoDJ is enabled, prevent it from cloning decks if the same track
        // is in the AutoDJ queue twice in a row. This can happen when the option to
        // repeat the AutoDJ queue is enabled and the user presses the "Skip now"
        // button repeatedly.
        // AutoDJProcessor is initialized after PlayerManager, so check that the
        // ControlProxy is pointing to the real ControlObject.
        if (!m_pAutoDjEnabled) {
            m_pAutoDjEnabled = make_parented<ControlProxy>("[AutoDJ]", "enabled", this);
        }
        bool autoDjSkipClone = m_pAutoDjEnabled->toBool() &&
                (pPlayer == m_decks.at(0) || pPlayer == m_decks.at(1));

        if (cloneOnDoubleTap && m_lastLoadedPlayer == group &&
                elapsed < mixxx::Duration::fromSeconds(0.5) &&
                !autoDjSkipClone) {
            // load was pressed twice quickly while [Controls],CloneDeckOnLoadDoubleTap is TRUE,
            // so clone another playing deck instead of loading the selected track
            clone = true;
        }

#ifdef __STEM__
        // Reset the QuickFx of stem to their default value
        if (m_pConfig->getValue(
                    ConfigKey("[Mixer Profile]", "stem_auto_reset"), true)) {
            ChannelHandleAndGroup handleGroup =
                    m_pEngine->getChannelGroup(groupForDeck(m_decks.count()));
            // Setup stem QuickEffect chain for this deck
            for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
                ChannelHandleAndGroup stemHandleGroup =
                        m_pEngine->registerChannelGroup(groupForDeckStem(group, stemIdx));
                m_pEffectsManager->resetStemQuickFxKnob(stemHandleGroup);
            }
        }
#endif
    } else if (isPreviewDeckGroup(group) && play) {
        // This extends/overrides the behaviour of [PreviewDeckN],LoadSelectedTrackAndPlay:
        // if the track is already loaded, toggle play/pause.
        if (pTrack == pPlayer->getLoadedTrack()) {
            auto* pPlay =
                    ControlObject::getControl(ConfigKey(group, QStringLiteral("play")));
            double newPlay = pPlay->toBool() ? 0.0 : 1.0;
            pPlay->set(newPlay);
            return;
        }
    }

    if (clone) {
        pPlayer->slotCloneDeck();
    } else {
#ifdef __STEM__
        pPlayer->slotLoadTrack(pTrack, stemMask, play);
#else
        pPlayer->slotLoadTrack(pTrack, play);
#endif
    }

    m_lastLoadedPlayer = group;
}

void PlayerManager::slotLoadLocationToPlayer(
        const QString& location, const QString& group, bool play) {
    // The library will get the track and then signal back to us to load the
    // track via slotLoadTrackToPlayer.
    emit loadLocationToPlayer(location, group, play);
}

void PlayerManager::slotLoadLocationToPlayerMaybePlay(
        const QString& location, const QString& group) {
    bool play = false;
    LoadWhenDeckPlaying loadWhenDeckPlaying = m_pConfig->getValue(
            kConfigKeyLoadWhenDeckPlaying, kDefaultLoadWhenDeckPlaying);
    switch (loadWhenDeckPlaying) {
    case LoadWhenDeckPlaying::AllowButStopDeck:
    case LoadWhenDeckPlaying::Reject:
        break;
    case LoadWhenDeckPlaying::Allow:
        if (ControlObject::get(ConfigKey(group, "play")) > 0.0) {
            // deck is currently playing, so immediately play new track
            play = true;
        }
        break;
    }
    slotLoadLocationToPlayer(location, group, play);
}

void PlayerManager::slotLoadToDeck(const QString& location, int deck) {
    slotLoadLocationToPlayer(location, groupForDeck(deck - 1), false);
}

void PlayerManager::slotLoadToPreviewDeck(const QString& location, int previewDeck) {
    slotLoadLocationToPlayer(location, groupForPreviewDeck(previewDeck - 1), false);
}

void PlayerManager::slotLoadToSampler(const QString& location, int sampler) {
    slotLoadLocationToPlayer(location, groupForSampler(sampler - 1), false);
}

void PlayerManager::slotLoadTrackIntoNextAvailableDeck(TrackPointer pTrack) {
    auto locker = QMutexLocker(&m_mutex);
    BaseTrackPlayer* pDeck = findFirstStoppedPlayerInList(m_decks);
    if (pDeck == nullptr) {
        qDebug() << "PlayerManager: No stopped deck found, not loading track!";
        return;
    }
#ifdef __STEM__
    // Reset the QuickFx of stem to their default value
    if (m_pConfig->getValue(
                ConfigKey("[Mixer Profile]", "stem_auto_reset"), true)) {
        ChannelHandleAndGroup handleGroup =
                m_pEngine->getChannelGroup(groupForDeck(m_decks.count()));
        // Setup stem QuickEffect chain for this deck
        for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
            ChannelHandleAndGroup stemHandleGroup =
                    m_pEngine->registerChannelGroup(groupForDeckStem(pDeck->getGroup(), stemIdx));
            m_pEffectsManager->resetStemQuickFxKnob(stemHandleGroup);
        }
    }
#endif

    pDeck->slotLoadTrack(pTrack,
#ifdef __STEM__
            mixxx::StemChannelSelection(),
#endif
            false);
}

void PlayerManager::slotLoadLocationIntoNextAvailableDeck(const QString& location, bool play) {
    auto locker = QMutexLocker(&m_mutex);
    BaseTrackPlayer* pDeck = findFirstStoppedPlayerInList(m_decks);
    if (pDeck == nullptr) {
        qDebug() << "PlayerManager: No stopped deck found, not loading track!";
        return;
    }

    slotLoadLocationToPlayer(location, pDeck->getGroup(), play);
}

void PlayerManager::slotLoadTrackIntoNextAvailableSampler(TrackPointer pTrack) {
    auto locker = QMutexLocker(&m_mutex);
    BaseTrackPlayer* pSampler = findFirstStoppedPlayerInList(m_samplers);
    if (pSampler == nullptr) {
        qDebug() << "PlayerManager: No stopped sampler found, not loading track!";
        return;
    }
    locker.unlock();

#ifdef __STEM__
    pSampler->slotLoadTrack(pTrack, mixxx::StemChannelSelection(), false);
#else
    pSampler->slotLoadTrack(pTrack, false);
#endif
}

void PlayerManager::slotAnalyzeTrack(TrackPointer track) {
    VERIFY_OR_DEBUG_ASSERT(track) {
        return;
    }
    if (m_pTrackAnalysisScheduler) {
        if (m_pTrackAnalysisScheduler->scheduleTrack(track->getId())) {
            m_pTrackAnalysisScheduler->resume();
        }
        // The first progress signal will suspend a running batch analysis
        // until all loaded tracks have been analyzed. Emit it once just now
        // before any signals from the analyzer queue arrive.
        emit trackAnalyzerProgress(track->getId(), kAnalyzerProgressUnknown);
    }
}

void PlayerManager::slotSaveEjectedTrack(TrackPointer track) {
    VERIFY_OR_DEBUG_ASSERT(track) {
        return;
    }
    const TrackId id = track->getId();
    if (id == m_lastEjectedTrackId) {
        return;
    }
    m_secondLastEjectedTrackId = m_lastEjectedTrackId;
    m_lastEjectedTrackId = id;
}

void PlayerManager::onTrackAnalysisProgress(TrackId trackId, AnalyzerProgress analyzerProgress) {
    emit trackAnalyzerProgress(trackId, analyzerProgress);
}

void PlayerManager::onTrackAnalysisFinished() {
    emit trackAnalyzerIdle();
}

#ifdef __STEM__
bool PlayerManager::copyAiStemChunkStatesForTrack(
        const TrackPointer& pTrack,
        std::vector<uint8_t>* pOutStates,
        SINT* pOutTotalFrames,
        SINT* pOutChunkFrames) const {
    if (!m_pRamStemManager || !pTrack) {
        if (pOutStates != nullptr) {
            pOutStates->clear();
        }
        return false;
    }
    return m_pRamStemManager->copyChunkStatesSnapshot(
            mixxx::groove::ai::RamStemManager::makeTrackKey(pTrack),
            pOutStates,
            pOutTotalFrames,
            pOutChunkFrames);
}

void PlayerManager::setRamStemManagerForTest(
        std::unique_ptr<mixxx::groove::ai::RamStemManager> pRamStemManager) {
    QList<Deck*> decksSnapshot;
    {
        const auto locker = QMutexLocker(&m_mutex);
        decksSnapshot = m_decks;
    }
    for (Deck* pDeck : std::as_const(decksSnapshot)) {
        if (pDeck && pDeck->getEngineDeck()) {
            pDeck->getEngineDeck()->setRamStemManager(nullptr);
        }
    }
    if (m_pRamStemManager) {
        m_pRamStemManager->setPermanentStemStore(nullptr);
    }
    m_pRamStemManager = std::move(pRamStemManager);
    const bool fourStemAvail =
            m_pRamStemManager && m_pRamStemManager->isFourStemAvailable();
    const auto storeCodec = m_pPermanentStemStore
            ? m_pPermanentStemStore->codec()
            : mixxx::groove::ai::StemAudioCodec::Aac;
    const bool storageAvail =
            fourStemAvail &&
            m_pPermanentStemStore != nullptr &&
            mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(storeCodec);

    if (m_pRamStemManager) {
        m_pRamStemManager->setPermanentStemStore(m_pPermanentStemStore.get());
        const bool wants4s = m_pCOAiStemMode && m_pCOAiStemMode->get() >= 0.5;
        const bool wantsDisk = m_pCOAiStemStorage && m_pCOAiStemStorage->get() >= 0.5;
        m_pRamStemManager->setPreferredMode(
                (wants4s || (wantsDisk && storageAvail))
                        ? mixxx::groove::ai::AiStemMode::FourStem
                        : mixxx::groove::ai::AiStemMode::TwoStem);
        m_pRamStemManager->setAutoSavePermanent(wantsDisk && storageAvail);
    }
    for (Deck* pDeck : std::as_const(decksSnapshot)) {
        if (pDeck && pDeck->getEngineDeck()) {
            pDeck->getEngineDeck()->setRamStemManager(m_pRamStemManager.get());
        }
    }
    if (m_pCOAiFourStemAvailable) {
        m_pCOAiFourStemAvailable->forceSet(fourStemAvail ? 1.0 : 0.0);
    }
    if (m_pCOAiStemStorageAvailable) {
        m_pCOAiStemStorageAvailable->forceSet(storageAvail ? 1.0 : 0.0);
    }
    updateAiStemModeDisplay();
    updateAiStemStorageDisplay();
    updateAiCacheMetrics();
}

void PlayerManager::setPermanentStemStoreForTest(
        std::unique_ptr<mixxx::groove::ai::PermanentStemStore> pPermanentStemStore) {
    QList<Deck*> decksSnapshot;
    {
        const auto locker = QMutexLocker(&m_mutex);
        decksSnapshot = m_decks;
    }
    for (Deck* pDeck : std::as_const(decksSnapshot)) {
        if (pDeck && pDeck->getEngineDeck()) {
            pDeck->getEngineDeck()->setPermanentStemStore(nullptr);
        }
    }
    if (m_pRamStemManager) {
        m_pRamStemManager->setPermanentStemStore(nullptr);
    }
    m_pPermanentStemStore = std::move(pPermanentStemStore);
    mixxx::groove::ai::PermanentStemStore::setActiveInstance(m_pPermanentStemStore.get());
    if (m_pPermanentStemStore) {
        m_pPermanentStemStore->cleanupStaleTempFiles();
        m_pPermanentStemStore->refreshDiskMetrics();
    }
    const bool fourStemAvail =
            m_pRamStemManager && m_pRamStemManager->isFourStemAvailable();
    const auto storeCodec = m_pPermanentStemStore
            ? m_pPermanentStemStore->codec()
            : mixxx::groove::ai::StemAudioCodec::Aac;
    const bool storageAvail =
            fourStemAvail &&
            m_pPermanentStemStore != nullptr &&
            mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(storeCodec);

    if (m_pRamStemManager) {
        m_pRamStemManager->setPermanentStemStore(m_pPermanentStemStore.get());
        const bool wantsDisk = m_pCOAiStemStorage && m_pCOAiStemStorage->get() >= 0.5;
        m_pRamStemManager->setAutoSavePermanent(wantsDisk && storageAvail);
    }
    for (Deck* pDeck : std::as_const(decksSnapshot)) {
        if (pDeck && pDeck->getEngineDeck()) {
            pDeck->getEngineDeck()->setPermanentStemStore(m_pPermanentStemStore.get());
        }
    }
    if (m_pCOAiStemStorageAvailable) {
        m_pCOAiStemStorageAvailable->forceSet(storageAvail ? 1.0 : 0.0);
    }
    updateAiStemStorageDisplay();
    updateAiCacheMetrics();
}

void PlayerManager::slotAiStemModeChanged(double v) {
    const int clamped = (v >= 0.5) ? 1 : 0;
    if (m_pConfig) {
        m_pConfig->setValue(
                ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_mode")),
                clamped);
    }
    if (m_pRamStemManager) {
        m_pRamStemManager->setPreferredMode(
                clamped == 1
                        ? mixxx::groove::ai::AiStemMode::FourStem
                        : mixxx::groove::ai::AiStemMode::TwoStem);
    }
    updateAiStemModeDisplay();

    // Propagate live 2S <-> 4S mode change to all loaded decks without holding
    // PlayerManager::m_mutex while decks acquire EngineBuffer::m_pause.
    QList<Deck*> decksSnapshot;
    {
        const auto locker = QMutexLocker(&m_mutex);
        decksSnapshot = m_decks;
    }
    for (Deck* pDeck : std::as_const(decksSnapshot)) {
        if (pDeck && pDeck->getEngineDeck()) {
            pDeck->getEngineDeck()->refreshAiStemMode();
        }
    }
    updateAiCacheMetrics();
}

void PlayerManager::slotAiStemStorageChanged(double v) {
    const int clamped = (v >= 0.5) ? 1 : 0;
    if (m_pConfig) {
        m_pConfig->setValue(
                ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("ai_stem_storage")),
                clamped);
    }
    const bool storageAvail =
            m_pCOAiStemStorageAvailable && m_pCOAiStemStorageAvailable->get() >= 0.5;
    if (m_pRamStemManager) {
        m_pRamStemManager->setAutoSavePermanent(clamped == 1 && storageAvail);
    }
    // Standard NI `.stem.mp4` requires all 4 stems: automatically promote 2S -> 4S
    // when permanent `.STEM` mode is engaged and 4-stem separation is available.
    if (clamped == 1 && storageAvail) {
        if (m_pCOAiStemMode && m_pCOAiStemMode->get() < 0.5) {
            m_pCOAiStemMode->set(1.0);
            slotAiStemModeChanged(1.0);
        }
        if (m_pRamStemManager) {
            m_pRamStemManager->triggerExportForCompletedFourStemEntries();
        }
    }
    updateAiStemStorageDisplay();
    updateAiCacheMetrics();
}

void PlayerManager::slotAiCacheClear(double v) {
    if (v <= 0.0 || !m_pRamStemManager) {
        return;
    }
    m_pRamStemManager->clearUnpinnedCache();
    updateAiCacheMetrics();
}

void PlayerManager::slotAiBatchCancel(double v) {
    if (v <= 0.0) {
        return;
    }
    cancelAiStemBatch();
}

QString PlayerManager::defaultAiModelsDir() const {
    return m_pConfig ? (m_pConfig->getSettingsPath() + QStringLiteral("/models")) : QString();
}

QString PlayerManager::defaultAiStemCacheDir() const {
    return m_pConfig ? (m_pConfig->getSettingsPath() + QStringLiteral("/stems_cache")) : QString();
}

QString PlayerManager::defaultGrooveLoopsDir() const {
    return m_pConfig ? (m_pConfig->getSettingsPath() + QStringLiteral("/groove_loops")) : QString();
}

QString PlayerManager::effectiveGrooveLoopsDir() const {
    if (!m_pConfig) {
        return {};
    }
    const QString overrideDir = m_pConfig->getValue<QString>(
            ConfigKey(QStringLiteral("[DrumSwap]"), QStringLiteral("groove_loops_dir")),
            QString()).trimmed();
    return overrideDir.isEmpty() ? defaultGrooveLoopsDir() : overrideDir;
}

void PlayerManager::applyGrooveAiPreferences() {
    if (!m_pConfig) {
        return;
    }
    const QString kGroup = QStringLiteral("[DrumSwap]");

    const int aiCacheMb = std::clamp(
            m_pConfig->getValue(ConfigKey(kGroup, QStringLiteral("ai_stem_cache_mb")), 1024),
            256,
            4096);
    const auto aiBackendPref = mixxx::groove::ai::parseBackendPreference(
            m_pConfig->getValue<QString>(
                    ConfigKey(kGroup, QStringLiteral("ai_stem_backend")),
                    QStringLiteral("auto")));
    const int aiCpuThreads = std::clamp(
            m_pConfig->getValue(ConfigKey(kGroup, QStringLiteral("ai_stem_cpu_threads")), 0),
            0,
            64);
    const bool aiFinishUnloaded = m_pConfig->getValue(
            ConfigKey(kGroup, QStringLiteral("ai_stem_finish_unloaded")), false);

    const QString aiStemDirOverride = m_pConfig->getValue<QString>(
            ConfigKey(kGroup, QStringLiteral("ai_stem_dir")), QString()).trimmed();
    const QString aiStemDir =
            aiStemDirOverride.isEmpty() ? defaultAiStemCacheDir() : aiStemDirOverride;
    const bool aiStemSidecar = m_pConfig->getValue(
            ConfigKey(kGroup, QStringLiteral("ai_stem_sidecar")), false);
    const auto aiStemCodec = mixxx::groove::ai::parseStemAudioCodec(
            m_pConfig->getValue<QString>(
                    ConfigKey(kGroup, QStringLiteral("ai_stem_codec")),
                    QStringLiteral("aac")));
    const int aiStemBitrateKbps = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(kGroup, QStringLiteral("ai_stem_bitrate_kbps")),
                    mixxx::groove::ai::StemMp4Writer::kDefaultBitrateKbps),
            mixxx::groove::ai::StemMp4Writer::kMinBitrateKbps,
            mixxx::groove::ai::StemMp4Writer::kMaxBitrateKbps);
    const int aiStemDiskQuotaMb = std::max(
            0,
            m_pConfig->getValue(
                    ConfigKey(kGroup, QStringLiteral("ai_stem_disk_quota_mb")), 0));

    const bool persistCaptured = m_pConfig->getValue(
            ConfigKey(kGroup, QStringLiteral("persist_captured_loops")), false);
    const QString grooveLoopsDir = effectiveGrooveLoopsDir();
    const QString capturedDir = grooveLoopsDir + QStringLiteral("/captured");

    if (m_pPermanentStemStore) {
        const QString oldDir = m_pPermanentStemStore->cacheDir();
        const bool oldSidecar = m_pPermanentStemStore->sidecarMode();
        m_pPermanentStemStore->reconfigure(
                aiStemDir,
                aiStemSidecar,
                aiStemCodec,
                aiStemBitrateKbps,
                static_cast<uint64_t>(aiStemDiskQuotaMb) * 1024ULL * 1024ULL);
        if (m_pRamStemManager && (oldDir != aiStemDir || oldSidecar != aiStemSidecar)) {
            m_pRamStemManager->invalidateAllDiskStates();
        }
    }

    const int aiIdleReleaseSec = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(kGroup, QStringLiteral("ai_stem_idle_release_sec")),
                    mixxx::groove::ai::RamStemManager::kDefaultIdleSessionReleaseSec),
            0,
            3600);

    if (m_pRamStemManager) {
        m_pRamStemManager->setMaxCacheBytes(
                static_cast<std::size_t>(aiCacheMb) * 1024ULL * 1024ULL);
        m_pRamStemManager->setFinishUnloaded(aiFinishUnloaded);
        m_pRamStemManager->setIdleSessionReleaseSeconds(aiIdleReleaseSec);
        if (m_pRamStemManager->backendPreference() != aiBackendPref ||
                m_pRamStemManager->cpuThreads() != aiCpuThreads) {
            m_pRamStemManager->reconfigureBackend(aiBackendPref, aiCpuThreads, false);
        }
    }

    if (m_pCOAiCacheLimitMb) {
        m_pCOAiCacheLimitMb->forceSet(static_cast<double>(aiCacheMb));
    }

    if (m_pGrooveBank) {
        const bool dirChanged = (m_pGrooveBank->capturedDir() != capturedDir);
        m_pGrooveBank->configureCapturedPersistence(persistCaptured, capturedDir);
        if (dirChanged) {
            reloadGrooveBank();
        }
    }

    const bool storageAvailable =
            mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(aiStemCodec) &&
            m_pRamStemManager && m_pRamStemManager->isFourStemAvailable();
    if (m_pCOAiStemStorageAvailable) {
        m_pCOAiStemStorageAvailable->forceSet(storageAvailable ? 1.0 : 0.0);
    }
    updateAiStemModeDisplay();
    updateAiStemStorageDisplay();
    updateAiCacheMetrics();
}

void PlayerManager::resetDirectMlFallback() {
    const QString kGroup = QStringLiteral("[DrumSwap]");
    if (m_pConfig) {
        m_pConfig->setValue(
                ConfigKey(kGroup, QStringLiteral("ai_stem_dml_failed_fingerprint")),
                QString());
    }
    if (m_pRamStemManager) {
        m_pRamStemManager->reconfigureBackend(
                m_pRamStemManager->backendPreference(),
                m_pRamStemManager->cpuThreads(),
                true);
    }
}

void PlayerManager::rescanAiModels() {
    if (!m_pConfig || !m_pRamStemManager) {
        return;
    }
    const QString kGroup = QStringLiteral("[DrumSwap]");
    const QStringList aiModelDirs = {
            defaultAiModelsDir(),
            m_pConfig->getResourcePath() + QStringLiteral("/models"),
    };
    const QString aiModelOverride = m_pConfig->getValue<QString>(
            ConfigKey(kGroup, QStringLiteral("ai_stem_model")), QString());
    const QString aiFourStemModelOverride = m_pConfig->getValue<QString>(
            ConfigKey(kGroup, QStringLiteral("ai_4stem_model")), QString());

    m_pRamStemManager->rescanModels(aiModelDirs, aiModelOverride, aiFourStemModelOverride);

    const bool fourStemAvail = m_pRamStemManager->isFourStemAvailable();
    const auto storeCodec = m_pPermanentStemStore
            ? m_pPermanentStemStore->codec()
            : mixxx::groove::ai::StemAudioCodec::Aac;
    const bool storageAvail = fourStemAvail &&
            m_pPermanentStemStore != nullptr &&
            mixxx::groove::ai::StemMp4Writer::isEncoderAvailable(storeCodec);

    if (m_pCOAiFourStemAvailable) {
        m_pCOAiFourStemAvailable->forceSet(fourStemAvail ? 1.0 : 0.0);
    }
    if (m_pCOAiStemStorageAvailable) {
        m_pCOAiStemStorageAvailable->forceSet(storageAvail ? 1.0 : 0.0);
    }
    updateAiStemModeDisplay();
    updateAiStemStorageDisplay();

    QList<Deck*> decksSnapshot;
    {
        const auto locker = QMutexLocker(&m_mutex);
        decksSnapshot = m_decks;
    }
    for (Deck* pDeck : std::as_const(decksSnapshot)) {
        if (pDeck && pDeck->getEngineDeck()) {
            pDeck->getEngineDeck()->refreshAiStemMode();
        }
    }
    updateAiCacheMetrics();
}

std::size_t PlayerManager::clearAiRamCache() {
    if (!m_pRamStemManager) {
        return 0;
    }
    const std::size_t cleared = m_pRamStemManager->clearUnpinnedCache();
    updateAiCacheMetrics();
    return cleared;
}

mixxx::groove::ai::DiskCleanupStats PlayerManager::clearAiDiskCache() {
    mixxx::groove::ai::DiskCleanupStats stats;
    if (m_pPermanentStemStore) {
        stats = m_pPermanentStemStore->clearCacheDir();
    }
    if (m_pRamStemManager) {
        m_pRamStemManager->invalidateAllDiskStates();
    }
    updateAiCacheMetrics();
    return stats;
}

mixxx::groove::ai::DiskCleanupStats PlayerManager::cleanupStaleAiDiskCache() {
    mixxx::groove::ai::DiskCleanupStats stats;
    if (m_pPermanentStemStore) {
        stats = m_pPermanentStemStore->cleanupInvalidAndStaleFiles();
    }
    updateAiCacheMetrics();
    return stats;
}

void PlayerManager::reloadGrooveBank() {
    if (!m_pGrooveBank || !m_pConfig) {
        return;
    }
    const QString grooveDir = effectiveGrooveLoopsDir();
    const bool persistCaptured = m_pConfig->getValue(
            ConfigKey(QStringLiteral("[DrumSwap]"),
                    QStringLiteral("persist_captured_loops")),
            false);
    m_pGrooveBank->configureCapturedPersistence(
            persistCaptured, grooveDir + QStringLiteral("/captured"));
    const QStringList searchDirs = {
            grooveDir,
            defaultGrooveLoopsDir(),
            m_pConfig->getResourcePath() + QStringLiteral("/groove_loops"),
    };
    std::array<QString, mixxx::groove::kNumGrooveSlots> explicitSlotFiles;
    for (int i = 0; i < mixxx::groove::kNumGrooveSlots; ++i) {
        explicitSlotFiles[static_cast<std::size_t>(i)] = m_pConfig->getValue<QString>(
                ConfigKey(QStringLiteral("[DrumSwap]"),
                        QStringLiteral("slot_%1_file").arg(i)),
                QString()).trimmed();
    }
    const QString slotsMetaPath = grooveDir + QStringLiteral("/slots_meta.json");
    const double sr = ControlObject::get(
            ConfigKey(QStringLiteral("[App]"), QStringLiteral("samplerate")));
    m_pGrooveBank->loadPresetsFromDirectoriesAsync(
            searchDirs,
            sr > 0.0 ? sr : 44100.0,
            true,
            explicitSlotFiles,
            slotsMetaPath);
}

void PlayerManager::clearGrooveSlot(int slotIndex) {
    if (slotIndex < 0 || slotIndex >= mixxx::groove::kNumGrooveSlots) {
        return;
    }
    if (m_pConfig) {
        m_pConfig->setValue(
                ConfigKey(QStringLiteral("[DrumSwap]"),
                        QStringLiteral("slot_%1_file").arg(slotIndex)),
                QString());
    }
    mixxx::groove::GrooveBank::writeSlotMetaJson(
            effectiveGrooveLoopsDir() + QStringLiteral("/slots_meta.json"),
            slotIndex,
            nullptr);
    if (m_pGrooveBank) {
        m_pGrooveBank->clearSlot(slotIndex);
    }
}

bool PlayerManager::loadGrooveSlotFromFile(int slotIndex, const QString& filePath) {
    if (!m_pGrooveBank || slotIndex < 0 || slotIndex >= mixxx::groove::kNumGrooveSlots ||
            filePath.trimmed().isEmpty()) {
        return false;
    }
    const double sr = ControlObject::get(
            ConfigKey(QStringLiteral("[App]"), QStringLiteral("samplerate")));
    const QString absPath = QFileInfo(filePath.trimmed()).absoluteFilePath();
    if (!m_pGrooveBank->loadSlotFromFile(slotIndex, absPath, sr > 0.0 ? sr : 44100.0)) {
        return false;
    }
    // Remove any older persisted captured loop in this slot so restarting or
    // clicking Reload never silently overwrites the newly loaded custom file.
    const QString capDir = m_pGrooveBank->capturedDir().isEmpty()
            ? (effectiveGrooveLoopsDir() + QStringLiteral("/captured"))
            : m_pGrooveBank->capturedDir();
    mixxx::groove::GrooveBank::removePersistedSlotFiles(slotIndex, capDir);
    if (m_pConfig) {
        m_pConfig->setValue(
                ConfigKey(QStringLiteral("[DrumSwap]"),
                        QStringLiteral("slot_%1_file").arg(slotIndex)),
                absPath);
    }
    mixxx::groove::GrooveBank::writeSlotMetaJson(
            effectiveGrooveLoopsDir() + QStringLiteral("/slots_meta.json"),
            slotIndex,
            nullptr);
    return true;
}

void PlayerManager::loadGrooveSlotFromFileAsync(
        int slotIndex,
        const QString& filePath,
        std::function<void(bool ok, bool wasTruncated)> onFinished) {
    if (!m_pGrooveBank || slotIndex < 0 || slotIndex >= mixxx::groove::kNumGrooveSlots ||
            filePath.trimmed().isEmpty()) {
        if (onFinished) {
            onFinished(false, false);
        }
        return;
    }
    const double sr = ControlObject::get(
            ConfigKey(QStringLiteral("[App]"), QStringLiteral("samplerate")));
    const QString absPath = QFileInfo(filePath.trimmed()).absoluteFilePath();
    const QString capDir = m_pGrooveBank->capturedDir().isEmpty()
            ? (effectiveGrooveLoopsDir() + QStringLiteral("/captured"))
            : m_pGrooveBank->capturedDir();
    const QString metaJsonPath = effectiveGrooveLoopsDir() + QStringLiteral("/slots_meta.json");
    QPointer<PlayerManager> weakSelf(this);

    m_pGrooveBank->loadSlotFromFileAsync(
            slotIndex,
            absPath,
            sr > 0.0 ? sr : 44100.0,
            [weakSelf, slotIndex, absPath, capDir, metaJsonPath, cb = std::move(onFinished)](
                    bool ok, bool wasTruncated) mutable {
                if (ok) {
                    mixxx::groove::GrooveBank::removePersistedSlotFiles(slotIndex, capDir);
                    mixxx::groove::GrooveBank::writeSlotMetaJson(metaJsonPath, slotIndex, nullptr);
                }
                if (!weakSelf) {
                    return;
                }
                QMetaObject::invokeMethod(
                        weakSelf.data(),
                        [weakSelf, slotIndex, absPath, ok, wasTruncated, cb = std::move(cb)]() {
                            if (ok && weakSelf && weakSelf->m_pConfig) {
                                weakSelf->m_pConfig->setValue(
                                        ConfigKey(QStringLiteral("[DrumSwap]"),
                                                QStringLiteral("slot_%1_file").arg(slotIndex)),
                                        absPath);
                            }
                            if (cb) {
                                cb(ok, wasTruncated);
                            }
                        },
                        Qt::QueuedConnection);
            });
}

bool PlayerManager::updateGrooveSlotMetadata(
        int slotIndex, const QString& name, double bpm, double numBeats) {
    if (!m_pGrooveBank) {
        return false;
    }
    return m_pGrooveBank->updateSlotMetadata(
            slotIndex,
            name,
            bpm,
            numBeats,
            effectiveGrooveLoopsDir() + QStringLiteral("/slots_meta.json"));
}

void PlayerManager::slotOpenGroovePreferences(double v) {
    if (v > 0.5) {
        emit openGroovePreferencesRequested();
    }
}

int PlayerManager::preGenerateAiStems(const TrackPointerList& tracks) {
    if (!m_pRamStemManager || tracks.isEmpty()) {
        return 0;
    }
    std::vector<mixxx::groove::ai::BatchPreAnalyzeItem> items;
    items.reserve(static_cast<std::size_t>(tracks.size()));
    for (const TrackPointer& pTrack : tracks) {
        if (!pTrack || !pTrack->getStemInfo().isEmpty()) {
            continue;
        }
        const QString loc = pTrack->getLocation();
        if (loc.isEmpty()) {
            continue;
        }
        mixxx::groove::ai::BatchPreAnalyzeItem item;
        item.trackKey = mixxx::groove::ai::RamStemManager::makeTrackKey(pTrack);
        item.fileLocation = loc;
        item.pTrack = pTrack;
        // Leave sampleRate/totalFrames = 0 so worker probes exact AudioSource geometry.
        items.push_back(std::move(item));
    }
    const int enqueued = m_pRamStemManager->enqueueBatchPreAnalysis(items);
    updateAiCacheMetrics();
    return enqueued;
}

int PlayerManager::removeAiStemsFromCache(const TrackPointerList& tracks) {
    if (!m_pPermanentStemStore || tracks.isEmpty()) {
        return 0;
    }
    int removed = 0;
    for (const TrackPointer& pTrack : tracks) {
        if (!pTrack) {
            continue;
        }
        const QString trackKey = mixxx::groove::ai::RamStemManager::makeTrackKey(pTrack);
        if (m_pPermanentStemStore->removeStemForTrack(trackKey, pTrack->getLocation())) {
            ++removed;
            if (m_pRamStemManager) {
                m_pRamStemManager->invalidateDiskStateForTrack(trackKey);
            }
        }
    }
    if (removed > 0) {
        updateAiCacheMetrics();
    }
    return removed;
}

void PlayerManager::cancelAiStemBatch() {
    if (m_pRamStemManager) {
        m_pRamStemManager->cancelBatchPreAnalysis();
    }
    updateAiCacheMetrics();
}

bool PlayerManager::hasCachedAiStemForLocationFast(const QString& location) const {
    return m_pPermanentStemStore &&
            m_pPermanentStemStore->hasCachedStemForLocationFast(location);
}

uint64_t PlayerManager::diskStemIndexRevision() const {
    return m_pPermanentStemStore ? m_pPermanentStemStore->indexRevision() : 0;
}

void PlayerManager::slotPreGenerateAiStems(const TrackPointerList& tracks) {
    preGenerateAiStems(tracks);
}

void PlayerManager::slotRemoveAiStemsFromCache(const TrackPointerList& tracks) {
    removeAiStemsFromCache(tracks);
}

void PlayerManager::slotCancelAiStemBatch() {
    cancelAiStemBatch();
}

void PlayerManager::updateAiStemModeDisplay() {
    if (!m_pCOAiStemMode || !m_pCOAiStemModeDisplay) {
        return;
    }
    const bool wantsFourStem = m_pCOAiStemMode->get() >= 0.5;
    const bool fourStemAvail =
            m_pCOAiFourStemAvailable && m_pCOAiFourStemAvailable->get() >= 0.5;
    // 0 = 2S active, 1 = 4S active, 2 = 4S requested (safe fallback to 2S)
    double display = 0.0;
    if (wantsFourStem) {
        display = fourStemAvail ? 1.0 : 2.0;
    }
    m_pCOAiStemModeDisplay->forceSet(display);
}

void PlayerManager::updateAiStemStorageDisplay() {
    if (!m_pCOAiStemStorage || !m_pCOAiStemStorageDisplay) {
        return;
    }
    const bool wantsPermanent = m_pCOAiStemStorage->get() >= 0.5;
    const bool storageAvail =
            m_pCOAiStemStorageAvailable && m_pCOAiStemStorageAvailable->get() >= 0.5;
    // 0 = RAM active, 1 = .STEM active (Step 7+), 2 = .STEM selected (using RAM until Step 7)
    double display = 0.0;
    if (wantsPermanent) {
        display = storageAvail ? 1.0 : 2.0;
    }
    m_pCOAiStemStorageDisplay->forceSet(display);
}

void PlayerManager::updateAiCacheMetrics() {
    if (m_pRamStemManager && m_pCOAiCacheTracks && m_pCOAiCacheMb) {
        const int tracks = static_cast<int>(m_pRamStemManager->cachedTrackCount());
        const int mb = static_cast<int>(
                (m_pRamStemManager->totalCachedBytes() + (512ULL * 1024ULL)) /
                (1024ULL * 1024ULL));
        if (tracks != m_reportedAiCacheTracks) {
            m_reportedAiCacheTracks = tracks;
            m_pCOAiCacheTracks->forceSet(static_cast<double>(tracks));
        }
        if (mb != m_reportedAiCacheMb) {
            m_reportedAiCacheMb = mb;
            m_pCOAiCacheMb->forceSet(static_cast<double>(mb));
        }
    }
    if (m_pPermanentStemStore && m_pCOAiDiskCacheTracks && m_pCOAiDiskCacheMb) {
        const int diskTracks = m_pPermanentStemStore->cachedTrackCount();
        const int diskMb = static_cast<int>(
                (m_pPermanentStemStore->totalDiskBytes() + (512ULL * 1024ULL)) /
                (1024ULL * 1024ULL));
        if (diskTracks != m_reportedAiDiskCacheTracks) {
            m_reportedAiDiskCacheTracks = diskTracks;
            m_pCOAiDiskCacheTracks->forceSet(static_cast<double>(diskTracks));
        }
        if (diskMb != m_reportedAiDiskCacheMb) {
            m_reportedAiDiskCacheMb = diskMb;
            m_pCOAiDiskCacheMb->forceSet(static_cast<double>(diskMb));
        }
        const uint64_t rev = m_pPermanentStemStore->indexRevision();
        if (rev != m_reportedDiskIndexRevision) {
            m_reportedDiskIndexRevision = rev;
            if (m_pDiskStemRefreshTimer) {
                m_pDiskStemRefreshTimer->start();
            }
        }
    }
    if (m_pRamStemManager && m_pCOAiBatchQueued && m_pCOAiBatchActive) {
        const int queuedRemaining = m_pRamStemManager->batchQueuedFast();
        const int batchActive = m_pRamStemManager->isBatchActiveFast() ? 1 : 0;
        if (queuedRemaining != m_reportedAiBatchQueued) {
            m_reportedAiBatchQueued = queuedRemaining;
            m_pCOAiBatchQueued->forceSet(static_cast<double>(queuedRemaining));
        }
        if (batchActive != m_reportedAiBatchActive) {
            m_reportedAiBatchActive = batchActive;
            m_pCOAiBatchActive->forceSet(static_cast<double>(batchActive));
        }
    }
}

void PlayerManager::slotPollDrumSwaps() {
    const auto locker = QMutexLocker(&m_mutex);
    int totalPublished = 0;
    for (Deck* pDeck : std::as_const(m_decks)) {
        if (pDeck && pDeck->getEngineDeck()) {
            totalPublished += pDeck->getEngineDeck()->pollDrumSwap();
        }
    }
    if (m_pGrooveBank && (totalPublished > 0 || ++m_grooveReclaimTick >= 50)) {
        m_grooveReclaimTick = 0;
        m_pGrooveBank->reclaimRetired();
        if (m_pRamStemManager) {
            m_pRamStemManager->reclaimRetired();
        }
    }
    updateAiCacheMetrics();
}
#endif

int PlayerManager::numberOfDecks() const {
    return static_cast<int>(m_pCONumDecks->get());
}

int PlayerManager::numberOfPreviewDecks() const {
    return static_cast<int>(m_pCONumPreviewDecks->get());
}

int PlayerManager::numberOfSamplers() const {
    return static_cast<int>(m_pCONumSamplers->get());
}
