#include "GridInfo.hpp"

#include <Geode/Geode.hpp>
#include <alphalaneous.good_grid/DrawLayers/Grid.hpp>

#include <cmath>

using namespace geode::prelude;

std::optional<ExternalGridInfo> getExternalGridInfo(EditorUI* editor) {
    // Good Grid est une dépendance facultative : on ne touche à son API
    // que s'il est réellement chargé.
    // getLoadedMod ne renvoie que les mods réellement chargés.
    if (Loader::get()->getLoadedMod("alphalaneous.good_grid") == nullptr) {
        return std::nullopt;
    }

    if (editor == nullptr || editor->m_editorLayer == nullptr) {
        return std::nullopt;
    }

    auto drawGrid = editor->m_editorLayer->m_drawGridLayer;
    if (drawGrid == nullptr) {
        return std::nullopt;
    }

    auto node = drawGrid->getChildByID("alphalaneous.good_grid/grid");
    if (node == nullptr) {
        return std::nullopt;
    }

    auto grid = static_cast<alpha::grid::Grid*>(node);

    auto size = grid->getGridSize();
    if (!size.has_value()) {
        return std::nullopt;
    }

    auto valid = [](float v) {
        return std::isfinite(v) && v > 0.01f && v < 10000.0f;
    };

    if (!valid(size->width) || !valid(size->height)) {
        return std::nullopt;
    }

    ExternalGridInfo info;
    info.sizeX = size->width;
    info.sizeY = size->height;

    auto offset = grid->getGridOffset();
    if (offset.has_value() &&
        std::isfinite(offset->x) && std::isfinite(offset->y)) {
        info.offsetX = offset->x;
        info.offsetY = offset->y;
    }

    return info;
}
