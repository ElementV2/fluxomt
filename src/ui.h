// FluxOMT - interface kit, native: Direct2D for drawing, DirectWrite for text, plain Win32 for
// windows and input. No UI framework underneath.
//
// The controls follow Apple's macOS Human Interface Guidelines (System Settings idiom): grouped
// rows on rounded panels, pop-up menus, switches, sliders, capsule buttons, a title bar with the
// three window buttons. One typeface throughout: SF Pro when the machine has it, otherwise the
// Inter font embedded in the executable.
#pragma once
#include "common.h"

#include <d2d1.h>
#include <dwrite_3.h>
#include <functional>
#include <memory>

namespace ui {

// ------------------------------------------------------------------ basics

struct Color { float r, g, b, a; };
constexpr Color Rgb(int r, int g, int b, int a = 255) { return { r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f }; }
inline Color Fade(Color c, float alpha) { c.a *= alpha; return c; }
Color Mix(Color a, Color b, float t);

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    float cx() const { return x + w * 0.5f; }
    float cy() const { return y + h * 0.5f; }
    bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
    Rect inset(float d) const { return { x + d, y + d, w - 2 * d, h - 2 * d }; }
};

struct Theme {
    bool dark = true;
    Color window, group, groupBorder, separator, text, secondary, tertiary;
    Color accent, red, green, yellow, control, controlBorder, hover, field, fieldBorder;
    Color track, knob, menu, menuBorder;
    COLORREF windowBorder = 0;
};
extern Theme T;

enum class Weight { Regular = 400, Medium = 500, Semibold = 600, Bold = 700 };
struct Font {
    float  size = 13.0f;
    Weight weight = Weight::Regular;
    bool   tabular = false;     // fixed-width digits, for numbers that change
};
enum class Align { Left, Center, Right };

bool Init();            // factories, typeface, theme. False when Direct2D is unavailable.
int  Run();             // message loop of the application
void RepaintAll();

// ------------------------------------------------------------------ drawing

class Canvas {
public:
    ID2D1RenderTarget* rt = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;

    void fill(const Rect& r, Color c);
    void fillRound(const Rect& r, float radius, Color c);
    void strokeRound(const Rect& r, float radius, Color c, float width = 1.0f);
    void circle(float cx, float cy, float radius, Color c);
    void strokeCircle(float cx, float cy, float radius, Color c, float width);
    void line(float x0, float y0, float x1, float y1, Color c, float width);
    void polyline(const D2D1_POINT_2F* pts, int count, Color c, float width);    // round caps and joins
    void polygon(const D2D1_POINT_2F* pts, int count, Color c);
    void arc(float cx, float cy, float radius, float fromDeg, float toDeg, Color c, float width);
    void clip(const Rect& r);
    void unclip();

    // Plain text, vertically centred in `r`. Wraps when `wrap`, otherwise truncates with an ellipsis.
    void text(const std::wstring& s, const Rect& r, const Font& f, Color c, Align align = Align::Left, bool wrap = false);
    // Text with <b>bold</b> and <i>italic</i> runs, wrapped, top aligned.
    void rich(const std::wstring& markup, const Rect& r, const Font& f, Color c);
};

float TextWidth(const std::wstring& s, const Font& f);
float TextHeight(const std::wstring& s, const Font& f, float width);            // wrapped
float RichHeight(const std::wstring& markup, const Font& f, float width);

// ------------------------------------------------------------------ controls

class View;

struct Control {
    Rect  r;
    bool  enabled = true, visible = true;
    bool  hovered = false, pressed = false, focused = false;
    View* view = nullptr;

    virtual ~Control() = default;
    virtual void paint(Canvas&) {}
    virtual bool interactive() const { return false; }
    virtual bool focusable() const { return false; }
    virtual Rect hitRect() const { return r; }
    virtual void press(float, float) {}
    virtual void drag(float, float) {}
    virtual void release(float, float, bool /*inside*/) {}
    virtual void doubleClick(float x, float y) { press(x, y); }
    virtual void wheel(int /*delta*/) {}
    virtual void key(WPARAM /*vk*/, bool /*ctrl*/, bool /*shift*/) {}
    virtual void character(wchar_t) {}
    virtual void focusChanged() {}
    virtual bool tick() { return false; }       // animation frame; true while still animating
    void repaint();
};

struct Label : Control {
    std::wstring text;
    Font  font;
    Align align = Align::Left;
    bool  wrap = false;
    bool  secondary = false;        // dimmer ink
    Color* tint = nullptr;          // optional explicit colour (points into the theme)
    void paint(Canvas& c) override;
};

// A rounded panel; `separators` are the y positions of the hairlines between its rows.
struct Panel : Control {
    std::vector<float> separators;
    void paint(Canvas& c) override;
};

struct PopUp : Control {
    std::vector<std::wstring> items;
    std::vector<std::wstring> data;
    int   current = -1;
    float right = 0;                // the control is right-aligned on this x
    float maxText = 230;
    std::function<void()> refresh;          // called right before the menu opens
    std::function<void(int)> activated;     // the user picked an entry
    std::function<void()> resized;          // the width changed (neighbours may need to move)

    void clear() { items.clear(); data.clear(); current = -1; }
    void add(const std::wstring& label, const std::wstring& value = L"") { items.push_back(label); data.push_back(value); }
    int  find(const std::wstring& value) const;
    void select(int index);
    void fit();                             // recompute the width from the current label
    bool interactive() const override { return true; }
    void paint(Canvas& c) override;
    void press(float, float) override;
    bool open = false;
};

struct Switch : Control {
    bool  on = false;
    float t = 0.0f;                 // animated knob position
    std::function<void(bool)> toggled;
    void set(bool value) { on = value; t = value ? 1.0f : 0.0f; }
    bool interactive() const override { return true; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override;
    bool tick() override;
};

struct CheckBox : Control {
    std::wstring text;
    bool on = false;
    bool interactive() const override { return true; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override { if (inside) { on = !on; repaint(); } }
};

struct Slider : Control {
    int max = 100, value = 0;
    int snap = -1;                          // optional detent, also the double-click target
    std::function<void(int)> changed;       // every value change
    std::function<void()> released;         // end of a drag, wheel step or double-click
    void set(int v);
    bool interactive() const override { return true; }
    void paint(Canvas& c) override;
    void press(float x, float) override { moveTo(x); }
    void drag(float x, float) override { moveTo(x); }
    void release(float, float, bool) override { if (released) released(); }
    void doubleClick(float, float) override { if (snap >= 0) { set(snap); if (released) released(); } }
    void wheel(int delta) override { set(value + (delta > 0 ? 10 : -10)); if (released) released(); }
private:
    void moveTo(float x);
};

struct Button : Control {
    enum Kind { Secondary, Primary, Destructive };
    std::wstring text;
    Kind  kind = Secondary;
    float minWidth = 0;
    std::function<void()> clicked;
    float naturalWidth() const;
    bool interactive() const override { return true; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override { if (inside && clicked) clicked(); }
};

// Mute toggle: a speaker, struck out and red when the source is cut.
struct MuteButton : Control {
    bool on = false;
    std::function<void(bool)> toggled;
    bool interactive() const override { return true; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override;
};

// Single-line text field with caret, selection and clipboard.
struct TextField : Control {
    std::wstring text;
    size_t maxLength = 60;
    bool   numeric = false, alignRight = false;
    Font   font;
    std::function<void()> committed;        // Enter or loss of focus
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    void paint(Canvas& c) override;
    void press(float x, float) override;
    void drag(float x, float) override;
    void doubleClick(float, float) override;
    void key(WPARAM vk, bool ctrl, bool shift) override;
    void character(wchar_t ch) override;
    void focusChanged() override;
    bool caretOn = true;
private:
    size_t caret = 0, anchor = 0;
    float  scroll = 0;
    size_t indexAt(float x) const;
    float  offsetOf(size_t index) const;
    void   insert(const std::wstring& s);
    void   eraseSelection();
    float  originX() const;
};

// ------------------------------------------------------------------ windows

// A window without the Windows frame: rounded corners and shadow from the compositor, a title
// bar with the close / minimise / zoom buttons on the left, dragged by its title bar.
class View {
public:
    static constexpr float kBar = 40.0f;

    View(View* owner, const std::wstring& title, float width, float height, bool mainWindow);
    virtual ~View();

    template <class C> C* add(C* control) {
        control->view = this;
        controls_.emplace_back(control);
        return control;
    }
    Label*  label(const std::wstring& text, const Rect& r, const Font& f = {}, bool secondary = false, Align align = Align::Left);
    Panel*  panel(const Rect& r);

    void show(int cmd = SW_SHOW);
    int  runModal();                    // blocks until endModal(); returns its code
    void endModal(int code);
    void close();
    void repaint();                     // whole window
    void repaint(const Rect& area);     // only this area (the rest of the picture is kept)
    void resize(float width, float height);
    void setTimer(UINT_PTR id, UINT ms);
    void animate();                     // start the animation clock (controls' tick())
    void setFocus(Control* c);
    HWND hwnd() const { return hwnd_; }
    float width() const { return w_; }
    float height() const { return h_; }
    bool  minimized() const { return hwnd_ && IsIconic(hwnd_); }

    std::wstring title;
    bool showTitle = true;
    std::function<void()> defaultAction;        // Enter
    std::function<bool()> canClose;             // return false to veto

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);

protected:
    virtual void onTimer(UINT_PTR) {}
    virtual void onClosing() {}

private:
    friend struct Control;
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void paint(const Rect& dirty);
    void chrome();
    void discardTarget();
    Control* at(float x, float y) const;
    int  lightAt(float x, float y) const;

    HWND  hwnd_ = nullptr;
    View* owner_ = nullptr;
    bool  main_ = false, active_ = true, hoverLights_ = false, modal_ = false, modalDone_ = false, tracking_ = false;
    int   pressedLight_ = -1, modalCode_ = 0;
    float w_ = 0, h_ = 0, scale_ = 1.0f;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush*  brush_ = nullptr;
    std::vector<std::unique_ptr<Control>> controls_;
    Control* hover_ = nullptr;
    Control* captured_ = nullptr;
    Control* focus_ = nullptr;
};

// Pop-up menu under `anchor` (view coordinates), right-aligned with it.
void ShowMenu(View* owner, const Rect& anchor, const std::vector<std::wstring>& items, int current,
              std::function<void(int)> chosen, std::function<void()> closed);

// macOS-style alert: icon, bold message, explanation, buttons. Returns the index of the button.
int Alert(View* owner, const std::wstring& message, const std::wstring& info, const std::vector<std::wstring>& buttons,
          int primary = -1, bool* suppressed = nullptr, const std::wstring& suppressText = L"");

// The application mark (same drawing as the icon), for alerts.
void DrawAppIcon(Canvas& c, const Rect& r);

} // namespace ui
