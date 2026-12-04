// FluxOMT - preview: a small, low-rate picture of what is sent, to tell which screen or camera
// was chosen without looking at a receiver.
//
// It costs nothing while closed. Open, it takes four pictures a second of the chosen display
// (GDI, about 0.2 % of one core) or eight of the camera (opened at a small size, or, while live,
// thumbnails made by the video engine, which then owns the device).
#pragma once
#include "common.h"
#include "ui.h"
#include <functional>
#include <memory>

class VideoEngine;
class OverlayCamera;

struct PreviewSettings {
    bool camera = false;
    std::wstring id;                // GDI display name (\\.\DISPLAY1) or camera id
    int outW = 0, outH = 0;         // output size; 0 = native
    bool cursor = true;             // displays: draw the pointer
    VideoEngine* live = nullptr;    // live with a camera: thumbnails come from the engine
    OverlayCamera* overlay = nullptr;   // displays: the camera laid over it, placed here with the mouse
    std::wstring caption;           // under the picture: what is sent
    bool operator==(const PreviewSettings& o) const {
        return camera == o.camera && id == o.id && outW == o.outW && outH == o.outH && cursor == o.cursor && live == o.live &&
               overlay == o.overlay;
    }
};

class PreviewWindow : public ui::View {
public:
    // `closed` is called when the user closes the window; the owner then destroys it.
    PreviewWindow(ui::View* owner, std::function<void()> closed);
    ~PreviewWindow() override;

    void configure(const PreviewSettings& settings);   // restarts the capture when the source changed
    void pause();                                       // stops capturing (the camera is released) until configure()
    void placeBeside(ui::View* owner);
    std::function<void()> placed;                       // the overlay camera was moved or resized

protected:
    bool onCommand(UINT msg, WPARAM wp, LPARAM lp) override;
    bool onKey(WPARAM vk, bool ctrl, bool shift) override;

private:
    struct Capture;
    std::unique_ptr<Capture> capture_;
    struct Picture;
    Picture* picture_ = nullptr;
    ui::Label* caption_ = nullptr;
    std::function<void()> closed_;
    PreviewSettings current_;
    bool running_ = false;
    ui::View* owner_ = nullptr;
    int shownW_ = 0, shownH_ = 0;       // proportions the window is laid out for
    void fitTo(int w, int h);           // the window takes the picture's proportions
};
