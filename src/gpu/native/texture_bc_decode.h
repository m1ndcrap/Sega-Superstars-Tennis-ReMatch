// CPU decoding of BC1-BC5 (DXT1 / DXT3 / DXT5 / DXT5A / DXN) for GPUs without BC support.
// Output formats: RGBA8 (BC1-3), R8 (BC4), R8G8 (BC5).
// Each little-endian block produces 4x4 row-major texels.

#pragma once

#include <cstdint>
#include <cstring>

namespace sst::native::bc_decode
{
  // BC1 colour palette (BC2 / BC3 always use four colours)
  inline void ColourBlock(const uint8_t *b, bool four_colour, uint8_t out[16][4])
  {
    const uint16_t c0 = uint16_t(b[0] | (b[1] << 8)), c1 = uint16_t(b[2] | (b[3] << 8));
    const uint32_t bits = uint32_t(b[4]) | (uint32_t(b[5]) << 8) | (uint32_t(b[6]) << 16) | (uint32_t(b[7]) << 24);
    uint8_t pal[4][4];

    auto expand = [](uint16_t c, uint8_t *p)
    {
      const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, bl = c & 31;
      p[0] = uint8_t((r << 3) | (r >> 2));
      p[1] = uint8_t((g << 2) | (g >> 4));
      p[2] = uint8_t((bl << 3) | (bl >> 2));
      p[3] = 255;
    };

    expand(c0, pal[0]);
    expand(c1, pal[1]);

    if (four_colour || c0 > c1)
    {
      for (int i = 0; i < 3; ++i)
      {
        pal[2][i] = uint8_t((2 * pal[0][i] + pal[1][i] + 1) / 3);
        pal[3][i] = uint8_t((pal[0][i] + 2 * pal[1][i] + 1) / 3);
      }

      pal[2][3] = pal[3][3] = 255;
    }
    else
    {
      for (int i = 0; i < 3; ++i)
        pal[2][i] = uint8_t((pal[0][i] + pal[1][i]) / 2);

      pal[2][3] = 255;
      pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0; // Transparent black
    }

    for (int i = 0; i < 16; ++i)
      std::memcpy(out[i], pal[(bits >> (2 * i)) & 3], 4);
  }

  // Decode an 8-byte BC3 / BC4 alpha block
  inline void AlphaBlock(const uint8_t *b, uint8_t out[16])
  {
    const uint32_t a0 = b[0], a1 = b[1];
    uint64_t bits = 0;

    for (int i = 0; i < 6; ++i)
      bits |= uint64_t(b[2 + i]) << (8 * i);

    uint8_t pal[8];
    pal[0] = uint8_t(a0);
    pal[1] = uint8_t(a1);

    if (a0 > a1)
    {
      for (uint32_t i = 1; i < 7; ++i)
        pal[1 + i] = uint8_t(((7 - i) * a0 + i * a1 + 3) / 7);
    }
    else
    {
      for (uint32_t i = 1; i < 5; ++i)
        pal[1 + i] = uint8_t(((5 - i) * a0 + i * a1 + 2) / 5);

      pal[6] = 0;
      pal[7] = 255;
    }

    for (int i = 0; i < 16; ++i)
      out[i] = pal[(bits >> (3 * i)) & 7];
  }

  enum class Kind : uint8_t
  {
    kBC1,
    kBC2,
    kBC3,
    kBC4,
    kBC5
  };

  inline uint32_t Channels(Kind k) { return k == Kind::kBC4 ? 1 : k == Kind::kBC5 ? 2
                                                                                  : 4; }

  // Decode 16 texels, each Channels(k) bytes
  inline void Decode(Kind k, const uint8_t *b, uint8_t *texels)
  {
    switch (k)
    {
    case Kind::kBC1:
    {
      uint8_t c[16][4];
      ColourBlock(b, false, c);
      std::memcpy(texels, c, 64);
      break;
    }

    case Kind::kBC2:
    {
      uint8_t c[16][4];
      ColourBlock(b + 8, true, c);

      for (int i = 0; i < 16; ++i)
      {
        const uint32_t a = (b[i / 2] >> (4 * (i & 1))) & 15;
        c[i][3] = uint8_t(a | (a << 4));
      }

      std::memcpy(texels, c, 64);
      break;
    }

    case Kind::kBC3:
    {
      uint8_t c[16][4], a[16];
      ColourBlock(b + 8, true, c);
      AlphaBlock(b, a);

      for (int i = 0; i < 16; ++i)
        c[i][3] = a[i];

      std::memcpy(texels, c, 64);
      break;
    }

    case Kind::kBC4:
      AlphaBlock(b, texels);
      break;

    case Kind::kBC5:
    {
      uint8_t r[16], g[16];
      AlphaBlock(b, r);
      AlphaBlock(b + 8, g);

      for (int i = 0; i < 16; ++i)
      {
        texels[2 * i] = r[i];
        texels[2 * i + 1] = g[i];
      }

      break;
    }
    }
  }
}