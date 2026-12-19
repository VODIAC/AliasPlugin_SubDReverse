#pragma once

#include "geometry.hpp"

#include <optional>

namespace rev {

using Polygons = std::vector<std::vector<Vertex>>;
using SkipMap = std::map<int, std::string>;
using Creases = std::set<EdgeKey>;

struct CreaseDescriptor {
    std::size_t face, side;
    double strength;
};

struct FitResult {
    std::vector<Vec3> positions;
    std::size_t constraints;
    std::optional<double> midpointErrorMm;
};

std::map<EdgeKey, Curve> edgeConstraints(const std::vector<Face>& faces);
Creases detectCreases(const std::vector<Face>& faces);
std::vector<CreaseDescriptor> creaseDescriptors(const Polygons& faces, const Creases& creases);
FitResult fitPositions(const std::vector<Face>& faces, const std::vector<Vec3>& positions,
                       double regularization, const Creases& creases, const Progress& progress,
                       Geometry& geometry, bool checkDeviation = true);
std::vector<std::vector<Face>> recoverableRegions(const std::vector<Face>& faces, SkipMap& skipped,
                                                   Geometry& geometry, const Progress& progress = {});
std::pair<std::vector<Face>, std::vector<Vec3>> regionGeometry(const std::vector<Face>& region,
                                                               const std::vector<Vec3>& positions);
void validateFaces(const Polygons& faces);
void orientFaces(std::vector<Face>& faces);

}
