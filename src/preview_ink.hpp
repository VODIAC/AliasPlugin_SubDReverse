#pragma once

#include "geometry.hpp"

#include <AlColor.h>
#include <Windows.h>

#include <memory>

namespace rev {

struct Highlight {
    Span span;
    std::set<std::size_t> owners;
    bool pole;
};

struct PreviewTriangle {
    std::array<Vec3, 3> points;
    std::size_t owner;
};

std::vector<PreviewTriangle> samplePreviewSurface(const Surface& surface, std::size_t owner);

class PreviewInk {
public:
    PreviewInk();
    ~PreviewInk();
    void setGeometry(std::vector<Highlight> highlights, const std::vector<PreviewTriangle>& occluders);
    void setStyle(AlColor edge, AlColor pole, double width, bool hidden);
    void hide();
    void draw(HWND owner);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
