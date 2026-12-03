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

void FreeMediaType(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat) CoTaskMemFree(mt.pbFormat);
    if (mt.pUnk) mt.pUnk->Release();
    mt.cbFormat = 0; mt.pbFormat = nullptr; mt.pUnk = nullptr;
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

// Extracts size and frame interval from either video header flavour.
bool VideoHeader(const AM_MEDIA_TYPE& mt, BITMAPINFOHEADER& bih, REFERENCE_TIME& interval) {
    if (mt.formattype == FORMAT_VideoInfo && mt.cbFormat >= sizeof(VIDEOINFOHEADER) && mt.pbFormat) {
        const auto* v = reinterpret_cast<const VIDEOINFOHEADER*>(mt.pbFormat);
        bih = v->bmiHeader; interval = v->AvgTimePerFrame;
        return true;
    }
    if (mt.formattype == FORMAT_VideoInfo2 && mt.cbFormat >= sizeof(VIDEOINFOHEADER2) && mt.pbFormat) {
        const auto* v = reinterpret_cast<const VIDEOINFOHEADER2*>(mt.pbFormat);
        bih = v->bmiHeader; interval = v->AvgTimePerFrame;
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

// What the sink hands every frame to.
struct FrameTarget {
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
    void Detach() { target_ = nullptr; }

    // IUnknown (delegates the count to the filter)
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IPin
    HRESULT STDMETHODCALLTYPE Connect(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin* connector, const AM_MEDIA_TYPE* mt) override {
        if (!connector || !mt) return E_POINTER;
        if (connected_) return VFW_E_ALREADY_CONNECTED;
        if (QueryAccept(mt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        FreeMediaType(type_);
        if (!CopyMediaType(type_, *mt)) return E_OUTOFMEMORY;
        connected_ = connector;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Disconnect() override {
        if (!connected_) return S_FALSE;
        connected_.Reset();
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
    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* mt) override {
        PixFmt fmt;
        BITMAPINFOHEADER bih{};
        REFERENCE_TIME interval = 0;
        if (!mt || mt->majortype != MEDIATYPE_Video || !SubtypeToFormat(mt->subtype, fmt)) return S_FALSE;
        if (!VideoHeader(*mt, bih, interval) || bih.biWidth < 16 || std::abs(bih.biHeight) < 16) return S_FALSE;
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
    HRESULT STDMETHODCALLTYPE Receive(IMediaSample* sample) override {
        if (!sample) return E_POINTER;
        BYTE* data = nullptr;
        if (target_ && SUCCEEDED(sample->GetPointer(&data)) && data) target_->OnFrame(data, sample->GetActualDataLength());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReceiveMultiple(IMediaSample** samples, long count, long* processed) override {
        long done = 0;
        for (; done < count; done++)
            if (FAILED(Receive(samples[done]))) break;
        if (processed) *processed = done;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ReceiveCanBlock() override { return S_FALSE; }

private:
    SinkFilter*   filter_;
    FrameTarget*  target_;
    ComPtr<IPin>  connected_;
    AM_MEDIA_TYPE type_{};
};

class SinkFilter final : public IBaseFilter {
public:
    explicit SinkFilter(FrameTarget* target) : pin_(this, target) {}

    SinkPin& Pin() { return pin_; }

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
    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* state) override { *state = state_; return S_OK; }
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
    FILTER_STATE  state_ = State_Stopped;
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

    int    width = 0, height = 0, srcStride = 0, tightStride = 0;
    PixFmt fmt = PixFmt::YUY2;
    bool   bottomUp = false;
    size_t frameBytes = 0;
    std::wstring error;             // which step of Open() failed, for diagnostics

    std::mutex mx;
    std::vector<uint8_t> latest;
    bool fresh = false;
    std::atomic<int64_t> lastFrame{ 0 };

    // Called on a DirectShow streaming thread for every frame.
    void OnFrame(const BYTE* data, long length) override {
        if (!data || length <= 0) return;
        std::lock_guard<std::mutex> lock(mx);
        if (frameBytes == 0) return;
        if (latest.size() != frameBytes) latest.resize(frameBytes);
        uint8_t* dst = latest.data();
        if (fmt == PixFmt::NV12) {
            // luma plane then interleaved chroma plane, repacked without row padding
            const int rows = height + height / 2;
            if ((size_t)length < (size_t)srcStride * rows) return;
            if (srcStride == tightStride) std::memcpy(dst, data, (size_t)tightStride * rows);
            else for (int y = 0; y < rows; y++) std::memcpy(dst + (size_t)y * tightStride, data + (size_t)y * srcStride, tightStride);
        } else if (fmt == PixFmt::YV12 || fmt == PixFmt::I420) {
            // luma plane then two quarter-size chroma planes
            const int cs = srcStride / 2, ct = tightStride / 2, ch = height / 2;
            if ((size_t)length < (size_t)srcStride * height + (size_t)cs * ch * 2) return;
            if (srcStride == tightStride) {
                std::memcpy(dst, data, frameBytes);
            } else {
                for (int y = 0; y < height; y++) std::memcpy(dst + (size_t)y * tightStride, data + (size_t)y * srcStride, tightStride);
                const BYTE* sp = data + (size_t)srcStride * height;
                uint8_t* dp = dst + (size_t)tightStride * height;
                for (int y = 0; y < ch * 2; y++) std::memcpy(dp + (size_t)y * ct, sp + (size_t)y * cs, ct);
            }
        } else {
            if ((size_t)length < (size_t)srcStride * height) return;
            if (!bottomUp && srcStride == tightStride) {
                std::memcpy(dst, data, (size_t)tightStride * height);
            } else {
                for (int y = 0; y < height; y++) {
                    const BYTE* row = data + (size_t)(bottomUp ? height - 1 - y : y) * srcStride;
                    std::memcpy(dst + (size_t)y * tightStride, row, tightStride);
                }
            }
        }
        fresh = true;
        lastFrame.store(QpcNow(), std::memory_order_relaxed);
    }

    // Picks the device mode: largest picture among those reaching the wanted frame rate.
    // Only for hardware: a virtual camera already outputs what its application was set to.
    void ChooseFormat(ICaptureGraphBuilder2* builder, double wantFps) {
        ComPtr<IAMStreamConfig> config;
        if (FAILED(builder->FindInterface(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, source.Get(), IID_PPV_ARGS(&config))) || !config) return;
        int count = 0, size = 0;
        if (FAILED(config->GetNumberOfCapabilities(&count, &size)) || size != sizeof(VIDEO_STREAM_CONFIG_CAPS)) return;
        AM_MEDIA_TYPE* best = nullptr;
        double bestScore = -1.0;
        REFERENCE_TIME bestInterval = 0;
        for (int i = 0; i < count; i++) {
            AM_MEDIA_TYPE* mt = nullptr;
            VIDEO_STREAM_CONFIG_CAPS caps{};
            if (FAILED(config->GetStreamCaps(i, &mt, reinterpret_cast<BYTE*>(&caps))) || !mt) continue;
            BITMAPINFOHEADER bih{};
            REFERENCE_TIME interval = 0;
            const int rank = SubtypeRank(mt->subtype);
            double score = -1.0;
            REFERENCE_TIME chosen = 0;
            if (rank > 0 && VideoHeader(*mt, bih, interval) && bih.biWidth >= 16 && std::abs(bih.biHeight) >= 16) {
                const REFERENCE_TIME fastest = caps.MinFrameInterval > 0 ? caps.MinFrameInterval : interval;
                const REFERENCE_TIME slowest = caps.MaxFrameInterval > 0 ? caps.MaxFrameInterval : interval;
                const REFERENCE_TIME wanted = (REFERENCE_TIME)(kTicksPerSecond / wantFps);
                chosen = std::clamp(wanted, fastest, std::max(fastest, slowest));
                const double fps = chosen > 0 ? (double)kTicksPerSecond / chosen : 0.0;
                const double area = (double)bih.biWidth * std::abs(bih.biHeight);
                // reaching the frame rate matters most, then picture size, then an encoder-native layout
                score = (fps >= wantFps * 0.98 ? 1e12 : fps * 1e9) + area * 10.0 + rank;
            }
            if (score > bestScore) {
                if (best) { FreeMediaType(*best); CoTaskMemFree(best); }
                best = mt; bestScore = score; bestInterval = chosen;
            } else {
                FreeMediaType(*mt);
                CoTaskMemFree(mt);
            }
        }
        if (best) {
            if (bestInterval > 0) {
                if (best->formattype == FORMAT_VideoInfo) reinterpret_cast<VIDEOINFOHEADER*>(best->pbFormat)->AvgTimePerFrame = bestInterval;
                else if (best->formattype == FORMAT_VideoInfo2) reinterpret_cast<VIDEOINFOHEADER2*>(best->pbFormat)->AvgTimePerFrame = bestInterval;
            }
            config->SetFormat(best);
            FreeMediaType(*best);
            CoTaskMemFree(best);
        }
    }

    bool Fail(const wchar_t* step, HRESULT hr) {
        wchar_t buf[160];
        swprintf_s(buf, L"%s (0x%08X)", step, (unsigned)hr);
        error = buf;
        return false;
    }

    bool Open(const std::wstring& id, int fpsN, int fpsD) {
        error.clear();
        HRESULT hr;
        ComPtr<IBindCtx> bind;
        if (FAILED(hr = CreateBindCtx(0, &bind))) return Fail(L"CreateBindCtx", hr);
        ULONG eaten = 0;
        ComPtr<IMoniker> moniker;
        if (FAILED(hr = MkParseDisplayName(bind.Get(), id.c_str(), &eaten, &moniker)) || !moniker) return Fail(L"MkParseDisplayName", hr);
        if (FAILED(hr = moniker->BindToObject(bind.Get(), nullptr, IID_PPV_ARGS(&source))) || !source) return Fail(L"BindToObject", hr);

        ComPtr<ICaptureGraphBuilder2> builder;
        if (FAILED(hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&graph)))) return Fail(L"FilterGraph", hr);
        if (FAILED(hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&builder)))) return Fail(L"CaptureGraphBuilder2", hr);
        builder->SetFiltergraph(graph.Get());
        sink = new SinkFilter(this);
        if (FAILED(hr = graph->AddFilter(source.Get(), L"Source"))) return Fail(L"AddFilter source", hr);
        if (FAILED(hr = graph->AddFilter(sink, L"FluxOMT sink"))) return Fail(L"AddFilter sink", hr);

        if (id.find(L"@device:sw:") == std::wstring::npos) ChooseFormat(builder.Get(), (double)fpsN / fpsD);

        // The sink only accepts layouts the encoder takes as they are; when the device offers
        // something else (MJPEG webcams...), DirectShow inserts the decoder by itself.
        hr = builder->RenderStream(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, source.Get(), nullptr, sink);
        if (FAILED(hr) || !sink->Pin().Connected())
            hr = builder->RenderStream(nullptr, &MEDIATYPE_Video, source.Get(), nullptr, sink);
        if (FAILED(hr) || !sink->Pin().Connected()) return Fail(L"RenderStream", FAILED(hr) ? hr : E_FAIL);

        BITMAPINFOHEADER bih{};
        REFERENCE_TIME interval = 0;
        const AM_MEDIA_TYPE& mt = sink->Pin().Type();
        PixFmt f;
        if (!SubtypeToFormat(mt.subtype, f) || !VideoHeader(mt, bih, interval)) return Fail(L"format video", E_FAIL);

        {
            std::lock_guard<std::mutex> lock(mx);
            fmt = f;
            width = bih.biWidth & ~1;
            height = std::abs(bih.biHeight);
            bottomUp = false;
            if (fmt == PixFmt::NV12 || fmt == PixFmt::YV12 || fmt == PixFmt::I420) {
                height &= ~1;
                srcStride = bih.biWidth; tightStride = width;
                frameBytes = (size_t)tightStride * (height + height / 2);
            } else if (fmt == PixFmt::BGRX) {
                bottomUp = bih.biHeight > 0;        // DIB convention
                srcStride = bih.biWidth * 4; tightStride = width * 4;
                frameBytes = (size_t)tightStride * height;
            } else {
                srcStride = ((bih.biWidth * 2) + 3) & ~3; tightStride = width * 2;
                frameBytes = (size_t)tightStride * height;
            }
        }

        // No reference clock: deliver every frame as soon as the device produces it.
        ComPtr<IMediaFilter> mediaFilter;
        if (SUCCEEDED(graph.As(&mediaFilter))) mediaFilter->SetSyncSource(nullptr);
        if (FAILED(hr = graph.As(&control))) return Fail(L"IMediaControl", hr);
        if (FAILED(hr = control->Run())) return Fail(L"Run", hr);
        return true;
    }

    void Close() {
        if (control) control->Stop();
        control.Reset();
        if (sink) sink->Pin().Detach();
        if (graph) {
            if (sink) graph->RemoveFilter(sink);
            if (source) graph->RemoveFilter(source.Get());
        }
        if (sink) { sink->Release(); sink = nullptr; }
        source.Reset();
        graph.Reset();
        std::lock_guard<std::mutex> lock(mx);
        fresh = false;
        frameBytes = 0;
        lastFrame = 0;
    }
};

CameraCapture::CameraCapture() : d_(new Impl()) {}
CameraCapture::~CameraCapture() {
    Close();
    delete d_;
}

bool CameraCapture::Open(const std::wstring& id, int fpsN, int fpsD) {
    Close();
    if (fpsN <= 0 || fpsD <= 0) { fpsN = 60; fpsD = 1; }
    if (d_->Open(id, fpsN, fpsD)) return true;
    const std::wstring why = d_->error;
    d_->Close();
    d_->error = why;
    return false;
}
void CameraCapture::Close() { d_->Close(); }
bool CameraCapture::IsOpen() const { return d_->control != nullptr; }
int64_t CameraCapture::LastFrameTime() const { return d_->lastFrame.load(std::memory_order_relaxed); }
const std::wstring& CameraCapture::Error() const { return d_->error; }
void CameraCapture::Format(int& width, int& height, PixFmt& fmt) const { width = d_->width; height = d_->height; fmt = d_->fmt; }

bool CameraCapture::Latest(std::vector<uint8_t>& buf, int& width, int& height, int& stride, PixFmt& fmt) {
    std::lock_guard<std::mutex> lock(d_->mx);
    if (!d_->fresh || d_->latest.size() != d_->frameBytes || d_->frameBytes == 0) return false;
    buf.swap(d_->latest);
    d_->fresh = false;
    width = d_->width; height = d_->height; stride = d_->tightStride; fmt = d_->fmt;
    return true;
}
