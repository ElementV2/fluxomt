#include "camera.h"

#include <dshow.h>
#include <dvdmedia.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>

// The capture graph is: device -> (decoder inserted by DirectShow when needed) -> our own sink.
// The sink is a minimal renderer filter written here: Windows' stock "Sample Grabber" is no
// longer registered on current Windows 11 builds, so nothing below depends on it.

namespace {

constexpr double kFullHdArea = 1920.0 * 1080.0;

void FreeMediaType(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat) CoTaskMemFree(mt.pbFormat);
    if (mt.pUnk) mt.pUnk->Release();
    mt.cbFormat = 0; mt.pbFormat = nullptr; mt.pUnk = nullptr;
}
void DeleteMediaType(AM_MEDIA_TYPE* mt) {
    if (!mt) return;
    FreeMediaType(*mt);
    CoTaskMemFree(mt);
}

bool CopyMediaType(AM_MEDIA_TYPE& dst, const AM_MEDIA_TYPE& src) {
    dst = src;
    dst.pUnk = nullptr;
    dst.pbFormat = nullptr;
    if (src.cbFormat && src.pbFormat) {
        dst.pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(src.cbFormat));
        if (!dst.pbFormat) { dst.cbFormat = 0; return false; }
        std::memcpy(dst.pbFormat, src.pbFormat, src.cbFormat);
    } else {
        dst.cbFormat = 0;
    }
    return true;
}

// Size, frame interval, visible area and colour information from either video header flavour.
struct VideoHeaderInfo {
    BITMAPINFOHEADER bih{};
    REFERENCE_TIME interval = 0;
    RECT target{};
    int matrix = 0;             // 709, 601, or 0 when the source does not say
};
bool VideoHeader(const AM_MEDIA_TYPE& mt, VideoHeaderInfo& out) {
    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER) && mt.pbFormat) {
        const auto* v = reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat);
        out.bih = v->bmiHeader; out.interval = v->AvgTimePerFrame; out.target = v->rcTarget;
        return true;
    }
    if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2) && mt.pbFormat) {
        const auto* v = reinterpret_cast<const VIDEOINFOHEADER2*>(mt.pbFormat);
        out.bih = v->bmiHeader; out.interval = v->AvgTimePerFrame; out.target = v->rcTarget;
        // AMCONTROL_COLORINFO_PRESENT: the upper bits hold a DXVA_ExtendedFormat; transfer matrix at bit 15
        if (v->dwControlFlags & 0x80) {
            const DWORD matrix = (v->dwControlFlags >> 15) & 7;
            out.matrix = matrix == 1 ? 709 : (matrix == 2 || matrix == 3) ? 601 : 0;
        }
        return true;
    }
    return false;
}

const GUID kSubtypeI420 = { 0x30323449, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

// Layouts the VMX encoder takes as they are.
bool SubtypeToFormat(const GUID& sub, PixFmt& fmt) {
    if (sub == MEDIASUBTYPE_NV12)  { fmt = PixFmt::NV12; return true; }
    if (sub == MEDIASUBTYPE_YUY2)  { fmt = PixFmt::YUY2; return true; }
    if (sub == MEDIASUBTYPE_UYVY)  { fmt = PixFmt::UYVY; return true; }
    if (sub == MEDIASUBTYPE_YV12)  { fmt = PixFmt::YV12; return true; }
    if (sub == MEDIASUBTYPE_IYUV || sub == kSubtypeI420) { fmt = PixFmt::I420; return true; }
    if (sub == MEDIASUBTYPE_RGB32) { fmt = PixFmt::BGRX; return true; }
    return false;
}

int SubtypeRank(const GUID& sub) {
    PixFmt f;
    if (SubtypeToFormat(sub, f)) return f == PixFmt::BGRX ? 1 : 3;     // straight to the encoder
    if (sub == MEDIASUBTYPE_MJPG) return 2;                             // needs a decoder
    if (sub == MEDIASUBTYPE_RGB24) return 1;
    return 0;
}

// What the sink hands every frame and every format change to. Runs on DirectShow's streaming thread.
struct FrameTarget {
    virtual void OnMediaType(const AM_MEDIA_TYPE& mt) = 0;
    virtual void OnFrame(const BYTE* data, long length) = 0;
};

class SinkFilter;

class EmptyMediaTypes final : public IEnumMediaTypes {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == IID_IUnknown || riid == IID_IEnumMediaTypes) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --refs_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Next(ULONG, AM_MEDIA_TYPE**, ULONG* fetched) override { if (fetched) *fetched = 0; return S_FALSE; }
    HRESULT STDMETHODCALLTYPE Skip(ULONG) override { return S_FALSE; }
    HRESULT STDMETHODCALLTYPE Reset() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumMediaTypes** out) override { *out = new EmptyMediaTypes(); return S_OK; }
private:
    std::atomic<ULONG> refs_{ 1 };
};

// The single input pin of the sink. Its lifetime is the filter's.
class SinkPin final : public IPin, public IMemInputPin {
public:
    SinkPin(SinkFilter* filter, FrameTarget* target) : filter_(filter), target_(target) {}
    ~SinkPin() { FreeMediaType(type_); }

    bool Connected() const { return connected_ != nullptr; }
    const AM_MEDIA_TYPE& Type() const { return type_; }
    void Detach() { target_.store(nullptr); }

    // IUnknown (delegates the count to the filter)
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin* connector, const AM_MEDIA_TYPE* mt) override;
    HRESULT STDMETHODCALLTYPE Disconnect() override {
        if (!connected_) return S_FALSE;
        connected_.Reset();
        FreeMediaType(type_);
        std::memset(&type_, 0, sizeof(type_));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pin) override {
        if (!pin) return E_POINTER;
        if (!connected_) { *pin = nullptr; return VFW_E_NOT_CONNECTED; }
        *pin = connected_.Get();
        (*pin)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* mt) override {
        if (!mt) return E_POINTER;
        if (!connected_) { std::memset(mt, 0, sizeof(*mt)); return VFW_E_NOT_CONNECTED; }
        return CopyMediaType(*mt, type_) ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* info) override;
    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* dir) override { *dir = PINDIR_INPUT; return S_OK; }
    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* id) override {
        *id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(L"In")));
        if (!*id) return E_OUTOFMEMORY;
        std::memcpy(*id, L"In", sizeof(L"In"));
        return S_OK;
    }
    // Any layout the encoder takes, at any size: a change of size is followed through Receive().
    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* mt) override {
        PixFmt fmt;
        VideoHeaderInfo vh;
        if (!mt || mt->majortype != MEDIATYPE_Video || !SubtypeToFormat(mt->subtype, fmt)) return S_FALSE;
        if (!VideoHeader(*mt, vh) || vh.bih.biWidth < 16 || std::abs(vh.bih.biHeight) < 16) return S_FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes** out) override { *out = new EmptyMediaTypes(); return S_OK; }
    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EndOfStream() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE BeginFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE EndFlush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    // IMemInputPin
    HRESULT STDMETHODCALLTYPE GetAllocator(IMemAllocator** a) override { *a = nullptr; return VFW_E_NO_ALLOCATOR; }
    HRESULT STDMETHODCALLTYPE NotifyAllocator(IMemAllocator*, BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Receive(IMediaSample* sample) override;
    HRESULT STDMETHODCALLTYPE ReceiveMultiple(IMediaSample** samples, long count, long* processed) override {
        long done = 0;
        for (; done < count; done++)
            if (Receive(samples[done]) != S_OK) break;
        if (processed) *processed = done;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReceiveCanBlock() override { return S_FALSE; }

private:
    SinkFilter*   filter_;
    std::atomic<FrameTarget*> target_;
    ComPtr<IPin>  connected_;
    AM_MEDIA_TYPE type_{};
};

class SinkFilter final : public IBaseFilter {
public:
    explicit SinkFilter(FrameTarget* target) : pin_(this, target) {}

    SinkPin& Pin() { return pin_; }
    bool Stopped() const { return state_.load() == State_Stopped; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter || riid == IID_IBaseFilter) {
            *out = static_cast<IBaseFilter*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --refs_; if (!r) delete this; return r; }

    HRESULT STDMETHODCALLTYPE GetClassID(CLSID* id) override { *id = GUID_NULL; return S_OK; }
    HRESULT STDMETHODCALLTYPE Stop() override { state_ = State_Stopped; return S_OK; }
    HRESULT STDMETHODCALLTYPE Pause() override { state_ = State_Paused; return S_OK; }
    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override { state_ = State_Running; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* state) override { *state = state_.load(); return S_OK; }
    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock* clock) override { clock_ = clock; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** clock) override {
        *clock = clock_.Get();
        if (*clock) (*clock)->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** out) override;
    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR id, IPin** pin) override {
        if (id && wcscmp(id, L"In") == 0) { *pin = &pin_; pin_.AddRef(); return S_OK; }
        *pin = nullptr;
        return VFW_E_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* info) override {
        wcscpy_s(info->achName, name_);
        info->pGraph = graph_;
        if (graph_) graph_->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* graph, LPCWSTR name) override {
        graph_ = graph;     // not ref-counted, by DirectShow convention
        wcscpy_s(name_, name ? name : L"");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR*) override { return E_NOTIMPL; }

private:
    ~SinkFilter() = default;
    std::atomic<ULONG> refs_{ 1 };
    std::atomic<FILTER_STATE> state_{ State_Stopped };
    IFilterGraph* graph_ = nullptr;
    wchar_t       name_[MAX_FILTER_NAME] = L"";
    ComPtr<IReferenceClock> clock_;
    SinkPin       pin_;
};

HRESULT STDMETHODCALLTYPE SinkPin::QueryInterface(REFIID riid, void** out) {
    if (riid == IID_IUnknown || riid == IID_IPin) { *out = static_cast<IPin*>(this); AddRef(); return S_OK; }
    if (riid == IID_IMemInputPin) { *out = static_cast<IMemInputPin*>(this); AddRef(); return S_OK; }
    *out = nullptr;
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE SinkPin::AddRef() { return filter_->AddRef(); }
ULONG STDMETHODCALLTYPE SinkPin::Release() { return filter_->Release(); }
HRESULT STDMETHODCALLTYPE SinkPin::QueryPinInfo(PIN_INFO* info) {
    info->pFilter = filter_;
    filter_->AddRef();
    info->dir = PINDIR_INPUT;
    wcscpy_s(info->achName, L"In");
    return S_OK;
}
HRESULT STDMETHODCALLTYPE SinkPin::ReceiveConnection(IPin* connector, const AM_MEDIA_TYPE* mt) {
    if (!connector || !mt) return E_POINTER;
    if (connected_) return VFW_E_ALREADY_CONNECTED;
    if (!filter_->Stopped()) return VFW_E_NOT_STOPPED;
    PIN_DIRECTION dir = PINDIR_INPUT;
    if (FAILED(connector->QueryDirection(&dir)) || dir != PINDIR_OUTPUT) return VFW_E_INVALID_DIRECTION;
    if (QueryAccept(mt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
    FreeMediaType(type_);
    if (!CopyMediaType(type_, *mt)) return E_OUTOFMEMORY;
    connected_ = connector;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE SinkPin::Receive(IMediaSample* sample) {
    if (!sample) return E_POINTER;
    if (filter_->Stopped()) return VFW_E_WRONG_STATE;
    FrameTarget* target = target_.load();
    // A sample may carry a new format (resolution change on a capture card, a virtual camera
    // reconfigured by its application, a decoder changing stride): follow it.
    AM_MEDIA_TYPE* changed = nullptr;
    if (sample->GetMediaType(&changed) == S_OK && changed) {
        if (QueryAccept(changed) == S_OK) {
            FreeMediaType(type_);
            CopyMediaType(type_, *changed);
            if (target) target->OnMediaType(type_);
        }
        DeleteMediaType(changed);
    }
    BYTE* data = nullptr;
    if (target && SUCCEEDED(sample->GetPointer(&data)) && data) target->OnFrame(data, sample->GetActualDataLength());
    return S_OK;
}

class OnePinEnum final : public IEnumPins {
public:
    OnePinEnum(SinkFilter* filter, int index) : filter_(filter), index_(index) { filter_->AddRef(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == IID_IUnknown || riid == IID_IEnumPins) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --refs_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Next(ULONG count, IPin** pins, ULONG* fetched) override {
        ULONG n = 0;
        if (count > 0 && index_ == 0) {
            pins[0] = &filter_->Pin();
            pins[0]->AddRef();
            index_ = 1;
            n = 1;
        }
        if (fetched) *fetched = n;
        return n == count ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG count) override { index_ += (int)count; return index_ > 1 ? S_FALSE : S_OK; }
    HRESULT STDMETHODCALLTYPE Reset() override { index_ = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumPins** out) override { *out = new OnePinEnum(filter_, index_); return S_OK; }
private:
    ~OnePinEnum() { filter_->Release(); }
    std::atomic<ULONG> refs_{ 1 };
    SinkFilter* filter_;
    int index_;
};

HRESULT STDMETHODCALLTYPE SinkFilter::EnumPins(IEnumPins** out) {
    *out = new OnePinEnum(this, 0);
    return S_OK;
}

} // namespace

std::vector<CameraInfo> EnumerateCameras() {
    std::vector<CameraInfo> out;
    ComPtr<ICreateDevEnum> devEnum;
    if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devEnum)))) return out;
    ComPtr<IEnumMoniker> monikers;
    if (devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &monikers, 0) != S_OK || !monikers) return out;
    ComPtr<IMoniker> moniker;
    while (monikers->Next(1, &moniker, nullptr) == S_OK) {
        CameraInfo info;
        ComPtr<IPropertyBag> bag;
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) {
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &v, nullptr)) && v.vt == VT_BSTR && v.bstrVal) info.name = v.bstrVal;
            VariantClear(&v);
        }
        LPOLESTR display = nullptr;
        if (SUCCEEDED(moniker->GetDisplayName(nullptr, nullptr, &display)) && display) {
            info.id = display;
            CoTaskMemFree(display);
        }
        if (!info.id.empty()) {
            if (info.name.empty()) info.name = L"Périphérique vidéo";
            out.push_back(std::move(info));
        }
        moniker.Reset();
    }
    return out;
}

struct CameraCapture::Impl : FrameTarget {
    ComPtr<IGraphBuilder> graph;
    ComPtr<IMediaControl> control;
    ComPtr<IBaseFilter>   source;
    SinkFilter*           sink = nullptr;       // one reference held here
    std::atomic<bool>     open{ false }, wanted{ true };
    HANDLE                abort = nullptr;      // signalled when the caller gives up on Open()

    // geometry of the incoming frames: written before Run() and on the streaming thread only
    CameraFrame geo;
    int    srcStride = 0, srcChromaStride = 0, srcRows = 0, offX = 0, offY = 0;
    bool   bottomUp = false;
    size_t frameBytes = 0;
    std::vector<uint8_t> spare;                 // streaming thread's copy buffer

    mutable std::mutex mx;                      // guards everything below
    std::vector<uint8_t> latest;
    CameraFrame latestGeo;
    bool fresh = false;
    std::wstring error;                         // which step of Open() failed, for diagnostics
    std::atomic<int64_t> lastFrame{ 0 };

    // Computes the layout of `mt` (visible area, strides, plane sizes). False when unusable.
    bool Configure(const AM_MEDIA_TYPE& mt) {
        PixFmt f;
        VideoHeaderInfo vh;
        if (!SubtypeToFormat(mt.subtype, f) || !VideoHeader(mt, vh)) return false;
        const int fullW = vh.bih.biWidth, fullH = std::abs(vh.bih.biHeight);
        if (fullW < 16 || fullH < 16) return false;
        int w = fullW, h = fullH;
        offX = offY = 0;
        // rcTarget, when set, is the visible part of a padded buffer (biWidth is then the stride)
        const RECT& t = vh.target;
        if (t.left >= 0 && t.top >= 0 && t.right > t.left && t.bottom > t.top && t.right <= fullW && t.bottom <= fullH) {
            w = t.right - t.left; h = t.bottom - t.top;
            offX = t.left; offY = t.top;
        }
        CameraFrame g;
        g.fmt = f;
        g.width = w & ~1;
        g.height = h;
        g.colorSpace = vh.matrix;
        bottomUp = false;
        srcRows = fullH;
        switch (f) {
        case PixFmt::NV12:
        case PixFmt::YV12:
        case PixFmt::I420:
            g.height &= ~1;
            offX &= ~1; offY &= ~1;
            srcStride = fullW;
            srcChromaStride = f == PixFmt::NV12 ? fullW : fullW / 2;
            g.stride = g.width;
            frameBytes = (size_t)g.stride * (g.height + g.height / 2);
            break;
        case PixFmt::BGRX:
            bottomUp = vh.bih.biHeight > 0;     // DIB convention
            srcStride = fullW * 4;
            g.stride = g.width * 4;
            frameBytes = (size_t)g.stride * g.height;
            break;
        default:
            offX &= ~1;
            srcStride = ((fullW * 2) + 3) & ~3;
            g.stride = g.width * 2;
            frameBytes = (size_t)g.stride * g.height;
            break;
        }
        geo = g;
        return true;
    }

    void OnMediaType(const AM_MEDIA_TYPE& mt) override {
        if (!Configure(mt)) frameBytes = 0;
    }

    // Called on a DirectShow streaming thread for every frame. The copy happens outside the lock.
    void OnFrame(const BYTE* data, long length) override {
        if (!data || length <= 0 || frameBytes == 0) return;
        lastFrame.store(QpcNow(), std::memory_order_relaxed);
        if (!wanted.load(std::memory_order_relaxed)) return;
        if (spare.size() != frameBytes) spare.resize(frameBytes);
        uint8_t* dst = spare.data();
        const CameraFrame& g = geo;
        if (g.fmt == PixFmt::NV12 || g.fmt == PixFmt::YV12 || g.fmt == PixFmt::I420) {
            const size_t lumaBytes = (size_t)srcStride * srcRows;
            const size_t chromaRows = (size_t)(srcRows + 1) / 2;
            const size_t chromaBytes = g.fmt == PixFmt::NV12 ? (size_t)srcChromaStride * chromaRows : (size_t)srcChromaStride * chromaRows * 2;
            if ((size_t)length < lumaBytes + chromaBytes) return;
            for (int y = 0; y < g.height; y++)
                std::memcpy(dst + (size_t)y * g.stride, data + (size_t)(y + offY) * srcStride + offX, g.width);
            const BYTE* chroma = data + lumaBytes;       // planes start after the full luma plane
            uint8_t* out = dst + (size_t)g.stride * g.height;
            if (g.fmt == PixFmt::NV12) {
                for (int y = 0; y < g.height / 2; y++)
                    std::memcpy(out + (size_t)y * g.stride, chroma + (size_t)(y + offY / 2) * srcChromaStride + offX, g.width);
            } else {
                const int cw = g.width / 2, cs = g.stride / 2;
                for (int plane = 0; plane < 2; plane++) {
                    const BYTE* src = chroma + (size_t)plane * srcChromaStride * chromaRows;
                    uint8_t* to = out + (size_t)plane * cs * (g.height / 2);
                    for (int y = 0; y < g.height / 2; y++)
                        std::memcpy(to + (size_t)y * cs, src + (size_t)(y + offY / 2) * srcChromaStride + offX / 2, cw);
                }
            }
        } else {
            const int bpp = g.fmt == PixFmt::BGRX ? 4 : 2;
            if ((size_t)length < (size_t)srcStride * srcRows) return;
            for (int y = 0; y < g.height; y++) {
                const int row = bottomUp ? srcRows - 1 - (y + offY) : y + offY;
                std::memcpy(dst + (size_t)y * g.stride, data + (size_t)row * srcStride + (size_t)offX * bpp, (size_t)g.width * bpp);
            }
        }
        std::lock_guard<std::mutex> lock(mx);
        latest.swap(spare);
        latestGeo = g;
        fresh = true;
    }

    // A device mode worth trying, best first.
    struct Mode {
        AM_MEDIA_TYPE* mt = nullptr;
        double score = 0;
        REFERENCE_TIME interval = 0;        // frame interval to ask for
    };

    // Ranks the device modes: the largest picture among those reaching the wanted frame rate.
    // MJPEG modes count as Full HD at most: above that, decoding costs more than the picture gains,
    // and a native YUV mode that reaches the frame rate in Full HD is preferred.
    // Many webcams list every mode twice, with a VIDEOINFOHEADER and a VIDEOINFOHEADER2 header;
    // Windows' MJPEG decoder only takes the former, so at equal merit it comes first.
    static std::vector<Mode> RankModes(IAMStreamConfig* config, double wantFps, int wantW, int wantH) {
        std::vector<Mode> list;
        int count = 0, size = 0;
        if (FAILED(config->GetNumberOfCapabilities(&count, &size)) || size != sizeof(VIDEO_STREAM_CONFIG_CAPS)) return list;
        for (int i = 0; i < count; i++) {
            AM_MEDIA_TYPE* mt = nullptr;
            VIDEO_STREAM_CONFIG_CAPS caps{};
            if (FAILED(config->GetStreamCaps(i, &mt, reinterpret_cast<BYTE*>(&caps))) || !mt) continue;
            VideoHeaderInfo vh;
            const int rank = SubtypeRank(mt->subtype);
            if (rank <= 0 || !VideoHeader(*mt, vh) || vh.bih.biWidth < 16 || std::abs(vh.bih.biHeight) < 16) { DeleteMediaType(mt); continue; }
            const REFERENCE_TIME fastest = caps.MinFrameInterval > 0 ? caps.MinFrameInterval : vh.interval;
            const REFERENCE_TIME slowest = caps.MaxFrameInterval > 0 ? caps.MaxFrameInterval : vh.interval;
            const REFERENCE_TIME wanted = (REFERENCE_TIME)(kTicksPerSecond / wantFps);
            const REFERENCE_TIME chosen = std::clamp(wanted, fastest, std::max(fastest, slowest));
            const double fps = chosen > 0 ? (double)kTicksPerSecond / chosen : 0.0;
            double area = (double)vh.bih.biWidth * std::abs(vh.bih.biHeight);
            if (wantW > 0 && wantH > 0) {
                // a chosen output size: the smallest mode that covers it (no upscaling, no wasted
                // decoding), otherwise the largest one below it
                const bool covers = vh.bih.biWidth >= wantW && std::abs(vh.bih.biHeight) >= wantH;
                area = covers ? 2e7 - (area - (double)wantW * wantH) : area;
            } else if (mt->subtype == MEDIASUBTYPE_MJPG && area > kFullHdArea) {
                area = kFullHdArea - 1.0;
            }
            const double score = (fps >= wantFps * 0.98 ? 1e13 : fps * 1e9) + area * 10.0 + rank +
                                 (mt->formattype == FORMAT_VideoInfo ? 0.5 : 0.0);
            list.push_back({ mt, score, chosen });
        }
        std::stable_sort(list.begin(), list.end(), [](const Mode& a, const Mode& b) { return a.score > b.score; });
        return list;
    }

    // Asks the device for `mode`; it may refuse a frame interval it advertised as a range, then
    // its own nominal interval is used.
    static bool ApplyMode(IAMStreamConfig* config, Mode& mode) {
        auto setInterval = [&](REFERENCE_TIME interval) {
            if (mode.mt->formattype == FORMAT_VideoInfo) reinterpret_cast<VIDEOINFOHEADER*>(mode.mt->pbFormat)->AvgTimePerFrame = interval;
            else if (mode.mt->formattype == FORMAT_VideoInfo2) reinterpret_cast<VIDEOINFOHEADER2*>(mode.mt->pbFormat)->AvgTimePerFrame = interval;
        };
        VideoHeaderInfo vh;
        VideoHeader(*mode.mt, vh);
        const REFERENCE_TIME nominal = vh.interval;
        if (mode.interval > 0) setInterval(mode.interval);
        if (SUCCEEDED(config->SetFormat(mode.mt))) return true;
        setInterval(nominal);
        return SUCCEEDED(config->SetFormat(mode.mt));
    }

    bool Fail(const wchar_t* step, HRESULT hr) {
        wchar_t buf[160];
        swprintf_s(buf, L"%s (0x%08X)", step, (unsigned)hr);
        std::lock_guard<std::mutex> lock(mx);
        error = buf;
        return false;
    }

    // Builds the graph device -> (decoder) -> sink, with `mode` when given (else the device's own
    // current mode), and starts it.
    bool Build(IMoniker* moniker, IBindCtx* bind, Mode* mode) {
        HRESULT hr;
        if (FAILED(hr = moniker->BindToObject(bind, nullptr, IID_PPV_ARGS(&source))) || !source) return Fail(L"BindToObject", hr);
        ComPtr<ICaptureGraphBuilder2> builder;
        if (FAILED(hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&graph)))) return Fail(L"FilterGraph", hr);
        if (FAILED(hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&builder)))) return Fail(L"CaptureGraphBuilder2", hr);
        builder->SetFiltergraph(graph.Get());
        sink = new SinkFilter(this);
        if (FAILED(hr = graph->AddFilter(source.Get(), L"Source"))) return Fail(L"AddFilter source", hr);
        if (FAILED(hr = graph->AddFilter(sink, L"FluxOMT sink"))) return Fail(L"AddFilter sink", hr);
        if (mode) {
            ComPtr<IAMStreamConfig> config;
            if (FAILED(builder->FindInterface(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, source.Get(), IID_PPV_ARGS(&config))) || !config ||
                !ApplyMode(config.Get(), *mode))
                return Fail(L"mode refusé", VFW_E_TYPE_NOT_ACCEPTED);
        }
        // The sink only accepts layouts the encoder takes as they are; when the device offers
        // something else (MJPEG webcams...), DirectShow inserts the decoder by itself.
        hr = builder->RenderStream(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, source.Get(), nullptr, sink);
        if (FAILED(hr) || !sink->Pin().Connected())
            hr = builder->RenderStream(nullptr, &MEDIATYPE_Video, source.Get(), nullptr, sink);
        if (FAILED(hr) || !sink->Pin().Connected()) return Fail(L"RenderStream", FAILED(hr) ? hr : E_FAIL);
        if (!Configure(sink->Pin().Type())) return Fail(L"format vidéo", E_FAIL);

        // Webcams lengthen their exposure in dim light and drop to 15 fps or less to do it ("low
        // light compensation"). For a live stream a steady frame rate matters more: ask for it
        // (KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY = 19, value 0 = keep the frame rate).
        ComPtr<IAMCameraControl> camera;
        if (SUCCEEDED(source.As(&camera))) {
            long minV = 0, maxV = 0, step = 0, def = 0, caps = 0;
            if (SUCCEEDED(camera->GetRange(19, &minV, &maxV, &step, &def, &caps)) && minV <= 0 && maxV >= 0)
                camera->Set(19, 0, CameraControl_Flags_Manual);
        }

        // No reference clock: deliver every frame as soon as the device produces it.
        ComPtr<IMediaFilter> mediaFilter;
        if (SUCCEEDED(graph.As(&mediaFilter))) mediaFilter->SetSyncSource(nullptr);
        if (FAILED(hr = graph.As(&control))) return Fail(L"IMediaControl", hr);
        if (FAILED(hr = control->Run())) return Fail(L"Run", hr);
        open = true;
        return true;
    }

    bool Open(const std::wstring& id, int fpsN, int fpsD, int wantW, int wantH) {
        { std::lock_guard<std::mutex> lock(mx); error.clear(); }
        // Only a device that is actually present: the id comes from a settings file, and binding an
        // arbitrary moniker string could instantiate anything.
        bool known = false;
        for (const auto& c : EnumerateCameras())
            if (c.id == id) { known = true; break; }
        if (!known) return Fail(L"périphérique absent", HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED));

        HRESULT hr;
        ComPtr<IBindCtx> bind;
        if (FAILED(hr = CreateBindCtx(0, &bind))) return Fail(L"CreateBindCtx", hr);
        ULONG eaten = 0;
        ComPtr<IMoniker> moniker;
        if (FAILED(hr = MkParseDisplayName(bind.Get(), id.c_str(), &eaten, &moniker)) || !moniker) return Fail(L"MkParseDisplayName", hr);

        // Hardware: rank its modes. A virtual camera already outputs what its application was set
        // to, so it is taken as it is.
        const double wantFps = (double)fpsN / fpsD;
        std::vector<Mode> modes;
        if (id.find(L"@device:sw:") == std::wstring::npos) {
            ComPtr<IBaseFilter> probe;
            if (SUCCEEDED(moniker->BindToObject(bind.Get(), nullptr, IID_PPV_ARGS(&probe))) && probe) {
                ComPtr<ICaptureGraphBuilder2> builder;
                ComPtr<IAMStreamConfig> config;
                if (SUCCEEDED(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&builder))) &&
                    SUCCEEDED(builder->FindInterface(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, probe.Get(), IID_PPV_ARGS(&config))) && config)
                    modes = RankModes(config.Get(), wantFps, wantW, wantH);
            }
        }

        // A mode can be accepted by the device and still not connect (no decoder for that header,
        // bandwidth): try the best few in turn, then the device's own default.
        bool ok = false;
        std::wstring firstError;
        const size_t tries = std::min<size_t>(modes.size(), 6);
        for (size_t i = 0; i <= tries && !ok; i++) {
            // the stream is being stopped: do not start another attempt (each can take seconds)
            if (abort && WaitForSingleObject(abort, 0) == WAIT_OBJECT_0) break;
            Mode* mode = i < tries ? &modes[i] : nullptr;
            ok = Build(moniker.Get(), bind.Get(), mode);
            if (!ok) {
                std::wstring why;
                { std::lock_guard<std::mutex> lock(mx); why = error; }
                if (firstError.empty()) firstError = why;
                Close();
                // a device in use by another application will not open in any mode: stop here
                if (why.find(L"800705AA") != std::wstring::npos || why.find(L"80070005") != std::wstring::npos) break;
            }
        }
        for (Mode& m : modes) DeleteMediaType(m.mt);
        if (!ok) {
            std::lock_guard<std::mutex> lock(mx);
            if (!firstError.empty()) error = firstError;
        }
        return ok;
    }

    void Close() {
        open = false;
        if (control) control->Stop();       // returns once the streaming threads are stopped
        control.Reset();
        if (sink) sink->Pin().Detach();
        if (graph) {
            if (sink) graph->RemoveFilter(sink);
            if (source) graph->RemoveFilter(source.Get());
        }
        if (sink) { sink->Release(); sink = nullptr; }
        source.Reset();
        graph.Reset();
        frameBytes = 0;
        lastFrame = 0;
        std::lock_guard<std::mutex> lock(mx);
        fresh = false;
    }
};

CameraCapture::CameraCapture() : d_(new Impl()) {}
CameraCapture::~CameraCapture() {
    Close();
    delete d_;
}

bool CameraCapture::Open(const std::wstring& id, int fpsN, int fpsD, int wantW, int wantH) {
    Close();
    if (fpsN <= 0 || fpsD <= 0) { fpsN = 60; fpsD = 1; }
    if (d_->Open(id, fpsN, fpsD, wantW, wantH)) return true;
    const std::wstring why = Error();
    d_->Close();
    std::lock_guard<std::mutex> lock(d_->mx);
    d_->error = why;
    return false;
}
void CameraCapture::Close() { d_->Close(); }
bool CameraCapture::IsOpen() const { return d_->open.load(); }
void CameraCapture::SetWanted(bool wanted) {
    if (d_->wanted.exchange(wanted) == wanted || !wanted) return;
    // watched again: a frame copied before the pause must not be shown as the newest one
    std::lock_guard<std::mutex> lock(d_->mx);
    d_->fresh = false;
}
void CameraCapture::SetAbort(HANDLE event) { d_->abort = event; }
int64_t CameraCapture::LastFrameTime() const { return d_->lastFrame.load(std::memory_order_relaxed); }
std::wstring CameraCapture::Error() const {
    std::lock_guard<std::mutex> lock(d_->mx);
    return d_->error;
}
CameraFrame CameraCapture::Format() const {
    std::lock_guard<std::mutex> lock(d_->mx);
    return d_->fresh || d_->latestGeo.width ? d_->latestGeo : d_->geo;
}

bool CameraCapture::Latest(std::vector<uint8_t>& buf, CameraFrame& frame) {
    std::lock_guard<std::mutex> lock(d_->mx);
    if (!d_->fresh) return false;
    buf.swap(d_->latest);
    d_->fresh = false;
    frame = d_->latestGeo;
    return true;
}
