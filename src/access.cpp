// FluxOMT - screen-reader bridge (Microsoft Active Accessibility).
//
// The controls are drawn, not real windows, so screen readers (Narrator, NVDA, JAWS) cannot see
// them by themselves. Each view answers WM_GETOBJECT with this object, which exposes every
// control as a "simple element": its name, role, value and state, its position, and its default
// action (press, open, toggle), so the whole application can be used without seeing it.
#include "ui.h"

#include <oleacc.h>
#include <cmath>

namespace ui {
namespace {

class ViewAccessible final : public IAccessible {
public:
    explicit ViewAccessible(View* view) : view_(view) {}

    void Disconnect() { view_ = nullptr; }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == IID_IUnknown || riid == IID_IDispatch || riid == IID_IAccessible) {
            *out = static_cast<IAccessible*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --refs_; if (!r) delete this; return r; }

    // IDispatch (not used by screen readers)
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* n) override { *n = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override { return E_NOTIMPL; }

    // IAccessible
    HRESULT STDMETHODCALLTYPE get_accParent(IDispatch** parent) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        return AccessibleObjectFromWindow(view_->hwnd(), (DWORD)OBJID_WINDOW, IID_IDispatch, reinterpret_cast<void**>(parent));
    }
    HRESULT STDMETHODCALLTYPE get_accChildCount(long* count) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        *count = (long)Exposed().size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accChild(VARIANT, IDispatch** child) override { *child = nullptr; return S_FALSE; }

    HRESULT STDMETHODCALLTYPE get_accName(VARIANT child, BSTR* name) override {
        *name = nullptr;
        if (!view_) return CO_E_OBJNOTCONNECTED;
        if (Self(child)) return Str(view_->title.empty() ? L"FluxOMT" : view_->title, name);
        const Control* c = At(child);
        if (!c) return E_INVALIDARG;
        if (!c->accName.empty()) return Str(c->accName, name);
        if (auto* l = dynamic_cast<const Label*>(c)) return Str(StripMarkup(l->text), name);
        if (auto* b = dynamic_cast<const Button*>(c)) return Str(b->text, name);
        if (auto* x = dynamic_cast<const CheckBox*>(c)) return Str(x->text, name);
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_accValue(VARIANT child, BSTR* value) override {
        *value = nullptr;
        if (!view_) return CO_E_OBJNOTCONNECTED;
        if (Self(child)) return S_FALSE;
        const Control* c = At(child);
        if (!c) return E_INVALIDARG;
        const std::wstring v = c->accValue();
        return v.empty() ? S_FALSE : Str(v, value);
    }
    HRESULT STDMETHODCALLTYPE get_accDescription(VARIANT, BSTR* d) override { *d = nullptr; return S_FALSE; }
    HRESULT STDMETHODCALLTYPE get_accRole(VARIANT child, VARIANT* role) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        role->vt = VT_I4;
        if (Self(child)) { role->lVal = ROLE_SYSTEM_CLIENT; return S_OK; }
        const Control* c = At(child);
        if (!c) { role->vt = VT_EMPTY; return E_INVALIDARG; }
        role->lVal = (LONG)c->accRole();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accState(VARIANT child, VARIANT* state) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        state->vt = VT_I4;
        if (Self(child)) { state->lVal = STATE_SYSTEM_FOCUSABLE | (GetFocus() == view_->hwnd() ? STATE_SYSTEM_FOCUSED : 0); return S_OK; }
        const Control* c = At(child);
        if (!c) { state->vt = VT_EMPTY; return E_INVALIDARG; }
        state->lVal = (LONG)c->accState();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accHelp(VARIANT, BSTR* h) override { *h = nullptr; return S_FALSE; }
    HRESULT STDMETHODCALLTYPE get_accHelpTopic(BSTR* f, VARIANT, long* id) override { *f = nullptr; *id = 0; return S_FALSE; }
    HRESULT STDMETHODCALLTYPE get_accKeyboardShortcut(VARIANT, BSTR* k) override { *k = nullptr; return S_FALSE; }
    HRESULT STDMETHODCALLTYPE get_accFocus(VARIANT* focus) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        const LONG id = view_->focused() ? AccessibleChildId(view_, view_->focused()) : 0;
        focus->vt = VT_I4;
        focus->lVal = id ? id : CHILDID_SELF;
        if (GetFocus() != view_->hwnd()) focus->vt = VT_EMPTY;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accSelection(VARIANT* sel) override { sel->vt = VT_EMPTY; return S_FALSE; }
    HRESULT STDMETHODCALLTYPE get_accDefaultAction(VARIANT child, BSTR* action) override {
        *action = nullptr;
        if (!view_) return CO_E_OBJNOTCONNECTED;
        if (Self(child)) return S_FALSE;
        const Control* c = At(child);
        if (!c) return E_INVALIDARG;
        const std::wstring a = c->accAction();
        return a.empty() ? S_FALSE : Str(a, action);
    }
    HRESULT STDMETHODCALLTYPE accSelect(long flags, VARIANT child) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        Control* c = At(child);
        if (!c) return E_INVALIDARG;
        if (flags & SELFLAG_TAKEFOCUS) {
            if (!c->focusable() || !c->enabled) return S_FALSE;
            SetFocus(view_->hwnd());
            view_->setFocus(c, true);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accLocation(long* x, long* y, long* w, long* h, VARIANT child) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        Rect r = { 0, 0, view_->width(), view_->height() };
        if (!Self(child)) {
            const Control* c = At(child);
            if (!c) return E_INVALIDARG;
            r = c->r;
        }
        const float s = view_->scale();
        POINT p = { (LONG)std::lround(r.x * s), (LONG)std::lround(r.y * s) };
        ClientToScreen(view_->hwnd(), &p);
        *x = p.x; *y = p.y;
        *w = (long)std::lround(r.w * s); *h = (long)std::lround(r.h * s);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accNavigate(long dir, VARIANT start, VARIANT* end) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        end->vt = VT_EMPTY;
        const auto list = Exposed();
        if (list.empty()) return S_FALSE;
        long id = start.vt == VT_I4 ? start.lVal : CHILDID_SELF;
        long next = 0;
        switch (dir) {
        case NAVDIR_FIRSTCHILD: if (id == CHILDID_SELF) next = 1; break;
        case NAVDIR_LASTCHILD:  if (id == CHILDID_SELF) next = (long)list.size(); break;
        case NAVDIR_NEXT: case NAVDIR_DOWN: case NAVDIR_RIGHT: if (id != CHILDID_SELF && id < (long)list.size()) next = id + 1; break;
        case NAVDIR_PREVIOUS: case NAVDIR_UP: case NAVDIR_LEFT: if (id > 1) next = id - 1; break;
        default: return E_INVALIDARG;
        }
        if (!next) return S_FALSE;
        end->vt = VT_I4;
        end->lVal = next;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accHitTest(long x, long y, VARIANT* hit) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        POINT p = { x, y };
        ScreenToClient(view_->hwnd(), &p);
        const float s = view_->scale(), dx = p.x / s, dy = p.y / s;
        if (dx < 0 || dy < 0 || dx >= view_->width() || dy >= view_->height()) { hit->vt = VT_EMPTY; return S_FALSE; }
        const auto list = Exposed();
        for (long i = (long)list.size() - 1; i >= 0; i--) {
            if (list[i]->r.contains(dx, dy)) { hit->vt = VT_I4; hit->lVal = i + 1; return S_OK; }
        }
        hit->vt = VT_I4;
        hit->lVal = CHILDID_SELF;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accDoDefaultAction(VARIANT child) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        Control* c = At(child);
        if (!c) return E_INVALIDARG;
        if (!c->enabled) return S_FALSE;
        c->activate();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_accName(VARIANT, BSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_accValue(VARIANT child, BSTR value) override {
        if (!view_) return CO_E_OBJNOTCONNECTED;
        auto* field = dynamic_cast<TextField*>(At(child));
        if (!field || !field->enabled) return E_NOTIMPL;
        field->setText(value ? value : L"");
        if (field->committed) field->committed();
        return S_OK;
    }

private:
    std::vector<Control*> Exposed() const { return ExposedControls(view_); }
    static bool Self(const VARIANT& v) { return v.vt == VT_I4 && v.lVal == CHILDID_SELF; }
    Control* At(const VARIANT& v) const {
        if (v.vt != VT_I4 || v.lVal <= 0) return nullptr;
        const auto list = Exposed();
        return v.lVal <= (long)list.size() ? list[v.lVal - 1] : nullptr;
    }
    static HRESULT Str(const std::wstring& s, BSTR* out) {
        *out = SysAllocStringLen(s.data(), (UINT)s.size());
        return *out ? S_OK : E_OUTOFMEMORY;
    }
public:
    static std::vector<Control*> ExposedControls(View* view) {
        std::vector<Control*> list;
        if (!view) return list;
        for (auto& c : view->controls())
            if (c->visible && c->accRole() != 0) list.push_back(c.get());
        return list;
    }

private:
    std::atomic<ULONG> refs_{ 1 };
    View* view_;
};

} // namespace

IAccessible* CreateViewAccessible(View* view) { return new ViewAccessible(view); }

void DisconnectViewAccessible(IAccessible* acc) {
    if (!acc) return;
    static_cast<ViewAccessible*>(acc)->Disconnect();
    acc->Release();
}

LONG AccessibleChildId(View* view, const Control* control) {
    const auto list = ViewAccessible::ExposedControls(view);
    for (size_t i = 0; i < list.size(); i++)
        if (list[i] == control) return (LONG)i + 1;
    return 0;
}

} // namespace ui
