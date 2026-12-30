#pragma once

#include <QPointer>
#include <memory>

#include "engine/groove/ai/aimodeldownloader.h"
#include "engine/groove/ai/drumsseparator.h"
#include "preferences/dialog/dlgpreferencepage.h"
#include "preferences/usersettings.h"

class PlayerManager;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSlider;
class QSpinBox;
class QTableWidget;
class QTimer;

/// Preferences page for Drum Swap & AI Stems (`[DrumSwap]` config group).
/// Exposes AI backend/models, hardware recommendation profile, RAM LRU cache,
/// permanent `.stem.mp4` disk cache, and Groove Bank loop slots with live apply.
class DlgPrefGroove : public DlgPreferencePage {
    Q_OBJECT
  public:
    DlgPrefGroove(
            QWidget* pParent,
            UserSettingsPointer pConfig,
            std::shared_ptr<PlayerManager> pPlayerManager = nullptr);
    ~DlgPrefGroove() override;

  public slots:
    void slotUpdate() override;
    void slotApply() override;
    void slotResetToDefaults() override;
    void slotShow() override;
    void slotHide() override;

  private slots:
    void slotRefreshLiveStatus();
    void slotApplyRecommendedHardwareProfile();
    void slotResetDirectMlFallback();
    void slotOpenModelsDir();
    void slotRescanModels();
    void slotDownload2sModel();
    void slotDownload4sModel();
    void slotDownloadMissingModels();
    void slotCancelModelDownload();
    void slotModelDownloadStateChanged();
    void slotModelDownloadProgress(
            mixxx::groove::ai::AiModelId id,
            qint64 bytesReceived,
            qint64 bytesTotal);
    void slotModelDownloadCompleted(
            mixxx::groove::ai::AiModelId id,
            const QString& finalPath);
    void slotModelDownloadFailed(
            mixxx::groove::ai::AiModelId id,
            const QString& errorMessage);
    void slotModelDownloadAllFinished(int succeededCount, int failedCount, bool canceled);
    void slotRamSliderChanged(int value);
    void slotRamSpinChanged(int value);
    void slotClearRamCache();
    void slotBrowseDiskCacheDir();
    void slotOpenDiskCacheDir();
    void slotCodecChanged(int index);
    void slotCleanupDiskCache();
    void slotClearDiskCache();
    void slotCancelBatchQueue();
    void slotBrowseGrooveLoopsDir();
    void slotOpenGrooveLoopsDir();
    void slotReloadGrooveLoops();
    void slotLoadGrooveSlot(int row);
    void slotEditGrooveSlot(int row);

  protected:
    void showEvent(QShowEvent* pEvent) override;
    void hideEvent(QHideEvent* pEvent) override;

  private:
    void buildUi();
    void updateCodecDependentUi();
    void refreshModelAndBackendStatus();
    void refreshModelDownloadUi();
    QString effectiveModelsDir() const;
    void refreshCacheStatus();
    void refreshGrooveSlotsTable();
    void openOrCreateDirectory(const QString& dirPath);

    UserSettingsPointer m_pConfig;
    std::shared_ptr<PlayerManager> m_pPlayerManager;
    mixxx::groove::ai::HardwareAiProfile m_hwProfile;
    QTimer* m_pRefreshTimer = nullptr;

    // Hardware recommendation banner
    QLabel* m_pHardwareSummaryLabel = nullptr;
    QLabel* m_pHardwareRecommendationLabel = nullptr;
    QPushButton* m_pApplyRecommendedBtn = nullptr;

    // AI Backend & Models
    QComboBox* m_pBackendCombo = nullptr;
    QSpinBox* m_pCpuThreadsSpin = nullptr;
    QSpinBox* m_pIdleReleaseSpin = nullptr;
    QLabel* m_pActiveBackendLabel = nullptr;
    QPushButton* m_pResetDirectMlBtn = nullptr;
    QLabel* m_pModel2sStatusLabel = nullptr;
    QPushButton* m_pDownload2sBtn = nullptr;
    QLabel* m_pModel4sStatusLabel = nullptr;
    QPushButton* m_pDownload4sBtn = nullptr;
    QLineEdit* m_pModelsDirEdit = nullptr;
    QPushButton* m_pOpenModelsDirBtn = nullptr;
    QPushButton* m_pRescanModelsBtn = nullptr;
    QPushButton* m_pDownloadMissingBtn = nullptr;
    QWidget* m_pModelDownloadRow = nullptr;
    QProgressBar* m_pModelDownloadBar = nullptr;
    QPushButton* m_pCancelDownloadBtn = nullptr;
    QLabel* m_pModelDownloadErrorLabel = nullptr;
    mixxx::groove::ai::AiModelDownloader* m_pModelDownloader = nullptr;
    QString m_lastModelDownloadMessage;

    // RAM Cache
    QSlider* m_pRamCacheSlider = nullptr;
    QSpinBox* m_pRamCacheSpin = nullptr;
    QProgressBar* m_pRamUsageBar = nullptr;
    QLabel* m_pRamUsageLabel = nullptr;
    QCheckBox* m_pFinishUnloadedCheck = nullptr;
    QPushButton* m_pClearRamBtn = nullptr;

    // Disk Cache (.stem.mp4)
    QLineEdit* m_pDiskDirEdit = nullptr;
    QPushButton* m_pBrowseDiskDirBtn = nullptr;
    QPushButton* m_pOpenDiskDirBtn = nullptr;
    QCheckBox* m_pSidecarCheck = nullptr;
    QComboBox* m_pCodecCombo = nullptr;
    QComboBox* m_pBitrateCombo = nullptr;
    QSpinBox* m_pDiskQuotaSpin = nullptr;
    QLabel* m_pDiskUsageLabel = nullptr;
    QLabel* m_pBatchStatusLabel = nullptr;
    QPushButton* m_pCancelBatchBtn = nullptr;
    QPushButton* m_pCleanupDiskBtn = nullptr;
    QPushButton* m_pClearDiskBtn = nullptr;

    // Drum Swap Bank
    QLineEdit* m_pGrooveDirEdit = nullptr;
    QPushButton* m_pBrowseGrooveDirBtn = nullptr;
    QPushButton* m_pOpenGrooveDirBtn = nullptr;
    QPushButton* m_pReloadGrooveBtn = nullptr;
    QCheckBox* m_pPersistCapturedCheck = nullptr;
    QTableWidget* m_pSlotsTable = nullptr;
};
