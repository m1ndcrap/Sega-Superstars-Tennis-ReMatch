float4 main(float4 p : SV_Position) : SV_Target {
  uint w, h; src.GetDimensions(w, h);
  float2 rcp = 1.0 / float2(w, h);
  float2 dsz = float2(uint(offset.w) & 0xFFFF, uint(offset.w) >> 16);
  float2 sp = lerp(float2(rect.xy), float2(rect.zw), (p.xy - float2(offset.xy)) / dsz);
  float2 lo = (float2(rect.xy) + 0.5) * rcp, hi = (float2(rect.zw) - 0.5) * rcp;
  float2 tc = sp - 0.5, i0 = floor(tc), f = tc - i0, f2 = f * f, f3 = f2 * f;
  float2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0, w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;
  float2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0, w3 = f3 / 6.0;
  float2 g0 = w0 + w1, g1 = w2 + w3;
  float2 h0 = (i0 - 1.0 + w1 / g0 + 0.5) * rcp, h1 = (i0 + 1.0 + w3 / g1 + 0.5) * rcp;
  h0 = clamp(h0, lo, hi); h1 = clamp(h1, lo, hi);
  float4 c = g0.y * (g0.x * src.SampleLevel(lin, h0, 0) + g1.x * src.SampleLevel(lin, float2(h1.x, h0.y), 0))
          + g1.y * (g0.x * src.SampleLevel(lin, float2(h0.x, h1.y), 0) + g1.x * src.SampleLevel(lin, h1, 0));
  if (offset.z & 1) c = c.bgra;
  return c;
}
