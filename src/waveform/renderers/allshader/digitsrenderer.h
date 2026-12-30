#pragma once

#include <QString>
#include <vector>

#include "rendergraph/context.h"
#include "rendergraph/geometrynode.h"
#include "util/class.h"

namespace rendergraph {
class TexturedVertexUpdater;
} // namespace rendergraph

namespace allshader {
class DigitsRenderNode;
} // namespace allshader

class allshader::DigitsRenderNode : public rendergraph::GeometryNode {
  public:
    struct Label {
        float x;
        float y;
        QString text;
    };

    DigitsRenderNode();
    ~DigitsRenderNode();

    void updateTexture(rendergraph::Context* pContext,
            float fontPointSize,
            float maxHeight,
            qreal devicePixelRatio);

    void update(
            float x,
            float y,
            bool multiLine,
            const QString& s1,
            const QString& s2);

    void updateLabels(const std::vector<Label>& labels);

    void clear();

    float height() const;
    float measureWidth(const QString& s) const;

  private:
    float addVertices(rendergraph::TexturedVertexUpdater& vertexUpdater,
            float x,
            float y,
            const QString& s);

    int m_penWidth;
    float m_offset[15];
    float m_width[14];
    float m_fontPointSize{};
    float m_height{};
    float m_maxHeight{};
    qreal m_devicePixelRatio{};
    DISALLOW_COPY_AND_ASSIGN(DigitsRenderNode);
};
