// FluxOMT - interface kit, native: Direct2D for drawing, DirectWrite for text, plain Win32 for
// windows and input. No UI framework underneath.
//
// The controls follow Apple's macOS Human Interface Guidelines (System Settings idiom): grouped
// rows on rounded panels, pop-up menus, switches, sliders, capsule buttons, a title bar with the
// three window buttons. One typeface throughout: SF Pro when the machine has it, otherwise the
// Inter font embedded in the executable.
//
// Every control can be reached with Tab and used with the keyboard, is exposed to screen readers
// (Microsoft Active Accessibility), and the colours follow Windows' high-contrast themes.
#pragma once
#include "common.h"

#include <d2d1.h>
#include <dwrite_3.h>
#include <oleacc.h>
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
    bool highContrast = false;
    Color window, group, groupBorder, separator, text, secondary, tertiary;
    Color accent, onAccent, red, green, yellow, control, controlBorder, hover, field, fieldBorder;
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

// Factories, typeface, theme. False when Direct2D is unavailable. `mainClass` is the window class
// of main windows, which a second instance of the same application looks for.
bool Init(const wchar_t* mainClass = L"FluxOMTMain");
int  Run();             // message loop of the application
void RepaintAll();
int  ModalDepth();      // number of modal windows currently open

// Keeps every window of the application (current and future, menus included) out of screen
// captures, or lets them back in. Returns false when Windows cannot exclude them (before
// Windows 10 2004): they are then shown as a black rectangle in captures instead.
bool ExcludeFromCapture(bool exclude);

// Drops mouse clicks queued while the interface was busy, so they do not act twice.
void FlushMouseInput(HWND hwnd);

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
    // Text with <b>bold</b> and <i>italic</i> runs, wrapped, top aligned. Use Escape() on any
    // text inserted into the markup that does not come from the program itself.
    void rich(const std::wstring& markup, const Rect& r, const Font& f, Color c);
};

// For code that draws on a thread of its own (the multiviewer's renderer): DirectWrite objects
// are free-threaded. The format is in the application's typeface; the caller releases it.
IDWriteFactory* DWrite();
IDWriteTextFormat* NewTextFormat(float size, Weight weight);
IDWriteRenderingParams* TextParams();       // may be null

float TextWidth(const std::wstring& s, const Font& f);
float TextHeight(const std::wstring& s, const Font& f, float width);            // wrapped
float RichHeight(const std::wstring& markup, const Font& f, float width);
std::wstring Escape(const std::wstring& text);                                  // literal text inside markup
std::wstring StripMarkup(const std::wstring& markup);                           // what a screen reader reads

// ------------------------------------------------------------------ controls

class View;

struct Control {
    Rect  r;
    bool  enabled = true, visible = true;
    bool  hovered = false, pressed = false, focused = false;
    View* view = nullptr;
    std::wstring accName;           // what a screen reader announces (usually the row's label)

    virtual ~Control() = default;
    virtual void paint(Canvas&) {}
    virtual bool interactive() const { return false; }
    virtual bool focusable() const { return false; }
    virtual Rect hitRect() const { return r; }
    virtual Rect focusRect() const { return r; }
    virtual float focusRadius() const { return 6.0f; }
    virtual void press(float, float) {}
    virtual void drag(float, float) {}
    virtual void release(float, float, bool /*inside*/) {}
    virtual void doubleClick(float x, float y) { press(x, y); }
    virtual void wheel(int /*delta*/) {}
    virtual void contextMenu(float, float) {}   // right click
    virtual bool key(WPARAM /*vk*/, bool /*ctrl*/, bool /*shift*/) { return false; }   // true when handled
    virtual void character(wchar_t) {}
    virtual void activate() {}                  // Space, Enter, or a screen reader's default action
    virtual void focusChanged() {}
    virtual bool tick() { return false; }       // animation frame; true while still animating
    virtual bool wantsTextInput() const { return false; }

    // accessibility
    virtual DWORD accRole() const { return 0; }             // 0 = not exposed
    virtual std::wstring accValue() const { return {}; }
    virtual DWORD accState() const;
    virtual std::wstring accAction() const { return {}; }

    void repaint();
};

struct Label : Control {
    std::wstring text;
    Font  font;
    Align align = Align::Left;
    bool  wrap = false;
    bool  secondary = false;        // dimmer ink
    void paint(Canvas& c) override;
    DWORD accRole() const override { return text.empty() ? 0 : ROLE_SYSTEM_STATICTEXT; }
    // a label given a name (a statistic, a level) is read as "name: value"
    std::wstring accValue() const override { return accName.empty() ? L"" : text; }
};

// A rounded panel; `separators` are the y positions of the hairlines between its rows.
struct Panel : Control {
    std::vector<float> separators;
    std::vector<Rect>  rules;       // other hairlines, edge to edge (a grid, a row split in two)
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

    // An entry may sit in a submenu (`group`, its title) and show another text once chosen
    // (`caption`, for example "Application — Google Chrome" for "Google Chrome").
    std::vector<std::wstring> groups, captions;

    void clear() { items.clear(); data.clear(); groups.clear(); captions.clear(); current = -1; }
    void add(const std::wstring& label, const std::wstring& value = L"", const std::wstring& group = L"", const std::wstring& caption = L"") {
        items.push_back(label); data.push_back(value); groups.push_back(group); captions.push_back(caption);
    }
    std::wstring label() const;             // what the closed control shows
    int  find(const std::wstring& value) const;
    void select(int index);
    void fit();                             // recompute the width from the current label
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    void paint(Canvas& c) override;
    void press(float, float) override { openMenu(); }
    void activate() override { openMenu(); }
    bool key(WPARAM vk, bool, bool) override;
    DWORD accRole() const override { return ROLE_SYSTEM_COMBOBOX; }
    std::wstring accValue() const override { return current >= 0 && current < (int)items.size() ? label() : L""; }
    std::wstring accAction() const override { return L"Ouvrir"; }
    bool open = false;
private:
    void openMenu();
};

struct Switch : Control {
    bool  on = false;
    float t = 0.0f;                 // animated knob position
    std::function<void(bool)> toggled;
    void set(bool value) { on = value; t = value ? 1.0f : 0.0f; }
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    float focusRadius() const override { return r.h * 0.5f; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override { if (inside) activate(); }
    void activate() override;
    bool tick() override;
    DWORD accRole() const override { return ROLE_SYSTEM_CHECKBUTTON; }
    DWORD accState() const override;
    std::wstring accAction() const override { return L"Basculer"; }
};

struct CheckBox : Control {
    std::wstring text;
    bool on = false;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    Rect focusRect() const override { return { r.x + 1, r.cy() - 7, 14, 14 }; }
    float focusRadius() const override { return 3.5f; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override { if (inside) activate(); }
    void activate() override { on = !on; repaint(); }
    DWORD accRole() const override { return ROLE_SYSTEM_CHECKBUTTON; }
    DWORD accState() const override;
    std::wstring accAction() const override { return L"Cocher"; }
};

struct Slider : Control {
    int max = 100, value = 0;
    int snap = -1;                          // optional detent, also the double-click target
    std::function<void(int)> changed;       // every value change
    std::function<void()> released;         // end of a drag, wheel step, key press or double-click
    std::function<std::wstring(int)> valueText;     // for screen readers
    void set(int v);
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    Rect focusRect() const override;
    float focusRadius() const override { return 9.0f; }
    void paint(Canvas& c) override;
    void press(float x, float) override { moveTo(x); }
    void drag(float x, float) override { moveTo(x); }
    void release(float, float, bool) override { if (released) released(); }
    void doubleClick(float, float) override { if (snap >= 0) { set(snap); if (released) released(); } }
    void wheel(int delta) override;
    bool key(WPARAM vk, bool, bool) override;
    DWORD accRole() const override { return ROLE_SYSTEM_SLIDER; }
    std::wstring accValue() const override { return valueText ? valueText(value) : std::to_wstring(value); }
private:
    void moveTo(float x);
    int wheelRest = 0;                      // touchpads send fractions of a notch
};

struct Button : Control {
    enum Kind { Secondary, Primary, Destructive };
    std::wstring text;
    Kind  kind = Secondary;
    float minWidth = 0;
    std::function<void()> clicked;
    float naturalWidth() const;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override { if (inside) activate(); }
    void doubleClick(float, float) override {}      // the second click of a double-click does nothing
    void activate() override { if (clicked) clicked(); }
    DWORD accRole() const override { return ROLE_SYSTEM_PUSHBUTTON; }
    std::wstring accAction() const override { return L"Appuyer"; }
};

// Mute toggle: a speaker, struck out and red when the source is cut.
struct MuteButton : Control {
    bool on = false;
    std::function<void(bool)> toggled;
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    void paint(Canvas& c) override;
    void release(float, float, bool inside) override { if (inside) activate(); }
    void doubleClick(float, float) override {}
    void activate() override;
    DWORD accRole() const override { return ROLE_SYSTEM_CHECKBUTTON; }
    DWORD accState() const override;
    std::wstring accAction() const override { return L"Basculer"; }
};

// Single-line text field with caret, selection, clipboard and IME support.
struct TextField : Control {
    size_t maxLength = 60;
    bool   numeric = false, alignRight = false;
    Font   font;
    std::function<void()> committed;        // Enter or loss of focus

    const std::wstring& text() const { return text_; }
    void setText(const std::wstring& s);    // replaces the content, keeps caret and selection valid
    bool interactive() const override { return true; }
    bool focusable() const override { return true; }
    bool wantsTextInput() const override { return true; }
    float focusRadius() const override { return 6.0f; }
    void paint(Canvas& c) override;
    void press(float x, float) override;
    void drag(float x, float) override;
    void doubleClick(float, float) override;
    bool key(WPARAM vk, bool ctrl, bool shift) override;
    void character(wchar_t ch) override;
    void focusChanged() override;
    DWORD accRole() const override { return ROLE_SYSTEM_TEXT; }
    std::wstring accValue() const override { return text_; }
    float caretX() const;                   // in view coordinates, for the IME window
    bool caretOn = true;
private:
    std::wstring text_, original_;
    size_t caret_ = 0, anchor_ = 0;
    float  scroll_ = 0;
    size_t indexAt(float x) const;
    float  offsetOf(size_t index) const;
    void   insert(const std::wstring& s);
    void   eraseSelection();
    float  originX() const;
    size_t prevStop(size_t i) const;        // never inside a surrogate pair
    size_t nextStop(size_t i) const;
};

// ------------------------------------------------------------------ windows

// A window without the Windows frame: rounded corners and shadow from the compositor, a title
// bar with the close / minimise / zoom buttons on the left, dragged by its title bar.
// The content is laid out in device-independent pixels; the window scales it to the monitor's
// DPI and to Windows' text size, and shrinks it if the monitor is too small to show it whole.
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
    int  runModal();                    // blocks until endModal(); returns its code (-1: closed / Escape)
    void endModal(int code);
    void close();
    void repaint();                     // whole window
    void repaint(const Rect& area);     // only this area (the rest of the picture is kept)
    void resize(float width, float height);
    // Lets the user resize and maximise the window (green button, double-click on the title bar).
    // The content is then laid out again in onResize(), with width() and height() in DIPs.
    void setResizable(float minWidth, float minHeight);
    void setFullScreen(bool on);        // whole monitor, no title bar
    bool fullScreen() const { return fullScreen_; }
    bool maximized() const { return hwnd_ && IsZoomed(hwnd_); }
    // Where the window sits when it is neither minimised, maximised nor full screen, and whether
    // it comes back maximised: what to remember between two runs.
    bool normalPlacement(RECT& rect, bool& maximised) const;
    void setTimer(UINT_PTR id, UINT ms);
    void animate();                     // start the animation clock (controls' tick())
    void setFocus(Control* c, bool fromKeyboard = false);
    Control* focused() const { return focus_; }
    bool focusRingShown() const { return keyboardFocus_ && active_; }   // the keyboard is being used
    HWND hwnd() const { return hwnd_; }
    float width() const { return w_; }
    float height() const { return h_; }
    float scale() const { return scale_; }
    bool  minimized() const { return hwnd_ && IsIconic(hwnd_); }
    const std::vector<std::unique_ptr<Control>>& controls() const { return controls_; }
    void notifyFocus();                 // tells screen readers which control has the focus

    std::wstring title;
    bool showTitle = true;
    std::function<void()> defaultAction;        // Enter, when the focused control does not use it
    std::function<bool()> canClose;             // return false to veto

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);

protected:
    virtual void onTimer(UINT_PTR) {}
    virtual void onClosing() {}
    virtual bool onCommand(UINT, WPARAM, LPARAM) { return false; }  // WM_APP and registered messages; true = handled
    virtual bool onMinimize() { return false; }         // true: handled (e.g. hidden to the notification area)
    virtual void onResize() {}                          // resizable windows: the size changed
    virtual bool onKey(WPARAM, bool /*ctrl*/, bool /*shift*/) { return false; }   // keys no control used
    virtual void onVisualChange() {}                    // hover, focus or pressed state of a control changed

private:
    friend struct Control;
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void paint(std::vector<Rect> dirty);
    void chrome();
    void discardTarget();
    void applyScale(const RECT* suggested);
    void placeOverOwner();
    void moveFocus(bool backwards);
    void placeImeWindow();
    Control* at(float x, float y) const;
    int  lightAt(float x, float y) const;

    HWND  hwnd_ = nullptr;
    View* owner_ = nullptr;
    bool  main_ = false, active_ = true, hoverLights_ = false, modal_ = false, modalDone_ = false, tracking_ = false;
    bool  keyboardFocus_ = false;
    bool  resizable_ = false, fullScreen_ = false;
    float minW_ = 0, minH_ = 0;
    WINDOWPLACEMENT restore_{ sizeof(WINDOWPLACEMENT) };      // before full screen
    bool  bar() const { return !fullScreen_; }                // the title bar is shown
    int   pressedLight_ = -1, modalCode_ = 0;
    float w_ = 0, h_ = 0, scale_ = 1.0f;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush*  brush_ = nullptr;
    IAccessible* acc_ = nullptr;
    std::vector<std::unique_ptr<Control>> controls_;
    Control* hover_ = nullptr;
    Control* captured_ = nullptr;
    Control* focus_ = nullptr;
};

// Pop-up menu under `anchor` (view coordinates), right-aligned with it.
void ShowMenu(View* owner, const Rect& anchor, const std::vector<std::wstring>& items, int current,
              std::function<void(int)> chosen, std::function<void()> closed);
bool MenuOpen();

// Context menu: opens with its top-left corner at (x, y) in view coordinates. Entries can carry a
// tick, be greyed out, be a separator line, or open a submenu (`children`, shown beside the entry
// when it is pointed at or chosen). `chosen` receives the entry's `id`, or its index in its own
// list when it has none (give ids to submenu entries).
struct MenuEntry {
    std::wstring text;
    bool checked = false, enabled = true, separator = false;
    int  id = -1;
    std::vector<MenuEntry> children;
};
void ShowMenuAt(View* owner, float x, float y, const std::vector<MenuEntry>& entries,
                std::function<void(int)> chosen, std::function<void()> closed = nullptr);

// macOS-style alert: icon, bold message, explanation, buttons. Returns the index of the button,
// or -1 when dismissed with Escape or by closing it.
int Alert(View* owner, const std::wstring& message, const std::wstring& info, const std::vector<std::wstring>& buttons,
          int primary = -1, bool* suppressed = nullptr, const std::wstring& suppressText = L"");

// The application mark (same drawing as the icon), for alerts.
void DrawAppIcon(Canvas& c, const Rect& r);

// Screen-reader bridge for a view (access.cpp).
IAccessible* CreateViewAccessible(View* view);
void DisconnectViewAccessible(IAccessible* acc);
LONG AccessibleChildId(View* view, const Control* control);    // 0 when not exposed

} // namespace ui
