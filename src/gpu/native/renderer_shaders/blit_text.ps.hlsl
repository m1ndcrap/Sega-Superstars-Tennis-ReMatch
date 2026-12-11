static const uint kFont[11] = {0x7b6f, 0x2c97, 0x73e7, 0x73cf, 0x5bc9, 0x79cf, 0x79ef,
                               0x7249, 0x7bef, 0x7bcf, 0x2};
float4 main(float4 p : SV_Position) : SV_Target {
  int2 q = (int2(p.xy) - offset.xy) / max(offset.z, 1) - int2(1, 1);
  uint chars[5]; uint n = 0;
  uint v = uint(offset.w) / 10, t = uint(offset.w) % 10;
  if (v >= 100) chars[n++] = (v / 100) % 10;
  if (v >= 10) chars[n++] = (v / 10) % 10;
  chars[n++] = v % 10; chars[n++] = 10; chars[n++] = t;
  float4 col = float4(0, 0, 0, 0.55);
  if (q.x >= 0 && q.y >= 0 && q.y < 5) {
    uint i = uint(q.x) / 4, x = uint(q.x) % 4;
    if (i < n && x < 3 && ((kFont[chars[i]] >> (14 - (uint(q.y) * 3 + x))) & 1))
      col = float4(1, 1, 1, 1);
  }
  return col;
}
