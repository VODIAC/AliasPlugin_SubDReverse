#pragma once

#include "geometry.hpp"

#include <AlSurfaceNode.h>

#include <memory>

namespace rev {

struct Selection {
    std::vector<std::unique_ptr<AlSurfaceNode>> nodes;
    std::vector<Surface> surfaces;
};

struct Cage {
    std::vector<Vec3> vertices;
    std::vector<std::vector<Vertex>> faces;
    struct Crease {
        int face;
        int edge;
        double weight;
    };
    std::vector<Crease> creases;
};

struct SceneResult {
    std::vector<std::string> names;
    std::vector<std::pair<std::size_t, std::string>> rejected;
    std::string removal;
};

Selection readSelection(const Progress& progress = {});
bool selectionIsValid(const Selection& selection);
SceneResult createCages(const std::vector<Cage>& cages, const Selection& selection, bool replace,
                       const Progress& progress = {});

}
