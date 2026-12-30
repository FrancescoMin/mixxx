#pragma once

#include <gtest/gtest_prod.h>

#include <QList>
#include <QMap>
#include <QObject>
#include <QRecursiveMutex>
#include <cstdint>
#include <vector>

#include "analyzer/trackanalysisscheduler.h"
#include "engine/channelhandle.h"
#include "preferences/usersettings.h"
#include "track/track_decl.h"
#include "util/parented_ptr.h"
#include "util/performancetimer.h"
#include "util/types.h"

class Auxiliary;
class BaseTrackPlayer;
class ControlObject;
class ControlPushButton;
class Deck;
class EffectsManager;
class EngineMixer;
class Library;
class Microphone;
class PreviewDeck;
class Sampler;
class SamplerBank;
class SoundManager;
class ControlProxy;
class QTimer;

namespace mixxx::groove {
class GrooveBank;
namespace ai {
struct DiskCleanupStats;
class PermanentStemStore;
class RamStemManager;
} // namespace ai
} // namespace mixxx::groove

// For mocking PlayerManager
class PlayerManagerInterface : public QObject {
    Q_OBJECT
  public:
    virtual ~PlayerManagerInterface() = default;

    virtual BaseTrackPlayer* getPlayer(const QString& group) const = 0;
    virtual BaseTrackPlayer* getPlayer(const ChannelHandle& channelHandle) const = 0;

    // Get the deck as BaseTrackPlayer by its deck index
    // to allow unit test to return a mocked Deck
    virtual BaseTrackPlayer* getDeckBase(int deckIndex) const = 0;

    virtual int numberOfDecks() const = 0;

    // Get the preview deck by its index.
    virtual PreviewDeck* getPreviewDeck(int previewPlayerIndex) const = 0;

    virtual int numberOfPreviewDecks() const = 0;

    // Get the sampler by its index
    virtual Sampler* getSampler(int samplerIndex) const = 0;

    virtual int numberOfSamplers() const = 0;

  signals:
    // Emitted when the number of decks changes.
    void numberOfDecksChanged(int decks);
    void numberOfSamplersChanged(int samplers);
};

class PlayerManager : public PlayerManagerInterface {
    Q_OBJECT
  public:
    PlayerManager(UserSettingsPointer pConfig,
            SoundManager* pSoundManager,
            EffectsManager* pEffectsManager,
            EngineMixer* pEngine);
    ~PlayerManager() override;

    // Add a deck to the PlayerManager
    // (currently unused, kept for consistency with other types)
    void addDeck();

    // Add number of decks according to configuration.
    void addConfiguredDecks();

    // Add a sampler to the PlayerManager
    void addSampler();

    // Load samplers from samplers.xml file in config directory
    void loadSamplers();

    // Add a PreviewDeck to the PlayerManager
    void addPreviewDeck();

    // Add a microphone to the PlayerManager
    void addMicrophone();

    // Add an auxiliary input to the PlayerManager
    void addAuxiliary();

    // Returns true if the group is a deck group. If index is non-NULL,
    // populates it with the deck number (1-indexed).
    static bool isDeckGroup(const QString& group, int* number = nullptr);

    // Returns true if the group is a sampler group. If index is non-NULL,
    // populates it with the deck number (1-indexed).
    static bool isSamplerGroup(const QString& group, int* number = nullptr);

    // Returns true if the group is a preview deck group. If index is non-NULL,
    // populates it with the deck number (1-indexed).
    static bool isPreviewDeckGroup(const QString& group, int* number = nullptr);

    // Get a BaseTrackPlayer (Deck, Sampler or PreviewDeck) by its group.
    // Auxiliaries and microphones are not players.
    BaseTrackPlayer* getPlayer(const QString& group) const override;
    // Get a BaseTrackPlayer (Deck, Sampler or PreviewDeck) by its handle.
    BaseTrackPlayer* getPlayer(const ChannelHandle& handle) const override;

    // Get the deck by its index.
    Deck* getDeck(int deckIndex) const;
    BaseTrackPlayer* getDeckBase(int deckIndex) const override;

    // Return the number of players. Thread-safe.
    int numberOfDecks() const override;

    // Get the preview deck by its index.
    PreviewDeck* getPreviewDeck(int previewDeckIndex) const override;
    // Return the number of preview decks. Thread-safe.
    int numberOfPreviewDecks() const override;

    // Get the sampler by its index.
    Sampler* getSampler(int samplerIndex) const override;
    // Return the number of samplers. Thread-safe.
    int numberOfSamplers() const override;

    // Returns the track that was last ejected or unloaded. Can return nullptr or
    // invalid TrackId in case of error.
    TrackPointer getLastEjectedTrack() const;
    TrackPointer getSecondLastEjectedTrack() const;

    // Get the microphone by its number. Microphones are numbered starting with 1.
    Microphone* getMicrophone(unsigned int microphone) const;

    // Get the auxiliary by its number. Auxiliaries are numbered starting with 1.
    Auxiliary* getAuxiliary(unsigned int auxiliary) const;

    // Binds signals between PlayerManager and Library. The library
    // must exist at least for the lifetime of this instance.
    void bindToLibrary(Library* pLibrary);

    QStringList getVisualPlayerGroups();

    // Returns the group for the ith sampler where i is zero indexed
    static QString groupForSampler(int i) {
        DEBUG_ASSERT(i >= 0);
        return QStringLiteral("[Sampler") + QString::number(i + 1) + QChar(']');
    }

    // Returns the group for the ith deck where i is zero indexed
    static QString groupForDeck(int i) {
        DEBUG_ASSERT(i >= 0);
        return QStringLiteral("[Channel") + QString::number(i + 1) + QChar(']');
    }

#ifdef __STEM__
    // Returns the group for the deck and stem where deckIndex and stemIndex are zero based
    static QString groupForDeckStem(int deckIdx, int stemIdx) {
        DEBUG_ASSERT(deckIdx >= 0 && stemIdx >= 0 && stemIdx < mixxx::kMaxSupportedStems);
        return QStringLiteral("[Channel") + QString::number(deckIdx + 1) +
                QStringLiteral("_Stem") + QChar('1' + stemIdx) + QChar(']');
    }

    // Returns the group for the deck and stem where deckIndex and stemInde are zero based
    static QString groupForDeckStem(const QString& channel, int stemIdx) {
        DEBUG_ASSERT(!channel.isEmpty() && stemIdx >= 0 && stemIdx < mixxx::kMaxSupportedStems);
        return channel.chopped(1) +
                QStringLiteral("_Stem") + QChar('1' + stemIdx) + QChar(']');
    }

    // Thread-safe non-RT snapshot of AI stem chunk readiness states for GUI overview rendering.
    bool copyAiStemChunkStatesForTrack(
            const TrackPointer& pTrack,
            std::vector<uint8_t>* pOutStates,
            SINT* pOutTotalFrames = nullptr,
            SINT* pOutChunkFrames = nullptr) const;

    // Safely detach all decks, replace the session RamStemManager (for unit/behavioral
    // tests), re-attach all decks, and refresh AI capability ControlObjects.
    void setRamStemManagerForTest(
            std::unique_ptr<mixxx::groove::ai::RamStemManager> pRamStemManager);

    // Replace the PermanentStemStore (for isolated behavioral tests using a temp dir).
    void setPermanentStemStoreForTest(
            std::unique_ptr<mixxx::groove::ai::PermanentStemStore> pPermanentStemStore);

    mixxx::groove::ai::RamStemManager* ramStemManagerForTest() const noexcept {
        return m_pRamStemManager.get();
    }

    mixxx::groove::ai::PermanentStemStore* permanentStemStoreForTest() const noexcept {
        return m_pPermanentStemStore.get();
    }

    mixxx::groove::GrooveBank* grooveBank() const noexcept {
        return m_pGrooveBank.get();
    }

    mixxx::groove::ai::RamStemManager* ramStemManager() const noexcept {
        return m_pRamStemManager.get();
    }

    mixxx::groove::ai::PermanentStemStore* permanentStemStore() const noexcept {
        return m_pPermanentStemStore.get();
    }

    QString defaultAiModelsDir() const;
    QString defaultAiStemCacheDir() const;
    QString defaultGrooveLoopsDir() const;
    QString effectiveGrooveLoopsDir() const;

    /// Apply all `[DrumSwap]` settings from `m_pConfig` live without restart.
    void applyGrooveAiPreferences();
    void resetDirectMlFallback();
    void rescanAiModels();
    std::size_t clearAiRamCache();
    mixxx::groove::ai::DiskCleanupStats clearAiDiskCache();
    mixxx::groove::ai::DiskCleanupStats cleanupStaleAiDiskCache();
    void reloadGrooveBank();
    void clearGrooveSlot(int slotIndex);
    bool loadGrooveSlotFromFile(int slotIndex, const QString& filePath);
    void loadGrooveSlotFromFileAsync(
            int slotIndex,
            const QString& filePath,
            std::function<void(bool ok, bool wasTruncated)> onFinished = {});
    bool updateGrooveSlotMetadata(
            int slotIndex, const QString& name, double bpm, double numBeats);

    /// Library batch pre-analysis & per-track `.stem.mp4` cache management.
    int preGenerateAiStems(const TrackPointerList& tracks);
    int removeAiStemsFromCache(const TrackPointerList& tracks);
    void cancelAiStemBatch();
    bool hasCachedAiStemForLocationFast(const QString& location) const;
    uint64_t diskStemIndexRevision() const;
#endif

    // Returns the group for the ith PreviewDeck where i is zero indexed
    static QString groupForPreviewDeck(int i) {
        DEBUG_ASSERT(i >= 0);
        return QStringLiteral("[PreviewDeck") + QString::number(i + 1) + QChar(']');
    }

    // Returns the group for the ith Microphone where i is zero indexed
    static QString groupForMicrophone(int i) {
        DEBUG_ASSERT(i >= 0);
        // Before Mixxx had multiple microphone support the first microphone had
        // the group [Microphone]. For backwards compatibility we keep it that
        // way.
        if (i > 0) {
            return QStringLiteral("[Microphone") + QString::number(i + 1) + QChar(']');
        } else {
            return QStringLiteral("[Microphone]");
        }
    }

    // Returns the group for the ith Auxiliary where i is zero indexed
    static QString groupForAuxiliary(int i) {
        DEBUG_ASSERT(i >= 0);
        return QStringLiteral("[Auxiliary") + QString::number(i + 1) + QChar(']');
    }

  public slots:
    // Slots for loading tracks into a Player, which is either a Sampler or a Deck
#ifdef __STEM__
    void slotLoadTrackToPlayer(TrackPointer pTrack,
            const QString& group,
            mixxx::StemChannelSelection stemMask,
            bool play);
#else
    void slotLoadTrackToPlayer(TrackPointer pTrack, const QString& group, bool play);
#endif
    void slotLoadLocationToPlayer(const QString& location, const QString& group, bool play);
    void slotLoadLocationToPlayerMaybePlay(const QString& location, const QString& group);

    void slotCloneDeck(const QString& source_group, const QString& target_group);

    // Slots for loading tracks to decks
    void slotLoadTrackIntoNextAvailableDeck(TrackPointer pTrack);
    void slotLoadLocationIntoNextAvailableDeck(const QString& location, bool play = false);
    // Loads the location to the deck. deckNumber is 1-indexed
    void slotLoadToDeck(const QString& location, int deckNumber);

    // Loads the location to the preview deck. previewDeckNumber is 1-indexed
    void slotLoadToPreviewDeck(const QString& location, int previewDeckNumber);
    // Slots for loading tracks to samplers
    void slotLoadTrackIntoNextAvailableSampler(TrackPointer pTrack);
    // Loads the location to the sampler. samplerNumber is 1-indexed
    void slotLoadToSampler(const QString& location, int samplerNumber);

    void slotChangeNumDecks(double v);
    void slotChangeNumSamplers(double v);
    void slotChangeNumPreviewDecks(double v);
    void slotChangeNumMicrophones(double v);
    void slotChangeNumAuxiliaries(double v);

  protected slots:
    FRIEND_TEST(PlayerManagerTest, UnEjectInvalidTrackIdTest);
    FRIEND_TEST(GrooveStep4BehavioralTest, WOverviewDrawsAiChunkReadinessPixels);
    FRIEND_TEST(GrooveStep5BehavioralTest, WOverviewDrawsAiChunksWithStemCount2AndCacheMetrics);
    FRIEND_TEST(GrooveStep5BehavioralTest, EngineDeckTwoStemMuteVolumeVuAndDrumSwap);
    FRIEND_TEST(GrooveStep6BehavioralTest, EngineDeckFourStemIsolationAcapellaInstrumentalBassAndGrooveSwap);
    FRIEND_TEST(GrooveStep6BehavioralTest, LiveSwitch2STo4SAndBackOnPlayingDeckWithLateNightPanel);
    FRIEND_TEST(GrooveStep7BehavioralTest, AutoExportAndTransparentShadowLoadAcrossSimulatedRestart);
    FRIEND_TEST(GrooveStep7BehavioralTest, OnDemandSaveFromRamModeAndFallbackOnCorruptCache);
    FRIEND_TEST(GrooveStep7BehavioralTest, LateNightStorageSelectorActiveAndSaveDiskPill);
    FRIEND_TEST(GrooveStep7BehavioralTest, RealOnnxFourStemExportAndShadowLoadSmokeTest);
    void slotSaveEjectedTrack(TrackPointer track);

  private slots:
    void slotAnalyzeTrack(TrackPointer track);

    void onTrackAnalysisProgress(TrackId trackId, AnalyzerProgress analyzerProgress);
    void onTrackAnalysisFinished();
#ifdef __STEM__
    void slotPollDrumSwaps();
    void slotAiStemModeChanged(double v);
    void slotAiStemStorageChanged(double v);
    void slotAiCacheClear(double v);
    void slotAiBatchCancel(double v);
    void slotOpenGroovePreferences(double v);
    void slotPreGenerateAiStems(const TrackPointerList& tracks);
    void slotRemoveAiStemsFromCache(const TrackPointerList& tracks);
    void slotCancelAiStemBatch();
#endif

  signals:
    void loadLocationToPlayer(const QString& location, const QString& group, bool play);

    // Emitted when the user tries to enable a microphone talkover control when
    // there is no input configured.
    void noMicrophoneInputConfigured();

    // Emitted when the user tries to enable an auxiliary `main_mix` control
    // when there is no input configured.
    void noAuxiliaryInputConfigured();

    // Emitted when the user tries to enable deck passthrough when there is no
    // input configured.
    void noDeckPassthroughInputConfigured();

    // Emitted when the user tries to enable vinyl control when there is no
    // input configured.
    void noVinylControlInputConfigured();

    void trackAnalyzerProgress(TrackId trackId, AnalyzerProgress analyzerProgress);
    void trackAnalyzerIdle();
#ifdef __STEM__
    void openGroovePreferencesRequested();
#endif

  private:
    TrackPointer lookupTrack(QString location);
    // Must hold m_mutex before calling this method. Internal method that
    // creates a new deck.
    void addDeckInner();
    // Must hold m_mutex before calling this method. Internal method that
    // creates a new sampler.
    void addSamplerInner();
    // Must hold m_mutex before calling this method. Internal method that
    // creates a new preview deck.
    void addPreviewDeckInner();
    // Must hold m_mutex before calling this method. Internal method that
    // creates a new microphone.
    void addMicrophoneInner();
    // Must hold m_mutex before calling this method. Internal method that
    // creates a new auxiliary.
    void addAuxiliaryInner();

    // Used to protect access to PlayerManager state across threads.
    mutable QRecursiveMutex m_mutex;

    PerformanceTimer m_cloneTimer;
    QString m_lastLoadedPlayer;

    UserSettingsPointer m_pConfig;
    Library* m_pLibrary;
    SoundManager* m_pSoundManager;
    EffectsManager* m_pEffectsManager;
    EngineMixer* m_pEngine;
    SamplerBank* m_pSamplerBank;
#ifdef __STEM__
    void updateAiStemModeDisplay();
    void updateAiStemStorageDisplay();
    void updateAiCacheMetrics();

    std::unique_ptr<mixxx::groove::GrooveBank> m_pGrooveBank;
    std::unique_ptr<mixxx::groove::ai::PermanentStemStore> m_pPermanentStemStore;
    std::unique_ptr<mixxx::groove::ai::RamStemManager> m_pRamStemManager;
    std::unique_ptr<ControlPushButton> m_pCOAiStemMode;
    std::unique_ptr<ControlObject> m_pCOAiFourStemAvailable;
    std::unique_ptr<ControlObject> m_pCOAiStemModeDisplay;
    std::unique_ptr<ControlPushButton> m_pCOAiStemStorage;
    std::unique_ptr<ControlObject> m_pCOAiStemStorageAvailable;
    std::unique_ptr<ControlObject> m_pCOAiStemStorageDisplay;
    std::unique_ptr<ControlObject> m_pCOAiCacheTracks;
    std::unique_ptr<ControlObject> m_pCOAiCacheMb;
    std::unique_ptr<ControlObject> m_pCOAiCacheLimitMb;
    std::unique_ptr<ControlObject> m_pCOAiDiskCacheTracks;
    std::unique_ptr<ControlObject> m_pCOAiDiskCacheMb;
    std::unique_ptr<ControlPushButton> m_pCOAiCacheClear;
    std::unique_ptr<ControlObject> m_pCOAiBatchQueued;
    std::unique_ptr<ControlObject> m_pCOAiBatchActive;
    std::unique_ptr<ControlPushButton> m_pCOAiBatchCancel;
    std::unique_ptr<ControlPushButton> m_pCOOpenGroovePreferences;
    int m_reportedAiCacheTracks = -1;
    int m_reportedAiCacheMb = -1;
    int m_reportedAiDiskCacheTracks = -1;
    int m_reportedAiDiskCacheMb = -1;
    int m_reportedAiBatchQueued = -1;
    int m_reportedAiBatchActive = -1;
    uint64_t m_reportedDiskIndexRevision = 0;
    QTimer* m_pGroovePollTimer = nullptr;
    QTimer* m_pDiskStemRefreshTimer = nullptr;
    int m_grooveReclaimTick = 0;
#endif
    std::unique_ptr<ControlObject> m_pCONumDecks;
    std::unique_ptr<ControlObject> m_pCONumSamplers;
    std::unique_ptr<ControlObject> m_pCONumPreviewDecks;
    std::unique_ptr<ControlObject> m_pCONumMicrophones;
    std::unique_ptr<ControlObject> m_pCONumAuxiliaries;
    parented_ptr<ControlProxy> m_pAutoDjEnabled;

    TrackAnalysisScheduler::Pointer m_pTrackAnalysisScheduler;

    TrackId m_secondLastEjectedTrackId;
    TrackId m_lastEjectedTrackId;

    QList<Deck*> m_decks;
    QList<Sampler*> m_samplers;
    QList<PreviewDeck*> m_previewDecks;
    QList<Microphone*> m_microphones;
    QList<Auxiliary*> m_auxiliaries;
    QMap<ChannelHandle, BaseTrackPlayer*> m_players;
};
