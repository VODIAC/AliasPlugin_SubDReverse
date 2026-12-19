#include "convert.hpp"
#include "preview_ink.hpp"
#include "review.hpp"

#include <AlCurve.h>
#include <AlCurveNode.h>
#include <AlEditor.h>
#include <AlFunction.h>
#include <AlFunctionHandle.h>
#include <AlGroupNode.h>
#include <AlLayer.h>
#include <AlLiveData.h>
#include <AlMessage.h>
#include <AlPickList.h>
#include <AlToolPickBox.h>
#include <AlUniverse.h>
#include <AlWindow.h>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace {

constexpr auto command = "SubDReverseNative";
constexpr auto quickCommand = "SubDReverseNativeConvert";
constexpr auto title = "SubD Reverse";

AlContinuousFunction tool;
AlFunctionHandle button;
AlMomentaryFunction quickTool;
AlFunctionHandle quickButton;
std::unique_ptr<AlEditor> editor;
bool keepOriginals = true;
bool findCreases = true;
bool busy = false;
constexpr AlColor defaultEdge{1., 204. / 255., 0., 1.};
constexpr AlColor defaultPole{67. / 255., 1., 163. / 255., 1.};
AlColor edgeColor = defaultEdge;
AlColor poleColor = defaultPole;
bool showHiddenLines = false;
double highlightWidth = 2.;
HWND viewportOwner = nullptr;
enum class Mode { Preview, Edge, Pole };
Mode mode = Mode::Preview;

struct Cancelled : std::exception {};

void status(const std::string& text)
{
    AlPrintf(kPrompt, "SubD Reverse: %s", text.c_str());
}

void require(statusCode code, const char* text)
{
    if (code != sSuccess)
        throw std::runtime_error(text);
}

struct Busy {
    Busy() { busy = true; }
    ~Busy() { busy = false; }
};

class ProgressBar {
public:
    explicit ProgressBar(const char* label)
    {
        if (editor)
            visible_ = editor->showProgressBar(label, 1, 100, true) == sSuccess;
    }
    ~ProgressBar()
    {
        if (visible_)
            editor->hideProgressBar();
    }
    void check()
    {
        if (visible_ && editor->progressBarCancelled())
            throw Cancelled{};
    }
    void advance(int value)
    {
        if (visible_) {
            editor->incrementProgressBarValue(value - value_);
            value_ = value;
            check();
        }
    }
private:
    bool visible_ = false;
    int value_ = 0;
};

template<class Callback>
void guarded(Callback callback)
{
    try {
        callback();
    } catch (const Cancelled&) {
        status("Cancelled with Esc.");
    } catch (const std::exception& error) {
        status(error.what());
    } catch (...) {
        status("Unexpected Alias tool error.");
    }
}

struct Marker {
    std::unique_ptr<AlCurveNode> node;
    std::optional<rev::ReviewEdge> edge;

    ~Marker()
    {
        if (node && AlIsValid(node.get()))
            node->deleteObject();
    }
    Marker() = default;
    Marker(Marker&&) noexcept = default;
    Marker& operator=(Marker&&) = delete;
};

class Markers {
public:
    ~Markers()
    {
        clear();
        if (layer_ && AlIsValid(layer_.get()))
            layer_->deleteObject();
    }
    void clear()
    {
        ink_.setGeometry({}, occluders_);
        ink_.hide();
        markers.clear();
    }
    void draw(const rev::Review& review)
    {
        clear();
        const auto& selection = review.selection();
        std::map<rev::ReviewEdge, bool> visible;
        for (const auto part : selection.poles) {
            for (std::size_t side = 0; side < 4; ++side)
                visible[review.edgeKeys.at({part, side})] = true;
        }
        for (const auto& key : selection.edges)
            visible[key] = false;
        std::vector<rev::Highlight> highlights;
        for (const auto& [key, pole] : visible) {
            const auto& candidates = review.owners.at(key);
            const auto [part, side] = candidates.front();
            std::set<std::size_t> owners;
            for (const auto& owner : candidates)
                owners.insert(owner.first);
            for (const auto& span : review.parts[part].edges[side])
                highlights.push_back({span, owners, pole});
        }
        if (mode == Mode::Edge) {
            for (const auto& key : review.shared) {
                const auto [part, side] = review.owners.at(key).front();
                add(review.parts[part].edges[side], key);
            }
        }
        ink_.setGeometry(std::move(highlights), occluders_);
        recolor();
    }
    void sample(const rev::Review& review, const std::vector<rev::Surface>& surfaces)
    {
        occluders_.clear();
        for (const auto& [source, owner] : review.bySource) {
            try {
                const auto triangles = rev::samplePreviewSurface(surfaces.at(source), owner);
                occluders_.insert(occluders_.end(), triangles.begin(), triangles.end());
            } catch (const std::invalid_argument&) {
                // Unsupported display samples do not affect exact conversion.
            }
        }
    }
    void recolor()
    {
        ink_.setStyle(edgeColor, poleColor, highlightWidth, showHiddenLines);
        drawInk();
        AlUniverse::redrawScreen();
    }
    void drawInk()
    {
        try {
            ink_.draw(viewportOwner);
            lastError_.clear();
        } catch (const std::exception& error) {
            ink_.hide();
            if (lastError_ != error.what()) {
                lastError_ = error.what();
                status("Screen highlights unavailable (" + lastError_ + ")");
            }
        }
    }

    std::vector<Marker> markers;

private:
    AlLayer& layer()
    {
        if (!layer_ || !AlIsValid(layer_.get())) {
            auto layer = std::make_unique<AlLayer>();
            require(layer->create("Reverse_Edge_Pick_Preview"), "Could not create a preview layer");
            layer_ = std::move(layer);
            layer_->setVisibleInLayerBar(FALSE);
        }
        return *layer_;
    }
    void add(const rev::Curve& curve, const rev::ReviewEdge& edge)
    {
        for (const auto& span : curve) {
            if (span.size() < 2 || (span.size() == 2 && rev::distance(rev::xyz(span[0]), rev::xyz(span[1])) < 1e-12))
                continue;
            AlCurve geometry;
            const double knots[]{0., 1.};
            std::vector<std::array<double, 4>> points;
            for (const auto& control : span) {
                const auto point = rev::xyz(control);
                points.push_back({point.x, point.y, point.z, control.w});
            }
            require(geometry.create(static_cast<int>(span.size()) - 1, kOpen, 2, knots,
                                    static_cast<int>(span.size()),
                                    reinterpret_cast<const double (*)[4]>(points.data()), nullptr),
                    "Could not create a preview curve");
            auto& marker = markers.emplace_back();
            marker.node = std::make_unique<AlCurveNode>();
            if (marker.node->create(&geometry) != sSuccess) {
                geometry.deleteObject();
                throw std::runtime_error("Could not display a preview curve");
            }
            marker.edge = edge;
            marker.node->setLayer(&layer());
            for (const auto flag : {kDisplayGeomCVs, kDisplayGeomHull, kDisplayGeomEditPoints,
                                    kDisplayGeomKeyPoints})
                geometry.setDisplayMode(flag, FALSE);
        }
    }

    std::unique_ptr<AlLayer> layer_;
    std::vector<rev::PreviewTriangle> occluders_;
    rev::PreviewInk ink_;
    std::string lastError_;
};

struct Preview {
    rev::Selection selection;
    std::unique_ptr<rev::Review> review;
    Markers markers;
};

std::unique_ptr<Preview> preview;

void previewRefresh(AlMessageType)
{
    if (preview && !busy)
        preview->markers.drawInk();
}

void sceneChanging(AlMessageType)
{
    if (!preview)
        return;
    if (busy) {
        preview->markers.clear();
    } else {
        auto old = std::move(preview);
        mode = Mode::Preview;
    }
}

constexpr std::array previewEvents{kMessagePreStore, kMessagePreRetrieve, kMessageStageActive,
                                   kMessageDeleteAll, kMessageQuit};

void hint()
{
    if (!preview) {
        status("Select surfaces or objects. Preview with Space or Update.");
        return;
    }
    const auto& review = *preview->review;
    const char* label = mode == Mode::Edge ? "Merge Edge" : mode == Mode::Pole ? "Pole Face" : "Preview";
    status(std::string(label) + " | " + std::to_string(review.selection().edges.size()) +
           " seams, " + std::to_string(review.selection().poles.size()) +
           " pole patches | Accept or press Space");
}

std::unique_ptr<rev::Review> analyze(const rev::Selection& selection, ProgressBar& bar,
                                     const rev::Progress& progress)
{
    if (selection.nodes.empty())
        throw std::runtime_error("Select one or more NURBS surfaces.");
    bar.advance(15);
    auto review = std::make_unique<rev::Review>(selection.surfaces, progress);
    bar.advance(68);
    return review;
}

void refreshMarkers()
{
    if (!preview)
        return;
    try {
        preview->markers.draw(*preview->review);
    } catch (...) {
        preview->markers.clear();
        AlUniverse::redrawScreen();
        throw;
    }
    hint();
}

void editEdges()
{
    if (!preview || busy)
        return;
    guarded([] {
        if (mode == Mode::Edge)
            preview->review->editEdges(preview->review->selection().edges, rev::ReviewOperation::Remove);
        mode = Mode::Edge;
        refreshMarkers();
    });
}

void editPoles()
{
    if (!preview || busy)
        return;
    guarded([] {
        mode = Mode::Pole;
        refreshMarkers();
    });
}

void undoAll()
{
    if (!preview || busy)
        return;
    guarded([] {
        preview->review->reset();
        refreshMarkers();
    });
}

void update()
{
    if (busy)
        return;
    guarded([] {
        Busy lock;
        ProgressBar bar("SubD Reverse Preview");
        const rev::Progress progress = [&bar] { bar.check(); };
        if (preview) {
            if (!rev::selectionIsValid(preview->selection))
                throw std::runtime_error("The source surfaces changed. Select the surfaces again.");
            const auto selection = preview->review->selection();
            auto fresh = analyze(preview->selection, bar, progress);
            fresh->restoreSelection(selection);
            preview->review = std::move(fresh);
        } else {
            auto pending = std::make_unique<Preview>();
            pending->selection = rev::readSelection(progress);
            pending->review = analyze(pending->selection, bar, progress);
            preview = std::move(pending);
        }
        preview->markers.sample(*preview->review, preview->selection.surfaces);
        bar.advance(100);
        refreshMarkers();
    });
}

void convert(Preview& input, ProgressBar& bar, const rev::Progress& progress, bool keep, bool creases)
{
    if (!rev::selectionIsValid(input.selection))
        throw std::runtime_error("The source surfaces changed. Update the preview.");
    auto& review = *input.review;
    const auto& records = review.resolve(progress);
    const auto faces = review.usesDefaults() ? review.autoFaces
                                           : rev::fanFaces(records, review.geometry, progress);
    auto conversion = rev::fitCages(faces, review.automatic.positions, review.automatic.skipped,
                                    review.geometry, creases, progress);
    bar.advance(93);
    rev::publishConversion(conversion, input.selection, keep, review.geometry.budgetExhausted(), progress);
}

void accept()
{
    if (busy)
        return;
    if (!preview) {
        update();
        return;
    }
    guarded([] {
        Busy lock;
        ProgressBar bar("Rebuilding SubD");
        const rev::Progress progress = [&bar] { bar.check(); };
        preview->markers.clear();
        convert(*preview, bar, progress, keepOriginals, findCreases);
        preview.reset();
        mode = Mode::Preview;
    });
}

void quickConvert()
{
    if (busy)
        return;
    guarded([] {
        Busy lock;
        ProgressBar bar("Rebuilding SubD");
        const rev::Progress progress = [&bar] { bar.check(); };
        Preview input;
        input.selection = rev::readSelection(progress);
        input.review = analyze(input.selection, bar, progress);
        convert(input, bar, progress, true, true);
    });
}

void reset()
{
    if (busy || !editor)
        return;
    editor->setBool("keep_originals", true);
    editor->setBool("detect_creases", true);
    editor->setBool("show_hidden_lines", false);
    editor->setDouble("highlight_width", 2.);
    keepOriginals = true;
    findCreases = true;
    showHiddenLines = false;
    highlightWidth = 2.;
    edgeColor = defaultEdge;
    poleColor = defaultPole;
    if (preview)
        preview->markers.recolor();
}

struct PickScope {
    PickScope() { require(AlPickList::pushPickList(FALSE), "Could not preserve the Alias pick list"); }
    ~PickScope() { AlPickList::popPickList(); }
};

struct PickMask {
    explicit PickMask(int mask)
    {
        require(AlPickList::getPickMask(old), "Could not read the Alias pick mode");
        require(AlPickList::setPickMask(mask), "Could not set the Alias pick mode");
    }
    ~PickMask() { AlPickList::setPickMask(old); }
    int old = 0;
};

enum class PickOperation { Toggle, Add, Remove };

struct Drag {
    Screencoord x, y;
    PickOperation operation;
    AlToolPickBox::PickMask mask;
    std::unique_ptr<AlToolPickBox> box;
};

std::optional<Drag> drag;

std::vector<std::unique_ptr<AlObject>> selectedNodes(bool sourceOnly)
{
    std::vector<std::unique_ptr<AlObject>> selected;
    for (auto code = AlPickList::firstPickItem(); code == sSuccess; code = AlPickList::nextPickItem()) {
        std::unique_ptr<AlObject> item(AlPickList::getObject());
        if (item && item->asDagNodePtr() &&
            (!sourceOnly || item->asSurfaceNodePtr() || item->asGroupNodePtr()))
            selected.push_back(std::move(item));
    }
    return selected;
}

void mouseDown(int input, Screencoord x, Screencoord y)
{
    int pressed = 0;
    if (busy || AlContinuousFunction::translateInput(input, pressed) != kInputButton)
        return;
    const auto modifiers = AlContinuousFunction::inputModifierMask();
    const auto operation = (pressed == kButton3 || (modifiers & kModifierControl)) ? PickOperation::Remove
                         : (pressed == kButton2 || (modifiers & kModifierShift)) ? PickOperation::Add
                         : PickOperation::Toggle;
    int mask = 0;
    AlPickList::getPickMask(mask);
    const bool root = !preview && (mask & AlPickList::kMaskRoot) && !(mask & AlPickList::kMaskLeaf);
    drag.emplace(Drag{x, y, operation, root ? AlToolPickBox::PickMask::Root : AlToolPickBox::PickMask::Leaf, {}});
}

void moveBox(Screencoord x, Screencoord y)
{
    if (!drag->box) {
        if (std::max(std::abs(x - drag->x), std::abs(y - drag->y)) < 4)
            return;
        auto box = std::make_unique<AlToolPickBox>();
        require(box->init(drag->x, drag->y, drag->mask), "Could not start an Alias box pick");
        drag->box = std::move(box);
    }
    drag->box->move(x, y);
}

void mouseMove(int, Screencoord x, Screencoord y)
{
    if (busy || !drag)
        return;
    guarded([=] { moveBox(x, y); });
}

void mouseUp(int, Screencoord x, Screencoord y)
{
    if (busy || !drag)
        return;
    guarded([=] {
        moveBox(x, y);
        auto picked = [&] {
            PickScope preserve;
            if (drag->box) {
                Screencoord rect[4];
                drag->box->finish(x, y, rect);
            } else {
                PickMask mask(static_cast<int>(drag->mask));
                AlPickList::pickFromScreen(drag->x, drag->y);
            }
            return selectedNodes(!preview || mode == Mode::Preview);
        }();
        if (preview && mode != Mode::Preview) {
            const auto& markers = preview->markers.markers;
            std::set<rev::ReviewEdge> edges;
            std::set<std::size_t> poles;
            for (const auto& item : picked) {
                if (mode == Mode::Edge) {
                    for (const auto& marker : markers) {
                        if (marker.edge && AlAreEqual(marker.node.get(), item.get())) {
                            edges.insert(*marker.edge);
                            break;
                        }
                    }
                } else {
                    for (const auto& [source, part] : preview->review->bySource) {
                        if (AlAreEqual(preview->selection.nodes.at(source).get(), item.get())) {
                            poles.insert(part);
                            break;
                        }
                    }
                }
            }
            if (edges.empty() && poles.empty()) {
                status("No matching selection. Zoom in or drag a box.");
                return;
            }
            if (!drag->box && (edges.size() > 1 || preview->review->ambiguousPoles(poles))) {
                status("Several candidates. Zoom in or drag a box.");
                return;
            }
            const auto op = drag->operation == PickOperation::Add ? rev::ReviewOperation::Add
                          : drag->operation == PickOperation::Remove ? rev::ReviewOperation::Remove
                          : rev::ReviewOperation::Toggle;
            if (mode == Mode::Edge)
                preview->review->editEdges(edges, op);
            else
                preview->review->editPoles(poles, op);
            refreshMarkers();
            return;
        }
        const auto before = selectedNodes(true);
        for (const auto& item : picked) {
            auto* node = item->asDagNodePtr();
            const auto already = std::any_of(before.begin(), before.end(), [node](const auto& old) {
                return AlAreEqual(node, old.get());
            });
            if (already && drag->operation != PickOperation::Add)
                AlPickList::remove(node);
            else if (!already && drag->operation != PickOperation::Remove)
                AlPickList::add(node);
        }
        if (!picked.empty()) {
            preview.reset();
            AlUniverse::redrawScreen();
            status("Select surfaces or objects. Preview with Space or Update.");
        }
    });
    drag.reset();
}

HHOOK keyboardHook = nullptr;
UINT_PTR keyboardTimer = 0;
bool spaceDown = false;

bool pointerInViewport()
{
    if (!viewportOwner || GetForegroundWindow() != viewportOwner || GetFocus() != viewportOwner)
        return false;
    POINT mouse{};
    RECT bounds{};
    if (!GetCursorPos(&mouse) || WindowFromPoint(mouse) != viewportOwner ||
        !ScreenToClient(viewportOwner, &mouse) || !GetClientRect(viewportOwner, &bounds))
        return false;
    std::unique_ptr<AlWindow> view(AlUniverse::currentWindow());
    Screencoord width = 0, height = 0;
    if (!view || view->resolution(width, height) != sSuccess)
        return false;
    const long top = bounds.bottom - height;
    return width == bounds.right && top >= 0 && top <= 320 && height >= bounds.bottom * 0.65 &&
           mouse.x >= 0 && mouse.x < bounds.right && mouse.y >= top && mouse.y < bounds.bottom;
}

void CALLBACK spaceTimer(HWND, UINT, UINT_PTR id, DWORD)
{
    KillTimer(nullptr, id);
    keyboardTimer = 0;
    if (!busy && !drag && pointerInViewport())
        accept();
}

LRESULT CALLBACK handleSpace(int code, WPARAM key, LPARAM flags)
{
    if (code == HC_ACTION && key == VK_SPACE) {
        if ((flags & (1L << 31)) && spaceDown) {
            spaceDown = false;
            return 1;
        }
        if ((flags & (1L << 30)) && spaceDown)
            return 1;
        if (!(flags & (3L << 30)) && !busy && !drag && !keyboardTimer &&
            GetKeyState(VK_SHIFT) >= 0 && GetKeyState(VK_CONTROL) >= 0 &&
            GetKeyState(VK_MENU) >= 0 && GetKeyState(VK_LWIN) >= 0 && GetKeyState(VK_RWIN) >= 0 &&
            pointerInViewport()) {
            keyboardTimer = SetTimer(nullptr, 0, 10, spaceTimer);
            spaceDown = keyboardTimer != 0;
            if (spaceDown)
                return 1;
        }
    }
    return CallNextHookEx(keyboardHook, code, key, flags);
}

void start()
{
    guarded([] {
        auto control = std::make_unique<AlEditor>("SubD Reverse Control", command);
        control->setUseDefaultButtons(false);
        require(control->create(), "Could not create the Alias control panel");
        editor = std::move(control);
        require(editor->addCheckbox("Keep originals", keepOriginals, [](bool value) {
            keepOriginals = value;
        }, "keep_originals"), "Could not add Keep originals");
        require(editor->addCheckbox("Detect creases", findCreases, [](bool value) {
            findCreases = value;
        }, "detect_creases"), "Could not add Detect creases");
        require(editor->addCheckbox("Show hidden lines", showHiddenLines, [](bool value) {
            showHiddenLines = value;
            if (preview && !busy)
                preview->markers.recolor();
        }, "show_hidden_lines"), "Could not add Show hidden lines");
        require(editor->addColor("Merge Edge", edgeColor, [](AlColor value) {
            edgeColor = value;
            if (preview && !busy)
                preview->markers.recolor();
        }, "merge_color"), "Could not add Merge Edge color");
        require(editor->addColor("Pole Face", poleColor, [](AlColor value) {
            poleColor = value;
            if (preview && !busy)
                preview->markers.recolor();
        }, "pole_color"), "Could not add Pole Face color");
        require(editor->addDoubleSlider("Highlight Width (px)", highlightWidth, 0., 6., [](double value) {
            highlightWidth = value;
            if (preview && !busy)
                preview->markers.recolor();
        }, 2, "highlight_width"), "Could not add Highlight Width");
        require(editor->addButton("Merge Edge", editEdges, false), "Could not add Merge Edge");
        require(editor->addButton("Pole Face", editPoles, false), "Could not add Pole Face");
        require(editor->addButton("Reset", reset, false), "Could not add Reset");
        require(editor->addButton("Update", update, false), "Could not add Update");
        require(editor->addButton("Undo All", undoAll, false), "Could not add Undo All");
        require(editor->addButton("Accept", accept, false), "Could not add Accept");
        require(editor->addNextButton(), "Could not add Next");
        require(editor->openEditor(), "Could not open the Alias control panel");
        const HWND foreground = GetForegroundWindow();
        if (foreground && GetWindowThreadProcessId(foreground, nullptr) == GetCurrentThreadId()) {
            viewportOwner = foreground;
            keyboardHook = SetWindowsHookExW(WH_KEYBOARD, handleSpace, nullptr, GetCurrentThreadId());
        }
        status("Select surfaces or objects. Preview with Space or Update.");
    });
}

void stop()
{
    if (keyboardTimer)
        KillTimer(nullptr, keyboardTimer);
    if (keyboardHook)
        UnhookWindowsHookEx(keyboardHook);
    keyboardTimer = 0;
    keyboardHook = nullptr;
    viewportOwner = nullptr;
    spaceDown = false;
    drag.reset();
    preview.reset();
    mode = Mode::Preview;
    if (editor) {
        editor->dispose();
        editor.reset();
    }
}

}

extern "C" PLUGINAPI_DECL int plugin_init(const char*)
{
    AlUniverse::initialize();
    if (tool.create(command, start, mouseDown, mouseMove, mouseUp, stop, TRUE) != sSuccess)
        return 1;
    if (button.create(title, &tool) != sSuccess) {
        tool.deleteObject();
        return 1;
    }
    button.setToolTitle(title);
    button.setAttributeString("SubD Reverse");
    if (button.appendToMenu("al_subdiv_tools") != sSuccess &&
        button.appendToMenu("mp_objtools") != sSuccess) {
        button.deleteObject();
        tool.deleteObject();
        return 1;
    }
    if (quickTool.create(quickCommand, quickConvert) == sSuccess)
        quickButton.create(quickCommand, &quickTool);
    AlMessage::addMessageHandler(kMessagePreRefresh, reinterpret_cast<void*>(previewRefresh));
    for (const auto event : previewEvents)
        AlMessage::addMessageHandler(event, reinterpret_cast<void*>(sceneChanging));
    status("Installed on the Subdivision palette.");
    return 0;
}

extern "C" PLUGINAPI_DECL int plugin_exit()
{
    AlMessage::removeMessageHandler(kMessagePreRefresh, reinterpret_cast<void*>(previewRefresh));
    for (const auto event : previewEvents)
        AlMessage::removeMessageHandler(event, reinterpret_cast<void*>(sceneChanging));
    if (tool.isActiveContinuousFunction())
        tool.finished();
    stop();
    quickButton.deleteObject();
    quickTool.deleteObject();
    button.removeFromMenu();
    button.deleteObject();
    tool.deleteObject();
    return 0;
}
