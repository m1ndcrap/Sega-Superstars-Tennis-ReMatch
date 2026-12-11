float Ign(float2 q) { return frac(52.9829189 * frac(dot(q, float2(0.06711056, 0.00583715)))); }
float4 main(float4 p : SV_Position) : SV_Target {
  // A depth image reduced 2^shift times (offset.z bits 20-21): the farthest of 4 depths per block (reversed: the smallest), as blit_depth.ps; rect.zw = the source region's end
  const uint shift = (uint(offset.z) >> 20) & 3;
  if (shift != 0) {
    const int s = 1 << shift, lo = s / 4, hi = (3 * s) / 4;
    const int2 b = int2(p.xy) * s + offset.xy, m = rect.zw - 1;
    float d = src.Load(int3(min(b + int2(lo, lo), m), 0)).x;
    d = min(d, src.Load(int3(min(b + int2(hi, lo), m), 0)).x);
    d = min(d, src.Load(int3(min(b + int2(lo, hi), m), 0)).x);
    d = min(d, src.Load(int3(min(b + int2(hi, hi), m), 0)).x);
    return float4(d, 0, 0, 1);
  }
  float4 c = src.Load(int3(int2(p.xy) + offset.xy, 0));
  if (offset.z & 1) c = c.bgra;
  if (offset.w != 0) c.rgb = pow(saturate(c.rgb), asfloat(offset.w));
  if ((uint(offset.z) >> 17) & 1) c.rgb = saturate(c.rgb + (Ign(p.xy) + Ign(p.xy + float2(47.0, 17.0)) - 1.0) / 255.0);
  return c;
}
