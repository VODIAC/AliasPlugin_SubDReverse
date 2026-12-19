#include "convert.hpp"

#include <AlLiveData.h>

#include <algorithm>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace rev {

Conversion fitCages(const std::vector<Face>& faces, const std::vector<Vec3>& positions,
                    SkipMap skipped, Geometry& geometry, bool findCreases,
                    const Progress& progress)
{
    const auto regions = recoverableRegions(faces, skipped, geometry, progress);
    Conversion conversion;
    conversion.skipped = std::move(skipped);
    for (const auto& region : regions) {
        tick(progress);
        auto [local, regionPositions] = regionGeometry(region, positions);
        Cage cage;
        FitResult fit;
        try {
            orientFaces(local);
            for (const auto& face : local)
                cage.faces.push_back(face.vertices);
            validateFaces(cage.faces);
            const auto creases = findCreases ? detectCreases(local) : Creases{};
            fit = fitPositions(local, regionPositions, 0.0025, creases, progress, geometry);
            for (const auto& crease : creaseDescriptors(cage.faces, creases)) {
                cage.creases.push_back({static_cast<int>(crease.face), static_cast<int>(crease.side),
                                        crease.strength});
            }
        } catch (const std::invalid_argument& error) {
            for (const auto& face : region) {
                for (const auto& record : face.sourceRecords)
                    skipRecord(conversion.skipped, record, error.what());
            }
            continue;
        }
        std::set<int> sources;
        for (const auto& face : local) {
            for (const auto& record : face.sourceRecords) {
                const auto parts = sourceParts(record);
                sources.insert(parts.begin(), parts.end());
            }
        }
        const Vertex invalid = std::numeric_limits<Vertex>::max();
        std::vector<Vertex> index(fit.positions.size(), invalid);
        for (const auto& face : cage.faces) {
            for (const auto vertex : face)
                index.at(vertex) = 0;
        }
        for (Vertex vertex = 0; vertex < index.size(); ++vertex) {
            if (index[vertex] != invalid) {
                index[vertex] = cage.vertices.size();
                cage.vertices.push_back(fit.positions[vertex]);
            }
        }
        for (auto& face : cage.faces) {
            for (auto& vertex : face)
                vertex = index[vertex];
        }
        conversion.cages.push_back(std::move(cage));
        conversion.cageSources.push_back(std::move(sources));
        conversion.constraints += fit.constraints;
        if (conversion.deviationMm && fit.midpointErrorMm)
            conversion.deviationMm = std::max(*conversion.deviationMm, *fit.midpointErrorMm);
        else
            conversion.deviationMm.reset();
    }
    return conversion;
}

void publishConversion(const Conversion& conversion, const Selection& selection,
                       bool keepOriginals, bool exhausted, const Progress& progress)
{
    std::set<int> covered;
    for (const auto& cage : conversion.cageSources)
        covered.insert(cage.begin(), cage.end());
    const bool complete = covered.size() == selection.nodes.size() && conversion.skipped.empty();
    const bool replace = !keepOriginals && complete && !exhausted;
    const auto result = createCages(conversion.cages, selection, replace, progress);
    auto skipped = conversion.skipped;
    for (const auto& failure : result.rejected) {
        for (const int source : conversion.cageSources[failure.first])
            skipped[source] = failure.second;
    }
    if (result.names.empty())
        throw std::runtime_error("No SubD created. " +
            (skipped.empty() ? std::string("No recoverable surface topology") : skipped.begin()->second));
    std::set<std::size_t> rejected;
    for (const auto& failure : result.rejected)
        rejected.insert(failure.first);
    std::size_t faces = 0, vertices = 0, creases = 0;
    for (std::size_t i = 0; i < conversion.cages.size(); ++i) {
        if (rejected.count(i))
            continue;
        faces += conversion.cages[i].faces.size();
        vertices += conversion.cages[i].vertices.size();
        creases += conversion.cages[i].creases.size();
    }
    std::ostringstream summary;
    summary << "SubD Reverse: " << selection.nodes.size() << " surfaces -> " << result.names.size()
            << " cages, " << faces << " faces, " << vertices << " vertices, " << creases << " creases";
    if (conversion.deviationMm)
        summary << " | Deviation " << std::setprecision(4) << *conversion.deviationMm << " mm";
    if (!skipped.empty())
        summary << " | Skipped " << skipped.size() << " (" << skipped.begin()->second << ")";
    if (!result.removal.empty())
        summary << " | " << result.removal;
    else if (!keepOriginals && !replace)
        summary << " | Originals kept (" << (exhausted ? "work budget reached" : "incomplete conversion") << ")";
    AlPrintf(kPrompt, "%s", summary.str().c_str());
}

}
