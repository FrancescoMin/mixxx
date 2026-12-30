#pragma once

#include <QPointer>

#include "control/controlproxy.h"
#include "util/parented_ptr.h"
#include "widget/wpushbutton.h"

class PlayerManager;

/// Drum Swap slot selector button (slots 1..8) extending WPushButton with:
/// - Drag & Drop of audio files (WAV/FLAC/OGG/MP3) directly onto the slot button
///   to load a drum loop into that exact slot (U3).
/// - Live dynamic tooltip showing the slot's actual Name, BPM, beats, and state.
class WGrooveSlotButton : public WPushButton {
    Q_OBJECT
    Q_PROPERTY(int highlight READ getHighlight WRITE setHighlight)
    Q_PROPERTY(int dragHover READ getDragHover WRITE setDragHover)
  public:
    explicit WGrooveSlotButton(
            QWidget* pParent,
            PlayerManager* pPlayerManager = nullptr);

    void setup(const QDomNode& node, const SkinContext& context) override;

    int getHighlight() const {
        return m_highlight;
    }
    void setHighlight(int highlight);

    int getDragHover() const {
        return m_dragHover;
    }
    void setDragHover(int dragHover);

  protected:
    void dragEnterEvent(QDragEnterEvent* pEvent) override;
    void dragLeaveEvent(QDragLeaveEvent* pEvent) override;
    void dropEvent(QDropEvent* pEvent) override;

  private slots:
    void updateSlotTooltip();

  private:
    static bool isSupportedAudioUrl(const QUrl& url, QString* pOutLocalPath = nullptr);

    QPointer<PlayerManager> m_pPlayerManager;
    int m_slotIndex = 0;
    int m_highlight = 0;
    int m_dragHover = 0;
    QString m_lastDropNotice;
    parented_ptr<ControlProxy> m_pSlotStateProxy;
    parented_ptr<ControlProxy> m_pBankRevisionProxy;
};
