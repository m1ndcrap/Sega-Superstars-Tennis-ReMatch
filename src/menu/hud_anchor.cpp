// Ultrawide HUD anchoring

#include "menu/hud_anchor.h"
#include "menu/be_bytes.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>

#include <format>

namespace sst::menu::hud
{
  namespace
  {
    struct Track
    {
      uint8_t *keys;
      uint16_t count, kind;
      float w, h = 0.0f;

      size_t KeySize() const { return kind == 2 ? 0x38 : kind == 1 ? 0x64
                                                                   : 0x28; } // 1: PART

      float X() const { return count ? RdF(keys + 0xC) : 0.0f; }
      float Y() const { return count ? RdF(keys + 0x10) : 0.0f; }
    };

    struct Object
    {
      uint32_t type;
      std::vector<uint32_t> children;
      float pivot_x = 0.0f; // TXTR: horizontal scaling pivot relative to x
    };
  }

  bool IsHudScene(const std::string &name)
  {
    static const char *kNames[] = {"hud.dat", "hudicons.dat", "spechud.dat", "stadiumig.dat", "ingame.dat"};

    for (const char *n : kNames)
    {
      if (name == n)
        return true;
    }

    return false;
  }

  bool IsEdgeHudScene(const std::string &name)
  {
    return name == "bghuds.dat";
  }

  bool IsSpreadScene(const std::string &name)
  {
    return name == "loading.dat" || name == "charselect.dat";
  }

  namespace
  {
    int Run(uint8_t *d, size_t n, float shift, std::vector<std::string> *log, bool sides, bool edge_only, bool spread);

    thread_local const std::vector<uint32_t> *t_kept = nullptr;

    bool Kept(uint32_t h)
    {
      return t_kept && std::find(t_kept->begin(), t_kept->end(), h) != t_kept->end();
    }
  }

  int Anchor(uint8_t *d, size_t n, float shift, std::vector<std::string> *log, bool sides, bool edge_only)
  {
    return Run(d, n, shift, log, sides, edge_only, false);
  }

  int Spread(uint8_t *d, size_t n, float shift, std::vector<std::string> *log)
  {
    return Run(d, n, shift, log, false, false, true);
  }

  namespace
  {
    int Run(uint8_t *d, size_t n, float shift, std::vector<std::string> *log, bool sides, bool edge_only, bool spread)
    {
      if (shift <= 0.0f)
        return 0;

      // Chunks
      uint8_t *kfrm = nullptr, *objs = nullptr, *scne = nullptr;
      size_t kfrm_size = 0, objs_size = 0, scne_size = 0;

      for (size_t o = 0; o + 16 <= n;)
      {
        const uint32_t tag = Rd32(d + o), csize = Rd32(d + o + 4), dsize = Rd32(d + o + 8);

        if (!tag || csize < 16 || o + 16 + dsize > n)
          break;

        if (tag == Tag("KFRM"))
          kfrm = d + o + 16, kfrm_size = dsize;

        if (tag == Tag("OBJS"))
          objs = d + o + 16, objs_size = dsize;

        if (tag == Tag("SCNE"))
          scne = d + o + 16, scne_size = dsize;

        o += csize;
      }

      if (!kfrm || !objs || !scne || kfrm_size < 4 || objs_size < 12 || scne_size < 0x1C)
        return 0;

      std::map<uint32_t, Track> tracks;

      {
        const uint32_t count = Rd32(kfrm);

        if (4 + size_t(count) * 0x14 > kfrm_size)
          return 0;

        for (uint32_t i = 0; i < count; ++i)
        {
          const uint8_t *e = kfrm + 4 + 0x14 * i;
          Track t{kfrm + Rd32(e + 4), uint16_t((e[8] << 8) | e[9]), uint16_t((e[10] << 8) | e[11]), RdF(e + 12), RdF(e + 16)};

          if (size_t(t.keys - kfrm) + t.count * t.KeySize() > kfrm_size)
            return 0;

          tracks[Rd32(e)] = t;
        }
      }

      std::map<uint32_t, Object> objects;

      {
        const uint32_t count = Rd32(objs + 8);

        if (12 + size_t(count) * 16 > objs_size)
          return 0;

        for (uint32_t i = 0; i < count; ++i)
        {
          const uint8_t *e = objs + 12 + 16 * i;
          const uint32_t off = Rd32(e + 8);
          Object o{Rd32(e + 4), {}};

          if (o.type == Tag("TXTR") && off + 0x34 <= objs_size)
            o.pivot_x = RdF(objs + off + 0x2C);

          if (o.type == Tag("GROP") && off + 0x1C <= objs_size)
          {
            const uint32_t kids = Rd32(objs + off + 0x14), list = Rd32(objs + off + 0x18);

            if (list + 4 * size_t(kids) <= objs_size)
            {
              for (uint32_t c = 0; c < kids; ++c)
                o.children.push_back(Rd32(objs + list + 4 * c));
            }
          }

          objects[Rd32(e)] = std::move(o);
        }
      }

      // Horizontal bounds in layout units: TXTR spans [x, x + w], TEXT uses its anchor, GROP adds child offsets.
      std::function<void(uint32_t, float, int, float &, float &)> extent = [&](uint32_t h, float parent_x, int depth, float &lo, float &hi)
      {
        auto o = objects.find(h);

        if (o == objects.end() || depth > 16)
          return;

        auto t = tracks.find(h);
        const float x = parent_x + (t != tracks.end() ? t->second.X() : 0.0f);

        if (o->second.type == Tag("TXTR"))
        {
          const float w = t != tracks.end() ? std::fabs(t->second.w) : 0.0f;
          lo = std::min(lo, x), hi = std::max(hi, x + w);
        }
        else if (o->second.type == Tag("GORD"))
        {
          // Solid rectangle: width times key scale
          const float w = t != tracks.end() && t->second.count ? std::fabs(t->second.w * RdF(t->second.keys + 0x14)) : 0.0f;
          lo = std::min(lo, x), hi = std::max(hi, x + w);
        }
        else if (o->second.type == Tag("TEXT"))
        {
          lo = std::min(lo, x), hi = std::max(hi, x);
        }
        else if (o->second.type == Tag("GROP"))
        {
          for (uint32_t c : o->second.children)
            extent(c, x, depth + 1, lo, hi);
        }
      };

      // TXTR / GORD bounds from first keyframes: {x0, x1, y0, y1}
      struct Box
      {
        float x0, x1, y0, y1;
      };

      std::function<void(uint32_t, float, float, int, std::vector<Box> &)> boxes = [&](uint32_t h, float parent_x, float parent_y, int depth, std::vector<Box> &out)
      {
        auto o = objects.find(h);

        if (o == objects.end() || depth > 16)
          return;

        auto t = tracks.find(h);
        const bool keyed = t != tracks.end() && t->second.count;
        const float x = parent_x + (keyed ? t->second.X() : 0.0f), y = parent_y + (keyed ? t->second.Y() : 0.0f);

        if (keyed && (o->second.type == Tag("TXTR") || o->second.type == Tag("GORD")))
        {
          const bool gord = o->second.type == Tag("GORD");
          const float w = std::fabs(t->second.w * (gord ? RdF(t->second.keys + 0x14) : 1.0f));
          const float hh = std::fabs(t->second.h * (gord ? RdF(t->second.keys + 0x18) : 1.0f));
          out.push_back({x, x + w, y, y + hh});
        }
        else if (o->second.type == Tag("GROP"))
        {
          for (uint32_t c : o->second.children)
            boxes(c, x, y, depth + 1, out);
        }
      };

      // Detect centred text (x = 0.5), including banners with offset decorations.
      std::function<bool(uint32_t, float, int)> centred_text = [&](uint32_t h, float parent_x, int depth)
      {
        auto o = objects.find(h);

        if (o == objects.end() || depth > 16)
          return false;

        auto t = tracks.find(h);
        const float x = parent_x + (t != tracks.end() ? t->second.X() : 0.0f);

        if (o->second.type == Tag("TEXT"))
          return std::fabs(x - 0.5f) < 0.005f;

        if (o->second.type == Tag("GROP"))
        {
          for (uint32_t c : o->second.children)
          {
            if (centred_text(c, x, depth + 1))
              return true;
          }
        }

        return false;
      };

      // Resting bounds relative to object position; prefer pictures over text, using keys nearest the frame.
      struct Ext
      {
        float lo = 1e9f, hi = -1e9f;
        bool Valid() const { return lo <= hi; }
        void Add(float a, float b) { lo = std::min(lo, a), hi = std::max(hi, b); }
      };

      std::map<uint32_t, std::pair<Ext, Ext>> sizes; // Object -> (picture bounds, text bounds)
      std::function<std::pair<Ext, Ext>(uint32_t, int)> sizes_of;
      std::function<float(uint32_t, const Ext &)> RestX = [&](uint32_t h, const Ext &e)
      {
        auto t = tracks.find(h);

        if (t == tracks.end() || !t->second.count)
          return 0.0f;

        float rest = 0.0f, best = 1e9f, best_abs = 1e9f;

        for (uint16_t k = 0; k < t->second.count; ++k)
        {
          const float x = RdF(t->second.keys + k * t->second.KeySize() + 0xC);
          const float lo = x + (e.Valid() ? e.lo : 0.0f), hi = x + (e.Valid() ? e.hi : 0.0f);
          const float out = std::max({0.0f, -hi, lo - 1.0f});

          if (out < best - 1e-5f || (std::fabs(out - best) <= 1e-5f && std::fabs(x) < best_abs))
            best = out, best_abs = std::fabs(x), rest = x;
        }

        return rest;
      };

      sizes_of = [&](uint32_t h, int depth) -> std::pair<Ext, Ext>
      {
        if (auto it = sizes.find(h); it != sizes.end())
          return it->second;

        std::pair<Ext, Ext> r;
        auto o = objects.find(h);

        if (o == objects.end() || depth > 16)
          return r;

        auto t = tracks.find(h);

        if (o->second.type == Tag("TXTR") || o->second.type == Tag("GORD"))
        {
          if (t != tracks.end() && t->second.count)
          {
            // Scaling about pivot: left = x + pivot (1 - sx)
            const float sx = RdF(t->second.keys + 0x14);
            const float w = t->second.w * sx;
            const float left = o->second.pivot_x * (1.0f - sx);
            r.first.Add(left + std::min(0.0f, w), left + std::max(0.0f, w));
          }
        }
        else if (o->second.type == Tag("TEXT"))
        {
          r.second.Add(0.0f, 0.0f);
        }
        else if (o->second.type == Tag("GROP"))
        {
          for (uint32_t c : o->second.children)
          {
            const auto cs = sizes_of(c, depth + 1);
            const float x = RestX(c, cs.first.Valid() ? cs.first : cs.second);

            if (cs.first.Valid())
              r.first.Add(x + cs.first.lo, x + cs.first.hi);

            if (cs.second.Valid())
              r.second.Add(x + cs.second.lo, x + cs.second.hi);
          }
        }

        sizes[h] = r;
        return r;
      };

      auto Size = [&](uint32_t h)
      {
        const auto s = sizes_of(h, 0);
        return s.first.Valid() ? s.first : s.second;
      };

      // SCNE: u32 count, then {hash, object count, 0, list offset, width, height} per scene.
      std::vector<uint32_t> tops;
      std::map<uint32_t, std::vector<uint32_t>> scenes_of; // Top-level object -> scene indices

      {
        const uint32_t scenes = Rd32(scne);

        if (4 + 24 * size_t(scenes) > scne_size)
          return 0;

        for (uint32_t s = 0; s < scenes; ++s)
        {
          const uint8_t *e = scne + 4 + 24 * s;
          const uint32_t count = Rd32(e + 4), list = Rd32(e + 12);

          if (list + 4 * size_t(count) > scne_size)
            return 0;

          for (uint32_t i = 0; i < count; ++i)
          {
            const uint32_t h = Rd32(scne + list + 4 * i);
            scenes_of[h].push_back(s);

            if (std::find(tops.begin(), tops.end(), h) == tops.end())
              tops.push_back(h);
          }
        }
      }

      int moved = 0;

      if (spread)
      {
        // Spread by distance from frame centre times 2 * shift; true if moved.
        auto spread_one = [&](uint32_t h, float base, bool child) -> bool
        {
          auto t = tracks.find(h);

          if (t == tracks.end() || !t->second.count)
            return false;

          const Ext e = Size(h);

          if (!e.Valid())
            return false;

          const float rest = RestX(h, e), lo = base + rest + e.lo, hi = base + rest + e.hi;

          // Keep wide backgrounds, bars, off-screen elements and runtime-positioned corner elements.
          if (hi - lo > 0.6f || hi < 0.0f || lo > 1.0f || 0.5f * (lo + hi) < 0.08f)
            return false;

          Track &tr = t->second;
          const float mid = base + 0.5f * (e.lo + e.hi);

          // Keep character-select cursors aligned with the fixed grid.
          {
            std::vector<float> xs;

            for (uint16_t k = 0; k < tr.count; ++k)
            {
              const float c = RdF(tr.keys + k * tr.KeySize() + 0xC) + mid;

              if (c >= 0.0f && c <= 1.0f && std::none_of(xs.begin(), xs.end(), [&](float v)
                                                         { return std::fabs(v - c) < 0.002f; }))
                xs.push_back(c);
            }

            if (xs.size() > 4)
              return false;
          }

          // Spread each on-screen key by its centre; use the resting offset for off-screen keys to preserve slides.
          const float rest_delta = (rest + mid - 0.5f) * 2.0f * shift;

          for (uint16_t k = 0; k < tr.count; ++k)
          {
            uint8_t *key = tr.keys + k * tr.KeySize();
            const float x = RdF(key + 0xC);
            const float c = x + mid;
            WrF(key + 0xC, x + (c >= 0.0f && c <= 1.0f ? (c - 0.5f) * 2.0f * shift : rest_delta));
          }

          ++moved;

          if (log)
            log->push_back(std::format("{}{:08X} at rest {:.3f}-{:.3f}: spread by {:+.3f} ({} keys)", child ? "  " : "", h, lo, hi, rest_delta, tr.count));

          return true;
        };

        for (const uint32_t h : tops)
        {
          if (spread_one(h, 0.0f, false))
            continue;

          // Spread wide groups of 2-4 player subgroups individually (character-select banners).
          auto o = objects.find(h);
          auto t = tracks.find(h);

          if (o == objects.end() || o->second.type != Tag("GROP") || t == tracks.end() || !t->second.count)
            continue;

          const auto &kids = o->second.children;

          if (kids.size() < 2 || kids.size() > 4 || std::any_of(kids.begin(), kids.end(), [&](uint32_t c)
                                                                {
            auto co = objects.find(c);
            return co == objects.end() || co->second.type != Tag("GROP"); }))
            continue;

          const Ext e = Size(h);

          if (!e.Valid() || e.hi - e.lo <= 0.6f)
            continue;

          const float base = RestX(h, e);

          for (const uint32_t c : kids)
            spread_one(c, base, true);
        }

        return moved;
      }

      // Keep wide or centred elements in place. Edge-only mode moves outer elements and overlapping companions.
      struct Placed
      {
        float lo = 1e9f, hi = -1e9f;
        float by_centre = 0.0f, side = 0.0f;
        bool runtime = false; // Positioned by the game at runtime
        std::vector<Box> pictures;
      };

      std::map<uint32_t, Placed> placed;

      for (const uint32_t h : tops)
      {
        Placed p;
        extent(h, 0.0f, 0, p.lo, p.hi);
        boxes(h, 0.0f, 0.0f, 0, p.pictures);

        if (p.lo > p.hi || tracks.find(h) == tracks.end())
          continue;

        const float centre = 0.5f * (p.lo + p.hi);

        // Keep origin-based runtime markers aligned with the 3D scene (reticles, score pop-ups).
        p.runtime = sides && std::fabs(centre) < 0.02f && p.hi - p.lo < 0.2f;
        p.by_centre = p.runtime ? 0.0f : !sides || (p.hi - p.lo) > 0.6f || centred_text(h, 0.0f, 0) ? 0.0f
                                     : centre < 0.42f                                               ? -1.0f
                                     : centre > 0.58f                                               ? 1.0f
                                                                                                    : 0.0f;
        p.side = edge_only && ((p.by_centre < 0.0f && p.lo > 0.15f) || (p.by_centre > 0.0f && p.hi < 0.85f)) ? 0.0f : p.by_centre;

        if (Kept(h))
          p.by_centre = p.side = 0.0f;

        placed[h] = p;
      }

      if (edge_only)
      {
        // Compare only elements in the same scene.
        auto same_scene = [&](uint32_t a, uint32_t b)
        {
          for (uint32_t sa : scenes_of[a])
          {
            for (uint32_t sb : scenes_of[b])
            {
              if (sa == sb)
                return true;
            }
          }

          return false;
        };

        // Test individual picture overlap, not overall group bounds.
        auto overlap = [](const Placed &a, const Placed &b)
        {
          constexpr float kTouch = 0.002f;

          for (const Box &p : a.pictures)
          {
            for (const Box &q : b.pictures)
            {
              if (p.x0 <= q.x1 + kTouch && q.x0 <= p.x1 + kTouch && p.y0 <= q.y1 + kTouch && q.y0 <= p.y1 + kTouch)
                return true;
            }
          }

          return false;
        };

        for (bool changed = true; changed;)
        {
          changed = false;

          for (auto &[h, p] : placed)
          {
            if (p.side != 0.0f || p.by_centre == 0.0f)
              continue;

            for (const auto &[h2, q] : placed)
            {
              // Require horizontal containment to keep large decorations centred.
              const bool within = p.lo >= q.lo - 0.01f && p.hi <= q.hi + 0.01f;

              if (q.side == p.by_centre && within && overlap(p, q) && same_scene(h, h2))
              {
                p.side = p.by_centre;
                changed = true;
                break;
              }
            }
          }
        }
      }

      for (const uint32_t h : tops)
      {
        auto pl = placed.find(h);
        auto t = tracks.find(h);

        if (pl == placed.end() || t == tracks.end())
          continue;

        const float lo = pl->second.lo, hi = pl->second.hi, side = pl->second.side;

        if (pl->second.runtime)
        {
          if (log)
            log->push_back(std::format("{:08X} x {:.3f}-{:.3f} -> placed at run time (stays)", h, lo, hi));

          continue;
        }

        if (log)
        {
          log->push_back(std::format("{:08X} x {:.3f}-{:.3f} -> {}", h, lo, hi, side < 0 ? "left" : side > 0 ? "right"
                                                                                                             : "centre"));
        }

        if (side == 0.0f)
        {
          // Move off-screen banner keyframes beyond the wider frame.
          int parked = 0;

          // Park sliding or hidden objects off-screen; preserve groups that straddle the edge.
          std::function<void(uint32_t, float, const std::vector<float> &, Ext, int)> park = [&](uint32_t c, float rest_x, const std::vector<float> &group_xs, Ext parent, int depth)
          {
            auto o = objects.find(c);

            if (o == objects.end() || depth > 16)
              return;

            auto ct = tracks.find(c);
            Ext e = Size(c);
            std::vector<float> xs; // Object keyframe x values

            if (ct != tracks.end())
            {
              for (uint16_t k = 0; k < ct->second.count; ++k)
                xs.push_back(RdF(ct->second.keys + k * ct->second.KeySize() + 0xC));
            }
            else
            {
              xs.push_back(0.0f);
            }

            if (ct != tracks.end() && e.Valid())
            {
              auto off_right = [&](float abs_x)
              {
                return abs_x + e.lo >= 0.98f && abs_x + 0.5f * (e.lo + e.hi) > 1.0f;
              };

              auto off_left = [&](float abs_x)
              {
                return abs_x + e.hi <= 0.02f && abs_x + 0.5f * (e.lo + e.hi) < 0.0f;
              };

              bool on_at_rest = false;

              for (float x : xs)
                on_at_rest |= !off_right(rest_x + x) && !off_left(rest_x + x);

              Track &tr = ct->second;

              for (uint16_t k = 0; k < tr.count; ++k)
              {
                const float x = xs[k];

                for (int dir : {1, -1})
                {
                  auto off = [&](float a)
                  {
                    return dir > 0 ? off_right(a + x) : off_left(a + x);
                  };

                  if (!off(rest_x))
                    continue;

                  bool always = true;

                  for (float g : group_xs)
                    always &= off(g);

                  if (parent.Valid())
                    always &= dir > 0 ? parent.lo >= 0.98f : parent.hi <= 0.02f;

                  // Move hidden objects only if visible in the extra width.
                  const float lo_at = rest_x + x + e.lo, hi_at = rest_x + x + e.hi;
                  const bool shows = dir > 0 ? lo_at < 1.0f + shift - 0.01f : hi_at > -shift + 0.01f;

                  if (on_at_rest || (always && shows))
                  {
                    WrF(tr.keys + k * tr.KeySize() + 0xC, x + float(dir) * shift);
                    ++parked;
                  }

                  break;
                }
              }
            }

            if (o->second.type != Tag("GROP"))
              return;

            const float rest = RestX(c, e);
            std::vector<float> child_xs;

            for (float g : group_xs)
            {
              for (float x : xs)
              {
                if (child_xs.size() < 64)
                  child_xs.push_back(g + x);
              }
            }

            Ext here; // Group bounds at rest

            if (e.Valid())
              here.Add(rest_x + rest + e.lo, rest_x + rest + e.hi);

            for (uint32_t k : o->second.children)
              park(k, rest_x + rest, child_xs, here, depth + 1);
          };

          park(h, 0.0f, std::vector<float>{0.0f}, Ext{}, 0);

          if (parked && log)
            log->push_back(std::format("{:08X}   {} off-screen keyframes moved out", h, parked));

          continue;
        }

        Track &tr = t->second;

        for (uint16_t k = 0; k < tr.count; ++k)
        {
          uint8_t *key = tr.keys + k * tr.KeySize();
          WrF(key + 0xC, RdF(key + 0xC) + side * shift);
        }

        ++moved;
      }

      return moved;
    }
  }
}

namespace sst::menu::hud
{
  const std::vector<uint32_t> &ScoreCardElements()
  {
    // hud.dat bottom-left score card (y 0.72-0.93), player tags and serve speeds; excludes online join text (C49502FC).
    static const std::vector<uint32_t> kCard = {0x30CF8113, 0xD17EE685, 0x28DA4DF7, 0x58B0B1F0, 0x7CCA776A, 0x9B353822, 0xA0DD447A, 0xA4563A8E, 0x0B89FB60, 0x10B75A6C, 0x85EBC47C, 0xB1E67ED6, 0x7875D79A, 0x8DBCE62D, 0x9AF25FA4, 0xE56116ED};
    return kCard;
  }

  void SetKeptInBox(const std::vector<uint32_t> *elements)
  {
    t_kept = elements;
  }

  int MoveScoreCard(uint8_t *d, size_t n, float dx, float dy, std::vector<std::string> *log)
  {
    // SCIS 74EC4D77 / 49634BCE move with their parents; shifting them separately clips columns.
    const std::vector<uint32_t> &card = ScoreCardElements();
    int moved = 0;

    for (size_t o = 0; o + 16 <= n;)
    {
      const uint32_t tag = Rd32(d + o), csize = Rd32(d + o + 4), dsize = Rd32(d + o + 8);

      if (!tag || csize < 16 || o + 16 + dsize > n)
        break;

      if (tag == Tag("KFRM") && dsize >= 4)
      {
        uint8_t *kfrm = d + o + 16;
        const uint32_t count = Rd32(kfrm);

        for (uint32_t i = 0; i < count && 4 + size_t(i + 1) * 0x14 <= dsize; ++i)
        {
          const uint8_t *e = kfrm + 4 + 0x14 * i;
          const uint32_t hash = Rd32(e);

          if (std::find(card.begin(), card.end(), hash) == card.end())
            continue;

          const uint16_t keys = uint16_t((e[8] << 8) | e[9]), kind = uint16_t((e[10] << 8) | e[11]);
          const size_t key_size = kind == 2 ? 0x38 : kind == 1 ? 0x64
                                                               : 0x28;
          uint8_t *k0 = kfrm + Rd32(e + 4);

          if (size_t(k0 - kfrm) + keys * key_size > dsize)
            continue;

          for (uint16_t k = 0; k < keys; ++k)
          {
            WrF(k0 + k * key_size + 0xC, RdF(k0 + k * key_size + 0xC) + dx);
            WrF(k0 + k * key_size + 0x10, RdF(k0 + k * key_size + 0x10) + dy);
          }

          ++moved;

          if (log)
            log->push_back(std::format("{:08X} x {:+.3f} y {:+.3f}", hash, dx, dy));
        }
      }

      o += csize;
    }

    return moved;
  }
}