// FluxOMT - runtime binding to the VMX codec (libvmx.dll, MIT licensed, shipped with OMT).
// Encoding ourselves (instead of handing raw frames to libomt) gives us a real bitrate target,
// lets us skip encoding entirely when the picture is static, and keeps the encoder off the capture thread.
#pragma once
#include "common.h"
#include <type_traits>

struct VmxSize { int width; int height; };

constexpr int kVmxProfileOmtHq = 199;
constexpr int kVmxColorSpaceBt709 = 709;
constexpr int kVmxColorSpaceBt601 = 601;

struct VmxApi {
    void* (*Create)(VmxSize, int profile, int colorSpace) = nullptr;
    void  (*Destroy)(void*) = nullptr;
    int   (*EncodeUYVY)(void*, uint8_t* src, int stride, int interlaced) = nullptr;
    int   (*EncodeYUY2)(void*, uint8_t* src, int stride, int interlaced) = nullptr;
    int   (*EncodeBGRX)(void*, uint8_t* src, int stride, int interlaced) = nullptr;
    int   (*EncodeNV12)(void*, uint8_t* srcY, int strideY, uint8_t* srcUV, int strideUV, int interlaced) = nullptr;
    int   (*EncodeYV12)(void*, uint8_t* srcY, int strideY, uint8_t* srcU, int strideU, uint8_t* srcV, int strideV, int interlaced) = nullptr;
    int   (*SaveTo)(void*, uint8_t* dst, int maxLen) = nullptr;
    int   (*GetQuality)(void*) = nullptr;
    void  (*SetQuality)(void*, int) = nullptr;
    void  (*SetEncodingParameters)(void*, int frameMin, int frameMax, int minQuality, int dcShift) = nullptr;
    int   (*GetThreads)(void*) = nullptr;
    void  (*SetThreads)(void*, int) = nullptr;

    bool Load() {
        if (Create) return true;
        // already loaded by full path at start-up (main.cpp): never searched for on disk
        HMODULE dll = GetModuleHandleW(L"libvmx.dll");
        if (!dll) return false;
        auto bind = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name));
            return fn != nullptr;
        };
        bool ok = bind(Create, "VMX_Create");
        ok &= bind(Destroy, "VMX_Destroy");
        ok &= bind(EncodeUYVY, "VMX_EncodeUYVY");
        ok &= bind(EncodeYUY2, "VMX_EncodeYUY2");
        ok &= bind(EncodeBGRX, "VMX_EncodeBGRX");
        ok &= bind(EncodeNV12, "VMX_EncodeNV12");
        ok &= bind(EncodeYV12, "VMX_EncodeYV12");
        ok &= bind(SaveTo, "VMX_SaveTo");
        ok &= bind(GetQuality, "VMX_GetQuality");
        ok &= bind(SetQuality, "VMX_SetQuality");
        ok &= bind(SetEncodingParameters, "VMX_SetEncodingParameters");
        ok &= bind(GetThreads, "VMX_GetThreads");
        ok &= bind(SetThreads, "VMX_SetThreads");
        if (!ok) Create = nullptr;
        return ok;
    }
};
