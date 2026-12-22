// DLSSNR-AMD addition: v6_linearize + 1:1 v6_encode in one dispatch (HDR10/PQ or linear, NW==W && NH==H,
// passes==1, Divisor>0, no Preprocess). Writes work0 (RGBA16F) for resolve_commit and either OutputProxy (tiled
// RGBA16F for v6_tiled_io / fallback) or OutputLin (linear RGBA16F buffer under NR_LIN_IO) for the network.
// Rounds the in-register linear value through FP16 before encoding so every bit matches running v6_linearize
// followed by v6_encode.
#include "v6_common.hlsli"

#ifndef NR_LIN_IO
VK_BINDING(5) RWTexture2D<float4> OutputProxy : register(u1);
#endif

float3 WorkHalf3(float3 v) {
  return float3(f16tof32(f32tof16(v.r)), f16tof32(f32tof16(v.g)), f16tof32(f32tof16(v.b)));
}

[numthreads(16, 16, 1)]
void main(uint3 dispatch_id : SV_DispatchThreadID) {
  const uint2 pixel = dispatch_id.xy;
  if (any(pixel >= Size)) return;
  const float4 source = Original.Load(int3(pixel, 0));
  float3 linear_rgb = source.rgb;
  if (Encoding == 2u || Encoding == 4u) linear_rgb = PQToLinear(linear_rgb);
  if (Encoding == 3u) linear_rgb = SrgbDecodeExtended(linear_rgb);
  if (Encoding == 4u) linear_rgb = Bt2020ToBt709(linear_rgb);
  Output[pixel] = float4(linear_rgb, source.a);
  const float3 texel = WorkHalf3(linear_rgb);
  float3 proxy = ((asuint(texel) & 0x7F800000u) != 0x7F800000u
                  ? texel
                  : (texel > 0.0 ? 65504.0 : 0.0));
  proxy = max(proxy, 0.0) / Divisor;
  float m = max(proxy.x, max(proxy.y, proxy.z));
  if (Curve == 1u) {
    const float m2 = m + 0.014 * m / (m + 0.001);
    proxy *= m2 / max(m, 1e-6);
    m = m2;
  }
  [branch]
  if (m > 0.75) {
    proxy *= (0.75 + 0.25 * (1.0 - exp(-5.770780 * (m - 0.75)))) / max(m, 1e-6);
  }
#ifdef NR_LIN_IO
  const float4 s = float4(SrgbEncode(proxy), 1.0);
  OutputLin.Store2((pixel.y * lp8(max(Size.x, 1u)) + pixel.x) * 8u,
                   uint2(VkPackHalf2x16(s.xy), VkPackHalf2x16(s.zw)));
#else
  OutputProxy[pixel] = float4(SrgbEncode(proxy), 1.0);
#endif
}
