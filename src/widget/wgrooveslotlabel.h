#pragma once

#include <QPointer>
#include <QString>
#include <array>

#include "control/controlproxy.h"
#include "engine/groove/grooveslot.h"
#include "util/parented_ptr.h"
#include "widget/wlabel.h"

class PlayerManager;

/// Compact skin label displaying the active Drum Swap slot's name & BPM
/// (e.g. `S1 House 128` / `S3 Cap 126` / `S5 Empty`) with a detailed tooltip.
class WGrooveSlotLabel : public WLabel {
    Q_OBJECT
  public:
    explicit WGrooveSlotLabel(
            QWidget* pParent,
            PlayerManager* pPlayerManager = nullptr);

    void setup(const QDomNode& node, const SkinContext& context) override;

  protected:
    void resizeEvent(QResizeEvent* pEvent) override;

  private slots:
    void updateSlotDisplay();

  private:
    void applyElidedText();

    QPointer<PlayerManager> m_pPlayerManager;
    QString m_grooveGroup;
    QString m_fullDisplayText;
    int m_lastSlotState = -1;
    parented_ptr<ControlProxy> m_pActiveSlot;
    parented_ptr<ControlProxy> m_pBankRevision;
    std::array<parented_ptr<ControlProxy>, mixxx::groove::kNumGrooveSlots> m_slotStateProxies;
};
