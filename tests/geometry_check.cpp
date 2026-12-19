#include "geometry.hpp"
#include "solver.hpp"

#include <cassert>
#include <cmath>
#include <iostream>

namespace {

void checkRationalCurves()
{
    rev::Geometry geometry;
    const auto w = std::sqrt(0.5);
    const rev::Curve quarter{{{1, 0, 0, 1}, {w, w, 0, w}, {0, 1, 0, 1}}};
    const auto [left, right] = rev::splitSpan(quarter.front(), 0.5);
    assert(geometry.match(quarter, rev::Curve{left, right}, 1e-8));
    assert(!geometry.match(quarter, rev::Curve{{{1, 0, 0, 1}, {0, 1, 0, 1}}}, 1e-4));
    const auto nearest = geometry.nearest({1, 1, 0}, quarter);
    assert(std::abs(nearest.t - 0.5) < 1e-10);
    assert(std::abs(nearest.gap - (std::sqrt(2.0) - 1)) < 1e-10);

    const auto spans = rev::bezierSpans({{0, 0, 0, 1}, {1, 0, 0, 1}, {2, 0, 0, 1}, {3, 0, 0, 1}},
                                         {0, 0, 0, 0.5, 1, 1, 1}, 2);
    assert(spans.size() == 2);
    assert(spans[0].back().x == 1.5 && spans[1].front().x == 1.5);
}

std::vector<rev::Surface> squareGrid()
{
    std::vector<rev::Surface> surfaces;
    for (const double y : {0.0, 1.0}) {
        for (const double x : {0.0, 1.0}) {
            rev::Surface surface;
            surface.name = "SubdivFace";
            surface.degreeU = surface.degreeV = 1;
            surface.knotsU = surface.knotsV = {0, 0, 1, 1};
            surface.cvs = {{{x, y, 0, 1}, {x + 1, y, 0, 1}}, {{x, y + 1, 0, 1}, {x + 1, y + 1, 0, 1}}};
            surfaces.push_back(std::move(surface));
        }
    }
    return surfaces;
}

void checkGridRecovery()
{
    rev::Geometry geometry;
    auto recovery = rev::makeRecords(squareGrid(), true, geometry);
    assert(recovery.records.size() == 4);
    assert(recovery.positions.size() == 9);
    assert(recovery.skipped.empty());

    const std::set<rev::Seam> seams{{{0, 1}, {1, 3}}, {{0, 2}, {2, 0}}, {{1, 2}, {3, 0}}, {{2, 1}, {3, 3}}};
    auto incomplete = seams;
    incomplete.erase(incomplete.begin());
    assert(rev::mergeGrids(recovery.records, geometry, {}, &incomplete).empty());
    const auto merged = rev::mergeGrids(recovery.records, geometry, {}, &seams);
    assert(merged.size() == 1 && merged[0].parts.size() == 4);
    assert(merged[0].edges[0].size() == 2 && merged[0].edges[1].size() == 2);

    const auto faces = rev::fanFaces(merged, geometry);
    const auto regions = rev::recoverableRegions(faces, recovery.skipped, geometry);
    assert(regions.size() == 1 && regions[0].size() == 1);
    assert(recovery.skipped.empty());
    const auto [local, positions] = rev::regionGeometry(regions[0], recovery.positions);
    const auto fit = rev::fitPositions(local, positions, 0.0025, rev::detectCreases(local), {}, geometry);
    assert(fit.positions.size() == 4);
    assert(fit.midpointErrorMm.has_value());
}

}

int main()
{
    checkRationalCurves();
    checkGridRecovery();
    std::cout << "Rational curves, knot insertion, welded grid, manual merge, and cage fitting passed.\n";
}
