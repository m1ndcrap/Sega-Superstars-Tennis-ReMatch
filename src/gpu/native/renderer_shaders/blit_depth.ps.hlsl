// The scene's resolved depth (R32) into the glow layer's smaller depth target, so the ball's marker / trail glow hides where the scene hides it. offset.xy = source size, offset.zw = destination size; each pixel the farthest of 4
float main(float4 p : SV_Position) : SV_Depth {
  const float2 k = float2(offset.xy) / float2(offset.zw);
  const float2 a = (floor(p.xy) + 0.25) * k, b = (floor(p.xy) + 0.75) * k;
  const int2 m = offset.xy - 1;
  float d = src.Load(int3(min(int2(a), m), 0)).x;
  d = min(d, src.Load(int3(min(int2(b.x, a.y), m), 0)).x);
  d = min(d, src.Load(int3(min(int2(a.x, b.y), m), 0)).x);
  d = min(d, src.Load(int3(min(int2(b), m), 0)).x);
  return saturate(d);
}
