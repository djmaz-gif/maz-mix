#pragma once

#include <QMatrix4x4>
#include <memory>
#include <vector>

namespace rendergraph {
class Engine;
class BaseNode;
} // namespace rendergraph

class rendergraph::Engine {
  public:
    Engine(std::unique_ptr<BaseNode> pRootNode);
    ~Engine();

    void render();
    void resize(int w, int h);
    /// Dessine le temps de haut en bas au lieu de gauche à droite.
    /// À appeler avant resize().
    void setVertical(bool vertical) {
        m_vertical = vertical;
    }
    void preprocess();
    void add(BaseNode* pNode);
    void remove(BaseNode* pNode);
    const QMatrix4x4& matrix() const {
        return m_matrix;
    }

  private:
    void render(BaseNode* pNode);
    void resize(BaseNode* pNode, int, int);

    bool m_vertical{false};
    QMatrix4x4 m_matrix;
    std::unique_ptr<BaseNode> m_pRootNode;
    std::vector<BaseNode*> m_pPreprocessNodes;
    std::vector<BaseNode*> m_pInitializeNodes;
};
