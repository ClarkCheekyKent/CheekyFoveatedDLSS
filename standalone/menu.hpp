#pragma once
#include "overlay.hpp"
#include "overlay_input.hpp"
#include <memory>

namespace cheeky::standalone {
// The menu in the game: the companion app's pages, drawn from the same list of
// settings. One per ImGui context; used on the thread that presents.
class Menu {
public:
    Menu();
    ~Menu();
    // Between ImGui::NewFrame and ImGui::Render.
    void draw(const OverlayRuntime&, InputState&, const char* renderer, bool& open);
#ifdef CHEEKY_OVERLAY_TEST_DESKTOP
    bool find(const char* id, float& x, float& y) const; // Where a control is, in pixels.
#endif
private:
    struct View;
    std::unique_ptr<View> view_;
};

}
