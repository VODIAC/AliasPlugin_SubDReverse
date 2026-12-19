#include "alias_scene.hpp"

#include <AlGroupNode.h>
#include <AlLayer.h>
#include <AlPickList.h>
#include <AlSubdiv.h>
#include <AlSubdivNode.h>
#include <AlSurface.h>
#include <AlUniverse.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace rev {
namespace {

class ReadError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::string nameOf(const AlObject& object)
{
    const char* name = object.name();
    return name ? name : "";
}

std::string lower(std::string name)
{
    for (char& character : name)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    return name;
}

template<class Callback>
void visitBranch(AlDagNode& node, const Callback& visit)
{
    if (!visit(node))
        return;
    if (auto* group = node.asGroupNodePtr()) {
        for (std::unique_ptr<AlDagNode> child(group->childNode()); child;
             child.reset(child->nextNode()))
            visitBranch(*child, visit);
    }
}

bool fullRectangle(AlSurface& surface, const Surface& input, int uCount, int vCount,
                   const Progress& progress)
{
    const auto domain = [](const std::vector<double>& knots, int degree, int count) {
        const auto expected = count + degree + 1;
        const auto actual = static_cast<int>(knots.size());
        const int offset = actual == expected - 2;
        if (degree < 1 || degree >= count || actual != expected - 2 * offset)
            throw ReadError("Invalid NURBS knot vector");
        return std::pair<double, double>{knots[degree - offset], knots[count - offset]};
    };
    const auto [uStart, uEnd] = domain(input.knotsU, input.degreeU, uCount);
    const auto [vStart, vEnd] = domain(input.knotsV, input.degreeV, vCount);
    for (int i = 0; i <= 32; ++i) {
        tick(progress);
        const auto u = uStart + (uEnd - uStart) * (0.000001 + 0.999998 * i / 32);
        for (int j = 0; j <= 32; ++j) {
            const auto v = vStart + (vEnd - vStart) * (0.000001 + 0.999998 * j / 32);
            if (!surface.isPointActive(u, v))
                return false;
        }
    }
    return true;
}

void readGeometry(AlSurfaceNode& node, Surface& input, const Progress& progress)
{
    std::unique_ptr<AlSurface> surface(node.surface());
    if (!surface || !AlIsValid(surface.get()))
        throw ReadError("Alias could not read the NURBS surface");
    const int u = surface->uNumberOfCVs(), v = surface->vNumberOfCVs();
    const int uKnots = surface->realuNumberOfKnots(), vKnots = surface->realvNumberOfKnots();
    if (u < 2 || v < 2 || uKnots <= 0 || vKnots <= 0)
        throw ReadError("Invalid NURBS surface dimensions");
    input.degreeU = surface->uDegree();
    input.degreeV = surface->vDegree();
    input.trimmed = surface->trimmed();
    input.knotsU.resize(uKnots);
    input.knotsV.resize(vKnots);
    if (surface->realuKnotVector(input.knotsU.data()) != sSuccess ||
        surface->realvKnotVector(input.knotsV.data()) != sSuccess)
        throw ReadError("Could not read the NURBS knot vector");
    std::vector<double> coordinates(static_cast<std::size_t>(u) * v * 4);
    std::vector<int> uMultiplicities(u), vMultiplicities(v);
    if (surface->CVsWorldPosition(coordinates.data(), uMultiplicities.data(), vMultiplicities.data()) != sSuccess)
        throw ReadError("Could not read NURBS CVs in world space");
    input.cvs.assign(v, std::vector<Vec4>(u));
    for (int i = 0; i < u; ++i) {
        tick(progress);
        for (int j = 0; j < v; ++j) {
            const auto index = (static_cast<std::size_t>(i) * v + j) * 4;
            const double weight = coordinates[index + 3];
            const Vec4 point{coordinates[index] * weight, coordinates[index + 1] * weight,
                             coordinates[index + 2] * weight, weight};
            if (!(weight > 0) || !std::isfinite(weight) || !std::isfinite(point.x) ||
                !std::isfinite(point.y) || !std::isfinite(point.z))
                throw ReadError("Expected finite NURBS CVs with positive weights");
            input.cvs[j][i] = point;
        }
    }
    if (input.trimmed && lower(input.name).find("_xshell") != std::string::npos)
        input.rectActive = fullRectangle(*surface, input, u, v, progress);
}

std::unique_ptr<AlSubdiv> createLegacyCage(const Cage& cage)
{
    const auto maxCount = static_cast<std::size_t>(std::numeric_limits<int>::max());
    if (cage.vertices.size() > maxCount || cage.faces.size() > maxCount ||
        cage.creases.size() > maxCount)
        throw std::runtime_error("Recovered cage exceeds Alias topology limits");
    std::vector<double> vertices;
    for (const auto& point : cage.vertices)
        vertices.insert(vertices.end(), {point.x, point.y, point.z});
    std::vector<std::vector<int>> polygons;
    std::vector<AlSubdiv::AlFaceInfo> faces;
    for (const auto& face : cage.faces) {
        if (face.size() > maxCount)
            throw std::runtime_error("Recovered face exceeds Alias topology limits");
        auto& indices = polygons.emplace_back();
        for (const auto vertex : face)
            indices.push_back(static_cast<int>(vertex));
    }
    for (auto& indices : polygons)
        faces.push_back({static_cast<int>(indices.size()), indices.data()});
    std::vector<AlSubdiv::AlCreasedInfo> creases;
    for (const auto& crease : cage.creases)
        creases.push_back({crease.face, crease.edge, crease.weight});
    return std::unique_ptr<AlSubdiv>(AlSubdiv::create(static_cast<int>(cage.vertices.size()),
                                                    vertices.data(), static_cast<int>(faces.size()),
                                                    faces.data(), static_cast<int>(creases.size()),
                                                    creases.data()));
}

}

Selection readSelection(const Progress& progress)
{
    Selection selection;
    std::unordered_set<std::string> seen;
    const auto collect = [&](AlDagNode& node) {
        tick(progress);
        if (!seen.insert(nameOf(node)).second)
            return false;
        if (auto* surface = node.asSurfaceNodePtr())
            selection.nodes.emplace_back(surface->copyWrapper()->asSurfaceNodePtr());
        if (auto* group = node.asGroupNodePtr())
            return !std::unique_ptr<AlSubdiv>(group->asSubdivPtr());
        return false;
    };
    for (auto status = AlPickList::firstPickItem(); status == sSuccess;
         status = AlPickList::nextPickItem()) {
        const std::unique_ptr<AlObject> item(AlPickList::getObject());
        if (item) {
            if (auto* node = item->asDagNodePtr())
                visitBranch(*node, collect);
        }
    }
    std::unordered_map<std::string, int> groups;
    const auto groupId = [&](const AlGroupNode& group) {
        return groups.emplace(nameOf(group), static_cast<int>(groups.size())).first->second;
    };
    for (const auto& node : selection.nodes) {
        tick(progress);
        auto& input = selection.surfaces.emplace_back();
        input.name = nameOf(*node);
        const std::unique_ptr<AlLayer> layer(node->layer());
        if (layer)
            input.layer = nameOf(*layer);
        std::unique_ptr<AlGroupNode> parent(node->parentNode());
        if (parent) {
            input.parentName = nameOf(*parent);
            input.parentId = groupId(*parent);
            while (auto* next = parent->parentNode())
                parent.reset(next);
            input.rootId = groupId(*parent);
        }
        try {
            readGeometry(*node, input, progress);
        } catch (const ReadError& error) {
            input.readError = error.what();
        }
    }
    return selection;
}

bool selectionIsValid(const Selection& selection)
{
    return std::all_of(selection.nodes.begin(), selection.nodes.end(),
                       [](const auto& node) { return AlIsValid(node.get()); });
}

SceneResult createCages(const std::vector<Cage>& cages, const Selection& selection, bool replace,
                       const Progress& progress)
{
    if (!selectionIsValid(selection))
        throw std::runtime_error("The source surfaces changed. Repeat the conversion.");
    std::unordered_set<std::string> occupied;
    const auto collect = [&](AlDagNode& node) {
        occupied.insert(lower(nameOf(node)));
        return true;
    };
    for (std::unique_ptr<AlDagNode> node(AlUniverse::firstDagNode()); node;
         node.reset(node->nextNode()))
        visitBranch(*node, collect);

    SceneResult result;
    if (replace)
        result.removal = "Originals kept by the Alias 2026.1 build";
    std::vector<std::unique_ptr<AlSubdiv>> created;
    created.reserve(cages.size());
    unsigned nameIndex = 1;
    try {
        for (std::size_t i = 0; i < cages.size(); ++i) {
            tick(progress);
            auto object = createLegacyCage(cages[i]);
            if (!object) {
                result.rejected.emplace_back(i, "Alias rejected the SubD topology");
                continue;
            }
            auto& subdiv = created.emplace_back(std::move(object));
            const std::unique_ptr<AlSubdivNode> node(subdiv->subdivNode());
            if (!node)
                throw std::runtime_error("Alias did not return the created SubD node");
            std::string name;
            do {
                std::ostringstream candidate;
                candidate << "Reverse_" << std::setw(3) << std::setfill('0') << nameIndex++;
                name = candidate.str();
            } while (!occupied.insert(lower(name)).second);
            const auto status = node->setName(name.c_str());
            if (status != sSuccess && status != sNameChangedToUniqueOne)
                throw std::runtime_error("Alias could not name the created SubD object");
            result.names.push_back(nameOf(*node));
        }
        if (AlUniverse::doUpdates(TRUE) != sSuccess)
            throw std::runtime_error("Alias could not update the created SubD objects");
        tick(progress);
    } catch (...) {
        for (auto iter = created.rbegin(); iter != created.rend(); ++iter) {
            if (AlIsValid(iter->get()))
                (*iter)->deleteObject();
        }
        AlUniverse::redrawScreen();
        throw;
    }
    AlUniverse::redrawScreen();
    return result;
}

}
