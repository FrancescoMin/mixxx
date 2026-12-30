#include "waveform/renderers/allshader/waveformrenderbeat.h"

#include <QDomNode>
#include <algorithm>
#include <vector>

#include "engine/engine.h"
#include "moc_waveformrenderbeat.cpp"
#include "rendergraph/geometry.h"
#include "rendergraph/material/rgbamaterial.h"
#include "rendergraph/vertexupdaters/rgbavertexupdater.h"
#include "skin/legacy/skincontext.h"
#include "track/track.h"
#include "waveform/renderers/allshader/digitsrenderer.h"
#include "waveform/renderers/waveformwidgetrenderer.h"
#include "waveform/waveform.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wskincolor.h"

using namespace rendergraph;

namespace {

constexpr QColor kDefaultDownbeatColor(0xFF, 0x3B, 0x30); // Rekordbox red
constexpr float kDownbeatLineWidth = 2.0f;
constexpr float kDownbeatNotchHalfWidth = 4.0f;
constexpr float kDownbeatNotchHeight = 5.0f;
constexpr float kMinBarNumberSpacing = 28.0f;

} // namespace

namespace allshader {

WaveformRenderBeat::WaveformRenderBeat(WaveformWidgetRenderer* waveformWidget,
        ::WaveformRendererAbstract::PositionSource type)
        : ::WaveformRendererAbstract(waveformWidget),
          m_downbeatColor(kDefaultDownbeatColor),
          m_isSlipRenderer(type == ::WaveformRendererAbstract::Slip),
          m_pBarDigitsNode(nullptr) {
    initForRectangles<RGBAMaterial>(0);
    setUsePreprocess(true);
    if (!m_isSlipRenderer) {
        auto pDigitsNode = std::make_unique<DigitsRenderNode>();
        m_pBarDigitsNode = pDigitsNode.get();
        appendChildNode(std::move(pDigitsNode));
    }
}

void WaveformRenderBeat::setup(const QDomNode& node, const SkinContext& skinContext) {
    m_color = QColor(skinContext.selectString(node, QStringLiteral("BeatColor")));
    m_color = WSkinColor::getCorrectColor(m_color).toRgb();

    const QString downbeatColorStr =
            skinContext.selectString(node, QStringLiteral("DownbeatColor"));
    if (!downbeatColorStr.isEmpty()) {
        QColor parsed(downbeatColorStr);
        if (parsed.isValid()) {
            m_downbeatColor = WSkinColor::getCorrectColor(parsed).toRgb();
            return;
        }
    }
    m_downbeatColor = kDefaultDownbeatColor;
}

void WaveformRenderBeat::draw(QPainter*, QPaintEvent*) {
    DEBUG_ASSERT(false);
}

void WaveformRenderBeat::preprocess() {
    if (!preprocessInner()) {
        geometry().allocate(0);
        markDirtyGeometry();
        if (m_pBarDigitsNode) {
            m_pBarDigitsNode->clear();
        }
    }
}

bool WaveformRenderBeat::preprocessInner() {
    const TrackPointer trackInfo = m_pWaveformRenderer->getTrackInfo();

    if (!trackInfo || (m_isSlipRenderer && !m_pWaveformRenderer->isSlipActive())) {
        return false;
    }

#ifdef __STEM__
    const bool isStemTrack = trackInfo && trackInfo->hasStem() &&
            trackInfo->getWaveform() && trackInfo->getWaveform()->hasStem();
    const bool splitStemTracks = isStemTrack && WaveformWidgetFactory::isCreated() &&
            WaveformWidgetFactory::instance()->isStemSplitTracks();
#else
    constexpr bool splitStemTracks = false;
#endif

    auto positionType = m_isSlipRenderer ? ::WaveformRendererAbstract::Slip
                                         : ::WaveformRendererAbstract::Play;

    mixxx::BeatsPointer trackBeats = trackInfo->getBeats();
    if (!trackBeats) {
        return false;
    }

    const bool highlightDownbeats = !WaveformWidgetFactory::isCreated() ||
            WaveformWidgetFactory::instance()->getBeatGridHighlightDownbeats();
    const bool showBarNumbers = !m_isSlipRenderer && !splitStemTracks &&
            WaveformWidgetFactory::isCreated() &&
            WaveformWidgetFactory::instance()->getBeatGridShowBarNumbers();

#ifndef __SCENEGRAPH__
    int alpha = m_pWaveformRenderer->getBeatGridAlpha();
    if (alpha == 0) {
        return false;
    }
    m_color.setAlphaF(alpha / 100.0f);
    m_downbeatColor.setAlphaF(std::min(1.0f, (alpha / 100.0f) * 1.15f));
#else
    m_downbeatColor.setAlphaF(1.0f);
#endif

    if (!m_color.alpha()) {
        // Don't render the beatgrid lines if they are fully transparent
        return false;
    }

    const qreal devicePixelRatio = m_pWaveformRenderer->getDevicePixelRatio();

    const double trackSamples = m_pWaveformRenderer->getTrackSamples();
    if (trackSamples <= 0.0) {
        return false;
    }

    const double firstDisplayedPosition =
            m_pWaveformRenderer->getFirstDisplayedPosition(positionType);
    const double lastDisplayedPosition =
            m_pWaveformRenderer->getLastDisplayedPosition(positionType);

    const auto startPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            firstDisplayedPosition * trackSamples);
    const auto endPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            lastDisplayedPosition * trackSamples);

    if (!startPosition.isValid() || !endPosition.isValid()) {
        return false;
    }

    const float rendererBreadth = m_pWaveformRenderer->getBreadth();

    const int numVerticesPerLine = 6; // 2 triangles
    const int numVerticesPerNotch = 3; // 1 triangle
    const bool drawTopNotch = highlightDownbeats && !m_isSlipRenderer && !splitStemTracks;

    // Count the number of beats and downbeats in the range to reserve space.
    int numBeatsInRange = 0;
    int numDownbeatsInRange = 0;
    for (auto it = trackBeats->iteratorFrom(startPosition);
            it != trackBeats->cend() && *it <= endPosition;
            ++it) {
        numBeatsInRange++;
        if (drawTopNotch && trackBeats->isDownbeat(it)) {
            numDownbeatsInRange++;
        }
    }

    const int numBoxesPerBeat = (m_isSlipRenderer && splitStemTracks)
            ? mixxx::kMaxSupportedStems
            : 1;
    const int reserved = numBeatsInRange * numVerticesPerLine * numBoxesPerBeat +
            numDownbeatsInRange * numVerticesPerNotch;
    geometry().allocate(reserved);

    RGBAVertexUpdater vertexUpdater{
            geometry().vertexDataAs<Geometry::RGBAColoredPoint2D>()};

    const QVector4D beatRgba(
            m_color.redF(), m_color.greenF(), m_color.blueF(), m_color.alphaF());
    const QVector4D downbeatRgba(
            m_downbeatColor.redF(),
            m_downbeatColor.greenF(),
            m_downbeatColor.blueF(),
            m_downbeatColor.alphaF());

    const float boxBreadth = splitStemTracks
            ? rendererBreadth / static_cast<float>(mixxx::kMaxSupportedStems)
            : rendererBreadth;

    std::vector<DigitsRenderNode::Label> barLabels;
    float lastLabelX = -1e9f;

    for (auto it = trackBeats->iteratorFrom(startPosition);
            it != trackBeats->cend() && *it <= endPosition;
            ++it) {
        double beatPosition = it->toEngineSamplePos();
        double xBeatPoint =
                m_pWaveformRenderer->transformSamplePositionInRendererWorld(
                        beatPosition, positionType);

        xBeatPoint = qRound(xBeatPoint * devicePixelRatio) / devicePixelRatio;

        const bool isDownbeat = trackBeats->isDownbeat(it);
        const bool styleAsDownbeat = highlightDownbeats && isDownbeat;
        const QVector4D& rgba = styleAsDownbeat ? downbeatRgba : beatRgba;

        const float x1 = styleAsDownbeat
                ? static_cast<float>(xBeatPoint) - 0.5f
                : static_cast<float>(xBeatPoint);
        const float x2 = styleAsDownbeat
                ? x1 + kDownbeatLineWidth
                : x1 + 1.f;

        if (m_isSlipRenderer && splitStemTracks) {
            for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; ++stemIdx) {
                const float posy1 = stemIdx * boxBreadth;
                const float posy2 = posy1 + boxBreadth / 2.f;
                vertexUpdater.addRectangle({x1, posy1}, {x2, posy2}, rgba);
            }
        } else {
            vertexUpdater.addRectangle({x1, 0.f},
                    {x2, m_isSlipRenderer ? rendererBreadth / 2 : rendererBreadth},
                    rgba);
            if (drawTopNotch && isDownbeat) {
                const float xCenter = static_cast<float>(xBeatPoint) + 0.5f;
                vertexUpdater.addTriangle(
                        {xCenter - kDownbeatNotchHalfWidth, 0.f},
                        {xCenter + kDownbeatNotchHalfWidth, 0.f},
                        {xCenter, kDownbeatNotchHeight},
                        downbeatRgba);
            }
        }

        if (showBarNumbers && isDownbeat) {
            const int barNum = trackBeats->barNumber(it);
            if (barNum >= 1 && (static_cast<float>(xBeatPoint) - lastLabelX) >= kMinBarNumberSpacing) {
                barLabels.push_back({static_cast<float>(xBeatPoint) + 4.f,
                        2.f,
                        QString::number(barNum)});
                lastLabelX = static_cast<float>(xBeatPoint);
            }
        }
    }
    markDirtyGeometry();
    markDirtyMaterial();

    DEBUG_ASSERT(reserved == vertexUpdater.index());

    if (m_pBarDigitsNode) {
        if (showBarNumbers && !barLabels.empty() && m_pWaveformRenderer->getContext()) {
            m_pBarDigitsNode->updateTexture(m_pWaveformRenderer->getContext(),
                    10.f,
                    std::max(14.f, rendererBreadth * 0.24f),
                    devicePixelRatio);
            m_pBarDigitsNode->updateLabels(barLabels);
        } else {
            m_pBarDigitsNode->clear();
        }
    }

    return true;
}

} // namespace allshader
