// FluxOMT Multiviewer - the renderer: draws the tiles on a thread of its own, one frame per
// refresh of the display.
//
// Why not in the window's WM_PAINT like the rest of the interface: video must not wait for the
// interface thread (a menu, a resize, a settings write), a picture must reach the screen at the
// very next refresh, and several megabytes of pixels per frame have no business on that thread.
//
// The renderer owns a Direct3D flip-model swap chain on a child window that covers the mosaic,
// with a Direct2D device context on its back buffer. Each refresh it takes the newest picture of
// every receiver (the buffers change hands, nothing is copied on the way), uploads the new ones
// and presents - and only when something on screen actually changed.
#pragma once
#include "receiver.h"
#include <d2d1_1.h>
#include <functional>
#include <memory>

struct TileView {
    RECT rect{};                        // pixels, in the render window
    std::shared_ptr<Receiver> rx;       // null: no source
    std::wstring name, host;
    bool selected = false, dropTarget = false, hovered = false, focusRing = false;
    bool listening = false;             // its sound is being played: a speaker beside the meter
    bool pinInfo = false;               // size, rate and data stay on screen, not only under the pointer
};

struct Scene {
    std::vector<TileView> tiles;
    float scale = 1.0f;                 // pixels per device-independent pixel
    bool  square = false;               // full screen: no rounded corners; the selection frame on the picture
    bool  paused = false;               // the window is minimised: draw nothing
    bool  output = false;               // the output on another screen: no "click to choose" hint
    D2D1_COLOR_F background{}, accent{}, green{}, yellow{}, red{};
};

class Renderer {
public:
    explicit Renderer(HWND window);     // the child window to draw in; starts the thread
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void setScene(Scene scene);         // from the interface thread, whenever something changes
    void resized();                     // the window changed size
    // What a receiver calls when it has something new: cheap, and valid for as long as anybody
    // holds it (a receiver may outlive the renderer for a moment).
    std::function<void()> waker() const;

private:
    struct Impl;
    Impl* d_;
};
