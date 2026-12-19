#include "preview_ink.hpp"

#include <AlUniverse.h>
#include <AlWindow.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>

namespace rev {
namespace {

struct Projector {
    Vec3 origin, depthAxis, screenX, screenY;
    double slopeX, slopeY, bias, unit;
    int width, height;

    Projector(const std::array<Vec3, 6>& rays, int w, int h) : origin(rays[0]), width(w - 1), height(h - 1)
    {
        const auto u = rays[2] - origin;
        const auto v = rays[4] - origin;
        const auto d = rays[1] - origin;
        const auto n = cross(u, v);
        const auto scale = dot(n, d);
        const auto uu = dot(u, u), uv = dot(u, v), vv = dot(v, v);
        const auto determinant = uu * vv - uv * uv;
        if (!(std::abs(scale) > 1e-24) || !(determinant > 1e-24))
            throw std::runtime_error("Alias viewport projection is degenerate");
        depthAxis = n / scale;
        const auto bx = (u * vv - v * uv) / determinant;
        const auto by = (v * uu - u * uv) / determinant;
        slopeX = dot(bx, rays[3] - rays[1]) - 1.;
        slopeY = dot(by, rays[5] - rays[1]) - 1.;
        screenX = bx - depthAxis * dot(bx, d);
        screenY = by - depthAxis * dot(by, d);
        unit = norm(u) / width;
        bias = norm(depthAxis) * unit * .35;
    }
    double depth(Vec3 p) const { return dot(depthAxis, p - origin); }
    Vec3 project(Vec3 p) const
    {
        const auto value = p - origin;
        const auto t = depth(p);
        const auto w = 1. + slopeX * t, h = 1. + slopeY * t;
        return {width * dot(screenX, value) / w, height * (1. - dot(screenY, value) / h), t / w};
    }
};

Span sampleRow(const Span& row, const std::vector<double>& knots, int degree)
{
    const auto spans = bezierSpans(row, knots, degree);
    Span result{spans.front().front()};
    const int steps = degree == 1 ? 1 : spans.size() == 1 ? 3 : 2;
    for (const auto& span : spans) {
        for (int j = 1; j < steps; ++j)
            result.push_back(splitSpan(span, static_cast<double>(j) / steps).first.back());
        result.push_back(span.back());
    }
    return result;
}

using Interval = std::pair<double, double>;

bool clipInterval(Interval& interval, double a, double b)
{
    if (a < 0) {
        if (b <= 0)
            return false;
        interval.first = std::max(interval.first, a / (a - b));
    } else if (b < 0) {
        interval.second = std::min(interval.second, a / (a - b));
    }
    return interval.first < interval.second;
}

std::optional<Interval> hiddenInterval(Vec3 p, Vec3 q, const std::array<Vec3, 3>& triangle, double bias)
{
    const auto a = triangle[0], b = triangle[1] - a, c = triangle[2] - a;
    const auto determinant = b.x * c.y - b.y * c.x;
    if (std::abs(determinant) < 1e-8)
        return {};
    const auto barycentric = [&](Vec3 r) {
        r -= a;
        return Vec3{(r.x * c.y - r.y * c.x) / determinant,
                    (b.x * r.y - b.y * r.x) / determinant, r.z};
    };
    const auto first = barycentric(p), second = barycentric(q);
    const auto gap = [&](Vec3 r) { return r.z - r.x * b.z - r.y * c.z - bias; };
    const auto ap = gap(first), bp = gap(second);
    Interval interval{0., 1.};
    if ((ap <= 0 && bp <= 0) || !clipInterval(interval, ap, bp) ||
        !clipInterval(interval, first.x, second.x) || !clipInterval(interval, first.y, second.y) ||
        !clipInterval(interval, 1. - first.x - first.y, 1. - second.x - second.y))
        return {};
    return interval;
}

std::vector<Vec3> clipPolygon(std::vector<Vec3> polygon, const Projector& view)
{
    for (const auto sign : {1., -1.}) {
        if (polygon.empty())
            break;
        const double limit = sign > 0 ? 1e-10 : 1. - 1e-10;
        std::vector<Vec3> result;
        auto previous = polygon.back();
        auto a = (view.depth(previous) - limit) * sign;
        for (const auto point : polygon) {
            const auto b = (view.depth(point) - limit) * sign;
            if ((a < 0) != (b < 0))
                result.push_back(previous + (point - previous) * (a / (a - b)));
            if (b >= 0)
                result.push_back(point);
            previous = point;
            a = b;
        }
        polygon = std::move(result);
    }
    return polygon;
}

struct Box {
    double left, top, right, bottom, depth;
};

template<std::size_t Size>
Box boxOf(const std::array<Vec3, Size>& points)
{
    Box box{points[0].x, points[0].y, points[0].x, points[0].y, points[0].z};
    for (const auto p : points) {
        box.left = std::min(box.left, p.x);
        box.top = std::min(box.top, p.y);
        box.right = std::max(box.right, p.x);
        box.bottom = std::max(box.bottom, p.y);
        box.depth = std::min(box.depth, p.z);
    }
    return box;
}

class DepthIndex {
public:
    DepthIndex(const std::vector<PreviewTriangle>& source, const Projector& view)
        : columns_(view.width / tileSize + 1), rows_(view.height / tileSize + 1),
          tiles_(static_cast<std::size_t>(columns_) * rows_)
    {
        for (const auto& item : source) {
            auto polygon = clipPolygon({item.points.begin(), item.points.end()}, view);
            for (auto& point : polygon)
                point = view.project(point);
            for (std::size_t i = 1; i + 1 < polygon.size(); ++i) {
                const std::array<Vec3, 3> points{polygon[0], polygon[i], polygon[i + 1]};
                const auto box = boxOf(points);
                const auto index = triangles_.size();
                triangles_.push_back({points, box, item.owner});
                eachTile(box, [&](auto tile) { tiles_[tile].push_back(index); });
            }
        }
        touched_.resize(triangles_.size());
    }
    template<class Callback>
    void visible(Vec3 p, Vec3 q, const std::set<std::size_t>& owners, double bias, Callback draw)
    {
        auto box = boxOf(std::array<Vec3, 2>{p, q});
        const auto farDepth = std::max(p.z, q.z) - bias;
        std::vector<Interval> hidden;
        ++sequence_;
        eachTile(box, [&](auto tile) {
            for (const auto id : tiles_[tile]) {
                if (touched_[id] == sequence_)
                    continue;
                touched_[id] = sequence_;
                const auto& triangle = triangles_[id];
                const auto& b = triangle.box;
                if (owners.count(triangle.owner) || b.depth >= farDepth || b.left > box.right ||
                    b.right < box.left || b.top > box.bottom || b.bottom < box.top)
                    continue;
                if (const auto interval = hiddenInterval(p, q, triangle.points, bias))
                    hidden.push_back(*interval);
            }
        });
        std::sort(hidden.begin(), hidden.end());
        const auto delta = q - p;
        double begin = 0.;
        for (const auto& [start, end] : hidden) {
            if (start > begin + 1e-7)
                draw(p + delta * begin, p + delta * start);
            begin = std::max(begin, end);
        }
        if (begin < 1. - 1e-7)
            draw(p + delta * begin, q);
    }

private:
    template<class Callback>
    void eachTile(const Box& box, Callback visit)
    {
        const auto cell = [](double value) {
            return static_cast<int>(std::clamp(std::floor(value / tileSize), -1e6, 1e6));
        };
        for (int y = std::max(0, cell(box.top)); y <= std::min(rows_ - 1, cell(box.bottom)); ++y) {
            for (int x = std::max(0, cell(box.left)); x <= std::min(columns_ - 1, cell(box.right)); ++x)
                visit(static_cast<std::size_t>(y) * columns_ + x);
        }
    }
    static constexpr int tileSize = 64;
    struct Triangle {
        std::array<Vec3, 3> points;
        Box box;
        std::size_t owner;
    };
    int columns_, rows_;
    std::vector<std::vector<std::size_t>> tiles_;
    std::vector<Triangle> triangles_;
    std::vector<std::size_t> touched_;
    std::size_t sequence_ = 0;
};

void flatten(const Span& span, double tolerance, std::vector<Vec3>& path, int depth = 0)
{
    const auto a = xyz(span.front()), b = xyz(span.back());
    const auto ab = b - a;
    const auto length = std::max(1e-30, dot(ab, ab));
    if (depth < 10) {
        for (std::size_t i = 1; i + 1 < span.size(); ++i) {
            const auto delta = xyz(span[i]) - a;
            const auto t = std::clamp(dot(delta, ab) / length, 0., 1.);
            if (distance(delta, ab * t) > tolerance) {
                const auto halves = splitSpan(span, .5);
                flatten(halves.first, tolerance, path, depth + 1);
                flatten(halves.second, tolerance, path, depth + 1);
                return;
            }
        }
    }
    path.push_back(b);
}

Gdiplus::Color strokeColor(AlColor color)
{
    const auto component = [](double value) {
        return static_cast<BYTE>(std::clamp(value, 0., 1.) * 255. + .5);
    };
    return Gdiplus::Color(component(color.a), component(color.r), component(color.g), component(color.b));
}

}

std::vector<PreviewTriangle> samplePreviewSurface(const Surface& surface, std::size_t owner)
{
    if (surface.cvs.empty())
        return {};
    std::vector<Span> rows, columns;
    for (const auto& row : surface.cvs)
        rows.push_back(sampleRow(row, surface.knotsU, surface.degreeU));
    for (std::size_t u = 0; u < rows.front().size(); ++u) {
        Span column;
        for (const auto& row : rows)
            column.push_back(row[u]);
        columns.push_back(sampleRow(column, surface.knotsV, surface.degreeV));
    }
    std::vector<PreviewTriangle> result;
    for (std::size_t u = 1; u < columns.size(); ++u) {
        for (std::size_t v = 1; v < columns[u].size(); ++v) {
            const auto a = xyz(columns[u - 1][v - 1]), b = xyz(columns[u - 1][v]);
            const auto c = xyz(columns[u][v]), d = xyz(columns[u][v - 1]);
            result.push_back({{a, b, c}, owner});
            result.push_back({{a, c, d}, owner});
        }
    }
    return result;
}

struct PreviewInk::Impl {
    HWND window = nullptr;
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ old = nullptr;
    BYTE* bits = nullptr;
    ULONG_PTR gdi = 0;
    int width = 0, height = 0;
    bool dirty = true, hidden = false, drawing = false;
    POINT lastOrigin{};
    AlColor edge{}, pole{};
    double stroke = 2.;
    std::array<Vec3, 6> lastRays{};
    std::vector<Highlight> highlights;
    const std::vector<PreviewTriangle>* occluders = nullptr;

    ~Impl()
    {
        if (window)
            DestroyWindow(window);
        releaseBuffer();
        if (gdi)
            Gdiplus::GdiplusShutdown(gdi);
    }

    void releaseBuffer()
    {
        if (old)
            SelectObject(dc, old);
        if (bitmap)
            DeleteObject(bitmap);
        if (dc)
            DeleteDC(dc);
        dc = nullptr;
        bitmap = nullptr;
        old = nullptr;
        bits = nullptr;
        width = height = 0;
    }

    void surface(HWND owner, int w, int h)
    {
        if (!gdi) {
            Gdiplus::GdiplusStartupInput input;
            if (Gdiplus::GdiplusStartup(&gdi, &input, nullptr) != Gdiplus::Ok)
                throw std::runtime_error("Could not initialize preview drawing");
        }
        if (!window) {
            window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                     L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, owner, nullptr, nullptr, nullptr);
            if (!window)
                throw std::runtime_error("Could not create the Alias preview overlay");
        }
        if (bits && width == w && height == h)
            return;
        releaseBuffer();
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = w;
        info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        dc = CreateCompatibleDC(nullptr);
        void* pixels = nullptr;
        if (dc)
            bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (bitmap)
            old = SelectObject(dc, bitmap);
        if (!pixels || !old) {
            releaseBuffer();
            throw std::runtime_error("Could not allocate the Alias preview overlay");
        }
        bits = static_cast<BYTE*>(pixels);
        width = w;
        height = h;
    }
};

PreviewInk::PreviewInk() : impl_(std::make_unique<Impl>()) {}
PreviewInk::~PreviewInk() = default;

void PreviewInk::setGeometry(std::vector<Highlight> highlights, const std::vector<PreviewTriangle>& occluders)
{
    impl_->highlights = std::move(highlights);
    impl_->occluders = &occluders;
    impl_->dirty = true;
}

void PreviewInk::setStyle(AlColor edge, AlColor pole, double width, bool hidden)
{
    impl_->edge = edge;
    impl_->pole = pole;
    impl_->stroke = width;
    impl_->hidden = hidden;
    impl_->dirty = true;
}

void PreviewInk::hide()
{
    if (impl_->window)
        ShowWindow(impl_->window, SW_HIDE);
}

void PreviewInk::draw(HWND owner)
{
    auto& impl = *impl_;
    if (impl.drawing)
        return;
    struct Drawing {
        bool& active;
        explicit Drawing(bool& flag) : active(flag) { active = true; }
        ~Drawing() { active = false; }
    } scope(impl.drawing);
    RECT rect{};
    std::unique_ptr<AlWindow> view(AlUniverse::currentWindow());
    Screencoord w = 0, h = 0;
    if (!owner || impl.highlights.empty() || impl.stroke <= 0. || !view ||
        !GetClientRect(owner, &rect) || IsIconic(owner) || !IsWindowVisible(owner) ||
        view->resolution(w, h) != sSuccess || w != rect.right || rect.bottom - h < 0 ||
        rect.bottom - h > 320 || h < rect.bottom * .65 || w < 64 || h < 64 ||
        static_cast<double>(w) * h > 20'000'000) {
        hide();
        return;
    }
    POINT origin{0, rect.bottom - h};
    ClientToScreen(owner, &origin);
    std::array<Vec3, 6> rays;
    const std::array<std::array<Screencoord, 2>, 3> corners{{
        {0, 0}, {static_cast<Screencoord>(w - 1), 0}, {0, static_cast<Screencoord>(h - 1)}
    }};
    for (std::size_t i = 0; i < corners.size(); ++i) {
        auto& nearPoint = rays[2 * i];
        auto& farPoint = rays[2 * i + 1];
        if (view->mapToWorldSpace(corners[i][0], corners[i][1], nearPoint.x, nearPoint.y, nearPoint.z,
                                  farPoint.x, farPoint.y, farPoint.z) != sSuccess) {
            hide();
            return;
        }
    }
    const auto samePoint = [](Vec3 a, Vec3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
    if (!impl.dirty && impl.width == w && impl.height == h && impl.lastOrigin.x == origin.x &&
        impl.lastOrigin.y == origin.y && std::equal(rays.begin(), rays.end(), impl.lastRays.begin(), samePoint) &&
        impl.window && IsWindowVisible(impl.window))
        return;

    const Projector camera(rays, w, h);
    impl.surface(owner, w, h);
    std::memset(impl.bits, 0, static_cast<std::size_t>(w) * h * 4);
    std::optional<DepthIndex> index;
    if (!impl.hidden && impl.occluders)
        index.emplace(*impl.occluders, camera);
    {
        Gdiplus::Bitmap image(w, h, w * 4, PixelFormat32bppPARGB, impl.bits);
        Gdiplus::Graphics graphics(&image);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::Pen edge(strokeColor(impl.edge), static_cast<Gdiplus::REAL>(impl.stroke));
        Gdiplus::Pen pole(strokeColor(impl.pole), static_cast<Gdiplus::REAL>(impl.stroke));
        for (const auto& highlight : impl.highlights) {
            if (highlight.span.empty())
                continue;
            const auto& span = highlight.span;
            auto* pen = highlight.pole ? &pole : &edge;
            std::vector<Vec3> path{xyz(span.front())};
            const auto depth = std::clamp(camera.depth(path.front()), 0., 1.);
            flatten(span, camera.unit * std::max(.001, 1. + camera.slopeX * depth) * .15, path);
            const auto stroke = [&](Vec3 a, Vec3 b) {
                graphics.DrawLine(pen, static_cast<Gdiplus::REAL>(a.x), static_cast<Gdiplus::REAL>(a.y),
                                  static_cast<Gdiplus::REAL>(b.x), static_cast<Gdiplus::REAL>(b.y));
            };
            for (std::size_t i = 1; i < path.size(); ++i) {
                const auto a = path[i - 1], b = path[i];
                const auto da = camera.depth(a), db = camera.depth(b);
                Interval interval{0., 1.};
                if (!clipInterval(interval, da - 1e-10, db - 1e-10) ||
                    !clipInterval(interval, 1. - da - 1e-10, 1. - db - 1e-10))
                    continue;
                const auto p = camera.project(a + (b - a) * interval.first);
                const auto q = camera.project(a + (b - a) * interval.second);
                if (index) {
                    const auto bias = camera.bias * (1. - camera.slopeX * std::max(p.z, q.z));
                    index->visible(p, q, highlight.owners, bias, stroke);
                } else {
                    stroke(p, q);
                }
            }
        }
    }
    SIZE size{w, h};
    POINT source{};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (!UpdateLayeredWindow(impl.window, nullptr, &origin, &size, impl.dc, &source, 0,
                              &blend, ULW_ALPHA))
        throw std::runtime_error("Could not present the Alias preview overlay");
    const auto above = GetWindow(owner, GW_HWNDPREV);
    if (above != impl.window)
        SetWindowPos(impl.window, above, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER);
    ShowWindow(impl.window, SW_SHOWNOACTIVATE);
    impl.dirty = false;
    impl.lastOrigin = origin;
    impl.lastRays = rays;
}

}
