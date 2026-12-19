// RenoDX-equivalent parity decode (Playbook section 9.3).
// Reads Original (linear FP16), Proxy and Neural (sRGB-encoded UNORM) and
// reconstructs Final (linear FP16) with luminance restoration, OkLab hue
// correction and the AP1 gamut clamp. Must stay identical to
// src/parity/RenoDxParityCodec.cpp.

#include "HdrColor.hlsli"
cbuffer ParityParams : register(b0)
{
    float4 paritySettings; // x=paperWhiteScale y=transferStrength z=colorStrength w=unused
    uint4 parityDimensions; // x=width y=height w=bypass HDR highlight protection
};

Texture2D<float4> originalTex : register(t0);
Texture2D<float4> proxyTex : register(t1);
Texture2D<float4> neuralTex : register(t2);
RWTexture2D<float4> finalTex : register(u0);

float SrgbDecode1(float c)
{
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

float3 SrgbDecode(float3 c)
{
    return float3(SrgbDecode1(c.r), SrgbDecode1(c.g), SrgbDecode1(c.b));
}

float Luminance(float3 rgb)
{
    return dot(rgb, float3(0.212639, 0.715169, 0.072192));
}

[numthreads(16, 16, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    if (dispatchThreadId.x >= parityDimensions.x || dispatchThreadId.y >= parityDimensions.y) {
        return;
    }

    const float4 originalSample = originalTex[dispatchThreadId.xy];
    const float3 original = max(originalSample.rgb, 0.0) / paritySettings.x;
    const float3 proxy = SrgbDecode(proxyTex[dispatchThreadId.xy].rgb);
    const float3 neural = SrgbDecode(neuralTex[dispatchThreadId.xy].rgb);
    if(paritySettings.w>0.5){
        finalTex[dispatchThreadId.xy]=float4(HdrRestore(originalSample.rgb,proxy,neural,parityDimensions.w==0),originalSample.a);return;
    }

    const float originalY = Luminance(original);
    const float proxyY = Luminance(proxy);
    const float neuralY = Luminance(neural);

    float ratio;
    if (originalY < proxyY) {
        ratio = originalY / proxyY;
    }
    else {
        const float newY = neuralY + max(0.0, originalY - proxyY);
        ratio = neuralY > 0.0 ? newY / neuralY : 0.0;
    }

    // Since neural >= 0 (from UNORM sRGB) and ratio >= 0, OkLab scaling is homogeneous:
    // ToOkLab(neural * ratio) == cbrt(ratio) * ToOkLab(neural), so HueOkLab preserves
    // neural * ratio exactly and kBt709ToAp1 has all non-negative entries (ClampAp1 is identity).
    const float3 scaled = neural * ratio;
    if (paritySettings.y >= 1.0 && paritySettings.z >= 1.0) {
        finalTex[dispatchThreadId.xy] = float4(scaled * paritySettings.x, originalSample.a);
        return;
    }
    const float3 upgraded = lerp(original, scaled, paritySettings.y);

    const float upgradedY = Luminance(upgraded);
    const float finalRatio = originalY == 0.0 ? 1.0 : upgradedY / originalY;
    const float3 luminanceOnly = original * finalRatio;
    const float3 result = lerp(luminanceOnly, upgraded, paritySettings.z);

    finalTex[dispatchThreadId.xy] = float4(result * paritySettings.x, originalSample.a);
}
