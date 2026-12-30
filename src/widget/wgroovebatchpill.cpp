#include "widget/wgroovebatchpill.h"

#include <QAction>
#include <QFileInfo>
#include <QMenu>
#include <QMouseEvent>
#include <QTimer>

#include "control/controlobject.h"
#include "engine/groove/ai/ramstemmanager.h"
#include "mixer/playermanager.h"
#include "moc_wgroovebatchpill.cpp"

WGrooveBatchPill::WGrooveBatchPill(
        QWidget* pParent,
        PlayerManager* pPlayerManager)
        : WPushButton(pParent),
          m_pPlayerManager(pPlayerManager) {
    m_pRefreshTimer = new QTimer(this);
    m_pRefreshTimer->setInterval(500);
    connect(m_pRefreshTimer,
            &QTimer::timeout,
            this,
            &WGrooveBatchPill::refreshBatchTooltip);
}

void WGrooveBatchPill::setup(const QDomNode& node, const SkinContext& context) {
    WPushButton::setup(node, context);

    m_pBatchActiveProxy = make_parented<ControlProxy>(
            QStringLiteral("[DrumSwap]"),
            QStringLiteral("ai_batch_active"),
            this,
            ControlFlag::NoAssertIfMissing);
    m_pBatchActiveProxy->connectValueChanged(
            this, &WGrooveBatchPill::slotBatchStateChanged);

    m_pBatchQueuedProxy = make_parented<ControlProxy>(
            QStringLiteral("[DrumSwap]"),
            QStringLiteral("ai_batch_queued"),
            this,
            ControlFlag::NoAssertIfMissing);
    m_pBatchQueuedProxy->connectValueChanged(
            this, &WGrooveBatchPill::slotBatchStateChanged);

    slotBatchStateChanged(m_pBatchActiveProxy->get());
}

// static
QString WGrooveBatchPill::formatEta(int seconds) {
    if (seconds < 0) {
        return {};
    }
    if (seconds < 60) {
        return QStringLiteral("~%1s").arg(seconds);
    }
    const int mins = seconds / 60;
    const int remSec = seconds % 60;
    if (mins < 60) {
        return QStringLiteral("~%1m %2s").arg(mins).arg(remSec, 2, 10, QLatin1Char('0'));
    }
    const int hours = mins / 60;
    const int remMin = mins % 60;
    return QStringLiteral("~%1h %2m").arg(hours).arg(remMin, 2, 10, QLatin1Char('0'));
}

void WGrooveBatchPill::slotBatchStateChanged(double) {
    const bool active = m_pBatchActiveProxy && m_pBatchActiveProxy->toBool();
    if (active) {
        refreshBatchTooltip();
        if (m_pRefreshTimer && !m_pRefreshTimer->isActive()) {
            m_pRefreshTimer->start();
        }
    } else {
        if (m_pRefreshTimer && m_pRefreshTimer->isActive()) {
            m_pRefreshTimer->stop();
        }
        setBaseTooltip(tr("AI Stems Library Batch Queue (Idle)"));
    }
}

void WGrooveBatchPill::refreshBatchTooltip() {
    if (!m_pPlayerManager || !m_pPlayerManager->ramStemManager()) {
        return;
    }
    const auto stats = m_pPlayerManager->ramStemManager()->batchStats();
    if (!stats.active) {
        if (m_pRefreshTimer && m_pRefreshTimer->isActive()) {
            m_pRefreshTimer->stop();
        }
        return;
    }

    const int currentIndex = std::min(
            stats.totalCount,
            stats.completedCount + stats.failedCount + 1);
    const QString trackName = stats.currentTrackLocation.isEmpty()
            ? tr("Preparing…")
            : QFileInfo(stats.currentTrackLocation).fileName();
    const QString etaStr = formatEta(stats.estimatedRemainingSec);

    const QString pausedTag = stats.paused ? tr(" [PAUSED]") : QString();
    QString tip;
    if (etaStr.isEmpty() || stats.paused) {
        tip = tr("AI Stems Batch Pre-Generation%1: %2/%3 · %4 (%5%)\nClick for Pause / Resume / Cancel options.")
                      .arg(pausedTag)
                      .arg(currentIndex)
                      .arg(std::max(1, stats.totalCount))
                      .arg(trackName)
                      .arg(stats.currentTrackProgressPct);
    } else {
        tip = tr("AI Stems Batch Pre-Generation: %1/%2 · %3 (%4%) · %5\nClick for Pause / Resume / Cancel options.")
                      .arg(currentIndex)
                      .arg(std::max(1, stats.totalCount))
                      .arg(trackName)
                      .arg(stats.currentTrackProgressPct)
                      .arg(etaStr);
    }
    setBaseTooltip(tip);
}

std::unique_ptr<QMenu> WGrooveBatchPill::buildBatchMenu(QWidget* pMenuParent) {
    auto pMenu = std::make_unique<QMenu>(pMenuParent ? pMenuParent : this);
    auto* pRamMgr = m_pPlayerManager ? m_pPlayerManager->ramStemManager() : nullptr;
    const auto stats = pRamMgr ? pRamMgr->batchStats() : mixxx::groove::ai::BatchPreAnalysisStats{};

    const int currentIndex = std::min(
            stats.totalCount,
            stats.completedCount + stats.failedCount + 1);
    const QString trackName = stats.currentTrackLocation.isEmpty()
            ? tr("Preparing…")
            : QFileInfo(stats.currentTrackLocation).fileName();
    const QString etaStr = stats.paused ? tr("Paused") : formatEta(stats.estimatedRemainingSec);
    QString statusText = tr("Batch %1/%2 · %3 (%4%)")
                                 .arg(currentIndex)
                                 .arg(std::max(1, stats.totalCount))
                                 .arg(trackName)
                                 .arg(stats.currentTrackProgressPct);
    if (!etaStr.isEmpty()) {
        statusText += QStringLiteral(" · %1").arg(etaStr);
    }

    QAction* pHeaderAct = pMenu->addAction(statusText);
    pHeaderAct->setObjectName(QStringLiteral("batchStatusAction"));
    pHeaderAct->setEnabled(false);
    pMenu->addSeparator();

    QAction* pPauseAct = pMenu->addAction(
            stats.paused ? tr("Resume Queue") : tr("Pause Queue"));
    pPauseAct->setObjectName(QStringLiteral("batchPauseResumeAction"));
    pPauseAct->setEnabled(pRamMgr != nullptr && stats.active);
    connect(pPauseAct, &QAction::triggered, this, [this]() {
        if (m_pPlayerManager && m_pPlayerManager->ramStemManager()) {
            auto* pMgr = m_pPlayerManager->ramStemManager();
            pMgr->setBatchPaused(!pMgr->isBatchPaused());
            refreshBatchTooltip();
        }
    });

    QAction* pPrefsAct = pMenu->addAction(tr("Groove && AI Stems Preferences…"));
    pPrefsAct->setObjectName(QStringLiteral("batchPrefsAction"));
    connect(pPrefsAct, &QAction::triggered, this, []() {
        ControlObject::set(
                ConfigKey(QStringLiteral("[DrumSwap]"),
                        QStringLiteral("open_groove_preferences")),
                1.0);
    });

    pMenu->addSeparator();
    QAction* pCancelAct = pMenu->addAction(tr("Cancel Remaining Queue"));
    pCancelAct->setObjectName(QStringLiteral("batchCancelAction"));
    pCancelAct->setEnabled(m_pPlayerManager != nullptr && stats.active);
    connect(pCancelAct, &QAction::triggered, this, [this]() {
        if (m_pPlayerManager) {
            m_pPlayerManager->cancelAiStemBatch();
        }
    });

    return pMenu;
}

void WGrooveBatchPill::mousePressEvent(QMouseEvent* e) {
    if (e && (e->button() == Qt::LeftButton || e->button() == Qt::RightButton)) {
        auto pMenu = buildBatchMenu(this);
        if (pMenu) {
            pMenu->exec(mapToGlobal(QPoint(0, height())));
        }
        e->accept();
        return;
    }
    WPushButton::mousePressEvent(e);
}
