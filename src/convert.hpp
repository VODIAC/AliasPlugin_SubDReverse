#pragma once

#include "alias_scene.hpp"
#include "solver.hpp"

namespace rev {

struct Conversion {
    std::vector<Cage> cages;
    std::vector<std::set<int>> cageSources;
    SkipMap skipped;
    std::optional<double> deviationMm = 0;
    std::size_t constraints = 0;
};

Conversion fitCages(const std::vector<Face>& faces, const std::vector<Vec3>& positions,
                    SkipMap skipped, Geometry& geometry, bool findCreases,
                    const Progress& progress = {});
void publishConversion(const Conversion& conversion, const Selection& selection,
                       bool keepOriginals, bool exhausted, const Progress& progress = {});

}
