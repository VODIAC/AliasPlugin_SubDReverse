#pragma once

#include "solver.hpp"

#include <tuple>

namespace rev {

using ReviewSide = std::pair<std::size_t, std::size_t>;
using ReviewEdge = std::tuple<int, std::string, EdgeKey>;

struct ReviewSelection {
    std::set<ReviewEdge> edges;
    std::set<std::size_t> poles;
    bool operator==(const ReviewSelection& other) const { return edges == other.edges && poles == other.poles; }
};

enum class ReviewOperation { Add, Remove, Toggle };

class Review {
public:
    explicit Review(const std::vector<Surface>& surfaces, const Progress& progress = {});

    Geometry geometry;
    Records automatic;
    std::vector<Face> autoFaces;
    std::vector<Record> parts;
    std::map<int, std::size_t> bySource;
    std::map<ReviewEdge, std::vector<ReviewSide>> owners;
    std::map<ReviewSide, ReviewEdge> edgeKeys;
    std::set<ReviewEdge> shared;

    const ReviewSelection& selection() const { return selection_; }
    const ReviewSelection& defaults() const { return defaults_; }
    bool usesDefaults() const { return selection_ == defaults_; }
    void reset();
    void clear();
    void restoreSelection(const ReviewSelection& selection);
    std::vector<std::set<std::size_t>> poleGroups(const std::set<std::size_t>& hits) const;
    bool ambiguousPoles(const std::set<std::size_t>& hits) const;
    void editEdges(const std::set<ReviewEdge>& hits, ReviewOperation operation);
    void editPoles(const std::set<std::size_t>& hits, ReviewOperation operation);
    const std::vector<Record>& resolve(const Progress& progress = {});

private:
    ReviewSelection selection_, defaults_;
    std::map<std::set<std::size_t>, std::size_t> groups_;
    std::optional<std::vector<Record>> prepared_;

    void validateManualRims(const std::vector<Record>& records, const Progress& progress);
};

}
