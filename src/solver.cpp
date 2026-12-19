#include "solver.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <numeric>
#include <stdexcept>

namespace rev {
namespace {

template <typename Vertices, typename Function>
void forEachEdge(const Vertices& vertices, Function function)
{
    for (std::size_t side = 0; side < vertices.size(); ++side) {
        function(vertices[side], vertices[(side + 1) % vertices.size()], side);
    }
}

using EdgeFaces = std::map<EdgeKey, std::vector<std::size_t>>;

struct Topology {
    EdgeFaces edgeFaces;
    std::vector<EdgeKey> edgeOrder;
    std::map<Vertex, std::vector<std::size_t>> vertexFaces;

    explicit Topology(const Polygons& faces)
    {
        for (std::size_t i = 0; i < faces.size(); ++i) {
            forEachEdge(faces[i], [&](Vertex a, Vertex b, std::size_t) {
                const auto key = edgeKey(a, b);
                auto [edge, inserted] = edgeFaces.try_emplace(key);
                if (inserted) edgeOrder.push_back(key);
                edge->second.push_back(i);
                vertexFaces[a].push_back(i);
            });
        }
    }
};

Polygons polygons(const std::vector<Face>& faces)
{
    Polygons result;
    result.reserve(faces.size());
    for (const auto& face : faces) result.push_back(face.vertices);
    return result;
}

struct WindingConflict : std::invalid_argument {
    WindingConflict(std::size_t from, std::size_t to)
        : std::invalid_argument("Contradictory face winding at shared edge"), a(from), b(to) {}
    std::size_t a, b;
};

std::vector<int> faceFlips(const Polygons& faces)
{
    using Reference = std::pair<std::size_t, bool>;
    std::map<EdgeKey, std::vector<Reference>> users;
    std::vector<EdgeKey> order;
    for (std::size_t i = 0; i < faces.size(); ++i) {
        forEachEdge(faces[i], [&](Vertex a, Vertex b, std::size_t) {
            const auto key = edgeKey(a, b);
            auto [entry, inserted] = users.try_emplace(key);
            if (inserted) order.push_back(key);
            entry->second.emplace_back(i, a < b);
        });
    }
    std::vector<std::vector<Reference>> links(faces.size());
    for (const auto& edge : order) {
        const auto& refs = users.at(edge);
        if (refs.size() > 2) throw std::invalid_argument("Recovered topology is non-manifold; no Alias object was created");
        if (refs.size() == 2) {
            const auto [a, left] = refs[0];
            const auto [b, right] = refs[1];
            links[a].emplace_back(b, left == right);
            links[b].emplace_back(a, left == right);
        }
    }
    std::vector<int> flips(faces.size(), -1);
    for (std::size_t root = 0; root < faces.size(); ++root) {
        if (flips[root] >= 0) continue;
        flips[root] = 0;
        std::deque<std::size_t> queue{root};
        while (!queue.empty()) {
            const auto current = queue.front();
            queue.pop_front();
            for (const auto& [other, mustFlip] : links[current]) {
                const int desired = flips[current] ^ static_cast<int>(mustFlip);
                if (flips[other] < 0) {
                    flips[other] = desired;
                    queue.push_back(other);
                } else if (flips[other] != desired) {
                    throw WindingConflict(current, other);
                }
            }
        }
    }
    return flips;
}

using Stencil = std::map<Vertex, double>;

void addStencil(Stencil& out, const Stencil& from, double weight)
{
    for (const auto& [index, value] : from) out[index] += weight * value;
}

Stencil averageStencils(const std::vector<const Stencil*>& rows)
{
    Stencil out;
    for (const auto* row : rows) {
        for (const auto& [index, value] : *row) out[index] += value / static_cast<double>(rows.size());
    }
    return out;
}

struct Refinement {
    Polygons quads;
    std::vector<Stencil> stencils;
    std::map<EdgeKey, Vertex> midpoints;
};

Refinement refineOnce(std::size_t count, const Polygons& faces, const Topology& topology, const Creases& creases)
{
    std::vector<Stencil> original(count);
    for (Vertex v = 0; v < count; ++v) original[v][v] = 1.0;
    std::vector<std::vector<Vertex>> neighbors(count);
    for (const auto& [a, b] : topology.edgeOrder) {
        neighbors[a].push_back(b);
        neighbors[b].push_back(a);
    }
    std::vector<Stencil> centers;
    centers.reserve(faces.size());
    for (const auto& face : faces) {
        std::vector<const Stencil*> rows;
        for (auto vertex : face) rows.push_back(&original[vertex]);
        centers.push_back(averageStencils(rows));
    }

    Refinement out;
    out.stencils.resize(count);
    out.stencils.reserve(count + topology.edgeFaces.size() + faces.size());
    for (Vertex v = 0; v < count; ++v) {
        auto& ring = neighbors[v];
        std::sort(ring.begin(), ring.end());
        std::vector<Vertex> boundary;
        for (auto w : ring) {
            const auto edge = edgeKey(v, w);
            if (topology.edgeFaces.at(edge).size() == 1 || creases.count(edge)) boundary.push_back(w);
        }
        auto& row = out.stencils[v];
        if (boundary.size() > 2 || (boundary.size() == 2 && ring.size() == 2) || ring.empty()) {
            row = original[v];
        } else if (boundary.size() == 2) {
            addStencil(row, original[v], 0.75);
            addStencil(row, original[boundary[0]], 0.125);
            addStencil(row, original[boundary[1]], 0.125);
        } else {
            const double n = static_cast<double>(ring.size());
            std::vector<const Stencil*> faceRows;
            for (auto face : topology.vertexFaces.at(v)) faceRows.push_back(&centers[face]);
            std::vector<Stencil> edgeCenters;
            edgeCenters.reserve(ring.size());
            for (auto w : ring) edgeCenters.push_back(averageStencils({&original[v], &original[w]}));
            std::vector<const Stencil*> edgeRows;
            for (const auto& edgeCenter : edgeCenters) edgeRows.push_back(&edgeCenter);
            addStencil(row, averageStencils(faceRows), 1.0 / n);
            addStencil(row, averageStencils(edgeRows), 2.0 / n);
            addStencil(row, original[v], (n - 3.0) / n);
        }
    }
    for (const auto& edge : topology.edgeOrder) {
        const auto& uses = topology.edgeFaces.at(edge);
        std::vector<const Stencil*> terms{&original[edge.first], &original[edge.second]};
        if (uses.size() > 1 && !creases.count(edge)) {
            terms.push_back(&centers[uses[0]]);
            terms.push_back(&centers[uses[1]]);
        }
        out.midpoints.emplace(edge, out.stencils.size());
        out.stencils.push_back(averageStencils(terms));
    }
    const auto firstCenter = out.stencils.size();
    out.stencils.insert(out.stencils.end(), centers.begin(), centers.end());
    for (std::size_t i = 0; i < faces.size(); ++i) {
        const auto& face = faces[i];
        forEachEdge(face, [&](Vertex v, Vertex next, std::size_t side) {
            const auto prev = face[(side + face.size() - 1) % face.size()];
            out.quads.push_back({v, out.midpoints.at(edgeKey(v, next)), firstCenter + i,
                                 out.midpoints.at(edgeKey(prev, v))});
        });
    }
    return out;
}

std::map<Vertex, Stencil> limitRows(const Refinement& refinement, const std::set<Vertex>& samples,
                                    const Creases& creases)
{
    std::map<Vertex, std::map<Vertex, int>> neighbors;
    std::map<Vertex, std::vector<Vertex>> diagonals;
    for (const auto& quad : refinement.quads) {
        for (std::size_t i = 0; i < 4; ++i) {
            const auto v = quad[i];
            if (!samples.count(v)) continue;
            ++neighbors[v][quad[(i + 3) % 4]];
            ++neighbors[v][quad[(i + 1) % 4]];
            diagonals[v].push_back(quad[(i + 2) % 4]);
        }
    }
    std::map<Vertex, Stencil> out;
    for (const auto& [v, ring] : neighbors) {
        std::vector<Vertex> boundary;
        for (const auto& [w, count] : ring) {
            if (count == 1 || creases.count(edgeKey(v, w))) boundary.push_back(w);
        }
        const auto& stencils = refinement.stencils;
        auto& row = out[v];
        const double n = static_cast<double>(ring.size());
        if (boundary.size() > 2 || (boundary.size() == 2 && ring.size() == 2)) {
            row = stencils[v];
        } else if (boundary.size() == 2) {
            addStencil(row, stencils[v], 4.0 / 6.0);
            for (auto w : boundary) addStencil(row, stencils[w], 1.0 / 6.0);
        } else if (diagonals.at(v).size() == ring.size()) {
            const double divisor = n * (n + 5.0);
            addStencil(row, stencils[v], n * n / divisor);
            for (const auto& entry : ring) addStencil(row, stencils[entry.first], 4.0 / divisor);
            for (auto w : diagonals.at(v)) addStencil(row, stencils[w], 1.0 / divisor);
        } else {
            throw std::invalid_argument("Invalid vertex neighborhood in recovered cage");
        }
    }
    return out;
}

std::vector<Vec3> solvePositions(const std::vector<Vec3>& base, const std::vector<const Stencil*>& rows,
                                const std::vector<Vertex>& targets, double regularization,
                                const Topology& topology, const std::vector<bool>& fixed,
                                const Progress& progress)
{
    const std::size_t count = base.size();
    std::vector<double> diagonal(count, regularization);
    std::vector<Vec3> rhs;
    rhs.reserve(count);
    for (const auto& point : base) rhs.push_back(point * regularization);
    for (std::size_t j = 0; j < rows.size(); ++j) {
        for (const auto& [i, ai] : *rows[j]) {
            diagonal[i] += ai * ai;
            rhs[i] += base[targets[j]] * ai;
        }
    }
    const auto multiply = [&](const std::vector<double>& x) {
        std::vector<double> out(count);
        for (std::size_t i = 0; i < count; ++i) out[i] = regularization * x[i];
        for (const auto* row : rows) {
            double value = 0;
            for (const auto& [i, coefficient] : *row) value += coefficient * x[i];
            for (const auto& [i, coefficient] : *row) out[i] += coefficient * value;
        }
        return out;
    };
    const auto inner = [](const std::vector<double>& a, const std::vector<double>& b) {
        return std::inner_product(a.begin(), a.end(), b.begin(), 0.0);
    };
    std::vector<Vec3> solved(count);
    const auto steps = std::min<std::size_t>(600, std::max<std::size_t>(50, count * 2));
    for (std::size_t axis = 0; axis < 3; ++axis) {
        std::vector<double> x(count), z(count);
        for (std::size_t i = 0; i < count; ++i) x[i] = base[i][axis];
        auto r = multiply(x);
        for (std::size_t i = 0; i < count; ++i) {
            r[i] = rhs[i][axis] - r[i];
            z[i] = fixed[i] ? 0 : r[i] / std::max(diagonal[i], 1e-12);
        }
        auto p = z;
        double rz = inner(r, z);
        const double initial = std::sqrt(std::max(rz, 0.0));
        for (std::size_t step = 0; step < steps; ++step) {
            tick(progress);
            const auto ap = multiply(p);
            const double denominator = inner(p, ap);
            if (std::abs(denominator) < 1e-24) break;
            const double alpha = rz / denominator;
            for (std::size_t i = 0; i < count; ++i) {
                x[i] += alpha * p[i];
                r[i] -= alpha * ap[i];
                z[i] = fixed[i] ? 0 : r[i] / std::max(diagonal[i], 1e-12);
            }
            const double nextRz = inner(r, z);
            if (std::sqrt(std::max(nextRz, 0.0)) <= std::max(initial * 1e-8, 1e-10)) break;
            const double beta = nextRz / std::max(rz, 1e-30);
            for (std::size_t i = 0; i < count; ++i) p[i] = z[i] + beta * p[i];
            rz = nextRz;
        }
        for (std::size_t i = 0; i < count; ++i) solved[i][axis] = x[i];
    }
    std::vector<double> lengths;
    std::vector<std::vector<double>> incident(count);
    for (const auto& [a, b] : topology.edgeOrder) {
        const double length = distance(base[a], base[b]);
        if (length <= 1e-12) continue;
        lengths.push_back(length);
        incident[a].push_back(length);
        incident[b].push_back(length);
    }
    std::sort(lengths.begin(), lengths.end());
    const double globalScale = lengths.empty() ? 1.0 : lengths[lengths.size() / 2];
    for (std::size_t i = 0; i < count; ++i) {
        auto& local = incident[i];
        std::sort(local.begin(), local.end());
        const double scale = local.empty() ? globalScale : local[local.size() / 2];
        const double limit = std::max(scale * 1.6, 1e-8);
        const Vec3 delta = solved[i] - base[i];
        const double displacement = norm(delta);
        if (displacement > limit) solved[i] = base[i] + delta * (limit / displacement);
    }
    return solved;
}

}

std::map<EdgeKey, Curve> edgeConstraints(const std::vector<Face>& faces)
{
    std::map<EdgeKey, Curve> result;
    for (const auto& face : faces) {
        std::map<EdgeKey, Curve> segments;
        for (const auto& record : face.sourceRecords) {
            forEachEdge(record.ids, [&](Vertex a, Vertex b, std::size_t side) {
                segments[{a, b}] = record.edges[side];
                segments[{b, a}] = reverse(record.edges[side]);
            });
        }
        forEachEdge(face.vertices, [&](Vertex a, Vertex b, std::size_t) {
            Curve curve;
            const auto direct = segments.find({a, b});
            if (direct != segments.end()) {
                curve = direct->second;
            } else {
                // Merged fan cage edges each follow two source segments.
                std::optional<Vertex> mid;
                for (auto it = segments.lower_bound({a, 0}); it != segments.end() && it->first.first == a; ++it) {
                    const auto candidate = it->first.second;
                    if (!segments.count({candidate, b})) continue;
                    if (mid) throw std::invalid_argument("Ambiguous pole patch boundary");
                    mid = candidate;
                }
                if (!mid) throw std::invalid_argument("Ambiguous pole patch boundary");
                curve = concatenate(segments.at({a, *mid}), segments.at({*mid, b}));
            }
            const auto key = edgeKey(a, b);
            auto [entry, inserted] = result.try_emplace(key);
            if (inserted || curve.size() > entry->second.size()) {
                entry->second = key.first == a ? std::move(curve) : reverse(std::move(curve));
            }
        });
    }
    return result;
}

Creases detectCreases(const std::vector<Face>& faces)
{
    using Normals = std::map<Vertex, Vec3>;
    std::map<EdgeKey, std::vector<std::pair<std::optional<Vec3>, std::optional<Vec3>>>> planes;
    for (const auto& face : faces) {
        Normals normals;
        for (const auto& record : face.sourceRecords) {
            for (std::size_t i = 0; i < record.ids.size(); ++i) {
                const auto p = start(record.edges[i]);
                const auto a = record.handles[i].first - p;
                const auto b = record.handles[(i + 3) % 4].second - p;
                const auto normal = cross(a, b);
                const auto length = norm(normal);
                if (length > 1e-9 * norm(a) * norm(b)) normals[record.ids[i]] = normal / length;
            }
        }
        const auto findNormal = [&](Vertex v) -> std::optional<Vec3> {
            const auto entry = normals.find(v);
            if (entry == normals.end()) return std::nullopt;
            return entry->second;
        };
        forEachEdge(face.vertices, [&](Vertex a, Vertex b, std::size_t) {
            const auto key = edgeKey(a, b);
            planes[key].emplace_back(findNormal(key.first), findNormal(key.second));
        });
    }
    const double limit = std::cos(2.0 * std::acos(-1.0) / 180.0);
    const auto sharp = [&](const std::optional<Vec3>& a, const std::optional<Vec3>& b) {
        return a && b && std::abs(dot(*a, *b)) < limit;
    };
    Creases result;
    for (const auto& [edge, facesAtEdge] : planes) {
        if (facesAtEdge.size() != 2) continue;
        const auto& a = facesAtEdge[0];
        const auto& b = facesAtEdge[1];
        if (sharp(a.first, b.first) || sharp(a.second, b.second)) result.insert(edge);
    }
    return result;
}

std::vector<CreaseDescriptor> creaseDescriptors(const Polygons& faces, const Creases& creases)
{
    Creases seen;
    std::vector<CreaseDescriptor> result;
    for (std::size_t i = 0; i < faces.size(); ++i) {
        forEachEdge(faces[i], [&](Vertex a, Vertex b, std::size_t side) {
            const auto edge = edgeKey(a, b);
            if (creases.count(edge) && seen.insert(edge).second) result.push_back({i, side, 1.0});
        });
    }
    return result;
}

FitResult fitPositions(const std::vector<Face>& faces, const std::vector<Vec3>& positions,
                       double regularization, const Creases& creases, const Progress& progress,
                       Geometry& geometry, bool checkDeviation)
{
    const auto cage = polygons(faces);
    const Topology topology(cage);
    const auto refinement = refineOnce(positions.size(), cage, topology, creases);
    std::vector<Vertex> used;
    std::vector<bool> fixed(positions.size());
    for (const auto& [v, uses] : topology.vertexFaces) {
        used.push_back(v);
        fixed[v] = uses.size() == 1;
    }
    std::set<Vertex> samples(used.begin(), used.end());
    Creases refinedCreases;
    for (const auto& edge : creases) {
        const auto mid = refinement.midpoints.at(edge);
        refinedCreases.insert(edgeKey(edge.first, mid));
        refinedCreases.insert(edgeKey(edge.second, mid));
    }
    if (checkDeviation) {
        for (const auto& item : refinement.midpoints) samples.insert(item.second);
    }
    const auto stencils = limitRows(refinement, samples, refinedCreases);
    std::vector<const Stencil*> rows;
    rows.reserve(used.size());
    for (auto v : used) rows.push_back(&stencils.at(v));
    // Junction samples have independent rows. Keep only weak regularization.
    auto solved = solvePositions(positions, rows, used, regularization * 1e-5, topology, fixed, progress);
    FitResult result{std::move(solved), rows.size(), std::nullopt};
    if (!checkDeviation) return result;

    const auto curves = edgeConstraints(faces);
    double worst = 0;
    for (std::size_t i = 0; i < topology.edgeOrder.size(); ++i) {
        if (i % 32 == 0) tick(progress);
        const auto& edge = topology.edgeOrder[i];
        const auto& row = stencils.at(refinement.midpoints.at(edge));
        Vec3 point;
        for (const auto& [vertex, weight] : row) point += result.positions[vertex] * weight;
        try {
            const auto nearest = geometry.nearest(point, curves.at(edge), progress);
            worst = std::max(worst, nearest.gap);
        } catch (const CurveBudgetExceeded&) {
            return result;
        }
    }
    result.midpointErrorMm = worst * 10.0;
    return result;
}

std::vector<std::vector<Face>> recoverableRegions(const std::vector<Face>& faces, SkipMap& skipped,
                                                 Geometry& geometry, const Progress& progress)
{
    const auto cage = polygons(faces);
    const Topology topology(cage);
    std::map<std::set<Vertex>, std::vector<std::size_t>> byPolygon;
    for (std::size_t i = 0; i < faces.size(); ++i) {
        byPolygon[{cage[i].begin(), cage[i].end()}].push_back(i);
    }
    std::vector<bool> bad(faces.size());
    const auto reject = [&](std::size_t i, const std::string& reason) {
        bad[i] = true;
        for (const auto& record : faces[i].sourceRecords) skipRecord(skipped, record, reason);
    };
    for (const auto& [edge, uses] : topology.edgeFaces) {
        if (uses.size() > 2) for (auto i : uses) bad[i] = true;
    }
    for (const auto& [polygon, uses] : byPolygon) {
        if (uses.size() > 1) for (auto i : uses) bad[i] = true;
    }
    std::vector<std::optional<std::map<EdgeKey, Curve>>> boundaries(faces.size());
    for (std::size_t i = 0; i < faces.size(); ++i) {
        if (bad[i]) {
            reject(i, "Duplicate face or non-manifold edge");
            continue;
        }
        if (i % 64 == 0) tick(progress);
        try {
            boundaries[i] = edgeConstraints({faces[i]});
        } catch (const std::invalid_argument& error) {
            reject(i, error.what());
        }
    }
    for (const auto& edge : topology.edgeOrder) {
        const auto& uses = topology.edgeFaces.at(edge);
        if (uses.size() != 2) continue;
        const auto a = uses[0], b = uses[1];
        if (!boundaries[a] || !boundaries[b]) continue;
        if (!geometry.sharedEdge(boundaries[a]->at(edge), boundaries[b]->at(edge), progress)) {
            reject(a, "Recovered shared NURBS boundaries disagree");
            reject(b, "Recovered shared NURBS boundaries disagree");
        }
    }
    // Remove a contradictory pair and recompute connectivity around the cut.
    while (true) {
        Polygons activeFaces;
        std::vector<std::size_t> active;
        for (std::size_t i = 0; i < faces.size(); ++i) {
            if (bad[i]) continue;
            active.push_back(i);
            activeFaces.push_back(cage[i]);
        }
        try {
            faceFlips(activeFaces);
            break;
        } catch (const WindingConflict& conflict) {
            reject(active[conflict.a], conflict.what());
            reject(active[conflict.b], conflict.what());
        }
    }
    std::vector<std::vector<std::size_t>> adjacent(faces.size());
    for (const auto& edge : topology.edgeOrder) {
        const auto& uses = topology.edgeFaces.at(edge);
        if (uses.size() != 2) continue;
        const auto a = uses[0], b = uses[1];
        if (bad[a] || bad[b]) continue;
        adjacent[a].push_back(b);
        adjacent[b].push_back(a);
    }
    std::vector<std::vector<Face>> regions;
    auto seen = bad;
    for (std::size_t first = 0; first < faces.size(); ++first) {
        if (seen[first]) continue;
        seen[first] = true;
        std::vector<std::size_t> stack{first};
        auto& region = regions.emplace_back();
        while (!stack.empty()) {
            const auto i = stack.back();
            stack.pop_back();
            region.push_back(faces[i]);
            for (auto j : adjacent[i]) {
                if (seen[j]) continue;
                seen[j] = true;
                stack.push_back(j);
            }
        }
    }
    return regions;
}

std::pair<std::vector<Face>, std::vector<Vec3>> regionGeometry(const std::vector<Face>& region,
                                                             const std::vector<Vec3>& positions)
{
    const Topology topology(polygons(region));
    std::map<Vertex, std::map<std::size_t, std::vector<std::size_t>>> links;
    for (const auto& [edge, uses] : topology.edgeFaces) {
        if (uses.size() != 2) continue;
        for (auto v : {edge.first, edge.second}) {
            links[v][uses[0]].push_back(uses[1]);
            links[v][uses[1]].push_back(uses[0]);
        }
    }
    std::vector<Vec3> points;
    std::map<std::pair<std::size_t, Vertex>, Vertex> ids;
    // A cut can leave multiple fans touching at a point. Remap each fan to a separate vertex.
    for (const auto& [v, users] : topology.vertexFaces) {
        for (auto first : users) {
            const auto index = points.size();
            if (!ids.try_emplace({first, v}, index).second) continue;
            points.push_back(positions[v]);
            std::vector<std::size_t> stack{first};
            while (!stack.empty()) {
                const auto current = stack.back();
                stack.pop_back();
                for (auto other : links[v][current]) {
                    if (ids.try_emplace({other, v}, index).second) stack.push_back(other);
                }
            }
        }
    }
    auto local = region;
    for (std::size_t i = 0; i < local.size(); ++i) {
        for (auto& v : local[i].vertices) v = ids.at({i, v});
        for (auto& record : local[i].sourceRecords) {
            for (auto& v : record.ids) {
                // Keep spoke and intermediate rim vertices available to trace source boundaries.
                const auto [entry, inserted] = ids.try_emplace({i, v}, points.size());
                if (inserted) points.push_back(positions[v]);
                v = entry->second;
            }
        }
    }
    return {std::move(local), std::move(points)};
}

void validateFaces(const Polygons& faces)
{
    for (const auto& face : faces) {
        if (face.size() < 3 || std::set<Vertex>(face.begin(), face.end()).size() != face.size()) {
            throw std::invalid_argument("Recovered topology contains a degenerate face");
        }
    }
    const Topology topology(faces);
    std::map<Vertex, std::map<std::size_t, std::vector<std::size_t>>> neighbors;
    for (const auto& [edge, uses] : topology.edgeFaces) {
        if (uses.size() > 2) throw std::invalid_argument("Recovered topology is non-manifold; no Alias object was created");
        if (uses.size() != 2) continue;
        for (auto v : {edge.first, edge.second}) {
            neighbors[v][uses[0]].push_back(uses[1]);
            neighbors[v][uses[1]].push_back(uses[0]);
        }
    }
    for (const auto& [v, uses] : topology.vertexFaces) {
        std::set<std::size_t> pending(uses.begin(), uses.end());
        std::vector<std::size_t> stack{uses.front()};
        pending.erase(uses.front());
        while (!stack.empty()) {
            const auto face = stack.back();
            stack.pop_back();
            for (auto other : neighbors[v][face]) {
                if (pending.erase(other)) stack.push_back(other);
            }
        }
        if (!pending.empty()) throw std::invalid_argument("Recovered faces touch only at a corner; no Alias object was created");
    }
}

void orientFaces(std::vector<Face>& faces)
{
    const auto flipped = faceFlips(polygons(faces));
    for (std::size_t i = 0; i < faces.size(); ++i) {
        if (flipped[i]) std::reverse(faces[i].vertices.begin(), faces[i].vertices.end());
    }
}

}
