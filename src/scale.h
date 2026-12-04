// FluxOMT - picture resizing on the CPU, for capture devices (displays are resized on the GPU).
//
// A frame is fitted into the output size with its proportions kept and black bars around it.
// Quality: successive 2:1 box reductions (an exact average of the source pixels), then a bilinear
// pass for the remaining factor, so a 4K source reduced to 1080p is a clean 2x2 average.
#pragma once
#include "camera.h"
#include <cstdint>
#include <vector>

// Resizes one interleaved plane (comps bytes per element: 1 for Y, 2 for NV12 chroma, 4 for BGRX).
void ScalePlane(const uint8_t* src, int sw, int sh, int sstride, int comps,
                uint8_t* dst, int dw, int dh, int dstride);

// Fits a tightly packed frame into dw x dh. The output format is YV12 for 4:2:0 sources, UYVY for
// 4:2:2 sources and BGRX for BGRX. Returns false when the input cannot be handled.
bool ScaleFrame(const uint8_t* src, int sw, int sh, int sstride, PixFmt fmt, int dw, int dh,
                std::vector<uint8_t>& out, int& outStride, PixFmt& outFmt);
