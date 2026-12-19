#include "review.hpp"

#include <algorithm>
#include <iterator>
#include <stdexcept>

namespace rev {
namespace {

template <typename T>
void applyOperation(std::set<T>& selection, const std::set<T>& hits, ReviewOperation operation)
{
    for (const auto& hit : hits) {
        switch (operation) {
        case ReviewOperation::Add: selection.insert(hit); break;
        case ReviewOperation::Remove: selection.erase(hit); break;
        case ReviewOperation::Toggle:
            if (!selection.erase(hit)) selection.insert(hit);
            break;
        }
    }
}

Seam seamKey(ReviewSide a, ReviewSide b)
{
    if (b < a) std::swap(a, b);
    return {a, b};
}

const Curve& edgeAt(const std::vector<Record>& records, ReviewSide use)
{
    return records[use.first].edges[use.second];
}

}

Review::Review(const std::vector<Surface>& surfaces, const Progress& progress)
    : automatic(makeRecords(surfaces, true, geometry, progress))
{
    if (automatic.records.empty()) throw std::invalid_argument("No recoverable surface patches.");
    autoFaces = fanFaces(automatic.records, geometry, progress);
    std::set<int> inferred;
    for (const auto& face : autoFaces) {
        if (face.kind == FaceKind::Ordinary) continue;
        for (const auto& record : face.sourceRecords) inferred.insert(record.source);
    }
    for (std::size_t group = 0; group < automatic.records.size(); ++group) {
        const auto& record = automatic.records[group];
        std::set<std::size_t> members;
        const auto addPart = [&](const Record& part) {
            const auto i = parts.size();
            parts.push_back(part);
            members.insert(i);
            if (inferred.count(record.source)) selection_.poles.insert(i);
            for (const auto source : sourceParts(part)) bySource[source] = i;
            for (std::size_t side = 0; side < 4; ++side) {
                const ReviewEdge key{part.rootId, part.layer, edgeKey(part.ids[side], part.ids[(side + 1) % 4])};
                const ReviewSide use{i, side};
                owners[key].push_back(use);
                edgeKeys[use] = key;
            }
        };
        if (record.redundant) {
            for (const auto& part : record.parts) addPart(part);
        } else {
            addPart(record);
        }
        groups_.emplace(std::move(members), group);
    }
    for (const auto& [key, uses] : owners) {
        if (uses.size() != 2) continue;
        const auto [a, j] = uses[0];
        const auto [b, k] = uses[1];
        const auto& left = parts[a];
        const auto& right = parts[b];
        if (!left.parts.empty() || !right.parts.empty() || left.ids[j] != right.ids[(k + 1) % 4]) continue;
        if (geometry.sharedEdge(left.edges[j], reverse(right.edges[k]), progress)) shared.insert(key);
    }
    for (const auto& group : groups_) {
        const auto& members = group.first;
        if (members.size() < 2) continue;
        for (auto i : members) {
            for (std::size_t side = 0; side < 4; ++side) {
                const auto& key = edgeKeys.at({i, side});
                if (!shared.count(key)) continue;
                const auto& uses = owners.at(key);
                if (std::all_of(uses.begin(), uses.end(), [&](const auto& user){ return members.count(user.first); })) {
                    selection_.edges.insert(key);
                }
            }
        }
    }
    defaults_ = selection_;
}

void Review::reset()
{
    restoreSelection(defaults_);
}

void Review::clear()
{
    restoreSelection({});
}

void Review::restoreSelection(const ReviewSelection& selection)
{
    if (selection_ == selection) return;
    for (const auto& edge : selection.edges) {
        if (!shared.count(edge)) throw std::invalid_argument("Selection contains an unavailable merge edge.");
    }
    if (!selection.poles.empty() && *selection.poles.rbegin() >= parts.size()) {
        throw std::invalid_argument("Selection contains an unavailable pole patch.");
    }
    selection_ = selection;
    prepared_.reset();
}

std::vector<std::set<std::size_t>> Review::poleGroups(const std::set<std::size_t>& hits) const
{
    auto remaining = hits;
    remaining.erase(remaining.lower_bound(parts.size()), remaining.end());
    std::vector<std::set<std::size_t>> result;
    while (!remaining.empty()) {
        auto& group = result.emplace_back();
        std::vector<std::size_t> pending{*remaining.begin()};
        while (!pending.empty()) {
            const auto i = pending.back();
            pending.pop_back();
            if (!group.insert(i).second) continue;
            remaining.erase(i);
            for (std::size_t side = 0; side < 4; ++side) {
                const auto& key = edgeKeys.at({i, side});
                if (!selection_.edges.count(key)) continue;
                for (const auto& user : owners.at(key)) {
                    if (!group.count(user.first)) pending.push_back(user.first);
                }
            }
        }
    }
    return result;
}

bool Review::ambiguousPoles(const std::set<std::size_t>& hits) const
{
    if (hits.size() < 2) return false;
    const auto groups = poleGroups(hits);
    return groups.empty() || !std::includes(groups.front().begin(), groups.front().end(), hits.begin(), hits.end());
}

void Review::editEdges(const std::set<ReviewEdge>& hits, ReviewOperation operation)
{
    std::set<ReviewEdge> editable;
    std::set_intersection(hits.begin(), hits.end(), shared.begin(), shared.end(), std::inserter(editable, editable.end()));
    applyOperation(selection_.edges, editable, operation);
    prepared_.reset();
}

void Review::editPoles(const std::set<std::size_t>& hits, ReviewOperation operation)
{
    std::set<std::size_t> editable;
    for (const auto& group : poleGroups(hits)) {
        const auto& selected = selection_.poles;
        if (operation == ReviewOperation::Toggle && !std::includes(selected.begin(), selected.end(), group.begin(), group.end())) {
            std::set_difference(group.begin(), group.end(), selected.begin(), selected.end(), std::inserter(editable, editable.end()));
        } else {
            editable.insert(group.begin(), group.end());
        }
    }
    applyOperation(selection_.poles, editable, operation);
    prepared_.reset();
}

const std::vector<Record>& Review::resolve(const Progress& progress)
{
    if (prepared_) return *prepared_;
    if (usesDefaults()) return automatic.records;
    std::vector<std::vector<std::size_t>> links(parts.size());
    for (const auto& key : selection_.edges) {
        const auto& uses = owners.at(key);
        links[uses[0].first].push_back(uses[1].first);
        links[uses[1].first].push_back(uses[0].first);
    }
    std::vector<bool> visited(parts.size());
    std::vector<Record> result;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (visited[i]) continue;
        tick(progress);
        std::set<std::size_t> group;
        std::vector<std::size_t> pending{i};
        while (!pending.empty()) {
            const auto current = pending.back();
            pending.pop_back();
            if (!group.insert(current).second) continue;
            visited[current] = true;
            for (auto child : links[current]) if (!group.count(child)) pending.push_back(child);
        }
        for (auto member : group) {
            for (std::size_t side = 0; side < 4; ++side) {
                const auto& key = edgeKeys.at({member, side});
                if (!shared.count(key) || selection_.edges.count(key)) continue;
                const auto& uses = owners.at(key);
                if (group.count(uses[0].first) && group.count(uses[1].first)) {
                    throw std::invalid_argument("Unselected seam still enclosed. Remove the rest of its cut or reselect it.");
                }
            }
        }
        const auto original = groups_.find(group);
        Record record;
        if (original != groups_.end()) {
            record = automatic.records[original->second];
        } else if (group.size() == 1) {
            record = parts[i];
        } else {
            std::vector<Record> members;
            std::map<std::size_t, std::size_t> local;
            for (auto member : group) {
                local[member] = members.size();
                members.push_back(parts[member]);
            }
            std::set<Seam> selected;
            for (auto member : group) {
                for (std::size_t side = 0; side < 4; ++side) {
                    const auto& key = edgeKeys.at({member, side});
                    if (!selection_.edges.count(key)) continue;
                    const auto& uses = owners.at(key);
                    selected.insert(seamKey({local.at(uses[0].first), uses[0].second},
                                            {local.at(uses[1].first), uses[1].second}));
                }
            }
            auto merged = mergeGrids(members, geometry, progress, &selected);
            if (merged.empty()) {
                if (geometry.budgetExhausted()) {
                    throw std::invalid_argument("Could not verify the merge within the NURBS work budget. Review a smaller selection.");
                }
                throw std::invalid_argument("Merge needs one smooth four-sided region. Check seams near " + parts[i].name);
            }
            record = std::move(merged.front());
            record.manualOutline = true;
        }
        const auto& poles = selection_.poles;
        const auto count = std::count_if(group.begin(), group.end(), [&](auto part){ return poles.count(part); });
        if (count != 0 && static_cast<std::size_t>(count) != group.size()) {
            throw std::invalid_argument("Mixed pole selection inside a merge. Select all or none of its patches.");
        }
        record.reviewedPole = static_cast<std::size_t>(count) == group.size();
        record.kind = record.reviewedPole ? RecordKind::Pole : RecordKind::Ordinary;
        result.push_back(std::move(record));
    }
    validateManualRims(result, progress);
    prepared_ = std::move(result);
    return *prepared_;
}

void Review::validateManualRims(const std::vector<Record>& records, const Progress& progress)
{
    if (std::none_of(records.begin(), records.end(), [](const auto& record){ return record.manualOutline; })) return;
    std::map<std::size_t, std::size_t> owner;
    std::vector<std::map<EdgeKey, Curve>> rims;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& record = records[i];
        for (auto source : sourceParts(record)) owner[bySource.at(source)] = i;
        rims.push_back(edgeConstraints({{{record.ids.begin(), record.ids.end()}, {record}}}));
    }
    for (const auto& key : shared) {
        const auto& uses = owners.at(key);
        const auto a = owner.at(uses[0].first), b = owner.at(uses[1].first);
        if (a == b || (!records[a].manualOutline && !records[b].manualOutline)) continue;
        const auto& edge = std::get<2>(key);
        if (rims[a].count(edge) && rims[b].count(edge)) continue;
        const auto& first = edgeAt(parts, uses[0]);
        const auto& second = edgeAt(parts, uses[1]);
        const bool matching = std::any_of(rims[a].begin(), rims[a].end(), [&](const auto& left) {
            const auto right = rims[b].find(left.first);
            return right != rims[b].end() && containsSpanRun(left.second, first)
                && containsSpanRun(right->second, second) && geometry.match(left.second, right->second, weldSeam, progress);
        });
        if (!matching) {
            if (geometry.budgetExhausted()) {
                throw std::invalid_argument("Could not verify the shared rim within the NURBS work budget. Review a smaller selection.");
            }
            throw std::invalid_argument("Merge leaves a partial shared edge. Adjust the selected merge edges.");
        }
    }
}

}
