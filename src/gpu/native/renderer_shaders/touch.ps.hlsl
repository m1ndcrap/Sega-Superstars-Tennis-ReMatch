// Touch overlay: one control per draw. offset.xy = top-left, z = size (px), w = shape | pressed << 8 | no label << 9 | (1 - squash) * 1000 << 24; rect.xy = stick knob offset
// Shapes: 0 cross (green TOPSPIN), 1 circle, 2 square (red SLICE), 3 triangle; 4-7 L1/L2/R1/R2; 8 options, 9 create; 10-13 d-pad U/D/L/R; 14 stick, 15 superstar, 16 partner, 17 camera, 18 back
static const uint kGlyphs[4] = {0x4927, 0x6BAD, 0x2C97, 0x73E7}; // L, R, 1, 2 (3x5 bitmaps)
static const uint kLetters[9] = {0x7492, 0x7B6F, 0x7BE4, 0x79CF, 0x7497, 0x5FFD, 0x4927, 0x7927, 0x79E7}; // T O P S I N L C E
static const uint kTopspin[7] = {0, 1, 2, 3, 2, 4, 5};
static const uint kSlice[5] = {3, 6, 4, 7, 8};

bool Letter(uint g, int2 cell)
{
  return cell.x >= 0 && cell.x < 3 && cell.y >= 0 && cell.y < 5 && ((kLetters[g] >> (14 - (cell.y * 3 + cell.x))) & 1) != 0;
}

// Centered 3x5 text with one-column spacing; cell = pixel size
bool Word(float2 c, float2 centre, float cell, bool topspin)
{
  const uint count = topspin ? 7 : 5;
  const float width = (count * 4 - 1) * cell;
  const int2 g = int2(floor((c - centre + float2(width * 0.5, 2.5 * cell)) / cell));

  if (g.x < 0 || g.y < 0 || g.y >= 5)
    return false;

  const uint i = uint(g.x) / 4, x = uint(g.x) % 4;

  if (i >= count || x == 3)
    return false;

  return Letter(topspin ? kTopspin[i] : kSlice[i], int2(x, g.y));
}

float Segment(float2 p, float2 a, float2 b)
{
  float2 pa = p - a, ba = b - a;
  float h = saturate(dot(pa, ba) / dot(ba, ba));
  return length(pa - ba * h);
}

bool Glyph(uint g, int2 cell)
{
  return cell.x >= 0 && cell.x < 3 && cell.y >= 0 && cell.y < 5 && ((kGlyphs[g] >> (14 - (cell.y * 3 + cell.x))) & 1) != 0;
}

// 5x7 menu font: shape 64 + glyph, order " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-=.()/"; 35 bits, top-left first, high word = top 3 bits
static const uint2 kFont[43] = {uint2(0x0, 0x0), uint2(0x3, 0xA31FC631), uint2(0x7, 0xA31F463E), uint2(0x3, 0xA308422E), uint2(0x7, 0xA318C63E), uint2(0x7, 0xE10F421F), uint2(0x7, 0xE10F4210), uint2(0x3, 0xA30BC62F), uint2(0x4, 0x631FC631), uint2(0x3, 0x8842108E), uint2(0x1, 0xC4210A4C), uint2(0x4, 0x654C5251), uint2(0x4, 0x2108421F), uint2(0x4, 0x775AC631), uint2(0x4, 0x639ACE31), uint2(0x3, 0xA318C62E), uint2(0x7, 0xA31F4210), uint2(0x3, 0xA318D64D), uint2(0x7, 0xA31F5251), uint2(0x3, 0xE107043E), uint2(0x7, 0xC8421084), uint2(0x4, 0x6318C62E), uint2(0x4, 0x6318C544), uint2(0x4, 0x631AD6AA), uint2(0x4, 0x62A22A31), uint2(0x4, 0x62A21084), uint2(0x7, 0xC222221F), uint2(0x3, 0xA33AE62E), uint2(0x1, 0x1842108E), uint2(0x3, 0xA211111F), uint2(0x7, 0xC441062E), uint2(0x0, 0x8CA97C42), uint2(0x7, 0xE1E0862E), uint2(0x1, 0x910F462E), uint2(0x7, 0xC2222108), uint2(0x3, 0xA317462E), uint2(0x3, 0xA317844C), uint2(0x0, 0xF8000), uint2(0x0, 0x1F07C00), uint2(0x0, 0x18C), uint2(0x0, 0x88842082), uint2(0x2, 0x8210888), uint2(0x0, 0x42222210)};

bool FontBit(uint g, int2 cell)
{
  if (cell.x < 0 || cell.x > 4 || cell.y < 0 || cell.y > 6 || g >= 43)
    return false;

  const uint bit = 34 - uint(cell.y * 5 + cell.x);
  return bit >= 32 ? ((kFont[g].x >> (bit - 32)) & 1) != 0 : ((kFont[g].y >> bit) & 1) != 0;
}

float4 Shade(float4 pos)
{
  const float size = max(float(offset.z), 1.0);
  const float squash = 1.0 - float(uint(offset.w) >> 24) / 1000.0; // (the box's height / its width on the frame: a 16:10 screen shows the 16:9 frame 1/squash taller)
  const float2 c = ((pos.xy - float2(offset.xy)) / float2(size, size * squash)) * 2.0 - 1.0; // -1..1 across the box
  const uint shape = uint(offset.w) & 0xFF;
  const float keep = 1.0 - float((uint(offset.w) >> 16) & 0xFF) / 255.0; // Text fade follows game alpha
  const bool pressed = (uint(offset.w) & 0x100) != 0;
  const bool panel = (uint(offset.w) & 0x400) != 0; // Solid icons on TOUCH CONTROLS panel
  const float3 navy = float3(0.10, 0.36, 0.80);
  const float px = 2.0 / size; // one pixel in box units
  const float r = length(c);
  float fill = 0, edge = 0;

  if (shape == 21)
    return float4(0, 0, 0, 0.6); // Dimmed layout editor background

  // Menu back arrow (25): glossy blue with white rim, brighter when pressed
  if (shape == 25)
  {
    // Signed distances (< 0 inside): triangular head and rounded shaft
    const float k = 0.56 / 0.62;
    const float head = max(c.x + 0.10, (abs(c.y) - (c.x + 0.72) * k) / sqrt(1.0 + k * k));
    const float2 q = abs(c - float2(0.26, 0)) - float2(0.38, 0.17);
    const float shaft = length(max(q, 0)) + min(max(q.x, q.y), 0) - 0.04;
    const float dist = min(head, shaft);

    if (dist > px * 0.5)
      return float4(0, 0, 0, 0);

    if (dist > -2.0 * px)
      return float4(1, 1, 1, 0.95 * keep);

    const float v = saturate((c.y + 0.56) / 1.12);
    float3 blue = lerp(float3(0.62, 0.86, 1.0), float3(0.16, 0.48, 0.92), v);
    blue += v < 0.45 ? 0.12 * (1.0 - v / 0.45) : 0.0;
    return float4(saturate(blue * (pressed ? 1.2 : 1.0)), 0.97 * keep);
  }

  // Player slot (26): gold ring, white rim, brighter fill when selected
  if (shape == 26)
  {
    if (r > 1.0 + px)
      return float4(0, 0, 0, 0);

    if (r > 0.86)
      return float4(1, 1, 1, 0.95);

    if (r > 0.66)
      return float4(1.0, 0.78, 0.12, 0.97);

    return float4(1.0, 0.85, 0.30, pressed ? 0.55 : 0.18);
  }

  // Touch settings panel (22) and buttons (23): rounded rect.zw pixel boxes
  if (shape == 22 || shape == 23)
  {
    const float2 half_size = float2(rect.zw) * 0.5;
    const float corner = min(half_size.x, half_size.y) * (shape == 22 ? 0.18 : 0.36);
    const float2 local = pos.xy - float2(offset.xy);
    const float2 q = abs(local - half_size) - (half_size - corner);
    const float d = length(max(q, 0)) + min(max(q.x, q.y), 0) - corner;

    if (d > 0.5)
      return float4(0, 0, 0, 0);

    if (shape == 22)
      return float4(1, 1, 1, 1); // Opaque panel hides underlying rows

    // Glassy buttons: blue outline, white rim, upper gloss; orange when pressed
    const float aa = saturate(0.5 - d); // Anti-aliased outer edge
    const float rim = max(min(half_size.x, half_size.y) * 0.07, 2.0);

    if (d > -1.2)
      return float4(pressed ? float3(0.62, 0.36, 0.02) : float3(0.04, 0.22, 0.58), 0.95 * aa);

    if (d > -1.2 - rim)
      return float4(1, 1, 1, 0.97);

    const float inner_top = float(offset.y) + 1.2 + rim, inner_h = max(float(rect.w) - 2.0 * (1.2 + rim), 1.0);
    const float v = saturate((pos.y - inner_top) / inner_h); // Glass gradient: 0 top, 1 bottom
    const float3 hi_top = pressed ? float3(1.00, 0.93, 0.62) : float3(0.74, 0.88, 1.00);
    const float3 hi_bot = pressed ? float3(1.00, 0.80, 0.30) : float3(0.40, 0.66, 0.96);
    const float3 lo_top = pressed ? float3(0.98, 0.60, 0.04) : float3(0.03, 0.35, 0.82);
    const float3 lo_bot = pressed ? float3(1.00, 0.74, 0.20) : float3(0.16, 0.56, 0.96);
    float3 col = lerp(lo_top, lo_bot, smoothstep(0.45, 1.0, v));

    // Inset rounded gloss band over the top 45%
    const float inset = max(rim * 0.6, 1.5);
    const float2 g_half = float2(half_size.x - 1.2 - rim - inset, inner_h * 0.225);
    const float2 g_centre = float2(half_size.x, (inner_top - float(offset.y)) + inset * 0.5 + g_half.y);
    const float g_corner = min(g_half.x, g_half.y) * 0.9;
    const float2 gq = abs(local - g_centre) - (g_half - g_corner);
    const float gd = length(max(gq, 0)) + min(max(gq.x, gq.y), 0) - g_corner;
    const float band = saturate(0.5 - gd / 1.5);
    const float3 gloss = lerp(hi_top, hi_bot, saturate((local.y - (g_centre.y - g_half.y)) / max(2.0 * g_half.y, 1.0)));
    col = lerp(col, gloss, band * 0.92);

    return float4(saturate(col), 0.97);
  }

  // Settings row (27): rect.zw pixel box with pale rim and blue gradient
  if (shape == 27)
  {
    const float2 local = pos.xy - float2(offset.xy);

    if (local.x < 0 || local.y < 0 || local.x > float(rect.z) || local.y > float(rect.w))
      return float4(0, 0, 0, 0);

    const float v = local.y / max(float(rect.w), 1.0);
    const float side = saturate(abs(local.x / max(float(rect.z), 1.0) - 0.5) * 2.0); // 0 at center, 1 at edges
    float3 col;

    if (v < 0.07)
      col = float3(0.86, 0.93, 0.99);
    else if (v < 0.50)
      col = lerp(lerp(float3(0.55, 0.71, 0.91), float3(0.67, 0.81, 0.97), side), lerp(float3(0.46, 0.65, 0.89), float3(0.60, 0.77, 0.94), side), (v - 0.07) / 0.43);
    else
      col = lerp(float3(0.09, 0.42, 0.83), float3(0.15, 0.61, 0.91), side * side);

    return float4(col, 0.97);
  }

  // Opaque page (28): style 0 blue settings, 1 teal pause list
  if (shape == 28)
  {
    const float2 local = pos.xy - float2(offset.xy);

    if (local.x < 0 || local.y < 0 || local.x > float(rect.z) || local.y > float(rect.w))
      return float4(0, 0, 0, 0);

    const float v = saturate(local.y / max(float(rect.w), 1.0));
    const uint style = (uint(offset.w) >> 11) & 3;

    if (style == 1)
      return float4(lerp(float3(0.094, 0.46, 0.77), float3(0.135, 0.665, 0.76), pow(v, 0.6)), 1.0);

    return float4(lerp(float3(0.71, 0.847, 0.958), float3(0.875, 0.94, 0.98), v), 1.0);
  }

  // Phone screen (29): rounded rect.zw box inset by rect.x pixels, navy and white rim
  if (shape == 29)
  {
    const float2 local = pos.xy - float2(offset.xy);
    const float2 size = float2(rect.zw), half_size = size * 0.5;
    const float bezel = max(float(rect.x), 2.0);
    const float line_w = max(size.y * 0.012, 2.0);
    const float2 s_half = half_size - bezel;
    const float s_corner = min(s_half.x, s_half.y) * 0.16;
    const float2 sq = abs(local - half_size) - (s_half - s_corner);
    const float sd = length(max(sq, 0)) + min(max(sq.x, sq.y), 0) - s_corner; // < 0 inside the screen

    if (sd > 0.5)
      return float4(0, 0, 0, 0);

    if (sd > -line_w)
      return float4(0.07, 0.22, 0.58, 1.0);

    if (sd > -line_w - 1.5)
      return float4(1, 1, 1, 0.9);

    return float4(1.0, 1.0, 1.0, 0.45);
  }

  // Leader line (30): 2 px navy with white edge; style 0 TL-BR, 1 BL-TR
  if (shape == 30)
  {
    const float2 local = pos.xy - float2(offset.xy);
    const float pad = 3.0;
    const uint style = (uint(offset.w) >> 11) & 3;
    const float2 a = style == 0 ? float2(pad, pad) : float2(pad, float(rect.w) - pad);
    const float2 b = style == 0 ? float2(float(rect.z) - pad, float(rect.w) - pad) : float2(float(rect.z) - pad, pad);
    const float2 ab = b - a;
    const float t = saturate(dot(local - a, ab) / max(dot(ab, ab), 1e-4));
    const float dist = length(local - (a + ab * t));

    if (dist < 1.1)
      return float4(0.07, 0.22, 0.58, 1.0);

    if (dist < 2.3)
      return float4(1, 1, 1, 0.75);

    return float4(0, 0, 0, 0);
  }

  // Value arrow (31): yellow-orange triangle with white rim; style 0 left, 1 right
  if (shape == 31)
  {
    const float2 local = pos.xy - float2(offset.xy);
    const float2 size = float2(rect.zw);
    const uint style = (uint(offset.w) >> 11) & 3;
    const float u = style == 0 ? local.x / max(size.x, 1.0) : 1.0 - local.x / max(size.x, 1.0); // 0 at the tip
    const float v = local.y / max(size.y, 1.0);
    // Distance to triangle edges in pixels
    const float slope = size.y * 0.5 / max(size.x, 1.0);
    const float edge = (u * size.x * slope - abs(v - 0.5) * size.y) / sqrt(1.0 + slope * slope);
    const float d = min(edge, (1.0 - u) * size.x);

    if (d < 0)
      return float4(0, 0, 0, 0);

    if (d < 2.0)
      return float4(1, 1, 1, 0.95);

    return float4(lerp(float3(1.0, 0.86, 0.22), float3(1.0, 0.60, 0.04), saturate(v)), 0.97);
  }

  // Game font glyph (24): rect.x = x0 | y0 << 16, rect.y = x1 | y1 << 16; rect.zw = box size
  if (shape == 24)
  {
    float dims_w, dims_h;
    src.GetDimensions(dims_w, dims_h);
    const float2 p0 = float2(uint(rect.x) & 0xFFFF, uint(rect.x) >> 16), p1 = float2(uint(rect.y) & 0xFFFF, uint(rect.y) >> 16);
    const float2 t = saturate((pos.xy - float2(offset.xy)) / max(float2(rect.zw), 1.0));
    const float4 texel = src.SampleLevel(lin, lerp(p0, p1, t) / float2(dims_w, dims_h), 0);

    // Premultiplied DXT2 font: brightness separates fill and outline; pressed reverses colors
    const float bright = saturate(dot(texel.rgb, float3(0.299, 0.587, 0.114)) / max(texel.a, 0.004));
    const float k = smoothstep(0.25, 0.75, bright);
    const uint style = (uint(offset.w) >> 11) & 3;

    // Title text: cyan-blue gradient with white rim and dark blue shadow
    if (style == 2)
    {
      // Fade the 9 overlapping outline/shadow passes faster to prevent dark buildup
      const float k4 = keep * keep * keep * keep;
      return float4(0.02, 0.06, 0.22, texel.a * 0.9 * k4);
    }

    if (style == 1)
    {
      float3 blue = lerp(float3(0.62, 0.90, 1.0), float3(0.05, 0.38, 0.92), saturate((t.y - 0.18) / 0.6));
      const float band = (t.y - 0.42) / 0.07;
      blue = lerp(blue, float3(0.92, 0.98, 1.0), exp(-band * band) * 0.55); // Gloss band; avoid pow() with a negative base (NaN)
      return float4(lerp(float3(1, 1, 1), blue, k), texel.a * keep);
    }

    const float3 fill = pressed ? lerp(float3(1, 1, 1), float3(0.80, 0.89, 1.0), t.y) : lerp(float3(0.20, 0.45, 0.90), float3(0.04, 0.13, 0.42), t.y);
    const float3 outline = pressed ? float3(0.03, 0.10, 0.34) : float3(1, 1, 1);
    return float4(lerp(outline, fill, k), texel.a * keep);
  }

  // 5x7 glyph in an 8-cell-high box; white when pressed
  if (shape >= 64)
  {
    const float2 u = (c + 1) * 0.5 * 8;
    const int2 cell = int2(floor(u.x - 1.5), floor(u.y - 0.5));
    return FontBit(shape - 64, cell) ? (pressed ? float4(1, 1, 1, keep) : float4(0.08, 0.13, 0.32, keep)) : float4(0, 0, 0, 0);
  }

  if (shape == 14)
  {
    // Stick disc and knob; 1.45x box allows full tilt
    const float rs = r * 1.45;
    const float2 k = (c - float2(rect.xy) / size * 2.0) * 1.45;
    fill = rs < 1.0 ? 0.18 : 0;
    edge = abs(rs - 0.97) < 0.03 + px * 1.45 ? 0.5 : 0;

    if (length(k) < 0.42)
      fill = pressed ? 0.75 : 0.5;

    if (panel) // Blue base/ring, white knob
      return length(k) < 0.42 ? float4(1, 1, 1, 1) : edge > 0 ? float4(navy, 1) : rs < 1.0 ? float4(navy, 0.95) : float4(0, 0, 0, 0);

    return float4(1, 1, 1, max(fill, edge));
  }

  if (shape == 15)
  {
    // Superstar: gold disc and white five-pointed star, brighter when held
    const float a = atan2(c.x, -c.y); // 0 at the top, clockwise
    const float sector = 6.2831853 / 5.0;
    const float t = abs(frac(a / sector + 0.5) - 0.5) * sector; // angle from the nearest point
    const float outer = 0.62, inner = 0.26, half_sector = sector * 0.5;
    // Fold into a half-sector; test the line from outer point to inner notch
    const float2 p = float2(outer, 0), n2 = float2(inner * cos(half_sector), inner * sin(half_sector));
    const float2 d = n2 - p;
    float2 normal = normalize(float2(d.y, -d.x));
    normal = dot(normal, p) < 0 ? -normal : normal;
    const float2 q = r * float2(cos(t), sin(t));
    const bool in_star = dot(normal, q) < dot(normal, p);
    // 0x2000: disabled until meter fills
    const bool off = (uint(offset.w) & 0x2000) != 0;
    const float3 gold = off ? float3(0.55, 0.55, 0.58) : float3(1.0, 0.78, 0.22);
    const float dim = off ? 0.55 : 1.0;

    if (in_star)
      return float4(off ? float3(0.85, 0.85, 0.85) : float3(1, 1, 1), (pressed ? 1.0 : 0.9) * dim);

    if (abs(r - 0.96) < 0.05 + px)
      return float4(gold, (pressed ? 1.0 : 0.85) * dim);

    if (r < 1.0)
      return float4(gold, (panel ? 1.0 : pressed ? 0.7 : 0.4) * dim);

    return float4(0, 0, 0, 0);
  }

  if (shape == 0 || shape == 2)
  {
    // Colored shot buttons with centered labels
    const bool topspin = shape == 0;
    const float3 colour = topspin ? float3(0.16, 0.72, 0.30) : float3(0.86, 0.20, 0.20);

    if (r >= 1.0)
      return float4(0, 0, 0, 0);

    if (abs(r - 0.96) < 0.04 + px)
      return float4(1, 1, 1, pressed ? 0.95 : 0.75);

    if ((uint(offset.w) & 0x200) == 0 && Word(c, float2(0, 0), topspin ? 0.058 : 0.08, topspin)) // 0x200: separate text label
      return float4(1, 1, 1, pressed ? 1.0 : 0.95);

    return float4(colour * (pressed ? 1.25 : 1.0), panel ? 1.0 : pressed ? 0.85 : 0.6);
  }

  const bool label = shape >= 4 && shape <= 7;

  // Button disc or rounded label box; brighter when pressed
  if (label)
  {
    const float2 q = abs(c) - float2(0.75, 0.5);
    const float d = length(max(q, 0)) - 0.2;
    fill = d < 0 ? (pressed ? 0.6 : 0.3) : 0;
    edge = abs(d) < 0.04 + px ? 0.6 : 0;
  }
  else
  {
    fill = r < 1.0 ? (pressed ? 0.6 : 0.3) : 0;
    edge = abs(r - 0.96) < 0.04 + px ? 0.6 : 0;
  }

  float mark = 0;
  const float w = 0.08 + px;

  if (shape == 0)
    mark = (abs(c.x - c.y) < w * 1.414 || abs(c.x + c.y) < w * 1.414) && max(abs(c.x), abs(c.y)) < 0.42 ? 1 : 0;
  else if (shape == 1)
    mark = abs(r - 0.4) < w ? 1 : 0;
  else if (shape == 2)
    mark = abs(max(abs(c.x), abs(c.y)) - 0.36) < w ? 1 : 0;
  else if (shape == 3)
  {
    const float2 a = float2(0, -0.45), b = float2(-0.42, 0.3), d = float2(0.42, 0.3);
    mark = min(Segment(c, a, b), min(Segment(c, b, d), Segment(c, d, a))) < w ? 1 : 0;
  }
  else if (label)
  {
    // Centered L/R and 1/2 glyphs on a 7x5 grid
    const float cell = 0.16;
    const int2 g = int2(floor((c + float2(3.5 * cell, 2.5 * cell)) / cell));
    const uint first = shape <= 5 ? 0 : 1, second = (shape == 4 || shape == 6) ? 2 : 3;
    mark = (Glyph(first, g) || Glyph(second, g - int2(4, 0))) ? 1 : 0;
  }
  else if (shape == 8)
    mark = abs(abs(c.x) - 0.17) < 0.075 + px && abs(c.y) < 0.34 ? 1 : 0; // Pause: two bars
  else if (shape == 9)
    mark = (length(c - float2(-0.25, 0)) < 0.16 || length(c - float2(0.25, 0)) < 0.16) ? 1 : 0;
  else if (shape == 16)
  {
    // Partner icon: figure pointing sideways
    float d = length(c - float2(-0.06, -0.42)) - 0.18;                       // head
    d = min(d, Segment(c, float2(-0.08, -0.22), float2(-0.02, 0.16)) - 0.13); // body
    d = min(d, Segment(c, float2(-0.04, -0.14), float2(0.52, -0.26)) - 0.08); // pointing arm
    d = min(d, Segment(c, float2(-0.08, -0.12), float2(-0.34, 0.16)) - 0.075); // other arm
    d = min(d, Segment(c, float2(-0.02, 0.16), float2(-0.22, 0.58)) - 0.09);  // legs
    d = min(d, Segment(c, float2(-0.02, 0.16), float2(0.24, 0.56)) - 0.09);
    mark = d < 0 ? 1 : 0;
  }
  else if (shape == 17)
  {
    // Camera icon with viewfinder and lens
    const float2 q = abs(c - float2(0, 0.08)) - float2(0.40, 0.25);
    const float body = length(max(q, 0)) + min(max(q.x, q.y), 0) - 0.07;
    const float2 t = abs(c - float2(-0.12, -0.24)) - float2(0.14, 0.07);
    const float bump = length(max(t, 0)) + min(max(t.x, t.y), 0) - 0.03;
    const float lens = length(c - float2(0, 0.08));
    const bool cut = abs(lens - 0.19) < 0.05 + px;
    mark = (min(body, bump) < 0 && !cut) || lens < 0.08 ? 1 : 0;
  }
  else if (shape == 18)
  {
    // Back: left arrow
    const float d = min(Segment(c, float2(-0.36, 0), float2(0.38, 0)), min(Segment(c, float2(-0.38, 0), float2(-0.06, -0.32)), Segment(c, float2(-0.38, 0), float2(-0.06, 0.32))));
    mark = d < 0.07 + px ? 1 : 0;
  }
  else if (shape == 20)
  {
    // Discard: X
    mark = (abs(c.x - c.y) < 0.09 * 1.414 + px || abs(c.x + c.y) < 0.09 * 1.414 + px) && max(abs(c.x), abs(c.y)) < 0.36 ? 1 : 0;
  }
  else if (shape == 19)
  {
    // Confirm: check mark
    const float d = min(Segment(c, float2(-0.40, 0.02), float2(-0.12, 0.30)), Segment(c, float2(-0.12, 0.30), float2(0.42, -0.30)));
    mark = d < 0.08 + px ? 1 : 0;
  }
  else if (shape >= 10 && shape <= 13)
  {
    // D-pad: rotate an upward triangle
    float2 q = shape == 10 ? c : shape == 11 ? float2(c.x, -c.y) : shape == 12 ? float2(c.y, c.x) : float2(c.y, -c.x);
    mark = q.y > -0.4 && q.y < 0.3 && abs(q.x) < (q.y + 0.4) * 0.6 ? 1 : 0;
  }

  if (mark > 0)
    return float4(1, 1, 1, pressed || panel ? 1.0 : 0.85);

  if (panel) // Solid blue disc
    return fill > 0 ? float4(navy, 1) : float4(0, 0, 0, 0);

  return float4(1, 1, 1, max(fill * 0.5, edge));
}

// Panel and buttons (22, 23) fade with their text
float4 main(float4 pos : SV_Position) : SV_Target
{
  const uint shape = uint(offset.w) & 0xFF;
  float4 col = Shade(pos);

  if (shape == 22 || shape == 23)
    col.a *= 1.0 - float((uint(offset.w) >> 16) & 0xFF) / 255.0;

  return col;
}