float4 main(float4 p : SV_Position) : SV_Target0 {
  float d = p.w;
  float band = frac(d * 0.1);
  float edge = saturate(1.0 - 40.0 * (abs(ddx(p.z)) + abs(ddy(p.z))));
  float3 c = float3(0.35 + 0.65 * band, 0.5 + 0.5 * sin(d * 0.37), 1.0 - 0.6 * band);
  return float4(c * (0.4 + 0.6 * edge), 1.0);
}
