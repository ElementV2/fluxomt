// FluxOMT - desktop (BGRA) -> UYVY 4:2:2, BT.709 limited range, in a single GPU pass.
// One output texel (R8G8B8A8) holds two pixels: R=U, G=Y0, B=V, A=Y1, so the CPU reads back
// 2 bytes per pixel that the VMX encoder consumes directly (no CPU colour conversion at all).
// The pass also scales/letterboxes, handles rotated displays and composites the mouse pointer.

cbuffer Params : register(b0)
{
    float4 uvXform;     // desktopUV = outPixel * xy + zw
    float4 rot;         // textureUV = (dot(rot.xy, d), dot(rot.zw, d)) + rotOfs
    float2 rotOfs;
    float2 deskSize;    // desktop size in pixels (after rotation)
    float4 cursorRect;  // x, y, w, h in desktop pixels; w == 0 hides the pointer
    int    taps;        // supersampling taps per axis when downscaling (1..4)
    int    linearInput; // 1: the desktop is linear scRGB (HDR) and must be encoded to sRGB first
    float  pipLod;      // the level of the camera's mip chain matching its size in the output (0: same size)
    float  pad;
    float4 pipRect;     // a camera laid over the picture: x0, y0, x1, y1 in output pixels (empty: none)
};

Texture2D<float4> desk     : register(t0);
Texture2D<float4> curColor : register(t1);   // rgb + straight alpha
Texture2D<float4> curXor   : register(t2);   // rgb to XOR with the screen (I-beam, inverted pointers)
Texture2D<float4> pip      : register(t3);   // the camera: its own picture with its mip chain, or already at its size
SamplerState      smp      : register(s0);

float4 VS(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float3 Tap(float2 p)
{
    float2 d = p * uvXform.xy + uvXform.zw;
    if (d.x < 0.0 || d.y < 0.0 || d.x > 1.0 || d.y > 1.0)
        return float3(0.0, 0.0, 0.0);

    float2 t = float2(dot(rot.xy, d), dot(rot.zw, d)) + rotOfs;
    float3 c = desk.SampleLevel(smp, t, 0).rgb;
    if (linearInput != 0)
    {
        c = saturate(c);    // SDR white and below; brighter HDR highlights clip
        c = c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    }

    if (cursorRect.z > 0.0)
    {
        float2 cp = d * deskSize - cursorRect.xy;
        if (cp.x >= 0.0 && cp.y >= 0.0 && cp.x < cursorRect.z && cp.y < cursorRect.w)
        {
            int3 ci = int3(int2(cp), 0);
            float4 k = curColor.Load(ci);
            float3 x = curXor.Load(ci).rgb;
            c = lerp(c, k.rgb, k.a);
            c = c + x - 2.0 * c * x;    // exact XOR for the 0/1 masks used by pointers
        }
    }
    return c;
}

float3 Fetch(float2 p)
{
    if (taps <= 1)
        return Tap(p);
    float3 acc = float3(0.0, 0.0, 0.0);
    float inv = 1.0 / (float)taps;
    for (int j = 0; j < taps; j++)
        for (int i = 0; i < taps; i++)
            acc += Tap(p + (float2((float)i, (float)j) + 0.5) * inv - 0.5);
    return acc * inv * inv;
}

// The output pixel p, with the camera over the screen where it is placed.
float3 Pixel(float2 p)
{
    if (p.x >= pipRect.x && p.x < pipRect.z && p.y >= pipRect.y && p.y < pipRect.w)
        return pip.SampleLevel(smp, (p - pipRect.xy) / (pipRect.zw - pipRect.xy), pipLod).rgb;
    return Fetch(p);
}

float4 PS(float4 pos : SV_Position) : SV_Target
{
    float2 p0 = float2(floor(pos.x) * 2.0 + 0.5, pos.y);
    float3 a = Pixel(p0);
    float3 b = Pixel(p0 + float2(1.0, 0.0));

    const float3 kY = float3(0.2126, 0.7152, 0.0722);
    float y0 = dot(a, kY);
    float y1 = dot(b, kY);

    // Chroma is the average of the pixel pair, the same siting the VMX codec itself uses.
    float3 m  = (a + b) * 0.5;
    float  ym = dot(m, kY);
    float  u  = (m.b - ym) / 1.8556;
    float  v  = (m.r - ym) / 1.5748;

    const float yS = 219.0 / 255.0, yO = 16.0 / 255.0;
    const float cS = 224.0 / 255.0, cO = 128.0 / 255.0;
    return float4(u * cS + cO, y0 * yS + yO, v * cS + cO, y1 * yS + yO);
}
