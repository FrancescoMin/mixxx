#include "waveform/renderers/waveformrenderbeat.h"

#include <QPainter>
#include <QPolygonF>
#include <algorithm>

#include "track/track.h"
#include "util/painterscope.h"
#include "waveform/renderers/waveformwidgetrenderer.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wskincolor.h"

class QPaintEvent;

namespace {

constexpr QColor kDefaultDownbeatColor(0xFF, 0x3B, 0x30); // Rekordbox red
constexpr double kDownbeatNotchHalfWidth = 4.0;
constexpr double kDownbeatNotchHeight = 5.0;
constexpr double kMinBarNumberSpacing = 28.0;

} // namespace

WaveformRenderBeat::WaveformRenderBeat(WaveformWidgetRenderer* waveformWidgetRenderer)
        : WaveformRendererAbstract(waveformWidgetRenderer),
          m_downbeatColor(kDefaultDownbeatColor) {
    m_beats.resize(128);
    m_downbeats.resize(32);
}

WaveformRenderBeat::~WaveformRenderBeat() {
}

void WaveformRenderBeat::setup(const QDomNode& node, const SkinContext& context) {
    m_beatColor = QColor(context.selectString(node, "BeatColor"));
    m_beatColor = WSkinColor::getCorrectColor(m_beatColor).toRgb();

    const QString downbeatColorStr = context.selectString(node, "DownbeatColor");
    if (!downbeatColorStr.isEmpty()) {
        QColor parsed(downbeatColorStr);
        if (parsed.isValid()) {
            m_downbeatColor = WSkinColor::getCorrectColor(parsed).toRgb();
            return;
        }
    }
    m_downbeatColor = kDefaultDownbeatColor;
}

void WaveformRenderBeat::draw(QPainter* painter, QPaintEvent* /*event*/) {
    TrackPointer pTrackInfo = m_pWaveformRenderer->getTrackInfo();

    if (!pTrackInfo) {
        return;
    }

    mixxx::BeatsPointer trackBeats = pTrackInfo->getBeats();
    if (!trackBeats) {
        return;
    }

    int alpha = m_pWaveformRenderer->getBeatGridAlpha();
    if (alpha == 0) {
        return;
    }

    const bool highlightDownbeats = !WaveformWidgetFactory::isCreated() ||
            WaveformWidgetFactory::instance()->getBeatGridHighlightDownbeats();
    const bool showBarNumbers = WaveformWidgetFactory::isCreated() &&
            WaveformWidgetFactory::instance()->getBeatGridShowBarNumbers();

#ifdef MIXXX_USE_QOPENGL
    // Using alpha transparency with drawLines causes a graphical issue when
    // drawing with QPainter on the QOpenGLWindow: instead of individual lines
    // a large rectangle encompassing all beatlines is drawn.
    m_beatColor.setAlphaF(1.f);
    m_downbeatColor.setAlphaF(1.f);
#else
    m_beatColor.setAlphaF(alpha / 100.0);
    m_downbeatColor.setAlphaF(std::min(1.0, (alpha / 100.0) * 1.15));
#endif

    const double trackSamples = m_pWaveformRenderer->getTrackSamples();
    if (trackSamples <= 0) {
        return;
    }

    const qreal devicePixelRatio = m_pWaveformRenderer->getDevicePixelRatio();

    const double firstDisplayedPosition =
            m_pWaveformRenderer->getFirstDisplayedPosition();
    const double lastDisplayedPosition =
            m_pWaveformRenderer->getLastDisplayedPosition();

    const auto startPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            firstDisplayedPosition * trackSamples);
    const auto endPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            lastDisplayedPosition * trackSamples);
    auto it = trackBeats->iteratorFrom(startPosition);

    // if no beat do not waste time saving/restoring painter
    if (it == trackBeats->cend() || *it > endPosition) {
        return;
    }

    PainterScope PainterScope(painter);

    painter->setRenderHint(QPainter::Antialiasing);

    const Qt::Orientation orientation = m_pWaveformRenderer->getOrientation();
    const float rendererWidth = m_pWaveformRenderer->getWidth();
    const float rendererHeight = m_pWaveformRenderer->getHeight();

    int beatCount = 0;
    int downbeatCount = 0;
    QVector<QPair<double, int>> barLabels;
    double lastLabelPos = -1e9;

    for (; it != trackBeats->cend() && *it <= endPosition; ++it) {
        double beatPosition = it->toEngineSamplePos();
        double xBeatPoint =
                m_pWaveformRenderer->transformSamplePositionInRendererWorld(beatPosition);

        xBeatPoint = qRound(xBeatPoint * devicePixelRatio) / devicePixelRatio;

        const bool isDownbeat = trackBeats->isDownbeat(it);
        if (highlightDownbeats && isDownbeat) {
            if (downbeatCount >= m_downbeats.size()) {
                m_downbeats.resize(m_downbeats.size() * 2);
            }
            if (orientation == Qt::Horizontal) {
                m_downbeats[downbeatCount++].setLine(xBeatPoint, 0.0f, xBeatPoint, rendererHeight);
            } else {
                m_downbeats[downbeatCount++].setLine(0.0f, xBeatPoint, rendererWidth, xBeatPoint);
            }
        } else {
            if (beatCount >= m_beats.size()) {
                m_beats.resize(m_beats.size() * 2);
            }
            if (orientation == Qt::Horizontal) {
                m_beats[beatCount++].setLine(xBeatPoint, 0.0f, xBeatPoint, rendererHeight);
            } else {
                m_beats[beatCount++].setLine(0.0f, xBeatPoint, rendererWidth, xBeatPoint);
            }
        }

        if (showBarNumbers && isDownbeat) {
            const int barNum = trackBeats->barNumber(it);
            if (barNum >= 1 && (xBeatPoint - lastLabelPos) >= kMinBarNumberSpacing) {
                barLabels.append({xBeatPoint, barNum});
                lastLabelPos = xBeatPoint;
            }
        }
    }

    if (beatCount > 0) {
        QPen beatPen(m_beatColor);
        beatPen.setWidthF(std::max(1.0, scaleFactor()));
        painter->setPen(beatPen);
        // Make sure to use constData to prevent detaches!
        painter->drawLines(m_beats.constData(), beatCount);
    }

    if (downbeatCount > 0) {
        QPen downbeatPen(m_downbeatColor);
        downbeatPen.setWidthF(std::max(2.0, 2.0 * scaleFactor()));
        painter->setPen(downbeatPen);
        painter->drawLines(m_downbeats.constData(), downbeatCount);

        painter->setPen(Qt::NoPen);
        painter->setBrush(m_downbeatColor);
        const double notchHalfW = kDownbeatNotchHalfWidth * std::max(1.0, scaleFactor());
        const double notchH = kDownbeatNotchHeight * std::max(1.0, scaleFactor());
        for (int i = 0; i < downbeatCount; ++i) {
            if (orientation == Qt::Horizontal) {
                const double x = m_downbeats[i].x1();
                QPolygonF tri;
                tri << QPointF(x - notchHalfW, 0.0)
                    << QPointF(x + notchHalfW, 0.0)
                    << QPointF(x, notchH);
                painter->drawPolygon(tri);
            } else {
                const double y = m_downbeats[i].y1();
                QPolygonF tri;
                tri << QPointF(0.0, y - notchHalfW)
                    << QPointF(0.0, y + notchHalfW)
                    << QPointF(notchH, y);
                painter->drawPolygon(tri);
            }
        }
    }

    if (!barLabels.isEmpty()) {
        QFont font = painter->font();
        font.setPointSizeF(9.0);
        font.setBold(true);
        painter->setFont(font);
        for (const auto& entry : std::as_const(barLabels)) {
            const QString text = QString::number(entry.second);
            const QPointF pos = (orientation == Qt::Horizontal)
                    ? QPointF(entry.first + 4.0, 12.0)
                    : QPointF(6.0, entry.first + 12.0);
            painter->setPen(QColor(0, 0, 0, 210));
            painter->drawText(pos + QPointF(1.0, 1.0), text);
            painter->setPen(Qt::white);
            painter->drawText(pos, text);
        }
    }
}
