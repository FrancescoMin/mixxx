#include "widget/wgrooveslotbutton.h"

#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QMimeData>
#include <QStyle>
#include <QUrl>
#include <algorithm>

#include "engine/groove/groovebank.h"
#include "mixer/playermanager.h"
#include "moc_wgrooveslotbutton.cpp"
#include "skin/legacy/skincontext.h"

WGrooveSlotButton::WGrooveSlotButton(
        QWidget* pParent,
        PlayerManager* pPlayerManager)
        : WPushButton(pParent),
          m_pPlayerManager(pPlayerManager) {
    setAcceptDrops(true);
}

void WGrooveSlotButton::setHighlight(int highlight) {
    if (m_highlight == highlight) {
        return;
    }
    m_highlight = highlight;
    if (style()) {
        style()->unpolish(this);
        style()->polish(this);
    }
    update();
}

void WGrooveSlotButton::setDragHover(int dragHover) {
    if (m_dragHover == dragHover) {
        return;
    }
    m_dragHover = dragHover;
    if (style()) {
        style()->unpolish(this);
        style()->polish(this);
    }
    update();
}

void WGrooveSlotButton::setup(const QDomNode& node, const SkinContext& context) {
    WPushButton::setup(node, context);

    const int rawIdx = context.selectInt(node, QStringLiteral("SlotIdx"), nullptr);
    m_slotIndex = std::clamp(rawIdx, 0, mixxx::groove::kNumGrooveSlots - 1);

    m_pSlotStateProxy = make_parented<ControlProxy>(
            QStringLiteral("[GrooveBank]"),
            QStringLiteral("slot_%1_state").arg(m_slotIndex),
            this,
            ControlFlag::NoAssertIfMissing);
    m_pSlotStateProxy->connectValueChanged(
            this, [this](double) { updateSlotTooltip(); });

    m_pBankRevisionProxy = make_parented<ControlProxy>(
            QStringLiteral("[GrooveBank]"),
            QStringLiteral("bank_revision"),
            this,
            ControlFlag::NoAssertIfMissing);
    m_pBankRevisionProxy->connectValueChanged(
            this, [this](double) { updateSlotTooltip(); });

    updateSlotTooltip();
}

// static
bool WGrooveSlotButton::isSupportedAudioUrl(const QUrl& url, QString* pOutLocalPath) {
    if (!url.isLocalFile()) {
        return false;
    }
    const QString localPath = url.toLocalFile();
    const QFileInfo fi(localPath);
    if (!fi.exists() || !fi.isFile()) {
        return false;
    }
    const QString ext = fi.suffix().toLower();
    const bool ok = (ext == QStringLiteral("wav") ||
            ext == QStringLiteral("flac") ||
            ext == QStringLiteral("ogg") ||
            ext == QStringLiteral("mp3") ||
            ext == QStringLiteral("aiff") ||
            ext == QStringLiteral("aif"));
    if (ok && pOutLocalPath != nullptr) {
        *pOutLocalPath = fi.absoluteFilePath();
    }
    return ok;
}

void WGrooveSlotButton::dragEnterEvent(QDragEnterEvent* pEvent) {
    if (pEvent && pEvent->mimeData() && pEvent->mimeData()->hasUrls()) {
        const auto urls = pEvent->mimeData()->urls();
        for (const QUrl& url : urls) {
            if (isSupportedAudioUrl(url)) {
                setDragHover(1);
                pEvent->acceptProposedAction();
                return;
            }
        }
    }
    setDragHover(0);
    WPushButton::dragEnterEvent(pEvent);
}

void WGrooveSlotButton::dragLeaveEvent(QDragLeaveEvent* pEvent) {
    setDragHover(0);
    WPushButton::dragLeaveEvent(pEvent);
}

void WGrooveSlotButton::dropEvent(QDropEvent* pEvent) {
    setDragHover(0);
    if (pEvent && pEvent->mimeData() && pEvent->mimeData()->hasUrls() && m_pPlayerManager) {
        const auto urls = pEvent->mimeData()->urls();
        for (const QUrl& url : urls) {
            QString localPath;
            if (isSupportedAudioUrl(url, &localPath)) {
                m_lastDropNotice.clear();
                const QString fileName = QFileInfo(localPath).fileName();
                QPointer<WGrooveSlotButton> weakSelf(this);
                m_pPlayerManager->loadGrooveSlotFromFileAsync(
                        m_slotIndex,
                        localPath,
                        [weakSelf, fileName](bool ok, bool wasTruncated) {
                            if (!weakSelf) {
                                return;
                            }
                            if (!ok) {
                                weakSelf->m_lastDropNotice =
                                        tr("Last drop failed: could not decode \"%1\".").arg(fileName);
                            } else if (wasTruncated) {
                                weakSelf->m_lastDropNotice =
                                        tr("Note: \"%1\" exceeded 30 s and was trimmed to the first 30 s.")
                                                .arg(fileName);
                            } else {
                                weakSelf->m_lastDropNotice.clear();
                            }
                            weakSelf->updateSlotTooltip();
                        });
                pEvent->acceptProposedAction();
                return;
            }
        }
    }
    WPushButton::dropEvent(pEvent);
}

void WGrooveSlotButton::updateSlotTooltip() {
    mixxx::groove::GrooveSlotInfo info;
    info.index = m_slotIndex;
    if (m_pPlayerManager && m_pPlayerManager->grooveBank()) {
        info = m_pPlayerManager->grooveBank()->slotInfo(m_slotIndex);
    }

    QString tip;
    if (info.state == mixxx::groove::GrooveSlotState::Empty) {
        tip = tr("Groove Slot %1 (Empty)\n"
                 "Left-click: select Swap slot · Right-click: set Capture target\n"
                 "Drop WAV/FLAC/OGG/MP3 here to load a drum loop.")
                      .arg(m_slotIndex + 1);
    } else {
        const QString kind =
                (info.state == mixxx::groove::GrooveSlotState::Captured)
                ? tr("Captured")
                : tr("Preset");
        tip = tr("Groove Slot %1 (%2): %3\n%4 BPM · %5 beats\n"
                 "Left-click: select Swap slot · Right-click: set Capture target\n"
                 "Drop an audio file here to replace.")
                      .arg(m_slotIndex + 1)
                      .arg(kind, info.name)
                      .arg(QString::number(info.bpm, 'f', 1))
                      .arg(QString::number(info.numBeats, 'f', 0));
    }
    if (!m_lastDropNotice.isEmpty()) {
        tip += QStringLiteral("\n") + m_lastDropNotice;
    }
    setBaseTooltip(tip);
}
