#include "preferences/dialog/dlgprefgroove.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

#include "control/controlobject.h"
#include "engine/groove/ai/aimodeldownloader.h"
#include "engine/groove/ai/onnxdrumsseparator.h"
#include "engine/groove/ai/permanentstemstore.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "engine/groove/ai/stemmp4writer.h"
#include "engine/groove/groovebank.h"
#include "mixer/playermanager.h"
#include "moc_dlgprefgroove.cpp"

namespace {

const QString kGrooveCfgGroup = QStringLiteral("[DrumSwap]");
constexpr int kDefaultRamCacheMb = 1024;
constexpr int kMinRamCacheMb = 256;
constexpr int kMaxRamCacheMb = 4096;
constexpr int kRefreshIntervalMs = 500;

QString formatFileSizeMb(const QString& path) {
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        return {};
    }
    const double mb = static_cast<double>(fi.size()) / (1024.0 * 1024.0);
    return QStringLiteral("%1 (%2 MB)")
            .arg(fi.fileName(), QString::number(mb, 'f', 1));
}

QString formatBytesMb(qint64 bytes) {
    const double mb = static_cast<double>(std::max<qint64>(0, bytes)) / (1024.0 * 1024.0);
    return QStringLiteral("%1 MB").arg(QString::number(mb, 'f', 1));
}

int roundedMb(qint64 bytes) {
    return static_cast<int>(std::round(static_cast<double>(bytes) / (1024.0 * 1024.0)));
}

} // namespace

DlgPrefGroove::DlgPrefGroove(
        QWidget* pParent,
        UserSettingsPointer pConfig,
        std::shared_ptr<PlayerManager> pPlayerManager)
        : DlgPreferencePage(pParent),
          m_pConfig(std::move(pConfig)),
          m_pPlayerManager(std::move(pPlayerManager)),
          m_hwProfile(mixxx::groove::ai::OnnxDrumsSeparator::detectHardwareAiProfile()),
          m_pModelDownloader(new mixxx::groove::ai::AiModelDownloader(this)) {
    setObjectName(QStringLiteral("DlgPrefGroove"));
    buildUi();

    connect(m_pModelDownloader,
            &mixxx::groove::ai::AiModelDownloader::stateChanged,
            this,
            &DlgPrefGroove::slotModelDownloadStateChanged);
    connect(m_pModelDownloader,
            &mixxx::groove::ai::AiModelDownloader::progressChanged,
            this,
            &DlgPrefGroove::slotModelDownloadProgress);
    connect(m_pModelDownloader,
            &mixxx::groove::ai::AiModelDownloader::modelCompleted,
            this,
            &DlgPrefGroove::slotModelDownloadCompleted);
    connect(m_pModelDownloader,
            &mixxx::groove::ai::AiModelDownloader::downloadFailed,
            this,
            &DlgPrefGroove::slotModelDownloadFailed);
    connect(m_pModelDownloader,
            &mixxx::groove::ai::AiModelDownloader::allFinished,
            this,
            &DlgPrefGroove::slotModelDownloadAllFinished);

    m_pRefreshTimer = new QTimer(this);
    m_pRefreshTimer->setInterval(kRefreshIntervalMs);
    connect(m_pRefreshTimer,
            &QTimer::timeout,
            this,
            &DlgPrefGroove::slotRefreshLiveStatus);

    setScrollSafeGuardForAllInputWidgets(this);
    slotUpdate();
}

DlgPrefGroove::~DlgPrefGroove() = default;

void DlgPrefGroove::buildUi() {
    auto* pRootLayout = new QVBoxLayout(this);
    pRootLayout->setSpacing(10);

    // ------------------------------------------------------------------------
    // 1. Hardware Advisor Banner
    // ------------------------------------------------------------------------
    auto* pHwGroup = new QGroupBox(tr("Hardware Profile && Recommended Mode"), this);
    auto* pHwLayout = new QVBoxLayout(pHwGroup);

    m_pHardwareSummaryLabel = new QLabel(pHwGroup);
    m_pHardwareSummaryLabel->setObjectName(QStringLiteral("grooveHardwareSummaryLabel"));
    m_pHardwareSummaryLabel->setWordWrap(true);
    const double ramGb = static_cast<double>(m_hwProfile.totalRamMb) / 1024.0;
    const QString gpuSummary = m_hwProfile.gpuDedicatedVramMb > 0
            ? QStringLiteral("%1 (%2 MB VRAM, %3)")
                      .arg(m_hwProfile.gpuName)
                      .arg(m_hwProfile.gpuDedicatedVramMb)
                      .arg(m_hwProfile.isIntegratedGpu ? tr("integrated") : tr("dedicated"))
            : QStringLiteral("%1 (%2)")
                      .arg(m_hwProfile.gpuName,
                              m_hwProfile.isIntegratedGpu ? tr("integrated") : tr("dedicated"));
    m_pHardwareSummaryLabel->setText(
            tr("Detected system: <b>%1 GB RAM</b> · <b>%2 CPU threads</b> · <b>%3</b>")
                    .arg(QString::number(ramGb, 'f', 1))
                    .arg(m_hwProfile.logicalCpuCores)
                    .arg(gpuSummary));

    m_pHardwareRecommendationLabel = new QLabel(pHwGroup);
    m_pHardwareRecommendationLabel->setObjectName(QStringLiteral("grooveHardwareRecommendationLabel"));
    m_pHardwareRecommendationLabel->setWordWrap(true);
    if (m_hwProfile.totalRamMb > 0 && m_hwProfile.totalRamMb <= 9000ULL) {
        m_pHardwareRecommendationLabel->setText(
                tr("Recommended for 8 GB RAM / integrated GPU: use <b>2S Fast</b> for live "
                   "RAM separation (or pre-generate <b>.STEM</b> files on disk for 0 ms / 0 MB "
                   "4-Stem playback), <b>1024 MB</b> RAM cache, <b>CPU</b> backend (%1 threads), "
                   "and keep <i>Finish unloaded tracks</i> OFF.")
                        .arg(m_hwProfile.recommendedCpuThreads));
    } else if (m_hwProfile.totalRamMb >= 14000ULL) {
        m_pHardwareRecommendationLabel->setText(
                tr("Recommended for 16 GB+ RAM: <b>4S Full Stems</b> with <b>2048 MB</b> RAM "
                   "cache, <b>%1</b> backend (%2 CPU threads), and optional background "
                   "pre-separation of unloaded tracks or <b>.STEM</b> disk cache.")
                        .arg(m_hwProfile.recommendedBackend == mixxx::groove::ai::BackendPreference::Auto
                                        ? tr("Auto (DirectML → CPU)")
                                        : tr("CPU"))
                        .arg(m_hwProfile.recommendedCpuThreads));
    } else {
        m_pHardwareRecommendationLabel->setText(
                tr("Recommended balanced profile: <b>1024 MB</b> RAM cache, <b>.STEM</b> disk "
                   "persistence for frequently played tracks, and <b>%1</b> CPU threads.")
                        .arg(m_hwProfile.recommendedCpuThreads));
    }

    auto* pHwBtnRow = new QHBoxLayout();
    m_pApplyRecommendedBtn = new QPushButton(tr("Apply Recommended Settings"), pHwGroup);
    m_pApplyRecommendedBtn->setObjectName(QStringLiteral("grooveApplyRecommendedBtn"));
    connect(m_pApplyRecommendedBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotApplyRecommendedHardwareProfile);
    pHwBtnRow->addWidget(m_pApplyRecommendedBtn);
    pHwBtnRow->addStretch(1);

    pHwLayout->addWidget(m_pHardwareSummaryLabel);
    pHwLayout->addWidget(m_pHardwareRecommendationLabel);
    pHwLayout->addLayout(pHwBtnRow);
    pRootLayout->addWidget(pHwGroup);

    // ------------------------------------------------------------------------
    // 2. AI Engine & Models
    // ------------------------------------------------------------------------
    auto* pAiGroup = new QGroupBox(tr("AI Stems Engine && Models"), this);
    auto* pAiForm = new QFormLayout(pAiGroup);

    m_pBackendCombo = new QComboBox(pAiGroup);
    m_pBackendCombo->setObjectName(QStringLiteral("grooveBackendCombo"));
    m_pBackendCombo->addItem(tr("Auto (DirectML GPU → CPU fallback)"), QStringLiteral("auto"));
    m_pBackendCombo->addItem(tr("DirectML GPU (Windows GPU only)"), QStringLiteral("directml"));
    m_pBackendCombo->addItem(tr("CPU (most stable on Intel Iris Xe / iGPU)"), QStringLiteral("cpu"));
    pAiForm->addRow(tr("AI Execution Backend:"), m_pBackendCombo);

    m_pCpuThreadsSpin = new QSpinBox(pAiGroup);
    m_pCpuThreadsSpin->setObjectName(QStringLiteral("grooveCpuThreadsSpin"));
    m_pCpuThreadsSpin->setRange(0, std::max(4, m_hwProfile.logicalCpuCores));
    m_pCpuThreadsSpin->setSpecialValueText(
            tr("Auto (%1 threads)").arg(m_hwProfile.recommendedCpuThreads));
    m_pCpuThreadsSpin->setToolTip(
            tr("Number of non-spinning CPU threads used by ONNX Runtime. "
               "0 = Auto balances separation speed against audio/UI stability."));
    pAiForm->addRow(tr("ONNX CPU Threads:"), m_pCpuThreadsSpin);

    m_pIdleReleaseSpin = new QSpinBox(pAiGroup);
    m_pIdleReleaseSpin->setObjectName(QStringLiteral("grooveIdleReleaseSpin"));
    m_pIdleReleaseSpin->setRange(0, 600);
    m_pIdleReleaseSpin->setSingleStep(30);
    m_pIdleReleaseSpin->setSuffix(QStringLiteral(" s"));
    m_pIdleReleaseSpin->setSpecialValueText(tr("Disabled (keep loaded)"));
    m_pIdleReleaseSpin->setToolTip(
            tr("Automatically release the ONNX Runtime session (~350–500 MB RAM) "
               "after this many seconds of inactivity. Default: 90 s."));
    pAiForm->addRow(tr("Idle Session Release:"), m_pIdleReleaseSpin);

    auto* pActiveBackendRow = new QHBoxLayout();
    m_pActiveBackendLabel = new QLabel(pAiGroup);
    m_pActiveBackendLabel->setObjectName(QStringLiteral("grooveActiveBackendLabel"));
    m_pActiveBackendLabel->setWordWrap(true);
    m_pResetDirectMlBtn = new QPushButton(tr("Retry DirectML (Reset Fallback)"), pAiGroup);
    m_pResetDirectMlBtn->setObjectName(QStringLiteral("grooveResetDirectMlBtn"));
    m_pResetDirectMlBtn->setToolTip(
            tr("Clear the persisted GPU+driver fallback cache so DirectML is tried again "
               "(useful after updating GPU drivers)."));
    connect(m_pResetDirectMlBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotResetDirectMlFallback);
    pActiveBackendRow->addWidget(m_pActiveBackendLabel, 1);
    pActiveBackendRow->addWidget(m_pResetDirectMlBtn);
    pAiForm->addRow(tr("Runtime Status:"), pActiveBackendRow);

    auto* pModel2sRow = new QHBoxLayout();
    m_pModel2sStatusLabel = new QLabel(pAiGroup);
    m_pModel2sStatusLabel->setObjectName(QStringLiteral("grooveModel2sStatusLabel"));
    m_pModel2sStatusLabel->setWordWrap(true);
    m_pDownload2sBtn = new QPushButton(tr("Download"), pAiGroup);
    m_pDownload2sBtn->setObjectName(QStringLiteral("grooveDownload2sBtn"));
    m_pDownload2sBtn->setToolTip(
            tr("Download the dedicated 2-Stem Drums specialist model (htdemucs_ft_drums.onnx) "
               "from Hugging Face with SHA-256 verification."));
    connect(m_pDownload2sBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotDownload2sModel);
    pModel2sRow->addWidget(m_pModel2sStatusLabel, 1);
    pModel2sRow->addWidget(m_pDownload2sBtn);
    pAiForm->addRow(tr("2-Stem Model (Drums):"), pModel2sRow);

    auto* pModel4sRow = new QHBoxLayout();
    m_pModel4sStatusLabel = new QLabel(pAiGroup);
    m_pModel4sStatusLabel->setObjectName(QStringLiteral("grooveModel4sStatusLabel"));
    m_pModel4sStatusLabel->setWordWrap(true);
    m_pDownload4sBtn = new QPushButton(tr("Download"), pAiGroup);
    m_pDownload4sBtn->setObjectName(QStringLiteral("grooveDownload4sBtn"));
    m_pDownload4sBtn->setToolTip(
            tr("Download the 4-Stem model (htdemucs_fp16weights.onnx) from Hugging Face with "
               "SHA-256 verification. Enables 4S, .STEM, and also works as fallback for 2S."));
    connect(m_pDownload4sBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotDownload4sModel);
    pModel4sRow->addWidget(m_pModel4sStatusLabel, 1);
    pModel4sRow->addWidget(m_pDownload4sBtn);
    pAiForm->addRow(tr("4-Stem Model (Full):"), pModel4sRow);

    auto* pModelsDirRow = new QHBoxLayout();
    m_pModelsDirEdit = new QLineEdit(pAiGroup);
    m_pModelsDirEdit->setObjectName(QStringLiteral("grooveModelsDirEdit"));
    m_pModelsDirEdit->setReadOnly(true);
    m_pOpenModelsDirBtn = new QPushButton(tr("Open Folder"), pAiGroup);
    m_pOpenModelsDirBtn->setObjectName(QStringLiteral("grooveOpenModelsDirBtn"));
    connect(m_pOpenModelsDirBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotOpenModelsDir);
    m_pRescanModelsBtn = new QPushButton(tr("Rescan"), pAiGroup);
    m_pRescanModelsBtn->setObjectName(QStringLiteral("grooveRescanModelsBtn"));
    connect(m_pRescanModelsBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotRescanModels);
    m_pDownloadMissingBtn = new QPushButton(tr("Download Missing"), pAiGroup);
    m_pDownloadMissingBtn->setObjectName(QStringLiteral("grooveDownloadMissingBtn"));
    m_pDownloadMissingBtn->setToolTip(
            tr("Download all missing AI models sequentially (4-Stem first, then 2-Stem specialist)."));
    connect(m_pDownloadMissingBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotDownloadMissingModels);
    pModelsDirRow->addWidget(m_pModelsDirEdit, 1);
    pModelsDirRow->addWidget(m_pOpenModelsDirBtn);
    pModelsDirRow->addWidget(m_pRescanModelsBtn);
    pModelsDirRow->addWidget(m_pDownloadMissingBtn);
    pAiForm->addRow(tr("Models Folder:"), pModelsDirRow);

    m_pModelDownloadRow = new QWidget(pAiGroup);
    m_pModelDownloadRow->setObjectName(QStringLiteral("grooveModelDownloadRow"));
    auto* pDlLayout = new QHBoxLayout(m_pModelDownloadRow);
    pDlLayout->setContentsMargins(0, 0, 0, 0);
    m_pModelDownloadBar = new QProgressBar(m_pModelDownloadRow);
    m_pModelDownloadBar->setObjectName(QStringLiteral("grooveModelDownloadBar"));
    m_pModelDownloadBar->setRange(0, 1000);
    m_pModelDownloadBar->setValue(0);
    m_pCancelDownloadBtn = new QPushButton(tr("Cancel"), m_pModelDownloadRow);
    m_pCancelDownloadBtn->setObjectName(QStringLiteral("grooveCancelDownloadBtn"));
    m_pCancelDownloadBtn->setToolTip(
            tr("Pause and cancel the current download (partial progress is kept for resuming later)."));
    connect(m_pCancelDownloadBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotCancelModelDownload);
    pDlLayout->addWidget(m_pModelDownloadBar, 1);
    pDlLayout->addWidget(m_pCancelDownloadBtn);
    m_pModelDownloadRow->setVisible(false);
    pAiForm->addRow(tr("Model Download:"), m_pModelDownloadRow);

    m_pModelDownloadErrorLabel = new QLabel(pAiGroup);
    m_pModelDownloadErrorLabel->setObjectName(QStringLiteral("grooveModelDownloadErrorLabel"));
    m_pModelDownloadErrorLabel->setWordWrap(true);
    m_pModelDownloadErrorLabel->setVisible(false);
    pAiForm->addRow(QString(), m_pModelDownloadErrorLabel);

    pRootLayout->addWidget(pAiGroup);

    // ------------------------------------------------------------------------
    // 3. RAM Session Cache
    // ------------------------------------------------------------------------
    auto* pRamGroup = new QGroupBox(tr("Session RAM Cache (Live AI Stems)"), this);
    auto* pRamForm = new QFormLayout(pRamGroup);

    auto* pRamLimitRow = new QHBoxLayout();
    m_pRamCacheSlider = new QSlider(Qt::Horizontal, pRamGroup);
    m_pRamCacheSlider->setObjectName(QStringLiteral("grooveRamCacheSlider"));
    m_pRamCacheSlider->setRange(kMinRamCacheMb, kMaxRamCacheMb);
    m_pRamCacheSlider->setSingleStep(128);
    m_pRamCacheSlider->setPageStep(256);

    m_pRamCacheSpin = new QSpinBox(pRamGroup);
    m_pRamCacheSpin->setObjectName(QStringLiteral("grooveRamCacheSpin"));
    m_pRamCacheSpin->setRange(kMinRamCacheMb, kMaxRamCacheMb);
    m_pRamCacheSpin->setSingleStep(128);
    m_pRamCacheSpin->setSuffix(QStringLiteral(" MB"));

    connect(m_pRamCacheSlider,
            &QSlider::valueChanged,
            this,
            &DlgPrefGroove::slotRamSliderChanged);
    connect(m_pRamCacheSpin,
            QOverload<int>::of(&QSpinBox::valueChanged),
            this,
            &DlgPrefGroove::slotRamSpinChanged);

    pRamLimitRow->addWidget(m_pRamCacheSlider, 1);
    pRamLimitRow->addWidget(m_pRamCacheSpin);
    pRamForm->addRow(tr("RAM Cache Limit:"), pRamLimitRow);

    auto* pRamUsageRow = new QHBoxLayout();
    m_pRamUsageBar = new QProgressBar(pRamGroup);
    m_pRamUsageBar->setObjectName(QStringLiteral("grooveRamUsageBar"));
    m_pRamUsageBar->setRange(0, 100);
    m_pRamUsageBar->setTextVisible(true);

    m_pRamUsageLabel = new QLabel(pRamGroup);
    m_pRamUsageLabel->setObjectName(QStringLiteral("grooveRamUsageLabel"));

    m_pClearRamBtn = new QPushButton(tr("Clear RAM Cache"), pRamGroup);
    m_pClearRamBtn->setObjectName(QStringLiteral("grooveClearRamBtn"));
    m_pClearRamBtn->setToolTip(
            tr("Evict all unpinned tracks from session RAM cache immediately "
               "(tracks currently loaded on decks remain intact)."));
    connect(m_pClearRamBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotClearRamCache);

    pRamUsageRow->addWidget(m_pRamUsageBar, 1);
    pRamUsageRow->addWidget(m_pRamUsageLabel);
    pRamUsageRow->addWidget(m_pClearRamBtn);
    pRamForm->addRow(tr("Current RAM Usage:"), pRamUsageRow);

    m_pFinishUnloadedCheck = new QCheckBox(
            tr("Continue separating unloaded tracks in background (lower priority than active decks)"),
            pRamGroup);
    m_pFinishUnloadedCheck->setObjectName(QStringLiteral("grooveFinishUnloadedCheck"));
    m_pFinishUnloadedCheck->setToolTip(
            tr("Recommended OFF on 8 GB RAM laptops; optional ON on 16 GB+ systems."));
    pRamForm->addRow(QString(), m_pFinishUnloadedCheck);

    pRootLayout->addWidget(pRamGroup);

    // ------------------------------------------------------------------------
    // 4. Permanent Disk Cache (.stem.mp4)
    // ------------------------------------------------------------------------
    auto* pDiskGroup = new QGroupBox(tr("Permanent Disk Cache (.stem.mp4)"), this);
    auto* pDiskForm = new QFormLayout(pDiskGroup);

    auto* pDiskDirRow = new QHBoxLayout();
    m_pDiskDirEdit = new QLineEdit(pDiskGroup);
    m_pDiskDirEdit->setObjectName(QStringLiteral("grooveDiskDirEdit"));
    m_pBrowseDiskDirBtn = new QPushButton(tr("Browse…"), pDiskGroup);
    m_pBrowseDiskDirBtn->setObjectName(QStringLiteral("grooveBrowseDiskDirBtn"));
    connect(m_pBrowseDiskDirBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotBrowseDiskCacheDir);
    m_pOpenDiskDirBtn = new QPushButton(tr("Open Folder"), pDiskGroup);
    m_pOpenDiskDirBtn->setObjectName(QStringLiteral("grooveOpenDiskDirBtn"));
    connect(m_pOpenDiskDirBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotOpenDiskCacheDir);
    pDiskDirRow->addWidget(m_pDiskDirEdit, 1);
    pDiskDirRow->addWidget(m_pBrowseDiskDirBtn);
    pDiskDirRow->addWidget(m_pOpenDiskDirBtn);
    pDiskForm->addRow(tr("Cache Folder:"), pDiskDirRow);

    m_pSidecarCheck = new QCheckBox(
            tr("Save .stem.mp4 sidecar next to original audio file (instead of central cache folder)"),
            pDiskGroup);
    m_pSidecarCheck->setObjectName(QStringLiteral("grooveSidecarCheck"));
    pDiskForm->addRow(QString(), m_pSidecarCheck);

    auto* pCodecRow = new QHBoxLayout();
    m_pCodecCombo = new QComboBox(pDiskGroup);
    m_pCodecCombo->setObjectName(QStringLiteral("grooveCodecCombo"));
    m_pCodecCombo->addItem(tr("AAC (recommended, compact ~18 MB/track)"), QStringLiteral("aac"));
    m_pCodecCombo->addItem(tr("ALAC (lossless, ~110 MB/track)"), QStringLiteral("alac"));
    connect(m_pCodecCombo,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this,
            &DlgPrefGroove::slotCodecChanged);

    m_pBitrateCombo = new QComboBox(pDiskGroup);
    m_pBitrateCombo->setObjectName(QStringLiteral("grooveBitrateCombo"));
    for (const int kbps : {128, 160, 192, 256, 320}) {
        m_pBitrateCombo->addItem(QStringLiteral("%1 kbps").arg(kbps), kbps);
    }
    pCodecRow->addWidget(m_pCodecCombo, 1);
    pCodecRow->addWidget(new QLabel(tr("Bitrate:"), pDiskGroup));
    pCodecRow->addWidget(m_pBitrateCombo);
    pDiskForm->addRow(tr("Audio Codec:"), pCodecRow);

    m_pDiskQuotaSpin = new QSpinBox(pDiskGroup);
    m_pDiskQuotaSpin->setObjectName(QStringLiteral("grooveDiskQuotaSpin"));
    m_pDiskQuotaSpin->setRange(0, 65536);
    m_pDiskQuotaSpin->setSingleStep(512);
    m_pDiskQuotaSpin->setSuffix(QStringLiteral(" MB"));
    m_pDiskQuotaSpin->setSpecialValueText(tr("Unlimited (0 MB)"));
    m_pDiskQuotaSpin->setToolTip(
            tr("Optional maximum disk space for the central stems cache folder. "
               "Oldest .stem.mp4 files are automatically evicted when exceeded."));
    pDiskForm->addRow(tr("Max Disk Quota:"), m_pDiskQuotaSpin);

    auto* pDiskStatusRow = new QHBoxLayout();
    m_pDiskUsageLabel = new QLabel(pDiskGroup);
    m_pDiskUsageLabel->setObjectName(QStringLiteral("grooveDiskUsageLabel"));
    m_pCleanupDiskBtn = new QPushButton(tr("Clean Stale/Corrupt"), pDiskGroup);
    m_pCleanupDiskBtn->setObjectName(QStringLiteral("grooveCleanupDiskBtn"));
    connect(m_pCleanupDiskBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotCleanupDiskCache);
    m_pClearDiskBtn = new QPushButton(tr("Clear Disk Cache…"), pDiskGroup);
    m_pClearDiskBtn->setObjectName(QStringLiteral("grooveClearDiskBtn"));
    connect(m_pClearDiskBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotClearDiskCache);
    pDiskStatusRow->addWidget(m_pDiskUsageLabel, 1);
    pDiskStatusRow->addWidget(m_pCleanupDiskBtn);
    pDiskStatusRow->addWidget(m_pClearDiskBtn);
    pDiskForm->addRow(tr("Disk Usage:"), pDiskStatusRow);

    auto* pBatchRow = new QHBoxLayout();
    m_pBatchStatusLabel = new QLabel(pDiskGroup);
    m_pBatchStatusLabel->setObjectName(QStringLiteral("grooveBatchStatusLabel"));
    m_pCancelBatchBtn = new QPushButton(tr("Cancel Batch Queue"), pDiskGroup);
    m_pCancelBatchBtn->setObjectName(QStringLiteral("grooveCancelBatchBtn"));
    connect(m_pCancelBatchBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotCancelBatchQueue);
    pBatchRow->addWidget(m_pBatchStatusLabel, 1);
    pBatchRow->addWidget(m_pCancelBatchBtn);
    pDiskForm->addRow(tr("Library Batch Queue:"), pBatchRow);

    pRootLayout->addWidget(pDiskGroup);

    // ------------------------------------------------------------------------
    // 5. Drum Swap Loop Bank (Slots 1..8)
    // ------------------------------------------------------------------------
    auto* pGrooveGroup = new QGroupBox(tr("Drum Swap — Drum Loop Bank (Slots 1–8)"), this);
    auto* pGrooveLayout = new QVBoxLayout(pGrooveGroup);

    auto* pGrooveForm = new QFormLayout();
    auto* pGrooveDirRow = new QHBoxLayout();
    m_pGrooveDirEdit = new QLineEdit(pGrooveGroup);
    m_pGrooveDirEdit->setObjectName(QStringLiteral("grooveLoopsDirEdit"));
    m_pBrowseGrooveDirBtn = new QPushButton(tr("Browse…"), pGrooveGroup);
    m_pBrowseGrooveDirBtn->setObjectName(QStringLiteral("grooveBrowseLoopsDirBtn"));
    connect(m_pBrowseGrooveDirBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotBrowseGrooveLoopsDir);
    m_pOpenGrooveDirBtn = new QPushButton(tr("Open Folder"), pGrooveGroup);
    m_pOpenGrooveDirBtn->setObjectName(QStringLiteral("grooveOpenLoopsDirBtn"));
    connect(m_pOpenGrooveDirBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotOpenGrooveLoopsDir);
    m_pReloadGrooveBtn = new QPushButton(tr("Reload Loops"), pGrooveGroup);
    m_pReloadGrooveBtn->setObjectName(QStringLiteral("grooveReloadLoopsBtn"));
    connect(m_pReloadGrooveBtn,
            &QPushButton::clicked,
            this,
            &DlgPrefGroove::slotReloadGrooveLoops);
    pGrooveDirRow->addWidget(m_pGrooveDirEdit, 1);
    pGrooveDirRow->addWidget(m_pBrowseGrooveDirBtn);
    pGrooveDirRow->addWidget(m_pOpenGrooveDirBtn);
    pGrooveDirRow->addWidget(m_pReloadGrooveBtn);
    pGrooveForm->addRow(tr("Groove Loops Folder:"), pGrooveDirRow);

    m_pPersistCapturedCheck = new QCheckBox(
            tr("Persist captured drum loops to disk (groove_loops/captured/)"),
            pGrooveGroup);
    m_pPersistCapturedCheck->setObjectName(QStringLiteral("groovePersistCapturedCheck"));
    pGrooveForm->addRow(QString(), m_pPersistCapturedCheck);
    pGrooveLayout->addLayout(pGrooveForm);

    m_pSlotsTable = new QTableWidget(mixxx::groove::kNumGrooveSlots, 5, pGrooveGroup);
    m_pSlotsTable->setObjectName(QStringLiteral("grooveSlotsTable"));
    m_pSlotsTable->setHorizontalHeaderLabels(
            {tr("Slot"), tr("Type"), tr("Name"), tr("BPM / Beats"), tr("Action")});
    m_pSlotsTable->verticalHeader()->setVisible(false);
    m_pSlotsTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_pSlotsTable->setSelectionMode(QAbstractItemView::NoSelection);
    m_pSlotsTable->horizontalHeader()->setStretchLastSection(false);
    m_pSlotsTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_pSlotsTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_pSlotsTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_pSlotsTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_pSlotsTable->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    m_pSlotsTable->setMinimumHeight(210);
    m_pSlotsTable->setMaximumHeight(245);

    for (int row = 0; row < mixxx::groove::kNumGrooveSlots; ++row) {
        m_pSlotsTable->setItem(row, 0, new QTableWidgetItem(QString::number(row + 1)));
        m_pSlotsTable->setItem(row, 1, new QTableWidgetItem(tr("Empty")));
        m_pSlotsTable->setItem(row, 2, new QTableWidgetItem(QStringLiteral("—")));
        m_pSlotsTable->setItem(row, 3, new QTableWidgetItem(QStringLiteral("—")));
        auto* pActionsWidget = new QWidget(m_pSlotsTable);
        auto* pActionsLayout = new QHBoxLayout(pActionsWidget);
        pActionsLayout->setContentsMargins(2, 1, 2, 1);
        pActionsLayout->setSpacing(3);

        auto* pLoadSlotBtn = new QPushButton(tr("Load…"), pActionsWidget);
        pLoadSlotBtn->setObjectName(QStringLiteral("grooveLoadSlotBtn_%1").arg(row));
        connect(pLoadSlotBtn, &QPushButton::clicked, this, [this, row]() {
            slotLoadGrooveSlot(row);
        });

        auto* pEditSlotBtn = new QPushButton(tr("Edit"), pActionsWidget);
        pEditSlotBtn->setObjectName(QStringLiteral("grooveEditSlotBtn_%1").arg(row));
        pEditSlotBtn->setEnabled(false);
        connect(pEditSlotBtn, &QPushButton::clicked, this, [this, row]() {
            slotEditGrooveSlot(row);
        });

        auto* pClearSlotBtn = new QPushButton(tr("Clear"), pActionsWidget);
        pClearSlotBtn->setObjectName(QStringLiteral("grooveClearSlotBtn_%1").arg(row));
        pClearSlotBtn->setEnabled(false);
        connect(pClearSlotBtn, &QPushButton::clicked, this, [this, row]() {
            if (m_pPlayerManager) {
                m_pPlayerManager->clearGrooveSlot(row);
                refreshGrooveSlotsTable();
            }
        });

        pActionsLayout->addWidget(pLoadSlotBtn);
        pActionsLayout->addWidget(pEditSlotBtn);
        pActionsLayout->addWidget(pClearSlotBtn);
        m_pSlotsTable->setCellWidget(row, 4, pActionsWidget);
    }

    pGrooveLayout->addWidget(m_pSlotsTable);
    pRootLayout->addWidget(pGrooveGroup);
    pRootLayout->addStretch(1);
}

void DlgPrefGroove::slotUpdate() {
    if (!m_pConfig) {
        return;
    }

    const QString backendStr = m_pConfig->getValue<QString>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_backend")),
            QStringLiteral("auto")).trimmed().toLower();
    int backendIdx = m_pBackendCombo->findData(backendStr);
    if (backendIdx < 0) {
        backendIdx = 0;
    }
    m_pBackendCombo->setCurrentIndex(backendIdx);

    const int cpuThreads = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_cpu_threads")), 0),
            0,
            m_pCpuThreadsSpin->maximum());
    m_pCpuThreadsSpin->setValue(cpuThreads);

    const int idleReleaseSec = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_idle_release_sec")),
                    mixxx::groove::ai::RamStemManager::kDefaultIdleSessionReleaseSec),
            0,
            m_pIdleReleaseSpin->maximum());
    m_pIdleReleaseSpin->setValue(idleReleaseSec);

    const QString modelsDir = m_pPlayerManager
            ? m_pPlayerManager->defaultAiModelsDir()
            : (m_pConfig->getSettingsPath() + QStringLiteral("/models"));
    m_pModelsDirEdit->setText(QDir::toNativeSeparators(modelsDir));

    const int ramMb = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_cache_mb")),
                    kDefaultRamCacheMb),
            kMinRamCacheMb,
            kMaxRamCacheMb);
    {
        const QSignalBlocker b1(m_pRamCacheSlider);
        const QSignalBlocker b2(m_pRamCacheSpin);
        m_pRamCacheSlider->setValue(ramMb);
        m_pRamCacheSpin->setValue(ramMb);
    }

    m_pFinishUnloadedCheck->setChecked(m_pConfig->getValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_finish_unloaded")), false));

    const QString defaultDiskDir = m_pPlayerManager
            ? m_pPlayerManager->defaultAiStemCacheDir()
            : (m_pConfig->getSettingsPath() + QStringLiteral("/stems_cache"));
    const QString diskDirOverride = m_pConfig->getValue<QString>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_dir")), QString()).trimmed();
    m_pDiskDirEdit->setText(QDir::toNativeSeparators(
            diskDirOverride.isEmpty() ? defaultDiskDir : diskDirOverride));

    m_pSidecarCheck->setChecked(m_pConfig->getValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_sidecar")), false));

    const QString codecStr = m_pConfig->getValue<QString>(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_codec")),
            QStringLiteral("aac")).trimmed().toLower();
    int codecIdx = m_pCodecCombo->findData(codecStr);
    if (codecIdx < 0) {
        codecIdx = 0;
    }
    m_pCodecCombo->setCurrentIndex(codecIdx);

    const int bitrateKbps = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_bitrate_kbps")),
                    mixxx::groove::ai::StemMp4Writer::kDefaultBitrateKbps),
            mixxx::groove::ai::StemMp4Writer::kMinBitrateKbps,
            mixxx::groove::ai::StemMp4Writer::kMaxBitrateKbps);
    int brIdx = m_pBitrateCombo->findData(bitrateKbps);
    if (brIdx < 0) {
        brIdx = m_pBitrateCombo->findData(mixxx::groove::ai::StemMp4Writer::kDefaultBitrateKbps);
    }
    if (brIdx >= 0) {
        m_pBitrateCombo->setCurrentIndex(brIdx);
    }

    const int diskQuotaMb = std::clamp(
            m_pConfig->getValue(
                    ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_disk_quota_mb")), 0),
            0,
            m_pDiskQuotaSpin->maximum());
    m_pDiskQuotaSpin->setValue(diskQuotaMb);

    const QString grooveDir = m_pPlayerManager
            ? m_pPlayerManager->effectiveGrooveLoopsDir()
            : (m_pConfig->getSettingsPath() + QStringLiteral("/groove_loops"));
    m_pGrooveDirEdit->setText(QDir::toNativeSeparators(grooveDir));

    m_pPersistCapturedCheck->setChecked(m_pConfig->getValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("persist_captured_loops")), false));

    updateCodecDependentUi();
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotApply() {
    if (!m_pConfig) {
        return;
    }

    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_backend")),
            m_pBackendCombo->currentData().toString());
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_cpu_threads")),
            m_pCpuThreadsSpin->value());
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_idle_release_sec")),
            m_pIdleReleaseSpin->value());
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_cache_mb")),
            m_pRamCacheSpin->value());
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_finish_unloaded")),
            m_pFinishUnloadedCheck->isChecked());

    const QString defaultDiskDir = m_pPlayerManager
            ? m_pPlayerManager->defaultAiStemCacheDir()
            : (m_pConfig->getSettingsPath() + QStringLiteral("/stems_cache"));
    const QString chosenDiskDir = QDir::fromNativeSeparators(m_pDiskDirEdit->text().trimmed());
    const QString storedDiskDir =
            (chosenDiskDir.isEmpty() ||
                    QDir::cleanPath(chosenDiskDir).compare(
                            QDir::cleanPath(defaultDiskDir), Qt::CaseInsensitive) == 0)
            ? QString()
            : chosenDiskDir;
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_dir")), storedDiskDir);

    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_sidecar")),
            m_pSidecarCheck->isChecked());
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_codec")),
            m_pCodecCombo->currentData().toString());
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_bitrate_kbps")),
            m_pBitrateCombo->currentData().toInt());
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_disk_quota_mb")),
            m_pDiskQuotaSpin->value());

    const QString defaultGrooveDir = m_pPlayerManager
            ? m_pPlayerManager->defaultGrooveLoopsDir()
            : (m_pConfig->getSettingsPath() + QStringLiteral("/groove_loops"));
    const QString chosenGrooveDir = QDir::fromNativeSeparators(m_pGrooveDirEdit->text().trimmed());
    const QString storedGrooveDir =
            (chosenGrooveDir.isEmpty() ||
                    QDir::cleanPath(chosenGrooveDir).compare(
                            QDir::cleanPath(defaultGrooveDir), Qt::CaseInsensitive) == 0)
            ? QString()
            : chosenGrooveDir;
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("groove_loops_dir")), storedGrooveDir);
    m_pConfig->setValue(
            ConfigKey(kGrooveCfgGroup, QStringLiteral("persist_captured_loops")),
            m_pPersistCapturedCheck->isChecked());

    if (m_pPlayerManager) {
        m_pPlayerManager->applyGrooveAiPreferences();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotResetToDefaults() {
    m_pBackendCombo->setCurrentIndex(0); // Auto
    m_pCpuThreadsSpin->setValue(0);      // Auto
    m_pIdleReleaseSpin->setValue(
            mixxx::groove::ai::RamStemManager::kDefaultIdleSessionReleaseSec);
    {
        const QSignalBlocker b1(m_pRamCacheSlider);
        const QSignalBlocker b2(m_pRamCacheSpin);
        m_pRamCacheSlider->setValue(kDefaultRamCacheMb);
        m_pRamCacheSpin->setValue(kDefaultRamCacheMb);
    }
    m_pFinishUnloadedCheck->setChecked(false);

    const QString defaultDiskDir = m_pPlayerManager
            ? m_pPlayerManager->defaultAiStemCacheDir()
            : (m_pConfig ? (m_pConfig->getSettingsPath() + QStringLiteral("/stems_cache")) : QString());
    m_pDiskDirEdit->setText(QDir::toNativeSeparators(defaultDiskDir));
    m_pSidecarCheck->setChecked(false);
    m_pCodecCombo->setCurrentIndex(0); // AAC
    const int brIdx = m_pBitrateCombo->findData(
            mixxx::groove::ai::StemMp4Writer::kDefaultBitrateKbps);
    if (brIdx >= 0) {
        m_pBitrateCombo->setCurrentIndex(brIdx);
    }
    m_pDiskQuotaSpin->setValue(0);

    const QString defaultGrooveDir = m_pPlayerManager
            ? m_pPlayerManager->defaultGrooveLoopsDir()
            : (m_pConfig ? (m_pConfig->getSettingsPath() + QStringLiteral("/groove_loops")) : QString());
    m_pGrooveDirEdit->setText(QDir::toNativeSeparators(defaultGrooveDir));
    m_pPersistCapturedCheck->setChecked(false);

    updateCodecDependentUi();
}

void DlgPrefGroove::slotShow() {
    slotRefreshLiveStatus();
    if (m_pRefreshTimer && !m_pRefreshTimer->isActive()) {
        m_pRefreshTimer->start();
    }
}

void DlgPrefGroove::slotHide() {
    if (m_pRefreshTimer && m_pRefreshTimer->isActive()) {
        m_pRefreshTimer->stop();
    }
}

void DlgPrefGroove::showEvent(QShowEvent* pEvent) {
    DlgPreferencePage::showEvent(pEvent);
    slotShow();
}

void DlgPrefGroove::hideEvent(QHideEvent* pEvent) {
    DlgPreferencePage::hideEvent(pEvent);
    slotHide();
}

void DlgPrefGroove::slotRefreshLiveStatus() {
    refreshModelAndBackendStatus();
    refreshCacheStatus();
    refreshGrooveSlotsTable();
}

void DlgPrefGroove::refreshModelAndBackendStatus() {
    if (!m_pPlayerManager || !m_pPlayerManager->ramStemManager()) {
        m_pActiveBackendLabel->setText(tr("Not initialized"));
        m_pResetDirectMlBtn->setEnabled(false);
        m_pModel2sStatusLabel->setText(tr("Unavailable"));
        m_pModel4sStatusLabel->setText(tr("Unavailable"));
        return;
    }

    auto* pMgr = m_pPlayerManager->ramStemManager();
    const auto active = pMgr->activeBackend();
    const QString persistedFp = m_pConfig
            ? m_pConfig->getValue<QString>(
                      ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_dml_failed_fingerprint")),
                      QString()).trimmed()
            : QString();

    QString statusText;
    switch (active) {
    case mixxx::groove::ai::ExecutionBackend::DirectML:
        statusText = tr("Active: DirectML GPU (%1)").arg(m_hwProfile.gpuName);
        break;
    case mixxx::groove::ai::ExecutionBackend::CpuFallback:
        if (!persistedFp.isEmpty() || pMgr->wasDirectMlSkippedByCache()) {
            statusText = tr("Active: CPU (persisted DirectML fallback for %1)")
                                 .arg(m_hwProfile.gpuName);
        } else {
            statusText = tr("Active: CPU");
        }
        break;
    case mixxx::groove::ai::ExecutionBackend::Mock:
        statusText = tr("Active: Test Mock");
        break;
    case mixxx::groove::ai::ExecutionBackend::None:
    default:
        if (!persistedFp.isEmpty() || pMgr->wasDirectMlSkippedByCache()) {
            statusText = tr("Idle (CPU selected via persisted DirectML fallback for %1)")
                                 .arg(m_hwProfile.gpuName);
        } else {
            statusText = tr("Idle (lazy-loaded on first stereo track)");
        }
        break;
    }
    m_pActiveBackendLabel->setText(statusText);
    m_pResetDirectMlBtn->setEnabled(!persistedFp.isEmpty() || pMgr->wasDirectMlSkippedByCache());

    const QString path2s = pMgr->twoStemModelPath();
    const QString path4s = pMgr->fourStemModelPath();
    const auto spec2s = mixxx::groove::ai::AiModelDownloader::specFor(
            mixxx::groove::ai::AiModelId::TwoStemDrums);
    const auto spec4s = mixxx::groove::ai::AiModelDownloader::specFor(
            mixxx::groove::ai::AiModelId::FourStemFull);
    if (path2s.isEmpty()) {
        m_pModel2sStatusLabel->setText(
                tr("Missing — %1 (~%2 MB)")
                        .arg(spec2s.fileName)
                        .arg(roundedMb(spec2s.expectedSizeBytes)));
    } else if (path2s == path4s) {
        m_pModel2sStatusLabel->setText(
                tr("Ready (shared 4S): %1").arg(formatFileSizeMb(path2s)));
    } else {
        m_pModel2sStatusLabel->setText(tr("Ready: %1").arg(formatFileSizeMb(path2s)));
    }

    if (path4s.isEmpty()) {
        m_pModel4sStatusLabel->setText(
                tr("Missing — %1 (~%2 MB) to enable 4S && .STEM")
                        .arg(spec4s.fileName)
                        .arg(roundedMb(spec4s.expectedSizeBytes)));
    } else {
        m_pModel4sStatusLabel->setText(tr("Ready: %1").arg(formatFileSizeMb(path4s)));
    }

    refreshModelDownloadUi();
}

QString DlgPrefGroove::effectiveModelsDir() const {
    const QString edited = m_pModelsDirEdit
            ? QDir::fromNativeSeparators(m_pModelsDirEdit->text().trimmed())
            : QString();
    if (!edited.isEmpty()) {
        return edited;
    }
    if (m_pPlayerManager) {
        return m_pPlayerManager->defaultAiModelsDir();
    }
    return m_pConfig ? (m_pConfig->getSettingsPath() + QStringLiteral("/models")) : QString();
}

void DlgPrefGroove::refreshModelDownloadUi() {
    if (!m_pModelDownloader || !m_pDownload2sBtn || !m_pDownload4sBtn ||
            !m_pDownloadMissingBtn || !m_pModelDownloadRow || !m_pModelDownloadBar ||
            !m_pModelDownloadErrorLabel) {
        return;
    }

    const QString modelsDir = effectiveModelsDir();
    const auto spec2s = mixxx::groove::ai::AiModelDownloader::specFor(
            mixxx::groove::ai::AiModelId::TwoStemDrums);
    const auto spec4s = mixxx::groove::ai::AiModelDownloader::specFor(
            mixxx::groove::ai::AiModelId::FourStemFull);

    auto* pMgr = m_pPlayerManager ? m_pPlayerManager->ramStemManager() : nullptr;
    const QString path2s = pMgr ? pMgr->twoStemModelPath() : QString();
    const QString path4s = pMgr ? pMgr->fourStemModelPath() : QString();
    const bool hasDedicated2s = !path2s.isEmpty() && path2s != path4s;
    const bool has4s = !path4s.isEmpty();

    auto updateModelBtn = [&](QPushButton* pBtn,
                                  const mixxx::groove::ai::AiModelSpec& spec,
                                  bool alreadyPresent,
                                  const QString& missingLabelPrefix) {
        if (alreadyPresent) {
            pBtn->setVisible(false);
            pBtn->setEnabled(false);
            return;
        }
        pBtn->setVisible(true);
        const bool queuedOrActive = m_pModelDownloader->isModelQueuedOrActive(spec.id);
        if (queuedOrActive) {
            const bool isActive = m_pModelDownloader->activeModelId() == spec.id;
            pBtn->setEnabled(false);
            if (!isActive) {
                pBtn->setText(tr("Queued"));
            } else if (m_pModelDownloader->state() ==
                    mixxx::groove::ai::AiModelDownloader::State::Verifying) {
                pBtn->setText(tr("Verifying…"));
            } else {
                pBtn->setText(tr("Downloading…"));
            }
            return;
        }
        pBtn->setEnabled(true);
        const qint64 partBytes =
                mixxx::groove::ai::AiModelDownloader::existingPartSize(modelsDir, spec.fileName);
        if (partBytes > 0 && partBytes < spec.expectedSizeBytes) {
            const qint64 remaining = spec.expectedSizeBytes - partBytes;
            pBtn->setText(tr("Resume (%1 MB)").arg(roundedMb(remaining)));
        } else {
            pBtn->setText(tr("%1 (%2 MB)")
                            .arg(missingLabelPrefix)
                            .arg(roundedMb(spec.expectedSizeBytes)));
        }
    };

    updateModelBtn(
            m_pDownload2sBtn,
            spec2s,
            hasDedicated2s,
            (!path2s.isEmpty() && path2s == path4s)
                    ? tr("Download Specialist")
                    : tr("Download"));
    updateModelBtn(m_pDownload4sBtn, spec4s, has4s, tr("Download"));

    const bool anyMissing = !hasDedicated2s || !has4s;
    const bool anyUnqueuedMissing =
            (!has4s && !m_pModelDownloader->isModelQueuedOrActive(spec4s.id)) ||
            (!hasDedicated2s && !m_pModelDownloader->isModelQueuedOrActive(spec2s.id));
    m_pDownloadMissingBtn->setVisible(anyMissing);
    m_pDownloadMissingBtn->setEnabled(anyUnqueuedMissing);

    const bool busy = m_pModelDownloader->isBusy();
    m_pModelDownloadRow->setVisible(busy);
    if (busy) {
        slotModelDownloadProgress(
                m_pModelDownloader->activeModelId(),
                m_pModelDownloader->bytesReceived(),
                m_pModelDownloader->bytesTotal());
        m_pCancelDownloadBtn->setEnabled(true);
    }

    const bool hasMsg = !m_lastModelDownloadMessage.isEmpty();
    m_pModelDownloadErrorLabel->setVisible(hasMsg);
    m_pModelDownloadErrorLabel->setText(m_lastModelDownloadMessage);
}

void DlgPrefGroove::refreshCacheStatus() {
    if (!m_pPlayerManager) {
        return;
    }

    if (auto* pMgr = m_pPlayerManager->ramStemManager()) {
        const int tracks = static_cast<int>(pMgr->cachedTrackCount());
        const int usedMb = static_cast<int>(
                (pMgr->totalCachedBytes() + (512ULL * 1024ULL)) / (1024ULL * 1024ULL));
        const int limitMb = std::max(
                1,
                static_cast<int>(pMgr->maxCacheBytes() / (1024ULL * 1024ULL)));
        const int pct = std::clamp((usedMb * 100) / limitMb, 0, 100);
        m_pRamUsageBar->setValue(pct);
        m_pRamUsageBar->setFormat(QStringLiteral("%1 / %2 MB").arg(usedMb).arg(limitMb));
        m_pRamUsageLabel->setText(tr("%1 track(s)").arg(tracks));
        m_pClearRamBtn->setEnabled(tracks > 0);

        const auto bStats = pMgr->batchStats();
        if (bStats.active) {
            m_pBatchStatusLabel->setText(
                    tr("Running: %1 track(s) remaining (%2% current, %3 done)")
                            .arg(bStats.queuedRemaining)
                            .arg(bStats.currentTrackProgressPct)
                            .arg(bStats.completedCount));
            m_pCancelBatchBtn->setEnabled(true);
        } else if (bStats.completedCount > 0 || bStats.failedCount > 0) {
            m_pBatchStatusLabel->setText(
                    tr("Idle (last batch: %1 done, %2 failed)")
                            .arg(bStats.completedCount)
                            .arg(bStats.failedCount));
            m_pCancelBatchBtn->setEnabled(false);
        } else {
            m_pBatchStatusLabel->setText(tr("Idle (right-click tracks in Library to pre-generate)"));
            m_pCancelBatchBtn->setEnabled(false);
        }
    }

    if (auto* pStore = m_pPlayerManager->permanentStemStore()) {
        const int diskTracks = pStore->cachedTrackCount();
        const double diskMb = static_cast<double>(pStore->totalDiskBytes()) / (1024.0 * 1024.0);
        m_pDiskUsageLabel->setText(
                tr("%1 track(s) · %2 MB on disk")
                        .arg(diskTracks)
                        .arg(QString::number(diskMb, 'f', 1)));
        m_pClearDiskBtn->setEnabled(diskTracks > 0);
    }
}

void DlgPrefGroove::refreshGrooveSlotsTable() {
    if (!m_pPlayerManager || !m_pPlayerManager->grooveBank() || !m_pSlotsTable) {
        return;
    }
    const auto slotsInfo = m_pPlayerManager->grooveBank()->slotInfoSnapshot();
    for (int row = 0; row < mixxx::groove::kNumGrooveSlots; ++row) {
        const auto& info = slotsInfo[static_cast<std::size_t>(row)];
        QString typeText = tr("Empty");
        if (info.state == mixxx::groove::GrooveSlotState::Preset) {
            typeText = tr("Preset");
        } else if (info.state == mixxx::groove::GrooveSlotState::Captured) {
            typeText = tr("Captured");
        }
        m_pSlotsTable->item(row, 1)->setText(typeText);
        m_pSlotsTable->item(row, 2)->setText(
                info.state == mixxx::groove::GrooveSlotState::Empty
                        ? QStringLiteral("—")
                        : info.name);
        m_pSlotsTable->item(row, 3)->setText(
                info.state == mixxx::groove::GrooveSlotState::Empty
                        ? QStringLiteral("—")
                        : QStringLiteral("%1 BPM · %2 beats")
                                  .arg(QString::number(info.bpm, 'f', 1))
                                  .arg(QString::number(info.numBeats, 'f', 0)));
        if (QWidget* pCell = m_pSlotsTable->cellWidget(row, 4)) {
            const bool occupied = (info.state != mixxx::groove::GrooveSlotState::Empty);
            if (auto* pEditBtn = pCell->findChild<QPushButton*>(
                        QStringLiteral("grooveEditSlotBtn_%1").arg(row))) {
                pEditBtn->setEnabled(occupied);
            }
            if (auto* pClearBtn = pCell->findChild<QPushButton*>(
                        QStringLiteral("grooveClearSlotBtn_%1").arg(row))) {
                pClearBtn->setEnabled(occupied);
            }
        }
    }
}

void DlgPrefGroove::updateCodecDependentUi() {
    const bool isAac = (m_pCodecCombo->currentData().toString() != QStringLiteral("alac"));
    m_pBitrateCombo->setEnabled(isAac);
}

void DlgPrefGroove::slotApplyRecommendedHardwareProfile() {
    const QString backendStr =
            mixxx::groove::ai::backendPreferenceToString(m_hwProfile.recommendedBackend);
    const int backendIdx = m_pBackendCombo->findData(backendStr);
    if (backendIdx >= 0) {
        m_pBackendCombo->setCurrentIndex(backendIdx);
    }
    m_pCpuThreadsSpin->setValue(0); // Auto
    const int recommendedIdleSec =
            (m_hwProfile.totalRamMb > 0 && m_hwProfile.totalRamMb <= 9000ULL)
            ? 180
            : ((m_hwProfile.totalRamMb >= 14000ULL)
                              ? 0
                              : mixxx::groove::ai::RamStemManager::kDefaultIdleSessionReleaseSec);
    m_pIdleReleaseSpin->setValue(recommendedIdleSec);
    {
        const QSignalBlocker b1(m_pRamCacheSlider);
        const QSignalBlocker b2(m_pRamCacheSpin);
        m_pRamCacheSlider->setValue(m_hwProfile.recommendedCacheMb);
        m_pRamCacheSpin->setValue(m_hwProfile.recommendedCacheMb);
    }
    m_pFinishUnloadedCheck->setChecked(m_hwProfile.recommendedFinishUnloaded);
    if (ControlObject* pModeCo = ControlObject::getControl(
                ConfigKey(kGrooveCfgGroup, QStringLiteral("ai_stem_mode")),
                ControlFlag::NoWarnIfMissing)) {
        pModeCo->set(m_hwProfile.recommendedMode == mixxx::groove::ai::AiStemMode::FourStem
                        ? 1.0
                        : 0.0);
    }
    slotApply();
}

void DlgPrefGroove::slotResetDirectMlFallback() {
    if (m_pPlayerManager) {
        m_pPlayerManager->resetDirectMlFallback();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::openOrCreateDirectory(const QString& dirPath) {
    if (dirPath.isEmpty()) {
        return;
    }
    QDir dir(dirPath);
    if (!dir.exists()) {
        dir.mkpath(QStringLiteral("."));
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(dir.absolutePath()));
}

void DlgPrefGroove::slotOpenModelsDir() {
    openOrCreateDirectory(QDir::fromNativeSeparators(m_pModelsDirEdit->text().trimmed()));
}

void DlgPrefGroove::slotRescanModels() {
    if (m_pPlayerManager) {
        m_pPlayerManager->rescanAiModels();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotDownload2sModel() {
    if (!m_pModelDownloader) {
        return;
    }
    m_lastModelDownloadMessage.clear();
    m_pModelDownloader->enqueueModel(
            mixxx::groove::ai::AiModelId::TwoStemDrums,
            effectiveModelsDir());
    refreshModelDownloadUi();
}

void DlgPrefGroove::slotDownload4sModel() {
    if (!m_pModelDownloader) {
        return;
    }
    m_lastModelDownloadMessage.clear();
    m_pModelDownloader->enqueueModel(
            mixxx::groove::ai::AiModelId::FourStemFull,
            effectiveModelsDir());
    refreshModelDownloadUi();
}

void DlgPrefGroove::slotDownloadMissingModels() {
    if (!m_pModelDownloader) {
        return;
    }
    m_lastModelDownloadMessage.clear();
    const QString modelsDir = effectiveModelsDir();
    auto* pMgr = m_pPlayerManager ? m_pPlayerManager->ramStemManager() : nullptr;
    const QString path2s = pMgr ? pMgr->twoStemModelPath() : QString();
    const QString path4s = pMgr ? pMgr->fourStemModelPath() : QString();
    const bool hasDedicated2s = !path2s.isEmpty() && path2s != path4s;
    const bool has4s = !path4s.isEmpty();

    // Queue 4-Stem first (~158 MB): it immediately unlocks 2S, 4S, and .STEM.
    if (!has4s) {
        m_pModelDownloader->enqueueModel(
                mixxx::groove::ai::AiModelId::FourStemFull,
                modelsDir);
    }
    if (!hasDedicated2s) {
        m_pModelDownloader->enqueueModel(
                mixxx::groove::ai::AiModelId::TwoStemDrums,
                modelsDir);
    }
    refreshModelDownloadUi();
}

void DlgPrefGroove::slotCancelModelDownload() {
    if (!m_pModelDownloader) {
        return;
    }
    m_pModelDownloader->cancel(false);
}

void DlgPrefGroove::slotModelDownloadStateChanged() {
    refreshModelDownloadUi();
}

void DlgPrefGroove::slotModelDownloadProgress(
        mixxx::groove::ai::AiModelId,
        qint64 bytesReceived,
        qint64 bytesTotal) {
    if (!m_pModelDownloader || !m_pModelDownloadBar) {
        return;
    }
    const auto activeState = m_pModelDownloader->state();
    if (activeState == mixxx::groove::ai::AiModelDownloader::State::Verifying) {
        m_pModelDownloadBar->setRange(0, 0);
        m_pModelDownloadBar->setFormat(
                tr("Verifying SHA-256: %1…").arg(m_pModelDownloader->activeFileName()));
        return;
    }
    if (bytesTotal > 0) {
        m_pModelDownloadBar->setRange(0, 1000);
        const int permille = static_cast<int>(
                std::clamp<qint64>((bytesReceived * 1000LL) / bytesTotal, 0, 1000));
        m_pModelDownloadBar->setValue(permille);
        const qint64 bps = m_pModelDownloader->bytesPerSecond();
        if (bps > 0) {
            m_pModelDownloadBar->setFormat(
                    tr("%1 — %2 / %3 (%4/s)")
                            .arg(m_pModelDownloader->activeFileName(),
                                    formatBytesMb(bytesReceived),
                                    formatBytesMb(bytesTotal),
                                    formatBytesMb(bps)));
        } else {
            m_pModelDownloadBar->setFormat(
                    tr("%1 — %2 / %3")
                            .arg(m_pModelDownloader->activeFileName(),
                                    formatBytesMb(bytesReceived),
                                    formatBytesMb(bytesTotal)));
        }
    } else {
        m_pModelDownloadBar->setRange(0, 0);
        m_pModelDownloadBar->setFormat(
                tr("%1 — %2")
                        .arg(m_pModelDownloader->activeFileName(),
                                formatBytesMb(bytesReceived)));
    }
}

void DlgPrefGroove::slotModelDownloadCompleted(
        mixxx::groove::ai::AiModelId,
        const QString& finalPath) {
    if (m_pPlayerManager) {
        m_pPlayerManager->rescanAiModels();
    }
    m_lastModelDownloadMessage = tr("Installed: %1").arg(QFileInfo(finalPath).fileName());
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotModelDownloadFailed(
        mixxx::groove::ai::AiModelId,
        const QString& errorMessage) {
    m_lastModelDownloadMessage = errorMessage;
    refreshModelDownloadUi();
}

void DlgPrefGroove::slotModelDownloadAllFinished(
        int succeededCount,
        int failedCount,
        bool canceled) {
    if (canceled) {
        m_lastModelDownloadMessage =
                tr("Download paused/canceled. Partial progress is kept for resuming later.");
    } else if (failedCount == 0 && succeededCount > 0) {
        m_lastModelDownloadMessage =
                tr("Downloaded and verified %1 model(s). Ready to use!").arg(succeededCount);
    }
    if (m_pPlayerManager && succeededCount > 0) {
        m_pPlayerManager->rescanAiModels();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotRamSliderChanged(int value) {
    const QSignalBlocker blocker(m_pRamCacheSpin);
    m_pRamCacheSpin->setValue(value);
}

void DlgPrefGroove::slotRamSpinChanged(int value) {
    const QSignalBlocker blocker(m_pRamCacheSlider);
    m_pRamCacheSlider->setValue(value);
}

void DlgPrefGroove::slotClearRamCache() {
    if (m_pPlayerManager) {
        m_pPlayerManager->clearAiRamCache();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotBrowseDiskCacheDir() {
    const QString selected = QFileDialog::getExistingDirectory(
            this,
            tr("Select Permanent .stem.mp4 Cache Directory"),
            QDir::fromNativeSeparators(m_pDiskDirEdit->text().trimmed()));
    if (!selected.isEmpty()) {
        m_pDiskDirEdit->setText(QDir::toNativeSeparators(selected));
    }
}

void DlgPrefGroove::slotOpenDiskCacheDir() {
    openOrCreateDirectory(QDir::fromNativeSeparators(m_pDiskDirEdit->text().trimmed()));
}

void DlgPrefGroove::slotCodecChanged(int) {
    updateCodecDependentUi();
}

void DlgPrefGroove::slotCleanupDiskCache() {
    if (m_pPlayerManager) {
        m_pPlayerManager->cleanupStaleAiDiskCache();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotClearDiskCache() {
    if (!m_pPlayerManager) {
        return;
    }
    const auto reply = QMessageBox::question(
            this,
            tr("Clear .stem.mp4 Disk Cache"),
            tr("Delete all cached .stem.mp4 files from:\n%1\n\nOriginal audio tracks will NOT be affected.")
                    .arg(m_pDiskDirEdit->text()),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
    if (reply == QMessageBox::Yes) {
        m_pPlayerManager->clearAiDiskCache();
        slotRefreshLiveStatus();
    }
}

void DlgPrefGroove::slotCancelBatchQueue() {
    if (m_pPlayerManager) {
        m_pPlayerManager->cancelAiStemBatch();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotBrowseGrooveLoopsDir() {
    const QString selected = QFileDialog::getExistingDirectory(
            this,
            tr("Select Groove Loops Directory"),
            QDir::fromNativeSeparators(m_pGrooveDirEdit->text().trimmed()));
    if (!selected.isEmpty()) {
        m_pGrooveDirEdit->setText(QDir::toNativeSeparators(selected));
    }
}

void DlgPrefGroove::slotOpenGrooveLoopsDir() {
    openOrCreateDirectory(QDir::fromNativeSeparators(m_pGrooveDirEdit->text().trimmed()));
}

void DlgPrefGroove::slotReloadGrooveLoops() {
    slotApply();
    if (m_pPlayerManager) {
        m_pPlayerManager->reloadGrooveBank();
    }
    slotRefreshLiveStatus();
}

void DlgPrefGroove::slotLoadGrooveSlot(int row) {
    if (!m_pPlayerManager || row < 0 || row >= mixxx::groove::kNumGrooveSlots) {
        return;
    }
    const QString startDir = QDir::fromNativeSeparators(m_pGrooveDirEdit->text().trimmed());
    const QString filePath = QFileDialog::getOpenFileName(
            this,
            tr("Load Drum Loop into Groove Slot %1").arg(row + 1),
            startDir,
            tr("Audio Files (*.wav *.flac *.ogg *.mp3);;All Files (*.*)"));
    if (filePath.isEmpty()) {
        return;
    }
    if (!m_pPlayerManager->loadGrooveSlotFromFile(row, filePath)) {
        QMessageBox::warning(
                this,
                tr("Failed to Load Groove Loop"),
                tr("Could not decode audio file:\n%1").arg(QDir::toNativeSeparators(filePath)));
        return;
    }
    refreshGrooveSlotsTable();
}

void DlgPrefGroove::slotEditGrooveSlot(int row) {
    if (!m_pPlayerManager || !m_pPlayerManager->grooveBank() ||
            row < 0 || row >= mixxx::groove::kNumGrooveSlots) {
        return;
    }
    const auto info = m_pPlayerManager->grooveBank()->slotInfo(row);
    if (info.state == mixxx::groove::GrooveSlotState::Empty) {
        return;
    }

    QDialog dlg(this);
    dlg.setWindowTitle(tr("Edit Groove Slot %1").arg(row + 1));
    auto* pForm = new QFormLayout(&dlg);

    auto* pNameEdit = new QLineEdit(info.name, &dlg);
    pForm->addRow(tr("Name:"), pNameEdit);

    auto* pBpmSpin = new QDoubleSpinBox(&dlg);
    pBpmSpin->setRange(40.0, 240.0);
    pBpmSpin->setDecimals(1);
    pBpmSpin->setSingleStep(1.0);
    pBpmSpin->setValue(info.bpm > 0.0 ? info.bpm : 128.0);
    pForm->addRow(tr("BPM:"), pBpmSpin);

    auto* pBeatsSpin = new QDoubleSpinBox(&dlg);
    pBeatsSpin->setRange(1.0, 64.0);
    pBeatsSpin->setDecimals(0);
    pBeatsSpin->setSingleStep(4.0);
    pBeatsSpin->setValue(info.numBeats > 0.0 ? info.numBeats : 16.0);
    pForm->addRow(tr("Beats:"), pBeatsSpin);

    auto* pButtons = new QDialogButtonBox(
            QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(pButtons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(pButtons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    pForm->addRow(pButtons);

    if (dlg.exec() == QDialog::Accepted) {
        m_pPlayerManager->updateGrooveSlotMetadata(
                row, pNameEdit->text(), pBpmSpin->value(), pBeatsSpin->value());
        refreshGrooveSlotsTable();
    }
}
