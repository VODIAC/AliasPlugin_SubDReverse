#include "solver.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>

namespace rev {
namespace {

using Side = std::pair<std::size_t, std::size_t>;
using SideMap = std::map<EdgeKey, std::vector<Side>>;
using Group = std::set<std::size_t>;
using Partition = std::pair<int, std::string>;
constexpr Vertex noVertex = std::numeric_limits<Vertex>::max();

Partition partition(const Record& record) { return {record.rootId, record.layer}; }

template<class T>
std::set<T> intersect(const std::set<T>& a, const std::set<T>& b)
{
    std::set<T> out;
    std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::inserter(out, out.end()));
    return out;
}

std::string lowercase(std::string text)
{
    for (auto& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

std::string baseName(std::string text)
{
    text = lowercase(std::move(text));
    return text.substr(0, text.find('#'));
}

RecordKind nameKind(const std::string& name)
{
    auto root = baseName(name);
    const auto end = root.find_last_not_of("0123456789_");
    if (end == std::string::npos) return RecordKind::Unnamed;
    root.resize(end + 1);
    if (root == "subdivface") return RecordKind::Ordinary;
    if (root == "subdivpatch") return RecordKind::Pole;
    return RecordKind::Unnamed;
}

std::optional<std::pair<int, std::string>> splitKey(const Surface& surface)
{
    const auto name = lowercase(surface.name);
    const auto marker = name.find("_xshell");
    const auto parent = baseName(surface.parentName);
    if (surface.parentId >= 0 && marker != std::string::npos && (parent == "subdivface" || parent == "subdivpatch"))
        return std::pair{surface.parentId, name.substr(0, marker)};
    return {};
}

void setEdges(Record& record, std::array<Curve, 4> edges)
{
    record.edges = std::move(edges);
    for (std::size_t j = 0; j < 4; ++j) {
        const auto& curve = record.edges[j];
        record.corners[j] = start(curve);
        record.handles[j] = {xyz(curve.front()[1]), xyz(curve.back()[curve.back().size() - 2])};
    }
}

Record readSurface(const Surface& surface, int index, bool paired)
{
    if (!surface.readError.empty()) throw std::invalid_argument(surface.readError);
    if (surface.trimmed && !(paired && surface.rectActive))
        throw std::invalid_argument("Unsupported trimmed patch: " + surface.name);
    const auto& grid = surface.cvs;
    if (grid.size() < 2 || grid.front().size() < 2)
        throw std::invalid_argument("Invalid NURBS CV lattice");
    const auto u = grid.front().size(), v = grid.size();
    for (const auto& row : grid) {
        if (row.size() != u) throw std::invalid_argument("Invalid NURBS CV lattice");
        for (const auto p : row)
            if (p.w <= 0 || !std::isfinite(p.w) || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)
                || !std::isfinite(p.x / p.w) || !std::isfinite(p.y / p.w) || !std::isfinite(p.z / p.w))
                throw std::invalid_argument("Expected finite NURBS CVs with positive weights");
    }
    auto column = [&](std::size_t j) {
        Span result;
        for (const auto& row : grid) result.push_back(row[j]);
        return result;
    };
    auto horizontal = [&](std::size_t row) { return bezierSpans(grid[row], surface.knotsU, surface.degreeU); };
    auto vertical = [&](std::size_t col) { return bezierSpans(column(col), surface.knotsV, surface.degreeV); };

    Record record;
    record.source = index;
    record.rootId = surface.rootId;
    record.name = surface.name;
    record.layer = surface.layer;
    record.dimensions = {static_cast<int>(u), static_cast<int>(v)};
    record.kind = nameKind(surface.name);
    setEdges(record, {horizontal(0), vertical(u - 1), reverse(horizontal(v - 1)), reverse(vertical(0))});
    record.innerEdges = {horizontal(1), vertical(u - 2), reverse(horizontal(v - 2)), reverse(vertical(1))};
    return record;
}

Record joinSplitPair(const Record& a, const Record& b, double limit, Geometry& geometry, const Progress& progress)
{
    std::vector<Side> shared;
    for (std::size_t i = 0; i < 4; ++i)
        for (std::size_t j = 0; j < 4; ++j)
            if (distance(start(a.edges[i]), end(b.edges[j])) <= limit &&
                distance(end(a.edges[i]), start(b.edges[j])) <= limit) shared.emplace_back(i, j);
    if (shared.size() != 1) throw std::invalid_argument("Ambiguous split face seam: " + a.name);
    const auto [i, j] = shared.front();
    if (!geometry.match(a.edges[i], reverse(b.edges[j]), limit, progress))
        throw std::invalid_argument("Split face boundaries disagree: " + a.name);

    Record out = a;
    setEdges(out, {a.edges[(i + 2) % 4], concatenate(a.edges[(i + 3) % 4], b.edges[(j + 1) % 4]),
                   b.edges[(j + 2) % 4], concatenate(b.edges[(j + 3) % 4], a.edges[(i + 1) % 4])});
    out.parts = {a, b};
    return out;
}

class SpatialIndex {
public:
    explicit SpatialIndex(double radius) : radius_(radius) {}

    void add(Vec3 p, Vertex v) { cells_[cell(p)].emplace_back(p, v); }

    std::set<Vertex> near(Vec3 p) const
    {
        const auto [x, y, z] = cell(p);
        std::set<Vertex> hits;
        for (int i = -1; i <= 1; ++i)
            for (int j = -1; j <= 1; ++j)
                for (int k = -1; k <= 1; ++k) {
                    const auto found = cells_.find({x + i, y + j, z + k});
                    if (found == cells_.end()) continue;
                    for (const auto& [point, v] : found->second)
                        if (distance(p, point) <= radius_) hits.insert(v);
                }
        return hits;
    }

private:
    using Cell = std::array<long long, 3>;
    Cell cell(Vec3 p) const
    {
        Cell out;
        for (std::size_t axis = 0; axis < 3; ++axis)
            out[axis] = static_cast<long long>(std::clamp(std::floor(p[axis] / radius_), -9e18, 9e18));
        return out;
    }
    double radius_;
    std::map<Cell, std::vector<std::pair<Vec3, Vertex>>> cells_;
};

bool continuous(const Curve& a, const Curve& b)
{
    const auto t = end(a) - xyz(a.back()[a.back().size() - 2]);
    const auto u = xyz(b.front()[1]) - start(b);
    return dot(t, u) > std::cos(.1 * std::acos(-1.) / 180.) * norm(t) * norm(u);
}

void registerSides(SideMap& sides, const std::array<Vertex, 4>& loop, std::size_t index)
{
    for (std::size_t j = 0; j < 4; ++j)
        sides[edgeKey(loop[j], loop[(j + 1) % 4])].emplace_back(index, j);
}

Curve oriented(const std::vector<Record>& records, Side side, Vertex startId)
{
    const auto [index, edge] = side;
    const auto& record = records[index];
    return record.ids[edge] == startId ? record.edges[edge] : reverse(record.edges[edge]);
}

std::size_t cornerIndex(const std::array<Vertex, 4>& ids, Vertex value)
{
    return static_cast<std::size_t>(std::find(ids.begin(), ids.end(), value) - ids.begin());
}

Vertex opposite(const Record& record, Vertex hub) { return record.ids[(cornerIndex(record.ids, hub) + 2) % 4]; }

std::vector<Record> mergeRedundant(const std::vector<Record>& records, Geometry& geometry, const Progress& progress)
{
    SpatialIndex spatial(weldSeam);
    SideMap sides;
    Vertex next = 0;
    std::vector<std::array<Vertex, 4>> loops;
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (i % 64 == 0) tick(progress);
        std::array<Vertex, 4> loop;
        for (std::size_t j = 0; j < 4; ++j) {
            const auto point = records[i].corners[j];
            const auto hits = spatial.near(point);
            if (hits.empty()) { loop[j] = next++; spatial.add(point, loop[j]); }
            else loop[j] = hits.size() == 1 ? *hits.begin() : noVertex;
        }
        loops.push_back(loop);
        const std::set<Vertex> vertices(loop.begin(), loop.end());
        if (vertices.size() == 4 && !vertices.count(noVertex)) registerSides(sides, loop, i);
    }
    struct Join { bool full; std::optional<EdgeKey> neighbor; };
    auto joinEnd = [&](std::size_t i, std::size_t j, std::size_t k, std::size_t l) -> std::optional<Join> {
        const auto x = loops[i][(j + 3) % 4], z = loops[i][j], y = loops[k][(l + 2) % 4];
        const auto& a = records[i].edges[(j + 3) % 4];
        const auto& b = records[k].edges[(l + 1) % 4];
        if (x == y || distance(end(a), start(b)) > localSeamLimit(a, b) || !continuous(a, b)) return {};
        const auto& left = sides.at(edgeKey(x, z));
        const auto& right = sides.at(edgeKey(z, y));
        const auto across = sides.find(edgeKey(x, y));
        auto curve = [&](Side side, Vertex vertex) {
            const auto [h, o] = side;
            return loops[h][o] == vertex ? records[h].edges[o] : reverse(records[h].edges[o]);
        };
        if (across == sides.end()) {
            if (left.size() == 1 && right.size() == 1) return Join{false, {}};
            if (left.size() != 2 || right.size() != 2) return {};
            const auto u = left[left.front().first == i], v = right[right.front().first == k];
            if (!geometry.match(a, curve(u, x), weldSeam, progress) ||
                !geometry.match(b, curve(v, z), weldSeam, progress)) return {};
            return Join{false, edgeKey(u.first, v.first)};
        }
        if (across->second.size() != 1 || left.size() != 1 || right.size() != 1) return {};
        if (geometry.match(concatenate(a, b), curve(across->second.front(), x), weldSeam, progress))
            return Join{true, {}};
        return {};
    };
    struct Candidate { Record record; std::vector<EdgeKey> neighbors; };
    std::map<EdgeKey, Candidate> candidates;
    std::map<std::size_t, std::size_t> counts;
    for (const auto& item : sides) {
        const auto& uses = item.second;
        if (uses.size() != 2) continue;
        const auto [i, j] = uses[0];
        const auto [k, l] = uses[1];
        const auto& a = records[i];
        const auto& b = records[k];
        if (!a.parts.empty() || !b.parts.empty() || a.kind == RecordKind::Pole || b.kind == RecordKind::Pole
            || loops[i][j] != loops[k][(l + 1) % 4]) continue;
        auto unique = std::set<Vertex>(loops[i].begin(), loops[i].end());
        unique.insert(loops[k].begin(), loops[k].end());
        if (unique.size() != 6) continue;
        if (!sides.count(edgeKey(loops[i][(j + 3) % 4], loops[k][(l + 2) % 4]))
            && !sides.count(edgeKey(loops[k][(l + 3) % 4], loops[i][(j + 2) % 4]))) continue;
        const auto first = joinEnd(i, j, k, l), second = joinEnd(k, l, i, j);
        if (!first || !second || !(first->full || second->full)) continue;
        try {
            auto merged = joinSplitPair(a, b, localSeamLimit(a.edges[j], b.edges[l]), geometry, progress);
            if (!geometry.smoothSeam(a, j, b, l, progress)) continue;
            merged.kind = a.kind == RecordKind::Unnamed ? b.kind : a.kind;
            merged.redundant = true;
            Candidate candidate{std::move(merged), {}};
            for (const auto& result : {first, second}) if (result->neighbor) candidate.neighbors.push_back(*result->neighbor);
            candidates.emplace(edgeKey(i, k), std::move(candidate));
            ++counts[i];
            ++counts[k];
        } catch (const std::invalid_argument&) {
            continue;
        }
    }
    std::set<EdgeKey> valid;
    for (const auto& entry : candidates)
        if (counts[entry.first.first] == 1 && counts[entry.first.second] == 1) valid.insert(entry.first);
    for (;;) {
        std::vector<EdgeKey> rejected;
        for (const auto key : valid) {
            const auto& neighbors = candidates.at(key).neighbors;
            if (std::any_of(neighbors.begin(), neighbors.end(), [&](EdgeKey other) { return !valid.count(other); }))
                rejected.push_back(key);
        }
        if (rejected.empty()) break;
        for (const auto key : rejected) valid.erase(key);
    }
    std::map<std::size_t, const Record*> replacements;
    for (const auto key : valid) {
        replacements[key.first] = &candidates.at(key).record;
        replacements[key.second] = nullptr;
    }
    std::vector<Record> output;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto found = replacements.find(i);
        if (found == replacements.end()) output.push_back(records[i]);
        else if (found->second) output.push_back(*found->second);
    }
    return output;
}

Group seamConflicts(const std::vector<Record>& records, Geometry& geometry, const Progress& progress)
{
    SideMap sides;
    for (std::size_t i = 0; i < records.size(); ++i) registerSides(sides, records[i].ids, i);
    std::map<std::size_t, int> verified, counts;
    std::vector<EdgeKey> mismatches;
    for (const auto& [edge, owners] : sides) {
        if (owners.size() != 2) continue;
        tick(progress);
        const auto a = owners[0].first, b = owners[1].first;
        if (geometry.sharedEdge(oriented(records, owners[0], edge.first), oriented(records, owners[1], edge.first), progress)) {
            ++verified[a]; ++verified[b];
        } else {
            mismatches.emplace_back(a, b);
            ++counts[a]; ++counts[b];
        }
    }
    Group outliers;
    for (const auto& [index, count] : counts)
        if (count >= 2 && records[index].kind == RecordKind::Unnamed) outliers.insert(index);
    for (const auto [a, b] : mismatches) {
        if (counts[b] != 1 || verified[b] <= verified[a]) outliers.erase(a);
        if (counts[a] != 1 || verified[a] <= verified[b]) outliers.erase(b);
    }
    Group conflicts;
    for (const auto [a, b] : mismatches) {
        if (outliers.count(a) || outliers.count(b)) {
            if (outliers.count(a)) conflicts.insert(a);
            if (outliers.count(b)) conflicts.insert(b);
        } else if (records[a].kind == RecordKind::Unnamed || records[b].kind == RecordKind::Unnamed) {
            if (records[a].kind == RecordKind::Unnamed) conflicts.insert(a);
            if (records[b].kind == RecordKind::Unnamed) conflicts.insert(b);
        } else {
            conflicts.insert(a);
            conflicts.insert(b);
        }
    }
    return conflicts;
}

}

std::vector<int> sourceParts(const Record& record)
{
    if (record.parts.empty()) return {record.source};
    std::vector<int> output;
    for (const auto& part : record.parts) {
        const auto children = sourceParts(part);
        output.insert(output.end(), children.begin(), children.end());
    }
    return output;
}

void skipRecord(std::map<int, std::string>& skipped, const Record& record, const std::string& reason)
{
    for (const int source : sourceParts(record)) skipped[source] = reason;
}

Records makeRecords(const std::vector<Surface>& surfaces, bool merge, Geometry& geometry, const Progress& progress)
{
    Records output;
    using SplitKey = std::pair<int, std::string>;
    std::map<SplitKey, std::size_t> siblings;
    for (const auto& surface : surfaces)
        if (const auto key = splitKey(surface)) ++siblings[*key];
    std::map<SplitKey, std::vector<Record>> pairs;
    std::vector<Record> raw;
    double shortest = std::numeric_limits<double>::infinity();
    const Vec3 infinity{shortest, shortest, shortest};
    Vec3 lower = infinity, upper = -1 * infinity;
    for (std::size_t i = 0; i < surfaces.size(); ++i) {
        tick(progress);
        const auto& surface = surfaces[i];
        const auto key = splitKey(surface);
        const bool paired = key && siblings.at(*key) == 2;
        try {
            auto record = readSurface(surface, static_cast<int>(i), paired);
            for (std::size_t j = 0; j < 4; ++j) {
                const auto p = record.corners[j];
                for (std::size_t k = 0; k < 3; ++k) {
                    lower[k] = std::min(lower[k], p[k]);
                    upper[k] = std::max(upper[k], p[k]);
                }
                shortest = std::min(shortest, distance(p, record.corners[(j + 1) % 4]));
            }
            if (paired) pairs[*key].push_back(std::move(record));
            else raw.push_back(std::move(record));
        } catch (const std::invalid_argument& error) {
            output.skipped[static_cast<int>(i)] = error.what();
        }
    }
    if (raw.empty() && pairs.empty()) return output;
    const auto tolerance = std::min(weldSeam, std::max({norm(upper - lower) * 1e-7, shortest * 1e-6, 1e-7}));
    output.tolerance = tolerance;
    for (const auto& entry : pairs) {
        const auto& pair = entry.second;
        try {
            if (pair.size() != 2) throw std::invalid_argument("Incomplete split surface pair");
            auto joined = joinSplitPair(pair[0], pair[1], std::max(tolerance, splitSeam), geometry, progress);
            joined.kind = nameKind(surfaces[joined.source].parentName);
            raw.push_back(std::move(joined));
        } catch (const std::invalid_argument& error) {
            for (const auto& record : pair) skipRecord(output.skipped, record, error.what());
        }
    }
    std::map<Partition, std::vector<Record>> partitions;
    for (const auto& record : raw) partitions[partition(record)].push_back(record);
    if (merge) {
        std::map<int, const Record*> replacements;
        for (auto& entry : partitions) {
            auto& records = entry.second;
            records = mergeRedundant(records, geometry, progress);
            for (const auto& r : records) {
                if (!r.redundant) continue;
                replacements[r.parts[0].source] = &r;
                replacements[r.parts[1].source] = nullptr;
            }
        }
        std::vector<Record> replaced;
        for (auto& record : raw) {
            const auto found = replacements.find(record.source);
            if (found == replacements.end()) replaced.push_back(std::move(record));
            else if (found->second) replaced.push_back(*found->second);
        }
        raw = std::move(replaced);
    }
    std::map<Partition, SpatialIndex> strictCells, relaxedCells;
    for (auto& [key, records] : partitions) {
        strictCells.try_emplace(key, tolerance);
        if (std::none_of(records.begin(), records.end(), [](const Record& r) { return r.kind == RecordKind::Unnamed; }))
            continue;
        double length = std::numeric_limits<double>::infinity();
        for (const auto& r : records) {
            for (std::size_t j = 0; j < 4; ++j) {
                const auto d = distance(r.corners[j], r.corners[(j + 1) % 4]);
                if (d > tolerance) length = std::min(d, length);
            }
        }
        const auto relaxed = std::min(weldSeam, std::isfinite(length) ? .01 * length : 0.0);
        if (relaxed > tolerance) relaxedCells.try_emplace(key, relaxed);
        output.tolerance = std::max(output.tolerance, relaxed);
        records.clear();
    }
    for (auto& entry : partitions) entry.second.clear();
    auto assign = [&](Record& record, const Partition& key, const auto& recurse) -> void {
        auto& strict = strictCells.at(key);
        auto relaxed = relaxedCells.find(key);
        for (std::size_t j = 0; j < 4; ++j) {
            const auto point = record.corners[j];
            auto hits = strict.near(point);
            if (hits.empty() && relaxed != relaxedCells.end()) hits = relaxed->second.near(point);
            auto& id = record.ids[j];
            if (hits.size() == 1) id = *hits.begin();
            else {
                id = output.positions.size();
                output.positions.push_back(point);
                strict.add(point, id);
                if (relaxed != relaxedCells.end()) relaxed->second.add(point, id);
            }
        }
        for (auto& part : record.parts) recurse(part, key, recurse);
    };
    std::vector<Record> retained;
    for (auto& record : raw) {
        if (retained.size() % 64 == 0) tick(progress);
        const auto key = partition(record);
        assign(record, key, assign);
        if (std::set<Vertex>(record.ids.begin(), record.ids.end()).size() != 4) {
            skipRecord(output.skipped, record, "Degenerate face boundary");
            continue;
        }
        partitions.at(key).push_back(record);
        retained.push_back(std::move(record));
    }
    for (const auto& entry : partitions) {
        const auto& records = entry.second;
        for (const auto index : seamConflicts(records, geometry, progress))
            skipRecord(output.skipped, records[index], "Nearby corners have different edge curves");
    }
    retained.erase(std::remove_if(retained.begin(), retained.end(), [&](const Record& r) {
        return output.skipped.count(r.source) != 0;
    }), retained.end());
    output.records = merge ? mergeGrids(retained, geometry, progress) : std::move(retained);
    return output;
}

namespace {

using Counts = std::map<EdgeKey, std::size_t>;
using Around = std::map<Vertex, std::vector<std::size_t>>;
using Neighbors = std::map<Vertex, std::set<Vertex>>;

Counts edgeCounts(const std::vector<Record>& records, const Group& group)
{
    Counts edges;
    for (const auto i : group) {
        const auto& loop = records[i].ids;
        for (std::size_t j = 0; j < 4; ++j) ++edges[edgeKey(loop[j], loop[(j + 1) % 4])];
    }
    return edges;
}

bool contains(EdgeKey edge, Vertex point) { return edge.first == point || edge.second == point; }

std::set<Vertex> openVertices(const Counts& edges)
{
    std::set<Vertex> output;
    for (const auto& [edge, count] : edges) {
        if (count != 1) continue;
        output.insert(edge.first);
        output.insert(edge.second);
    }
    return output;
}

std::vector<Vertex> outerLoop(const Counts& edges, Vertex hub)
{
    Neighbors links;
    for (const auto& [edge, count] : edges) {
        if (count != 1 || contains(edge, hub)) continue;
        links[edge.first].insert(edge.second);
        links[edge.second].insert(edge.first);
    }
    if (links.empty() || std::any_of(links.begin(), links.end(), [](const auto& entry) {
        return entry.second.size() != 2;
    })) return {};
    const auto first = links.begin()->first;
    std::vector<Vertex> loop{first};
    std::set<Vertex> visited{first};
    Vertex previous = noVertex;
    for (;;) {
        const auto& adjacent = links.at(loop.back());
        const auto next = *adjacent.begin() == previous ? *adjacent.rbegin() : *adjacent.begin();
        if (next == first) return loop.size() == links.size() ? loop : std::vector<Vertex>{};
        if (!visited.insert(next).second) return {};
        previous = loop.back();
        loop.push_back(next);
    }
}

std::vector<Vertex> fanCorners(const std::vector<Vertex>& loop, const std::set<Vertex>& oppositePoints,
                               std::size_t size)
{
    if (loop.size() != 2 * size || oppositePoints.size() != size) return {};
    std::vector<Vertex> corners;
    for (std::size_t j = 0; j < loop.size(); ++j) {
        const auto value = oppositePoints.count(loop[j]);
        if (value == oppositePoints.count(loop[(j + 1) % loop.size()])) return {};
        if (value) corners.push_back(loop[j]);
    }
    return corners;
}

struct RadialTopology {
    Around around;
    Neighbors neighbors;
    Counts counts;

    RadialTopology(const std::vector<Record>& records, const Group& group) : counts(edgeCounts(records, group))
    {
        for (const auto i : group) {
            const auto& ids = records[i].ids;
            for (std::size_t j = 0; j < 4; ++j) {
                const auto a = ids[j], b = ids[(j + 1) % 4];
                around[a].push_back(i);
                neighbors[a].insert(b);
                neighbors[b].insert(a);
            }
        }
    }
};

Face fanFace(const std::vector<Record>& records, const Group& members, std::vector<Vertex> vertices, FaceKind kind)
{
    Face result{std::move(vertices), {}, kind};
    for (const auto i : members) result.sourceRecords.push_back(records[i]);
    return result;
}

}

std::vector<Face> fanFaces(const std::vector<Record>& records, Geometry& geometry, const Progress& progress)
{
    Group consumed, named, all;
    for (std::size_t i = 0; i < records.size(); ++i) {
        all.insert(i);
        if (records[i].kind == RecordKind::Pole) named.insert(i);
    }
    std::vector<Face> merged, output;
    const RadialTopology poles(records, named);
    const auto boundary = openVertices(poles.counts);
    std::vector<Vertex> ordered;
    for (const auto& [hub, ring] : poles.neighbors) if (ring.size() >= 5) ordered.push_back(hub);
    std::sort(ordered.begin(), ordered.end(), [&](Vertex a, Vertex b) {
        const auto x = poles.neighbors.at(a).size(), y = poles.neighbors.at(b).size();
        return x != y ? x > y : a < b;
    });
    for (const auto hub : ordered) {
        const auto valence = poles.neighbors.at(hub).size();
        const auto& possible = poles.around.at(hub);
        Group members;
        for (const auto i : possible) if (!consumed.count(i)) members.insert(i);
        if (members.size() != valence || boundary.count(hub)) continue;
        std::set<Vertex> opposites;
        std::size_t triangles = 0;
        for (const auto i : members) {
            const auto point = opposite(records[i], hub);
            opposites.insert(point);
            if (poles.neighbors.at(point).size() == 3) ++triangles;
        }
        if (triangles * 5 >= members.size() * 3) continue;
        const auto loop = outerLoop(edgeCounts(records, members), hub);
        auto corners = fanCorners(loop, opposites, valence);
        if (corners.empty()) continue;
        merged.push_back(fanFace(records, members, std::move(corners), FaceKind::PoleFan));
        consumed.insert(members.begin(), members.end());
    }
    Group unnamedTriangles;
    std::set_difference(named.begin(), named.end(), consumed.begin(), consumed.end(),
                        std::inserter(unnamedTriangles, unnamedTriangles.end()));
    const RadialTopology trianglePatches(records, unnamedTriangles);
    const auto triangleBoundary = openVertices(trianglePatches.counts);
    for (const auto& [hub, possible] : trianglePatches.around) {
        Group members;
        for (const auto i : possible) if (!consumed.count(i)) members.insert(i);
        if (members.size() != 3 || triangleBoundary.count(hub)) continue;
        std::set<Vertex> oppositePoints;
        for (const auto i : members) oppositePoints.insert(opposite(records[i], hub));
        if (oppositePoints.size() != 3 || std::count_if(oppositePoints.begin(), oppositePoints.end(), [&](Vertex v) {
            return trianglePatches.neighbors.at(v).size() != 4;
        }) < 2) continue;
        const auto loop = outerLoop(edgeCounts(records, members), hub);
        if (loop.size() != 6) continue;
        std::vector<Vertex> corners;
        for (const auto v : loop) if (oppositePoints.count(v)) corners.push_back(v);
        if (corners.size() != 3) continue;
        merged.push_back(fanFace(records, members, std::move(corners), FaceKind::TriangleFan));
        consumed.insert(members.begin(), members.end());
    }

    const RadialTopology topology(records, all);
    std::map<EdgeKey, Curve> curves;
    for (const auto& r : records) {
        for (std::size_t j = 0; j < 4; ++j) {
            const auto a = r.ids[j], b = r.ids[(j + 1) % 4];
            curves[{a, b}] = r.edges[j];
            curves[{b, a}] = reverse(r.edges[j]);
        }
    }
    std::vector<std::pair<Group, std::vector<Vertex>>> inferred;
    std::map<std::size_t, std::size_t> uses;
    for (const auto& [hub, possible] : topology.around) {
        const auto size = possible.size();
        if (size < 3 || size == 4) continue;
        const auto eligible = [&](std::size_t i) { return records[i].kind != RecordKind::Ordinary && !consumed.count(i); };
        const auto needsInference = [&](std::size_t i) {
            return records[i].kind == RecordKind::Unnamed || records[i].reviewedPole;
        };
        if (!std::all_of(possible.begin(), possible.end(), eligible)
            || !std::any_of(possible.begin(), possible.end(), needsInference)) continue;
        const Group members(possible.begin(), possible.end());
        const auto edges = edgeCounts(records, members);
        std::size_t spokes = 0, rim = 0;
        bool valid = true;
        for (const auto& [edge, count] : edges) {
            const auto expected = contains(edge, hub) ? 2U : 1U;
            if (count != expected || topology.counts.at(edge) != expected) { valid = false; break; }
            if (expected == 2) ++spokes;
            else ++rim;
        }
        if (!valid || spokes != size || rim != 2 * size) continue;
        std::set<Vertex> oppositePoints;
        for (const auto i : members) oppositePoints.insert(opposite(records[i], hub));
        const auto loop = outerLoop(edges, hub);
        auto corners = fanCorners(loop, oppositePoints, size);
        if (corners.empty()) continue;
        bool supported = false;
        for (std::size_t j = 0; j < corners.size(); ++j) {
            const auto a = corners[j], b = corners[(j + 1) % corners.size()];
            const auto count = topology.counts.find(edgeKey(a, b));
            if (count == topology.counts.end()) continue;
            if (count->second != 1) { valid = false; break; }
            const auto index = std::find(loop.begin(), loop.end(), a) - loop.begin();
            const auto middle = loop[(index + 1) % loop.size()];
            if (!geometry.match(concatenate(curves.at({a, middle}), curves.at({middle, b})),
                                curves.at({a, b}), weldSeam, progress)) { valid = false; break; }
            supported = true;
        }
        if (!valid || !supported) continue;
        inferred.emplace_back(members, std::move(corners));
        for (const auto i : members) ++uses[i];
    }
    std::vector<Face> inferredFaces;
    for (auto& [members, corners] : inferred) {
        if (std::any_of(members.begin(), members.end(), [&](std::size_t i) { return uses[i] != 1; })) continue;
        const auto kind = corners.size() == 3 ? FaceKind::TriangleFan : FaceKind::PoleFan;
        inferredFaces.push_back(fanFace(records, members, std::move(corners), kind));
        consumed.insert(members.begin(), members.end());
    }
    auto appendOrdinary = [&](bool pole) {
        for (std::size_t i = 0; i < records.size(); ++i) {
            const auto& r = records[i];
            if (consumed.count(i) || pole != (r.kind == RecordKind::Pole)) continue;
            output.push_back({{r.ids.begin(), r.ids.end()}, {r}, pole ? FaceKind::UnmergedPole : FaceKind::Ordinary});
        }
    };
    appendOrdinary(false);
    output.insert(output.end(), std::make_move_iterator(merged.begin()), std::make_move_iterator(merged.end()));
    output.insert(output.end(), std::make_move_iterator(inferredFaces.begin()), std::make_move_iterator(inferredFaces.end()));
    appendOrdinary(true);
    return output;
}

std::vector<Record> mergeGrids(const std::vector<Record>& records, Geometry& geometry,
                               const Progress& progress, const std::set<Seam>* selectedSeams)
{
    SideMap sides;
    Around around;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& ids = records[i].ids;
        registerSides(sides, ids, i);
        for (const auto v : ids) around[v].push_back(i);
    }
    const std::vector<Side> missing;
    auto users = [&](Vertex a, Vertex b) -> const std::vector<Side>& {
        const auto found = sides.find(edgeKey(a, b));
        return found == sides.end() ? missing : found->second;
    };
    std::map<Seam, bool> checked;
    auto smooth = [&](const Seam& seam) {
        const auto cached = checked.find(seam);
        if (cached != checked.end()) return cached->second;
        const auto [i, j] = seam.first;
        const auto [k, l] = seam.second;
        const auto& a = records[i];
        const auto& b = records[k];
        const bool valid = a.ids[j] == b.ids[(l + 1) % 4]
            && geometry.match(a.edges[j], reverse(b.edges[l]), weldSeam, progress)
            && geometry.smoothSeam(a, j, b, l, progress);
        checked.emplace(seam, valid);
        return valid;
    };
    auto outline = [&](const Group& group) -> std::optional<Record> {
        std::map<Vertex, std::pair<Vertex, const Curve*>> rim;
        std::vector<Seam> internal;
        for (const auto i : group) {
            const auto& r = records[i];
            for (std::size_t j = 0; j < 4; ++j) {
                const auto x = r.ids[j], y = r.ids[(j + 1) % 4];
                const auto& uses = users(x, y);
                if (uses.size() > 2) return {};
                if (uses.size() == 2 && group.count(uses[0].first) && group.count(uses[1].first)) {
                    if (i != uses[0].first) continue;
                    const auto seam = std::minmax(uses[0], uses[1]);
                    if (selectedSeams && !selectedSeams->count(seam)) return {};
                    internal.push_back(seam);
                } else if (!rim.emplace(x, std::pair{y, &r.edges[j]}).second) return {};
            }
        }
        if (rim.empty()) return {};
        std::set<Vertex> endpoints, corners;
        for (const auto& item : rim) {
            const auto [y, curve] = item.second;
            if (!rim.count(y) || !endpoints.insert(y).second) return {};
            if (!continuous(*curve, *rim.at(y).second)) corners.insert(y);
        }
        if (corners.size() != 4) return {};
        const auto first = *corners.begin();
        auto current = first;
        std::array<Vertex, 4> ids{};
        std::array<Curve, 4> edges;
        std::size_t corner = 0;
        for (std::size_t i = 0; i < rim.size(); ++i) {
            if (corners.count(current)) ids[corner++] = current;
            const auto [next, curve] = rim.at(current);
            edges[corner - 1].insert(edges[corner - 1].end(), curve->begin(), curve->end());
            current = next;
            if (current == first && i + 1 != rim.size()) return {};
        }
        if (current != first || corner != 4 || !std::all_of(internal.begin(), internal.end(), smooth)) return {};
        Record result = records[*group.begin()];
        result.parts.clear();
        setEdges(result, std::move(edges));
        result.ids = ids;
        result.redundant = true;
        for (const auto i : group) result.parts.push_back(records[i]);
        return result;
    };
    if (selectedSeams) {
        Group all;
        for (std::size_t i = 0; i < records.size(); ++i) all.insert(i);
        auto merged = outline(all);
        if (merged) return {std::move(*merged)};
        return {};
    }

    auto quad = [&](Vertex circleCenter, RecordKind kind) -> Group {
        const auto& members = around.at(circleCenter);
        Group group(members.begin(), members.end());
        if (group.size() != 4) return {};
        const auto groupPartition = partition(records[*group.begin()]);
        std::set<Vertex> unique;
        for (const auto i : group) {
            const auto& r = records[i];
            if (partition(r) != groupPartition || r.kind != kind || !r.parts.empty()) return {};
            const auto diagonal = opposite(r, circleCenter);
            for (const auto x : r.ids) {
                if (x != circleCenter && x != diagonal && users(circleCenter, x).size() != 2) return {};
                unique.insert(x);
            }
        }
        return unique.size() == 9 ? group : Group{};
    };

    std::set<Vertex> seeds;
    for (const auto& item : sides) {
        const auto& uses = item.second;
        if (uses.size() != 1) continue;
        const auto [h, o] = uses.front();
        const auto& full = records[h].edges[o];
        const auto x = records[h].ids[o], y = records[h].ids[(o + 1) % 4];
        for (const auto i : around.at(x)) {
            if (i == h) continue;
            const auto& r = records[i];
            const auto j = cornerIndex(r.ids, x);
            for (const auto step : {3U, 1U}) {
                const auto z = r.ids[(j + step) % 4];
                const auto& continuation = users(z, y);
                if (users(x, z).size() != 1 || continuation.size() != 1) continue;
                const auto k = continuation.front().first;
                if (k == i || k == h || partition(records[k]) != partition(r) || partition(r) != partition(records[h])) continue;
                const auto first = step == 1 ? r.edges[j] : reverse(r.edges[(j + 3) % 4]);
                const auto second = oriented(records, continuation.front(), z);
                if (!continuous(first, second) || !geometry.match(concatenate(first, second), full, weldSeam, progress))
                    continue;
                for (const auto shared : r.ids)
                    if (shared != z && cornerIndex(records[k].ids, shared) != 4) seeds.insert(shared);
            }
        }
    }

    std::map<Group, Record> candidates;
    Group occupied;
    for (const auto v : seeds) {
        const auto group = quad(v, RecordKind::Ordinary);
        if (group.empty()) continue;
        if (auto record = outline(group)) {
            candidates[group] = std::move(*record);
            occupied.insert(group.begin(), group.end());
        }
    }
    const auto seeded = candidates;
    for (const auto& [group, out] : seeded) {
        std::set<Group> extensions;
        for (const auto x : out.ids) {
            for (const auto i : group) {
                const auto& ids = records[i].ids;
                const auto j = cornerIndex(ids, x);
                if (j == 4) continue;
                for (const auto step : {3U, 1U}) {
                    const auto extra = quad(ids[(j + step) % 4], RecordKind::Ordinary);
                    if (intersect(group, extra).size() != 2) continue;
                    if (std::any_of(extra.begin(), extra.end(), [&](std::size_t h) {
                        return !group.count(h) && occupied.count(h);
                    })) continue;
                    auto expanded = group;
                    expanded.insert(extra.begin(), extra.end());
                    extensions.insert(std::move(expanded));
                }
            }
        }
        for (const auto& expanded : extensions)
            if (auto record = outline(expanded)) candidates[expanded] = std::move(*record);
    }

    struct Option {
        Group group;
        std::vector<Record> records;
        std::map<EdgeKey, Curve> edges;
    };
    std::vector<Option> options;
    for (auto& [group, r] : candidates) {
        Face face{{r.ids.begin(), r.ids.end()}, {r}, FaceKind::Ordinary};
        options.push_back({group, {r}, edgeConstraints({face})});
    }
    for (const auto& [hub, members] : around) {
        if (members.size() < 5) continue;
        const auto groupPartition = partition(records[members.front()]);
        Group regions;
        std::vector<Record> sectors;
        for (const auto i : members) {
            const auto& r = records[i];
            if (r.kind != RecordKind::Pole || partition(r) != groupPartition) break;
            const auto group = quad(opposite(r, hub), RecordKind::Pole);
            if (group.empty() || !intersect(regions, group).empty()) break;
            auto sector = outline(group);
            if (!sector || cornerIndex(sector->ids, hub) == 4) break;
            regions.insert(group.begin(), group.end());
            sectors.push_back(std::move(*sector));
        }
        if (sectors.size() != members.size()) continue;
        const auto faces = fanFaces(sectors, geometry, progress);
        if (faces.size() != 1 || faces.front().kind != FaceKind::PoleFan) continue;
        try {
            options.push_back({std::move(regions), std::move(sectors), edgeConstraints(faces)});
        } catch (const std::invalid_argument&) {
            continue;
        }
    }
    if (options.empty()) return records;

    auto openRim = [&](const Group& group, Vertex a, Vertex b, const Curve& curve) {
        struct Path { Vertex current; Curve boundary; std::set<Vertex> visited; };
        std::vector<Path> pending{{a, {}, {a}}};
        std::size_t work = 0;
        while (!pending.empty() && work++ < 4096) {
            if (work % 128 == 0) tick(progress);
            auto [current, path, visited] = std::move(pending.back());
            pending.pop_back();
            for (const auto i : around.at(current)) {
                if (!group.count(i)) continue;
                const auto& r = records[i];
                const auto j = cornerIndex(r.ids, current);
                for (const auto step : {3U, 1U}) {
                    const auto z = r.ids[(j + step) % 4];
                    const auto& owners = around.at(z);
                    if (visited.count(z) || users(current, z).size() != 1) continue;
                    if (z != b && std::any_of(owners.begin(), owners.end(), [&](std::size_t h) { return !group.count(h); }))
                        continue;
                    const auto edge = step == 1 ? r.edges[j] : reverse(r.edges[(j + 3) % 4]);
                    if (!path.empty() && !continuous(path, edge)) continue;
                    auto extended = concatenate(path, edge);
                    if (z == b) {
                        if (geometry.match(extended, curve, weldSeam, progress)) return true;
                    } else {
                        auto points = visited;
                        points.insert(z);
                        pending.push_back({z, std::move(extended), std::move(points)});
                    }
                }
            }
        }
        return false;
    };
    auto supports = [&](const Group& active) {
        std::map<EdgeKey, std::vector<std::pair<std::size_t, const Curve*>>> offered;
        for (const auto i : active)
            for (const auto& [key, curve] : options[i].edges) offered[key].emplace_back(i, &curve);
        Group keep;
        for (const auto i : active) {
            tick(progress);
            const auto& option = options[i];
            const auto& group = option.group;
            Group partners;
            std::size_t matched = 0;
            bool valid = true;
            for (const auto& [key, curve] : option.edges) {
                const auto [a, b] = key;
                std::vector<std::pair<std::size_t, const Curve*>> others;
                std::vector<Side> existing;
                for (const auto& item : offered.at(key)) {
                    const auto& neighbor = options[item.first].group;
                    if (!intersect(group, neighbor).empty()) continue;
                    others.push_back(item);
                    partners.insert(neighbor.begin(), neighbor.end());
                }
                for (const auto side : users(a, b)) if (!group.count(side.first)) existing.push_back(side);
                if (others.empty() && existing.empty()) {
                    if (!openRim(group, a, b, curve)) { valid = false; break; }
                    continue;
                }
                if (others.size() > 1) {
                    bool overlapping = true;
                    for (const auto& left : others)
                        for (const auto& right : others)
                            if (intersect(options[left.first].group, options[right.first].group).empty()) overlapping = false;
                    if (overlapping && std::all_of(others.begin(), others.end(), [&](const auto& item) {
                        return geometry.match(curve, *item.second, weldSeam, progress);
                    })) others.resize(1);
                }
                if (others.size() + existing.size() != 1) { valid = false; break; }
                const auto other = others.empty() ? oriented(records, existing.front(), a) : *others.front().second;
                if (!geometry.match(curve, other, weldSeam, progress)) { valid = false; break; }
                ++matched;
            }
            if (!valid || matched < 2) continue;
            for (const auto h : group) {
                const auto& ids = records[h].ids;
                for (std::size_t j = 0; j < 4; ++j)
                    for (const auto side : users(ids[j], ids[(j + 1) % 4]))
                        if (!group.count(side.first) && !partners.count(side.first)) valid = false;
            }
            if (valid) keep.insert(i);
        }
        return keep;
    };
    Group active;
    for (std::size_t i = 0; i < options.size(); ++i) active.insert(i);
    auto refine = [&] {
        for (;;) {
            auto valid = supports(active);
            if (valid == active) break;
            active = std::move(valid);
        }
    };
    refine();
    std::map<std::size_t, std::size_t> counts;
    for (const auto i : active) for (const auto h : options[i].group) ++counts[h];
    for (auto i = active.begin(); i != active.end();) {
        const auto& group = options[*i].group;
        if (std::any_of(group.begin(), group.end(), [&](std::size_t h) { return counts[h] != 1; })) i = active.erase(i);
        else ++i;
    }
    refine();
    std::map<int, const Record*> placements;
    for (const auto i : active) {
        for (const auto& record : options[i].records)
            for (const auto& part : record.parts)
                placements[part.source] = part.source == record.parts.front().source ? &record : nullptr;
    }
    std::vector<Record> result;
    for (const auto& r : records) {
        const auto found = placements.find(r.source);
        if (found == placements.end()) result.push_back(r);
        else if (found->second) result.push_back(*found->second);
    }
    return result;
}

}
