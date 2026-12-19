#include "convert.hpp"
#include "review.hpp"

#include <AlGroupNode.h>
#include <AlPickList.h>
#include <AlSubdiv.h>
#include <AlUniverse.h>

#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace {

void require(statusCode status, const char* action)
{
    if (status != sSuccess) throw std::runtime_error(std::string(action) + " (status " + std::to_string(status) + ")");
}

std::unique_ptr<AlDagNode> findNode(const char* name)
{
    const std::unique_ptr<AlDagNode> first(AlUniverse::firstDagNode());
    return std::unique_ptr<AlDagNode>(first ? first->searchAcross(name) : nullptr);
}

void writeCage(AlSubdiv& subdiv)
{
    const auto vertexCount = subdiv.numberOfVertices();
    const auto faceCount = subdiv.numberOfFaces();
    const auto creaseCount = subdiv.numberOfCreasedEdges();
    std::vector<double> vertices(static_cast<std::size_t>(vertexCount) * 3);
    std::vector<AlSubdiv::AlFaceInfo> faces(faceCount);
    std::vector<AlSubdiv::AlCreasedInfo> creases(creaseCount);
    require(subdiv.vertices(vertices.data()), "Read cage vertices");
    const auto faceStatus = subdiv.faces(faces.data());
    std::vector<std::unique_ptr<int[]>> faceIndices;
    faceIndices.reserve(faces.size());
    for (const auto& face : faces) faceIndices.emplace_back(face.vertsIds);
    require(faceStatus, "Read cage faces");
    if (creaseCount != 0) require(subdiv.creasedEdges(creases.data()), "Read cage creases");

    std::set<rev::EdgeKey> edges;
    std::cout << "{\"vertices\":[";
    for (int i = 0; i < vertexCount; ++i) {
        if (i) std::cout << ',';
        std::cout << '[' << vertices[i * 3] << ',' << vertices[i * 3 + 1] << ',' << vertices[i * 3 + 2] << ']';
    }
    std::cout << "],\"faces\":[";
    for (int i = 0; i < faceCount; ++i) {
        if (i) std::cout << ',';
        std::cout << '[';
        const auto count = faces[i].vertsNum;
        const auto& ids = faceIndices[i];
        for (int side = 0; side < count; ++side) {
            if (side) std::cout << ',';
            const auto a = ids[side];
            const auto b = ids[(side + 1) % count];
            std::cout << a;
            edges.insert(rev::edgeKey(a, b));
        }
        std::cout << ']';
    }
    std::cout << "],\"creases\":[";
    for (int i = 0; i < creaseCount; ++i) {
        if (i) std::cout << ',';
        const auto& crease = creases[i];
        std::cout << '[' << crease.faceId << ',' << crease.elementId << ',' << crease.creaseWeight << ']';
    }
    std::cout << "],\"edge_count\":" << edges.size() << '}';
}

}

int main(int argc, char** argv)
{
    if (argc != 3) {
        std::cerr << "Usage: wire_check <file.wire> <source DAG name>\n";
        return 2;
    }
    try {
        require(AlUniverse::initialize(), "Initialize Autodesk OpenModel");
        require(AlUniverse::retrieve(argv[1]), "Read WIRE file");
        const auto source = findNode(argv[2]);
        if (!source) throw std::runtime_error("Source DAG node not found");
        require(AlPickList::pickByName(argv[2]), "Select source DAG node");

        const auto input = rev::readSelection();
        rev::Review review(input.surfaces);
        auto conversion = rev::fitCages(review.autoFaces, review.automatic.positions,
                                        review.automatic.skipped, review.geometry, true, {});
        const auto published = rev::createCages(conversion.cages, input, false);
        if (published.names.empty() || !published.rejected.empty()) {
            throw std::runtime_error(published.rejected.empty() ? "Recovered no SubD cages" : published.rejected.front().second);
        }

        std::cout << std::setprecision(17) << "{\"source_surfaces\":" << input.surfaces.size()
                  << ",\"records\":" << review.automatic.records.size() << ",\"constraints\":" << conversion.constraints
                  << ",\"skipped_surfaces\":" << conversion.skipped.size()
                  << ",\"merge_edges\":" << review.selection().edges.size()
                  << ",\"pole_patches\":" << review.selection().poles.size() << ",\"midpoint_gap_mm\":";
        if (conversion.deviationMm) std::cout << *conversion.deviationMm;
        else std::cout << "null";
        std::cout << ",\"cages\":[";
        for (std::size_t i = 0; i < published.names.size(); ++i) {
            if (i) std::cout << ',';
            const auto node = findNode(published.names[i].c_str());
            auto* group = node ? node->asGroupNodePtr() : nullptr;
            const std::unique_ptr<AlSubdiv> subdiv(group ? group->asSubdivPtr() : nullptr);
            if (!subdiv) throw std::runtime_error("Created cage missing from the SDK scene");
            writeCage(*subdiv);
        }
        std::cout << "]}\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
