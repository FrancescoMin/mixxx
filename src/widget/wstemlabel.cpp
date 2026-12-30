#include "wstemlabel.h"

#include <cmath>

#include "engine/channels/enginedeck.h"
#include "mixer/playermanager.h"
#include "moc_wstemlabel.cpp"
#include "util/logger.h"

const mixxx::Logger kLogger("WStemLabel");

WStemLabel::WStemLabel(QWidget* pParent)
        : WLabel(pParent),
          m_stemInfo(QString(), QColor()),
          m_hasNativeStemInfo(false),
          m_stemNo(0),
          m_pStemCount(nullptr),
          m_pAiStemActive(nullptr) {
}

void WStemLabel::setup(const QDomNode& node, const SkinContext& context) {
    WLabel::setup(node, context);
    m_stemNo = context.selectInt(node, "StemNum");

    VERIFY_OR_DEBUG_ASSERT(m_stemNo >= 1 && m_stemNo <= mixxx::kMaxSupportedStems) {
        SKIN_WARNING(node,
                context,
                QStringLiteral("StemNum is out of range. It should be between "
                               "1 and %1")
                        .arg(mixxx::kMaxSupportedStems));
        m_stemNo = qBound(1,
                m_stemNo,
                mixxx::kMaxSupportedStems); // Ensure m_stemNo is within the
                                            // valid range
    }

    m_group = context.selectString(node, "Group");
    if (!m_group.isEmpty() && PlayerManager::isDeckGroup(m_group)) {
        m_pStemCount = make_parented<ControlProxy>(
                m_group, QStringLiteral("stem_count"), this, ControlFlag::NoAssertIfMissing);
        m_pStemCount->connectValueChanged(this, [this](double) { updateLabel(); });

        const QString grooveGroup = EngineDeck::getGroupForGroove(m_group);
        m_pAiStemActive = make_parented<ControlProxy>(
                grooveGroup,
                QStringLiteral("ai_stem_active"),
                this,
                ControlFlag::NoAssertIfMissing);
        m_pAiStemActive->connectValueChanged(this, [this](double) { updateLabel(); });
    }
    updateLabel();
}

void WStemLabel::slotTrackUnloaded(TrackPointer) {
    m_hasNativeStemInfo = false;
    m_stemInfo = StemInfo();
    updateLabel();
}

void WStemLabel::slotTrackLoaded(TrackPointer pTrack) {
    if (!pTrack) {
        m_hasNativeStemInfo = false;
        m_stemInfo = StemInfo();
        updateLabel();
        return;
    }

    auto stemInfo = pTrack->getStemInfo();

    if (stemInfo.isEmpty()) {
        // Regular stereo track (may use virtual AI stems — never mutate Track::stemInfo).
        m_hasNativeStemInfo = false;
        m_stemInfo = StemInfo();
        updateLabel();
        return;
    }

    VERIFY_OR_DEBUG_ASSERT(m_stemNo <= stemInfo.size()) {
        kLogger.warning() << "Stem number out of range. m_stemNo: " << m_stemNo
                          << ", stemInfo size: " << stemInfo.size();
        m_hasNativeStemInfo = false;
        m_stemInfo = StemInfo();
        updateLabel();
        return;
    }

    m_hasNativeStemInfo = true;
    m_stemInfo = stemInfo[m_stemNo - 1];
    updateLabel();
}

StemInfo WStemLabel::virtualAiStemInfo(int stemCount) const {
    if (stemCount == 2) {
        switch (m_stemNo) {
        case 1:
            return StemInfo(QStringLiteral("Drums"), QColor(0x00, 0xd2, 0xaf));
        case 2:
            return StemInfo(QStringLiteral("Residual"), QColor(0xe0, 0x96, 0x38));
        default:
            return StemInfo();
        }
    }
    if (stemCount == 4) {
        switch (m_stemNo) {
        case 1:
            return StemInfo(QStringLiteral("Drums"), QColor(0x00, 0xd2, 0xaf));
        case 2:
            return StemInfo(QStringLiteral("Bass"), QColor(0xb5, 0x65, 0xf2));
        case 3:
            return StemInfo(QStringLiteral("Other"), QColor(0xe0, 0x96, 0x38));
        case 4:
            return StemInfo(QStringLiteral("Vocals"), QColor(0x4e, 0xa8, 0xde));
        default:
            return StemInfo();
        }
    }
    return StemInfo();
}

void WStemLabel::updateLabel() {
    StemInfo info;
    if (m_hasNativeStemInfo) {
        info = m_stemInfo;
    } else if (m_pStemCount) {
        const int stemCount = static_cast<int>(std::lround(m_pStemCount->get()));
        if (stemCount > 0) {
            info = virtualAiStemInfo(stemCount);
        }
    }
    setTextColor(info.getColor());
    setLabelText(info.getLabel());
}

void WStemLabel::setTextColor(const QColor& color) {
    QPalette palette = this->palette();
    palette.setColor(QPalette::WindowText, color);
    this->setPalette(palette);
}

void WStemLabel::setLabelText(const QString& text) {
    this->setText(text);
}
