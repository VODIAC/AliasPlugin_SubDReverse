#include "geometry.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace rev {

bool Vec4::operator<(const Vec4& p) const { return std::tie(x, y, z, w) < std::tie(p.x, p.y, p.z, p.w); }
Vec3& operator+=(Vec3& a, Vec3 b) { a.x += b.x; a.y += b.y; a.z += b.z; return a; }
Vec3& operator-=(Vec3& a, Vec3 b) { a.x -= b.x; a.y -= b.y; a.z -= b.z; return a; }
Vec3 operator+(Vec3 a, Vec3 b) { return a += b; }
Vec3 operator-(Vec3 a, Vec3 b) { return a -= b; }
Vec3 operator*(Vec3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 operator*(double s, Vec3 a) { return a * s; }
Vec3 operator/(Vec3 a, double s) { return a * (1 / s); }
double dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double norm(Vec3 a) { return std::hypot(a.x, a.y, a.z); }
double distance(Vec3 a, Vec3 b) { return norm(a - b); }
Vec3 xyz(Vec4 p) { return {p.x / p.w, p.y / p.w, p.z / p.w}; }
EdgeKey edgeKey(Vertex a, Vertex b) { return {std::min(a, b), std::max(a, b)}; }
void tick(const Progress& progress) { if (progress) progress(); }
Vec3 start(const Curve& curve) { return xyz(curve.front().front()); }
Vec3 end(const Curve& curve) { return xyz(curve.back().back()); }

Curve reverse(Curve curve)
{
    std::reverse(curve.begin(), curve.end());
    for (auto& span : curve) std::reverse(span.begin(), span.end());
    return curve;
}

Curve concatenate(Curve a, const Curve& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

bool containsSpanRun(const Curve& curve, const Curve& part)
{
    const auto reversed = reverse(part);
    return std::search(curve.begin(), curve.end(), part.begin(), part.end()) != curve.end()
        || std::search(curve.begin(), curve.end(), reversed.begin(), reversed.end()) != curve.end();
}

double localSeamLimit(const Curve& a, const Curve& b)
{
    return std::clamp(.01 * std::min(distance(start(a), end(a)), distance(start(b), end(b))),
                      1e-7, weldSeam);
}

namespace {

Vec4 blend(Vec4 a, Vec4 b, double t)
{
    const auto s = 1 - t;
    return {s * a.x + t * b.x, s * a.y + t * b.y, s * a.z + t * b.z, s * a.w + t * b.w};
}

template <class T, class Mix>
std::pair<std::vector<T>, std::vector<T>> split(std::vector<T> values, double t, Mix mix)
{
    std::vector<T> left{values.front()}, right{values.back()};
    while (values.size() > 1) {
        for (std::size_t i = 1; i < values.size(); ++i) values[i - 1] = mix(values[i - 1], values[i], t);
        values.pop_back();
        left.push_back(values.front());
        right.push_back(values.back());
    }
    std::reverse(right.begin(), right.end());
    return {std::move(left), std::move(right)};
}

}

std::pair<Span, Span> splitSpan(Span span, double t)
{
    return split(std::move(span), t, blend);
}

Vec3 evaluate(const Span& span, double t)
{
    return xyz(splitSpan(span, t).first.back());
}

Curve bezierSpans(Span points, std::vector<double> knots, int degree)
{
    const auto count = points.size();
    if (degree < 1 || static_cast<std::size_t>(degree) >= count)
        throw std::invalid_argument("Invalid NURBS boundary degree");
    const auto d = static_cast<std::size_t>(degree);
    const auto expected = count + d + 1;
    if (!knots.empty() && knots.size() == expected - 2) {
        const auto first = knots.front(), last = knots.back();
        knots.insert(knots.begin(), first);
        knots.push_back(last);
    }
    if (knots.size() != expected || !std::is_sorted(knots.begin(), knots.end())
        || !std::all_of(knots.begin(), knots.end(), [](double k) { return std::isfinite(k); })
        || knots[d] >= knots[count])
        throw std::invalid_argument("Invalid NURBS knot vector");
    if (knots.front() != knots[d] || knots.back() != knots[count])
        throw std::invalid_argument("Only clamped NURBS patch boundaries are supported");
    std::map<double, std::size_t> interior;
    for (std::size_t i = d + 1; i < count; ++i) ++interior[knots[i]];
    for (const auto& [u, multiplicity] : interior) {
        if (multiplicity > d || u <= knots.front() || u >= knots.back())
            throw std::invalid_argument("Invalid NURBS boundary multiplicity");
        for (auto s = multiplicity; s < d; ++s) {
            auto span = static_cast<std::size_t>(std::lower_bound(knots.begin(), knots.end(), u) - knots.begin()) + s - 1;
            Span inserted;
            for (auto i = span - d + 1; i <= span - s; ++i) {
                const auto t = (u - knots[i]) / (knots[i + d] - knots[i]);
                inserted.push_back(blend(points[i - 1], points[i], t));
            }
            points.erase(points.begin() + span - d + 1, points.begin() + span - s);
            points.insert(points.begin() + span - d + 1, inserted.begin(), inserted.end());
            knots.insert(knots.begin() + span + 1, u);
        }
    }
    Curve out;
    for (std::size_t i = 0; i + d < points.size(); i += d)
        out.emplace_back(points.begin() + i, points.begin() + i + d + 1);
    return out;
}

namespace {

class Budget {
public:
    Budget(long& shared, const Progress& progress) : shared_(shared), progress_(progress) {}

    void step(std::size_t cost = 1)
    {
        const auto old = local_;
        local_ -= static_cast<long>(cost);
        shared_ -= static_cast<long>(cost);
        if (local_ < 0 || shared_ < 0)
            throw CurveBudgetExceeded("NURBS curve comparison exceeded its work budget");
        if (old / 128 != local_ / 128) tick(progress_);
    }

private:
    long local_ = 65536;
    long& shared_;
    const Progress& progress_;
};

using Coefficients = std::vector<double>;

Coefficients binomial(std::size_t degree)
{
    Coefficients result(degree + 1, 1.0);
    for (std::size_t i = 1; i < degree; ++i)
        result[i] = result[i - 1] * static_cast<double>(degree - i + 1) / static_cast<double>(i);
    return result;
}

Coefficients product(const Coefficients& a, const Coefficients& b)
{
    const auto m = binomial(a.size() - 1), n = binomial(b.size() - 1);
    const auto denominator = binomial(a.size() + b.size() - 2);
    Coefficients result(denominator.size());
    for (std::size_t i = 0; i < a.size(); ++i)
        for (std::size_t j = 0; j < b.size(); ++j)
            result[i + j] += a[i] * b[j] * m[i] * n[j] / denominator[i + j];
    return result;
}

Coefficients differences(const Coefficients& a)
{
    Coefficients result;
    for (std::size_t i = 1; i < a.size(); ++i) result.push_back(a[i] - a[i - 1]);
    return result;
}

double bernsteinValue(const Coefficients& row, double t, const Coefficients& weights)
{
    const bool mirrored = t > .5;
    if (mirrored) t = 1 - t;
    const auto ratio = t / (1 - t);
    double value = 0;
    for (std::size_t i = 0; i < row.size(); ++i)
        value = value * ratio + row[mirrored ? i : row.size() - i - 1] * weights[i];
    return value;
}

Coefficients stationaryRoots(const Coefficients& coefficients, Budget& budget)
{
    struct Interval { Coefficients values; double lo, hi; };
    std::vector<Interval> pending{{coefficients, 0.0, 1.0}};
    Coefficients roots;
    constexpr double precision = 2e-14;
    const auto weights = binomial(coefficients.size() - 1);
    while (!pending.empty()) {
        auto [row, lo, hi] = std::move(pending.back());
        pending.pop_back();
        budget.step(std::max<std::size_t>(1, row.size() / 8));
        int lastSign = 0, changes = 0;
        for (const auto value : row) {
            if (!value) continue;
            const auto sign = value > 0 ? 1 : -1;
            if (lastSign != 0 && lastSign != sign) ++changes;
            lastSign = sign;
        }
        if (changes == 0) continue;
        const auto mid = (lo + hi) * .5;
        if (hi - lo <= precision) {
            roots.push_back(mid);
            continue;
        }
        if (changes == 1 && row.front() && row.back() && (row.front() > 0) != (row.back() > 0)) {
            double a = 0, b = 1;
            while ((b - a) * (hi - lo) > precision) {
                budget.step();
                const auto t = (a + b) * .5;
                const auto value = bernsteinValue(row, t, weights);
                if (!value) { a = b = t; break; }
                if ((value > 0) == (row.front() > 0)) a = t;
                else b = t;
            }
            roots.push_back(lo + (hi - lo) * (a + b) * .5);
            continue;
        }
        auto [left, right] = split(std::move(row), .5, [](double a, double b, double) { return (a + b) * .5; });
        if (!left.back()) roots.push_back(mid);
        pending.push_back({std::move(left), lo, mid});
        pending.push_back({std::move(right), mid, hi});
    }
    return roots;
}

Nearest nearestPoint(Vec3 point, const Curve& curve, Budget& budget)
{
    Nearest best{std::numeric_limits<double>::infinity(), 0, 0.0};
    auto test = [&](Vec3 value, std::size_t index, double t) {
        const auto gap = distance(value, point);
        if (std::tie(gap, index, t) < std::tie(best.gap, best.index, best.t)) best = {gap, index, t};
    };
    for (std::size_t i = 0; i < curve.size(); ++i) {
        const auto& span = curve[i];
        budget.step(span.size() * span.size());
        auto lower = xyz(span.front()), upper = lower;
        Coefficients weights;
        for (const auto cv : span) {
            const auto p = xyz(cv);
            for (std::size_t k = 0; k < 3; ++k) {
                lower[k] = std::min(lower[k], p[k]);
                upper[k] = std::max(upper[k], p[k]);
            }
            weights.push_back(cv.w);
        }
        Vec3 boundsGap;
        for (std::size_t k = 0; k < 3; ++k)
            boundsGap[k] = std::max({lower[k] - point[k], 0.0, point[k] - upper[k]});
        if (norm(boundsGap) > best.gap) continue;
        test(xyz(span.front()), i, 0.0);
        test(xyz(span.back()), i, 1.0);
        const auto dw = differences(weights);
        const bool rational = std::any_of(dw.begin(), dw.end(), [](double w) { return w != 0; });
        Coefficients sum;
        for (std::size_t k = 0; k < 3; ++k) {
            Coefficients d;
            for (const auto p : span) d.push_back(p[k] - point[k] * p.w);
            auto tangent = differences(d);
            if (rational) {
                tangent = product(tangent, weights);
                const auto other = product(d, dw);
                for (std::size_t j = 0; j < tangent.size(); ++j) tangent[j] -= other[j];
            }
            const auto term = product(d, tangent);
            sum.resize(term.size());
            for (std::size_t j = 0; j < term.size(); ++j) sum[j] += term[j];
        }
        for (const auto t : stationaryRoots(sum, budget)) test(evaluate(span, t), i, t);
    }
    return best;
}

bool boundedGap(const Span& a, const Span& b, double limit)
{
    if (a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
                                          [](Vec4 p, Vec4 q) { return p.w == q.w; }))
        return std::equal(a.begin(), a.end(), b.begin(),
                          [&](Vec4 p, Vec4 q) { return distance(xyz(p), xyz(q)) <= limit; });
    const auto m = a.size() - 1, n = b.size() - 1;
    const auto ma = binomial(m), nb = binomial(n);
    for (std::size_t k = 0; k <= m + n; ++k) {
        Vec3 gap;
        double weight = 0;
        for (std::size_t i = k > n ? k - n : 0; i <= std::min(k, m); ++i) {
            const auto p = a[i], q = b[k - i];
            const auto c = ma[i] * nb[k - i];
            gap += c * Vec3{p.x * q.w - q.x * p.w, p.y * q.w - q.y * p.w, p.z * q.w - q.z * p.w};
            weight += c * p.w * q.w;
        }
        if (!std::isfinite(weight) || norm(gap) > limit * weight) return false;
    }
    return true;
}

std::pair<Curve, Curve> splitCurve(const Curve& curve, std::size_t index, double t)
{
    if (t == 0 && index > 0)
        return {{curve.begin(), curve.begin() + index}, {curve.begin() + index, curve.end()}};
    if (t == 1 && index + 1 < curve.size())
        return {{curve.begin(), curve.begin() + index + 1}, {curve.begin() + index + 1, curve.end()}};
    auto [left, right] = splitSpan(curve[index], t);
    Curve first(curve.begin(), curve.begin() + index), last{std::move(right)};
    first.push_back(std::move(left));
    last.insert(last.end(), curve.begin() + index + 1, curve.end());
    return {std::move(first), std::move(last)};
}

bool edgesAgree(const Curve& first, const Curve& second, double limit, Budget& budget)
{
    struct Job { Curve first, second; int depth; };
    std::vector<Job> pending{{first, second, 0}};
    while (!pending.empty()) {
        auto [a, b, depth] = std::move(pending.back());
        pending.pop_back();
        budget.step(a.size() + b.size());
        if (distance(start(a), start(b)) > limit || distance(rev::end(a), rev::end(b)) > limit) return false;
        if (a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](const Span& x, const Span& y) {
                budget.step(std::max<std::size_t>(1, x.size() * y.size() / 16));
                return boundedGap(x, y, limit);
            })) continue;
        if (depth >= 40) throw CurveBudgetExceeded("NURBS curve comparison exceeded its split depth");
        if (b.size() > a.size()) std::swap(a, b);
        auto [head, tail] = splitCurve(a, a.size() / 2, a.size() > 1 ? 0.0 : .5);
        auto nearest = nearestPoint(rev::end(head), b, budget);
        if (nearest.gap > limit) return false;
        auto [left, right] = splitCurve(b, nearest.index, nearest.t);
        pending.push_back({std::move(head), std::move(left), depth + 1});
        pending.push_back({std::move(tail), std::move(right), depth + 1});
    }
    return true;
}

Vec3 normalAt(const Curve& boundary, const Curve& inner, std::size_t index, double t)
{
    auto [left, right] = splitSpan(boundary[index], t);
    const auto point = xyz(left.back());
    const auto tangent = t < .5 ? xyz(right[1]) - point : point - xyz(left[left.size() - 2]);
    return cross(tangent, evaluate(inner[index], t) - point);
}

}

bool Geometry::match(const Curve& a, const Curve& b, double limit, const Progress& progress)
{
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    auto key = std::make_tuple(a, b, limit);
    const auto ra = reverse(a), rb = reverse(b);
    for (const auto& variant : {key, std::make_tuple(b, a, limit),
                                std::make_tuple(ra, rb, limit), std::make_tuple(rb, ra, limit)}) {
        const auto found = matches_.find(variant);
        if (found != matches_.end()) return found->second;
    }
    bool matched = false;
    Budget budget(remaining_, progress);
    try {
        matched = edgesAgree(a, b, limit, budget);
    } catch (const CurveBudgetExceeded&) {
        exhausted_ = true;
    }
    if (matches_.size() >= 4096) matches_.clear();
    matches_.emplace(std::move(key), matched);
    return matched;
}

bool Geometry::sharedEdge(const Curve& a, const Curve& b, const Progress& progress)
{
    return match(a, b, localSeamLimit(a, b), progress);
}

Nearest Geometry::nearest(Vec3 point, const Curve& curve, const Progress& progress)
{
    Budget budget(remaining_, progress);
    try {
        return nearestPoint(point, curve, budget);
    } catch (const CurveBudgetExceeded&) {
        exhausted_ = true;
        throw;
    }
}

bool Geometry::smoothSeam(const Record& a, std::size_t i, const Record& b, std::size_t j,
                          const Progress& progress)
{
    const auto& first = a.edges[i];
    const auto& second = b.edges[j];
    const auto& innerA = a.innerEdges[i];
    const auto& innerB = b.innerEdges[j];
    if (first.size() != innerA.size() || second.size() != innerB.size()) return false;
    const auto reversed = reverse(second);
    Budget budget(remaining_, progress);
    const auto threshold = std::cos(.5 * std::acos(-1.) / 180.);
    try {
        const bool direct = first == reversed || (first.size() == reversed.size()
            && std::equal(first.begin(), first.end(), reversed.begin(), [&](const Span& x, const Span& y) {
                budget.step(std::max<std::size_t>(1, x.size() * y.size() / 16));
                return boundedGap(x, y, 1e-8);
            }));
        auto check = [&](const Curve& edge, const Curve& inner, const Curve& other, const Curve& adjacent) {
            for (std::size_t k = 0; k < edge.size(); ++k) {
                tick(progress);
                for (const double t : {0., .25, .5, .75, 1.}) {
                    budget.step(std::max<std::size_t>(1, (edge[k].size() + inner[k].size()) / 4));
                    const auto near = direct ? Nearest{0., other.size() - 1 - k, 1 - t}
                                             : nearestPoint(evaluate(edge[k], t), other, budget);
                    const auto n = normalAt(edge, inner, k, t);
                    const auto m = normalAt(other, adjacent, near.index, near.t);
                    if (near.gap > weldSeam || dot(n, m) <= threshold * norm(n) * norm(m)) return false;
                }
            }
            return true;
        };
        return check(first, innerA, second, innerB) && (direct || check(second, innerB, first, innerA));
    } catch (const CurveBudgetExceeded&) {
        exhausted_ = true;
        return false;
    }
}

}
