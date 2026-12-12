// Pont JNI entre Kotlin et libvmx : encodage d'une image de caméra (YUV 4:2:0, avec rotation)
// et décodage d'une image VMX directement dans un Bitmap Android.
#include <jni.h>
#include <android/bitmap.h>
#include <android/log.h>
#include <cstdint>
#include <cstring>
#include <vector>
#include <algorithm>
#include <mutex>

#include "vmxcodec.h"

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "FluxOMT", __VA_ARGS__)

namespace {

struct Codec {
    VMX_INSTANCE* vmx = nullptr;
    int width = 0, height = 0;
    std::vector<uint8_t> nv12;          // image à encoder, NV12, après rotation
};

inline Codec* C(jlong h) { return reinterpret_cast<Codec*>(h); }

// Caméra incrustée : la dernière image de la caméra, tournée et réduite, en BGRX (uint32 B|G<<8|R<<16).
// Écrite par le fil de la caméra, lue par celui de l'écran.
struct Overlay {
    std::mutex mx;
    std::vector<uint32_t> px;
    int w = 0, h = 0;
};

inline uint8_t Clamp(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// Remplit codec->nv12 (largeur x hauteur du codec) depuis les trois plans d'une Image YUV_420_888,
// en tournant de 0, 90, 180 ou 270 degrés dans le sens horaire.
void BuildNV12(Codec* c, const uint8_t* y, int yRow, size_t yCap, const uint8_t* u, const uint8_t* v,
               int uvRow, int uvPixel, size_t uCap, size_t vCap, int srcW, int srcH, int rotation) {
    const int W = c->width, H = c->height;
    uint8_t* dy = c->nv12.data();
    uint8_t* duv = dy + (size_t)W * H;
    const int cw = W / 2, ch = H / 2;
    auto yAt = [&](int sx, int sy) -> uint8_t {
        const size_t o = (size_t)sy * yRow + sx;
        return o < yCap ? y[o] : 0;
    };
    auto uvAt = [&](int sx, int sy, uint8_t& uo, uint8_t& vo) {
        const size_t o = (size_t)sy * uvRow + (size_t)sx * uvPixel;
        uo = o < uCap ? u[o] : 128;
        vo = o < vCap ? v[o] : 128;
    };
    if (rotation == 0) {
        for (int r = 0; r < H; r++) {
            const size_t o = (size_t)r * yRow;
            const size_t n = std::min((size_t)W, o < yCap ? yCap - o : 0);
            memcpy(dy + (size_t)r * W, y + o, n);
            if (n < (size_t)W) memset(dy + (size_t)r * W + n, 0, W - n);
        }
        const bool interleaved = uvPixel == 2 && v == u + 1;        // déjà NV12
        for (int r = 0; r < ch; r++) {
            uint8_t* d = duv + (size_t)r * W;
            if (interleaved) {
                const size_t o = (size_t)r * uvRow;
                const size_t n = std::min((size_t)cw * 2, o < uCap ? uCap - o : 0);
                memcpy(d, u + o, n);
                if (n < (size_t)cw * 2) memset(d + n, 128, cw * 2 - n);
            } else {
                for (int x = 0; x < cw; x++) uvAt(x, r, d[2 * x], d[2 * x + 1]);
            }
        }
        return;
    }
    // Rotation : dst(x, y) lu dans la source aux coordonnées correspondantes.
    for (int dyR = 0; dyR < H; dyR++) {
        uint8_t* d = dy + (size_t)dyR * W;
        for (int x = 0; x < W; x++) {
            int sx, sy;
            if (rotation == 90) { sx = dyR; sy = srcH - 1 - x; }
            else if (rotation == 180) { sx = srcW - 1 - x; sy = srcH - 1 - dyR; }
            else { sx = srcW - 1 - dyR; sy = x; }
            d[x] = yAt(sx, sy);
        }
    }
    const int scw = srcW / 2, sch = srcH / 2;
    for (int r = 0; r < ch; r++) {
        uint8_t* d = duv + (size_t)r * W;
        for (int x = 0; x < cw; x++) {
            int sx, sy;
            if (rotation == 90) { sx = r; sy = sch - 1 - x; }
            else if (rotation == 180) { sx = scw - 1 - x; sy = sch - 1 - r; }
            else { sx = scw - 1 - r; sy = x; }
            uvAt(sx, sy, d[2 * x], d[2 * x + 1]);
        }
    }
}

} // namespace

extern "C" {

JNIEXPORT jlong JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeCreate(JNIEnv*, jclass, jint width, jint height, jint profile, jint colorSpace) {
    VMX_SIZE size{width, height};
    VMX_INSTANCE* vmx = VMX_Create(size, (VMX_PROFILE)profile, (VMX_COLORSPACE)colorSpace);
    if (!vmx) return 0;
    auto* c = new Codec();
    c->vmx = vmx;
    c->width = width;
    c->height = height;
    return reinterpret_cast<jlong>(c);
}

JNIEXPORT void JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeDestroy(JNIEnv*, jclass, jlong h) {
    Codec* c = C(h);
    if (!c) return;
    if (c->vmx) VMX_Destroy(c->vmx);
    delete c;
}

JNIEXPORT void JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeSetQuality(JNIEnv*, jclass, jlong h, jint q) {
    if (h) VMX_SetQuality(C(h)->vmx, q);
}

JNIEXPORT jint JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeGetQuality(JNIEnv*, jclass, jlong h) {
    return h ? VMX_GetQuality(C(h)->vmx) : 0;
}

JNIEXPORT jint JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeGetThreads(JNIEnv*, jclass, jlong h) {
    return h ? VMX_GetThreads(C(h)->vmx) : 0;
}

JNIEXPORT void JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeSetThreads(JNIEnv*, jclass, jlong h, jint n) {
    if (h) VMX_SetThreads(C(h)->vmx, n);
}

// Encode une image YUV_420_888 (plans en ByteBuffer directs). Renvoie la longueur du flux VMX écrit
// dans out, ou 0 ; la longueur de l'aperçu (début du flux) se lit ensuite par nativePreviewLength.
JNIEXPORT jint JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeEncodeYuv(JNIEnv* env, jclass, jlong h,
        jobject yBuf, jint yRow, jobject uBuf, jobject vBuf, jint uvRow, jint uvPixel,
        jint srcW, jint srcH, jint rotation, jbyteArray out) {
    Codec* c = C(h);
    if (!c) return 0;
    auto* y = static_cast<const uint8_t*>(env->GetDirectBufferAddress(yBuf));
    auto* u = static_cast<const uint8_t*>(env->GetDirectBufferAddress(uBuf));
    auto* v = static_cast<const uint8_t*>(env->GetDirectBufferAddress(vBuf));
    if (!y || !u || !v) return 0;
    const size_t yCap = (size_t)env->GetDirectBufferCapacity(yBuf);
    const size_t uCap = (size_t)env->GetDirectBufferCapacity(uBuf);
    const size_t vCap = (size_t)env->GetDirectBufferCapacity(vBuf);
    const bool turned = rotation == 90 || rotation == 270;
    if ((turned ? srcH : srcW) != c->width || (turned ? srcW : srcH) != c->height) return 0;
    c->nv12.resize((size_t)c->width * c->height * 3 / 2);
    BuildNV12(c, y, yRow, yCap, u, v, uvRow, uvPixel, uCap, vCap, srcW, srcH, rotation);
    uint8_t* base = c->nv12.data();
    if (VMX_EncodeNV12(c->vmx, base, c->width, base + (size_t)c->width * c->height, c->width, 0) != VMX_ERR_OK)
        return 0;
    const jsize cap = env->GetArrayLength(out);
    jbyte* dst = static_cast<jbyte*>(env->GetPrimitiveArrayCritical(out, nullptr));
    if (!dst) return 0;
    const int len = VMX_SaveTo(c->vmx, reinterpret_cast<BYTE*>(dst), cap);
    env->ReleasePrimitiveArrayCritical(out, dst, 0);
    return len > 0 ? len : 0;
}

// Encode une image d'écran RGBA (ImageReader RGBA_8888, lignes de rowStride octets) : rouge et bleu
// sont échangés vers BGRX, puis encodés. Renvoie la longueur du flux VMX écrit dans out, ou 0.
JNIEXPORT jlong JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeOverlayCreate(JNIEnv*, jclass) {
    return reinterpret_cast<jlong>(new Overlay());
}

JNIEXPORT void JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeOverlayDestroy(JNIEnv*, jclass, jlong h) {
    delete reinterpret_cast<Overlay*>(h);
}

JNIEXPORT void JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeOverlayClear(JNIEnv*, jclass, jlong h) {
    auto* o = reinterpret_cast<Overlay*>(h);
    if (!o) return;
    std::lock_guard<std::mutex> lock(o->mx);
    o->w = o->h = 0;
}

// Image de caméra YUV_420_888 -> incrustation dstW x dstH (BT.601 pleine échelle, comme les caméras Android).
JNIEXPORT void JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeOverlayUpdate(JNIEnv* env, jclass, jlong h,
        jobject yBuf, jint yRow, jobject uBuf, jobject vBuf, jint uvRow, jint uvPixel,
        jint srcW, jint srcH, jint rotation, jint dstW, jint dstH) {
    auto* o = reinterpret_cast<Overlay*>(h);
    if (!o || dstW <= 0 || dstH <= 0) return;
    auto* y = static_cast<const uint8_t*>(env->GetDirectBufferAddress(yBuf));
    auto* u = static_cast<const uint8_t*>(env->GetDirectBufferAddress(uBuf));
    auto* v = static_cast<const uint8_t*>(env->GetDirectBufferAddress(vBuf));
    if (!y || !u || !v) return;
    const size_t yCap = (size_t)env->GetDirectBufferCapacity(yBuf);
    const size_t uCap = (size_t)env->GetDirectBufferCapacity(uBuf);
    const size_t vCap = (size_t)env->GetDirectBufferCapacity(vBuf);
    const bool turned = rotation == 90 || rotation == 270;
    const int RW = turned ? srcH : srcW, RH = turned ? srcW : srcH;
    std::vector<uint32_t> px((size_t)dstW * dstH);
    for (int dy = 0; dy < dstH; dy++) {
        const int ry = (int)((int64_t)dy * RH / dstH);
        for (int dx = 0; dx < dstW; dx++) {
            const int rx = (int)((int64_t)dx * RW / dstW);
            int sx, sy;
            if (rotation == 90) { sx = ry; sy = srcH - 1 - rx; }
            else if (rotation == 180) { sx = srcW - 1 - rx; sy = srcH - 1 - ry; }
            else if (rotation == 270) { sx = srcW - 1 - ry; sy = rx; }
            else { sx = rx; sy = ry; }
            const size_t yo = (size_t)sy * yRow + sx;
            const size_t co = (size_t)(sy / 2) * uvRow + (size_t)(sx / 2) * uvPixel;
            const int Y = yo < yCap ? y[yo] : 0;
            const int U = (co < uCap ? u[co] : 128) - 128;
            const int V = (co < vCap ? v[co] : 128) - 128;
            const uint8_t R = Clamp(Y + ((359 * V) >> 8));
            const uint8_t G = Clamp(Y - ((88 * U + 183 * V) >> 8));
            const uint8_t B = Clamp(Y + ((454 * U) >> 8));
            px[(size_t)dy * dstW + dx] = (uint32_t)B | ((uint32_t)G << 8) | ((uint32_t)R << 16) | 0xFF000000u;
        }
    }
    std::lock_guard<std::mutex> lock(o->mx);
    o->px.swap(px);
    o->w = dstW;
    o->h = dstH;
}

JNIEXPORT jint JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeEncodeRgba(JNIEnv* env, jclass, jlong h, jobject buf, jint rowStride,
                                                 jint width, jint height, jlong overlay, jint ox, jint oy, jbyteArray out) {
    Codec* c = C(h);
    if (!c || width != c->width || height != c->height) return 0;
    auto* src = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buf));
    if (!src) return 0;
    const size_t cap = (size_t)env->GetDirectBufferCapacity(buf);
    if ((size_t)rowStride * (height - 1) + (size_t)width * 4 > cap) return 0;
    c->nv12.resize((size_t)width * height * 4);           // ici : l'image BGRX
    for (int r = 0; r < height; r++) {
        const uint32_t* s = reinterpret_cast<const uint32_t*>(src + (size_t)r * rowStride);
        uint32_t* d = reinterpret_cast<uint32_t*>(c->nv12.data() + (size_t)r * width * 4);
        for (int x = 0; x < width; x++) {
            const uint32_t q = s[x];
            d[x] = (q & 0xFF00FF00u) | ((q & 0xFFu) << 16) | ((q >> 16) & 0xFFu);
        }
    }
    if (auto* o = reinterpret_cast<Overlay*>(overlay)) {
        std::lock_guard<std::mutex> lock(o->mx);
        const int x0 = std::max(0, ox), y0 = std::max(0, oy);
        const int x1 = std::min(width, ox + o->w), y1 = std::min(height, oy + o->h);
        for (int r = y0; r < y1; r++)
            memcpy(c->nv12.data() + ((size_t)r * width + x0) * 4, o->px.data() + (size_t)(r - oy) * o->w + (x0 - ox),
                   (size_t)(x1 - x0) * 4);
    }
    if (VMX_EncodeBGRX(c->vmx, c->nv12.data(), width * 4, 0) != VMX_ERR_OK) return 0;
    const jsize outCap = env->GetArrayLength(out);
    jbyte* dst = static_cast<jbyte*>(env->GetPrimitiveArrayCritical(out, nullptr));
    if (!dst) return 0;
    const int len = VMX_SaveTo(c->vmx, reinterpret_cast<BYTE*>(dst), outCap);
    env->ReleasePrimitiveArrayCritical(out, dst, 0);
    return len > 0 ? len : 0;
}

JNIEXPORT jint JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativePreviewLength(JNIEnv*, jclass, jlong h) {
    return h ? VMX_GetEncodedPreviewLength(C(h)->vmx) : 0;
}

// Décode une image VMX (entière, ou seulement l'aperçu au 1/8) dans un Bitmap ARGB_8888 de la
// bonne taille. VMX donne du BGRA ; le Bitmap attend RGBA en mémoire : rouge et bleu sont échangés.
JNIEXPORT jboolean JNICALL
Java_fr_fluxomt_android_omt_Vmx_nativeDecodeToBitmap(JNIEnv* env, jclass, jlong h, jbyteArray data, jint offset, jint len,
                                                     jboolean preview, jobject bitmap) {
    Codec* c = C(h);
    if (!c || len <= 0 || offset < 0 || offset + len > env->GetArrayLength(data)) return JNI_FALSE;
    AndroidBitmapInfo info{};
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) return JNI_FALSE;
    jbyte* src = static_cast<jbyte*>(env->GetPrimitiveArrayCritical(data, nullptr));
    if (!src) return JNI_FALSE;
    const VMX_ERR loaded = VMX_LoadFrom(c->vmx, reinterpret_cast<BYTE*>(src) + offset, len);
    env->ReleasePrimitiveArrayCritical(data, src, JNI_ABORT);
    if (loaded != VMX_ERR_OK) return JNI_FALSE;
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || !pixels) return JNI_FALSE;
    const VMX_ERR rc = preview ? VMX_DecodePreviewBGRA(c->vmx, static_cast<BYTE*>(pixels), (int)info.stride)
                               : VMX_DecodeBGRA(c->vmx, static_cast<BYTE*>(pixels), (int)info.stride);
    if (rc == VMX_ERR_OK) {
        for (uint32_t r = 0; r < info.height; r++) {
            uint32_t* p = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(pixels) + (size_t)r * info.stride);
            for (uint32_t x = 0; x < info.width; x++) {
                const uint32_t q = p[x];
                p[x] = (q & 0xFF00FF00u) | ((q & 0xFFu) << 16) | ((q >> 16) & 0xFFu) | 0xFF000000u;
            }
        }
    }
    AndroidBitmap_unlockPixels(env, bitmap);
    return rc == VMX_ERR_OK ? JNI_TRUE : JNI_FALSE;
}

} // extern "C"
