#include "convert.hpp"
#include "review.hpp"

#include <AlFunction.h>
#include <AlFunctionHandle.h>
#include <AlLiveData.h>
#include <AlUniverse.h>

#include <exception>

namespace {

constexpr char command[] = "SubDReverseNativeConvert";
constexpr char title[] = "SubD Reverse (Automatic)";
AlMomentaryFunction function;
AlFunctionHandle button;

void convert()
{
    try {
        auto selection = rev::readSelection();
        if (selection.surfaces.empty()) {
            AlPrintf(kPrompt, "SubD Reverse: Select one or more NURBS surfaces.");
            return;
        }
        rev::Review review(selection.surfaces);
        const auto result = rev::fitCages(review.autoFaces, review.automatic.positions,
                                          review.automatic.skipped, review.geometry, true);
        rev::publishConversion(result, selection, true, review.geometry.budgetExhausted());
    } catch (const std::exception& error) {
        AlPrintf(kPrompt, "SubD Reverse: %s", error.what());
    } catch (...) {
        AlPrintf(kPrompt, "SubD Reverse: Unexpected Alias tool error.");
    }
}

}

extern "C" PLUGINAPI_DECL int plugin_init(const char*)
{
    AlUniverse::initialize();
    if (function.create(command, convert) != sSuccess)
        return 1;
    if (button.create(title, &function) != sSuccess) {
        function.deleteObject();
        return 1;
    }
    button.setToolTitle(title);
    button.setAttributeString("SubD Reverse");
    if (button.appendToMenu("al_subdiv_tools") != sSuccess &&
        button.appendToMenu("mp_objtools") != sSuccess) {
        button.deleteObject();
        function.deleteObject();
        return 1;
    }
    AlPrintf(kPrompt, "SubD Reverse: Automatic conversion installed. Originals are kept.");
    return 0;
}

extern "C" PLUGINAPI_DECL int plugin_exit()
{
    button.removeFromMenu();
    button.deleteObject();
    function.deleteObject();
    return 0;
}
