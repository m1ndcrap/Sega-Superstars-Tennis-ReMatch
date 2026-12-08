float4 main(float4 p : SV_Position) : SV_Target {
  int2 at = int2(p.xy) + offset.xy;
  uint n = max((uint(offset.z) >> 8) & 0xFF, 1u);
  float4 c = src.Load(at, 0);
  if (((uint(offset.z) >> 16) & 1) == 0) {
    for (uint i = 1; i < n; ++i) c += src.Load(at, i);
    c /= float(n);
  }
  if (offset.z & 1) c = c.bgra;
  if (offset.w != 0) c.rgb = pow(saturate(c.rgb), asfloat(offset.w));
  return c;
}
