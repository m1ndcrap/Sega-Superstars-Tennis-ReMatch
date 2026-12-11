static float2 lo_uv, hi_uv;
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float3 S(float2 uv) { return src.SampleLevel(lin, clamp(uv, lo_uv, hi_uv), 0).rgb; }
float4 main(float4 p : SV_Position) : SV_Target {
  uint w, h; src.GetDimensions(w, h);
  float2 rcp = 1.0 / float2(w, h);
  lo_uv = (float2(rect.xy) + 0.5) * rcp;
  hi_uv = (float2(rect.zw) - 0.5) * rcp;
  float2 uv = (floor(p.xy) + float2(offset.xy) + 0.5) * rcp;
  float4 m = src.SampleLevel(lin, uv, 0);
  float nw = Luma(S(uv + float2(-0.5, -0.5) * rcp));
  float ne = Luma(S(uv + float2(0.5, -0.5) * rcp));
  float sw = Luma(S(uv + float2(-0.5, 0.5) * rcp));
  float se = Luma(S(uv + float2(0.5, 0.5) * rcp));
  float lm = Luma(m.rgb);
  float lo = min(lm, min(min(nw, ne), min(sw, se)));
  float hi = max(lm, max(max(nw, ne), max(sw, se)));
  float4 c = m;
  if (hi - lo >= max(0.0312, hi * 0.125)) {
    float2 dir = float2(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));
    float reduce = max((nw + ne + sw + se) * (0.25 * 0.125), 1.0 / 128.0);
    float k = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
    dir = clamp(dir * k, -8.0, 8.0) * rcp;
    float3 a = 0.5 * (S(uv + dir * (1.0 / 3.0 - 0.5)) + S(uv + dir * (2.0 / 3.0 - 0.5)));
    float3 b = a * 0.5 + 0.25 * (S(uv - dir * 0.5) + S(uv + dir * 0.5));
    float lb = Luma(b);
    c.rgb = (lb < lo || lb > hi) ? a : b;
  }
  if (offset.z & 1) c = c.bgra;
  return c;
}
