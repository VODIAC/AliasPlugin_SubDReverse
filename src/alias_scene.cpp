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
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace rev {
namespace {

struct ReadError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string objectName(const AlObject& object)
{
    const auto* name = object.name();
    return name ? name : "";
}

std::string lower(std::string value)
{
    for (auto& character : value)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    return value;
}

void readStatus(statusCode status, const char* error)
{
    if (status != sSuccess)
        throw ReadError(error);
}

bool hasSubdiv(AlGroupNode& group)
{
    const std::unique_ptr<AlSubdiv> subdiv(group.asSubdivPtr());
    return subdiv != nullptr;
}

template<class Callback>
void visitBranch(AlDagNode& node, Callback& callback)
{
    if (!callback(node))
        return;
    if (auto* group = node.asGroupNodePtr()) {
        for (std::unique_ptr<AlDagNode> child(group->childNode()); child;
             child.reset(child->nextNode()))
            visitBranch(*child, callback);
    }
}

std::pair<double, double> domain(const std::vector<double>& knots, int degree, int count)
{
    const int expected = count + degree + 1;
    const int offset = static_cast<int>(knots.size()) == expected - 2 ? 1 : 0;
    if (degree < 1 || degree >= count || static_cast<int>(knots.size()) != expected - 2 * offset)
        throw ReadError("Invalid NURBS knot vector");
    return {knots[degree - offset], knots[count - offset]};
}

bool wholeRectangle(AlSurface& surface, const Surface& input, const Progress& progress)
{
    const auto [uStart, uEnd] = domain(input.knotsU, input.degreeU,
                                        static_cast<int>(input.cvs.front().size()));
    const auto [vStart, vEnd] = domain(input.knotsV, input.degreeV,
                                        static_cast<int>(input.cvs.size()));
    for (int i = 0; i <= 32; ++i) {
        tick(progress);
        const double u = uStart + (uEnd - uStart) * (0.000001 + 0.999998 * i / 32);
        for (int j = 0; j <= 32; ++j) {
            const double v = vStart + (vEnd - vStart) * (0.000001 + 0.999998 * j / 32);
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
    const int uCount = surface->uNumberOfCVs();
    const int vCount = surface->vNumberOfCVs();
    const int uKnots = surface->realuNumberOfKnots();
    const int vKnots = surface->realvNumberOfKnots();
    if (uCount < 2 || vCount < 2 || uKnots <= 0 || vKnots <= 0)
        throw ReadError("Invalid NURBS surface dimensions");
    input.degreeU = surface->uDegree();
    input.degreeV = surface->vDegree();
    input.trimmed = surface->trimmed();
    input.knotsU.resize(uKnots);
    input.knotsV.resize(vKnots);
    readStatus(surface->realuKnotVector(input.knotsU.data()), "Could not read the U knot vector");
    readStatus(surface->realvKnotVector(input.knotsV.data()), "Could not read the V knot vector");

    std::vector<double> coordinates(static_cast<std::size_t>(uCount) * vCount * 4);
    std::vector<int> uMultiplicities(uCount), vMultiplicities(vCount);
    readStatus(surface->CVsWorldPosition(coordinates.data(), uMultiplicities.data(),
                                          vMultiplicities.data()),
               "Alias could not read NURBS CVs in world space");
    input.cvs.assign(vCount, std::vector<Vec4>(uCount));
    for (int u = 0; u < uCount; ++u) {
        tick(progress);
        for (int v = 0; v < vCount; ++v) {
            const auto index = (static_cast<std::size_t>(u) * vCount + v) * 4;
            const auto w = coordinates[index + 3];
            const Vec4 point{coordinates[index] * w, coordinates[index + 1] * w,
                             coordinates[index + 2] * w, w};
            if (!(w > 0) || !std::isfinite(w) || !std::isfinite(point.x) ||
                !std::isfinite(point.y) || !std::isfinite(point.z))
                throw ReadError("Expected finite NURBS CVs with positive weights");
            input.cvs[v][u] = point;
        }
    }
    if (input.trimmed && lower(input.name).find("_xshell") != std::string::npos)
        input.rectActive = wholeRectangle(*surface, input, progress);
}

bool removable(AlSurfaceNode& node)
{
    if (!AlIsValid(&node) || node.isInstanced() || node.isAncestorAnInstance() ||
        node.isDisplayModeSet(kDisplayModeTemplate) || node.hasHistory())
        return false;
    for (std::unique_ptr<AlGroupNode> parent(node.parentNode()); parent;
         parent.reset(parent->parentNode())) {
        if (hasSubdiv(*parent) || parent->isInstanced() || parent->isInstanceNode())
            return false;
    }
    return true;
}

std::string removeSources(const Selection& selection, const std::vector<Cage>& cages,
                          const std::vector<std::unique_ptr<AlSubdiv>>& outputs,
                          const std::vector<std::string>& names)
{
    if (cages.size() != outputs.size() || outputs.size() != names.size())
        return "Originals kept (incomplete conversion)";
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        const auto& output = outputs[i];
        if (!AlIsValid(output.get()) ||
            static_cast<std::size_t>(output->numberOfVertices()) != cages[i].vertices.size() ||
            static_cast<std::size_t>(output->numberOfFaces()) != cages[i].faces.size())
            return "Originals kept (output unavailable or changed)";
        const std::unique_ptr<AlSubdivNode> node(output->subdivNode());
        if (!node || objectName(*node) != names[i])
            return "Originals kept (output unavailable or changed)";
    }
    for (std::size_t i = 0; i < selection.nodes.size(); ++i) {
        auto& node = *selection.nodes[i];
        const auto& snapshot = selection.surfaces[i];
        if (snapshot.trimmed || !removable(node))
            return "Originals kept (trimmed, templated, instanced, history-linked or changed input)";
        Surface current;
        current.name = objectName(node);
        try {
            readGeometry(node, current, {});
        } catch (const ReadError&) {
            return "Originals kept (source geometry unavailable)";
        }
        const std::unique_ptr<AlGroupNode> parent(node.parentNode());
        const std::unique_ptr<AlLayer> layer(node.layer());
        if (current.name != snapshot.name || current.trimmed != snapshot.trimmed ||
            current.cvs != snapshot.cvs || current.knotsU != snapshot.knotsU ||
            current.knotsV != snapshot.knotsV || current.degreeU != snapshot.degreeU ||
            current.degreeV != snapshot.degreeV || (parent ? objectName(*parent) : "") != snapshot.parentName ||
            (layer ? objectName(*layer) : "") != snapshot.layer)
            return "Originals kept (source geometry changed)";
    }
    std::size_t removed = 0;
    for (const auto& source : selection.nodes) {
        if (source->deleteObject() != sSuccess)
            break;
        ++removed;
    }
    if (removed != selection.nodes.size())
        return "Check original removal (" + std::to_string(removed) + "/" +
               std::to_string(selection.nodes.size()) + " surfaces removed)";
    return "Removed " + std::to_string(removed) + " original surfaces";
}

}

Selection readSelection(const Progress& progress)
{
    Selection selection;
    std::unordered_set<std::string> seen;
    std::unordered_map<std::string, int> groups;
    auto collect = [&](AlDagNode& node) {
        tick(progress);
        if (!seen.insert(objectName(node)).second)
            return false;
        if (auto* surface = node.asSurfaceNodePtr()) {
            auto* wrapper = surface->copyWrapper();
            selection.nodes.emplace_back(wrapper->asSurfaceNodePtr());
        }
        auto* group = node.asGroupNodePtr();
        return group && !hasSubdiv(*group);
    };
    for (auto status = AlPickList::firstPickItem(); status == sSuccess;
         status = AlPickList::nextPickItem()) {
        std::unique_ptr<AlObject> item(AlPickList::getObject());
        if (item) {
            if (auto* node = item->asDagNodePtr())
                visitBranch(*node, collect);
        }
    }
    auto groupId = [&](const AlGroupNode& group) {
        return groups.emplace(objectName(group), static_cast<int>(groups.size())).first->second;
    };
    for (const auto& node : selection.nodes) {
        tick(progress);
        auto& input = selection.surfaces.emplace_back();
        input.name = objectName(*node);
        std::unique_ptr<AlLayer> layer(node->layer());
        if (layer)
            input.layer = objectName(*layer);
        std::unique_ptr<AlGroupNode> immediate(node->parentNode());
        if (immediate) {
            input.parentName = objectName(*immediate);
            input.parentId = groupId(*immediate);
            auto root = std::move(immediate);
            while (auto* parent = root->parentNode())
                root.reset(parent);
            input.rootId = groupId(*root);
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
        throw std::runtime_error("The source surfaces changed. Update the preview.");
    std::unordered_set<std::string> occupied;
    auto collect = [&occupied](AlDagNode& node) {
        occupied.insert(lower(objectName(node)));
        return true;
    };
    for (std::unique_ptr<AlDagNode> node(AlUniverse::firstDagNode()); node;
         node.reset(node->nextNode()))
        visitBranch(*node, collect);

    SceneResult result;
    std::vector<std::unique_ptr<AlSubdiv>> objects;
    objects.reserve(cages.size());
    unsigned outputIndex = 1;
    try {
        for (std::size_t i = 0; i < cages.size(); ++i) {
            tick(progress);
            const auto& cage = cages[i];
            std::vector<double> vertices;
            std::vector<int> counts, indices;
            std::vector<AlSubdiv::AlCreasedInfo> creases;
            const auto maxCount = static_cast<std::size_t>(std::numeric_limits<int>::max());
            if (cage.vertices.size() > maxCount || cage.faces.size() > maxCount ||
                cage.creases.size() > maxCount)
                throw std::runtime_error("Recovered cage exceeds Alias topology limits");
            for (const auto& point : cage.vertices)
                vertices.insert(vertices.end(), {point.x, point.y, point.z});
            for (const auto& face : cage.faces) {
                if (face.size() > maxCount || indices.size() > maxCount - face.size())
                    throw std::runtime_error("Recovered cage exceeds Alias topology limits");
                counts.push_back(static_cast<int>(face.size()));
                for (const auto vertex : face)
                    indices.push_back(static_cast<int>(vertex));
            }
            for (const auto& crease : cage.creases)
                creases.push_back({crease.face, crease.edge, crease.weight});
            auto& subdiv = objects.emplace_back(std::make_unique<AlSubdiv>());
            const auto status = subdiv->createFromFaceTopology(
                static_cast<int>(cage.vertices.size()), vertices.data(),
                static_cast<int>(counts.size()), counts.data(), indices.data(),
                static_cast<int>(creases.size()), creases.data());
            if (status != sSuccess) {
                if (AlIsValid(subdiv.get()) && subdiv->deleteObject() != sSuccess)
                    throw std::runtime_error("Alias could not remove a rejected SubD object");
                objects.pop_back();
                result.rejected.emplace_back(i, "Alias rejected the SubD topology (status " +
                                                        std::to_string(status) + ")");
                continue;
            }
            std::unique_ptr<AlSubdivNode> node(subdiv->subdivNode());
            if (!node)
                throw std::runtime_error("Alias did not return the created SubD node");
            std::string name;
            do {
                std::ostringstream candidate;
                candidate << "Reverse_" << std::setfill('0') << std::setw(3) << outputIndex++;
                name = candidate.str();
            } while (!occupied.insert(lower(name)).second);
            const auto nameStatus = node->setName(name.c_str());
            if (nameStatus != sSuccess && nameStatus != sNameChangedToUniqueOne)
                throw std::runtime_error("Alias could not name the created SubD object");
            result.names.push_back(objectName(*node));
        }
        if (AlUniverse::doUpdates(TRUE) != sSuccess)
            throw std::runtime_error("Alias could not update the created SubD objects");
        tick(progress);
    } catch (...) {
        for (auto i = objects.rbegin(); i != objects.rend(); ++i) {
            if (AlIsValid(i->get()))
                (*i)->deleteObject();
        }
        AlUniverse::redrawScreen();
        throw;
    }
    if (replace) {
        if (!result.names.empty() && result.rejected.empty())
            result.removal = removeSources(selection, cages, objects, result.names);
        else
            result.removal = "Originals kept (incomplete conversion)";
    }
    AlUniverse::redrawScreen();
    return result;
}

}
