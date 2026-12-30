#include "widget/wgrooveslotlabel.h"

#include <QFontMetrics>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QStyle>
#include <algorithm>
#include <cmath>

#include "engine/groove/groovebank.h"
#include "mixer/playermanager.h"
#include "moc_wgrooveslotlabel.cpp"
#include "skin/legacy/skincontext.h"

namespace {

QString formatCompactSlotName(const QString& rawName) {
    QString s = rawName.trimmed();
    // Strip leading numeric prefix like "01_" and trailing "_128bpm_16beats" tags
    // so the compact label shows the human-readable groove name alongside BPM.
    static const QRegularExpression kLeadingNum(QStringLiteral(R"(^\d{1,2}[_\-\s]+)"));
    static const QRegularExpression kTrailingTags(
            QStringLiteral(R"(([_\-\s]+\d+(?:\.\d+)?\s*(?:bpm|beats?|bars?))+$)"),
            QRegularExpression::CaseInsensitiveOption);
    s.remove(kLeadingNum);
    s.remove(kTrailingTags);
    s.replace(QLatin1Char('_'), QLatin1Char(' '));
    s = s.simplified();
    return s.isEmpty() ? rawName.trimmed() : s;
}

} // namespace

WGrooveSlotLabel::WGrooveSlotLabel(
        QWidget* pParent,
        PlayerManager* pPlayerManager)
        : WLabel(pParent),
          m_pPlayerManager(pPlayerManager) {
    setProperty("slotState", 0);
}

void WGrooveSlotLabel::setup(const QDomNode& node, const SkinContext& context) {
    WLabel::setup(node, context);

    m_grooveGroup = context.selectString(node, QStringLiteral("Group")).trimmed();
    if (!m_grooveGroup.isEmpty()) {
        m_pActiveSlot = make_parented<ControlProxy>(
                m_grooveGroup,
                QStringLiteral("drum_swap_slot"),
                this,
                ControlFlag::NoAssertIfMissing);
        m_pActiveSlot->connectValueChanged(
                this, [this](double) { updateSlotDisplay(); });
    }

    for (int i = 0; i < mixxx::groove::kNumGrooveSlots; ++i) {
        m_slotStateProxies[static_cast<std::size_t>(i)] = make_parented<ControlProxy>(
                QStringLiteral("[GrooveBank]"),
                QStringLiteral("slot_%1_state").arg(i),
                this,
                ControlFlag::NoAssertIfMissing);
        m_slotStateProxies[static_cast<std::size_t>(i)]->connectValueChanged(
                this, [this](double) { updateSlotDisplay(); });
    }

    m_pBankRevision = make_parented<ControlProxy>(
            QStringLiteral("[GrooveBank]"),
            QStringLiteral("bank_revision"),
            this,
            ControlFlag::NoAssertIfMissing);
    m_pBankRevision->connectValueChanged(
            this, [this](double) { updateSlotDisplay(); });

    updateSlotDisplay();
}

void WGrooveSlotLabel::resizeEvent(QResizeEvent* pEvent) {
    WLabel::resizeEvent(pEvent);
    applyElidedText();
}

void WGrooveSlotLabel::applyElidedText() {
    const int availPx = std::max(24, contentsRect().width() - 4);
    const QString elided = fontMetrics().elidedText(
            m_fullDisplayText, Qt::ElideRight, availPx);
    setText(elided);
}

void WGrooveSlotLabel::updateSlotDisplay() {
    const int slotIdx = m_pActiveSlot
            ? std::clamp(
                      static_cast<int>(std::lround(m_pActiveSlot->get())),
                      0,
                      mixxx::groove::kNumGrooveSlots - 1)
            : 0;

    mixxx::groove::GrooveSlotInfo info;
    info.index = slotIdx;
    if (m_pPlayerManager && m_pPlayerManager->grooveBank()) {
        info = m_pPlayerManager->grooveBank()->slotInfo(slotIdx);
    }

    const int stateInt = static_cast<int>(info.state);
    if (info.state == mixxx::groove::GrooveSlotState::Empty) {
        m_fullDisplayText = tr("S%1 Empty").arg(slotIdx + 1);
        setBaseTooltip(tr("Groove Slot %1 (Empty)\n"
                          "Load drum loops into groove_loops/ or right-click a slot and press CAP to capture.")
                               .arg(slotIdx + 1));
    } else {
        const QString shortName = formatCompactSlotName(info.name);
        const int roundedBpm = static_cast<int>(std::lround(info.bpm));
        m_fullDisplayText = QStringLiteral("S%1 %2 %3")
                                    .arg(slotIdx + 1)
                                    .arg(shortName)
                                    .arg(roundedBpm);
        const QString kind =
                (info.state == mixxx::groove::GrooveSlotState::Captured)
                ? tr("Captured")
                : tr("Preset");
        setBaseTooltip(tr("Groove Slot %1 (%2): %3\n%4 BPM · %5 beats\n"
                          "Left-click slot 1–8 to select Swap loop; Right-click slot 1–8 to set Capture target.")
                               .arg(slotIdx + 1)
                               .arg(kind, info.name)
                               .arg(QString::number(info.bpm, 'f', 1))
                               .arg(QString::number(info.numBeats, 'f', 0)));
    }

    if (stateInt != m_lastSlotState) {
        m_lastSlotState = stateInt;
        setProperty("slotState", stateInt);
        if (style()) {
            style()->unpolish(this);
            style()->polish(this);
        }
        update();
    }

    applyElidedText();
}
