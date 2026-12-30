#pragma once

#include <QPointer>
#include <memory>

#include "control/controlproxy.h"
#include "util/parented_ptr.h"
#include "widget/wpushbutton.h"

class PlayerManager;
class QMenu;
class QTimer;

/// Toolbar batch pre-analysis status pill (`Q N`, U5 / Step 11) that shows live
/// remaining count, dynamically refreshes its tooltip (current track, %, ETA,
/// paused state) ONLY while a batch is active, and opens a non-destructive
/// Pause / Resume / Preferences / Cancel menu on click.
class WGrooveBatchPill : public WPushButton {
    Q_OBJECT
  public:
    explicit WGrooveBatchPill(
            QWidget* pParent,
            PlayerManager* pPlayerManager = nullptr);

    void setup(const QDomNode& node, const SkinContext& context) override;

    static QString formatEta(int seconds);

    /// Build the non-destructive batch control menu (exposed for unit tests).
    std::unique_ptr<QMenu> buildBatchMenu(QWidget* pMenuParent = nullptr);

  protected:
    void mousePressEvent(QMouseEvent* e) override;

  private slots:
    void slotBatchStateChanged(double);
    void refreshBatchTooltip();

  private:
    QPointer<PlayerManager> m_pPlayerManager;
    QTimer* m_pRefreshTimer = nullptr;
    parented_ptr<ControlProxy> m_pBatchActiveProxy;
    parented_ptr<ControlProxy> m_pBatchQueuedProxy;
};
