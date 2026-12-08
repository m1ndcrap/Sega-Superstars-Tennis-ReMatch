// Settings: add EXTRAS above SAVE / LOAD (desktop; settings_row.h)

#include "menu/scene_format.h"
#include "menu/scene_patches.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <set>

#include <format>

namespace sst::menu::scenes
{
  using namespace scene;

  namespace
  {
    // Cursor group BAD62344: six row groups (bar, label), chosen bar, highlight and pointer.
    constexpr uint32_t kCursor = 0xBAD62344;
    constexpr uint32_t kRows[6] = {0xC98FD5F5, 0x05101B5F, 0xE414F539, 0x0F4E118D, 0x55C609EA, 0x2E3929EE};
    constexpr uint32_t kChosenBar = 0x60B9B44F, kHighlight = 0xF9D7909F, kPointer = 0xA275ABA9;

    // Timeline: intro to 43; 4 -> 5: 79-88; 5 -> 0: 88-97 (row 0 at 93); selections from 98, row 4: 224-261, row 5: 262-301; ends at 321.
    constexpr uint32_t kIntroEnd = 43, kDown45 = 79, kOn5 = 88, kWrapEnd = 97, kWrapHalf = 93, kChosenStart = 98, kChoose5 = 262, kChosen5 = 301, kLast = 321;

    // New animations: 5 -> 6, 6 -> 0, select 6; reuse existing durations.
    constexpr uint32_t kDown = 400, kWrap = 410, kChoose = 420;

    // Y threshold separating row positions from the title.
    constexpr float kTitleY = 0.2f;

    using Keys = std::vector<Bytes>;
    using MapY = std::function<float(uint32_t frame, float y)>;

    uint32_t Frame(const Track &t, int k) { return Rd32(t.keys.data() + size_t(k) * t.KeySize() + 4); }

    // Interpolate the track at frame.
    Bytes Eval(const Track &t, uint32_t frame)
    {
      const size_t n = t.KeySize();
      int a = -1, b = -1;

      for (int k = 0; k < t.count; ++k)
      {
        const uint32_t f = Frame(t, k);

        if (f <= frame && (a < 0 || f >= Frame(t, a)))
          a = k;

        if (f > frame && (b < 0 || f < Frame(t, b)))
          b = k;
      }

      if (a < 0)
        a = b;

      Bytes key(t.keys.data() + a * n, t.keys.data() + (a + 1) * n);

      if (b < 0 || b == a)
        return key;

      const uint8_t *kb = t.keys.data() + b * n;
      const float fa = float(Frame(t, a)), fb = float(Frame(t, b));
      const float u = fb > fa ? (float(frame) - fa) / (fb - fa) : 0.0f;

      for (size_t off : {0xCu, 0x10u, 0x14u, 0x18u})
        WrF(key.data() + off, RdF(key.data() + off) + u * (RdF(kb + off) - RdF(key.data() + off)));

      for (size_t c = 8; c < 12; ++c)
        key[c] = uint8_t(std::lround(key[c] + u * (int(kb[c]) - int(key[c]))));

      return key;
    }

    Bytes Make(Bytes key, uint32_t label, uint32_t frame, float y)
    {
      if (label)
        Wr32(key.data(), label);

      Wr32(key.data() + 4, frame);
      WrF(key.data() + 0x10, y);
      return key;
    }

    // Copy frames [from, to] to at, remapping y.
    void Copy(const Track &src, uint32_t from, uint32_t to, uint32_t at, const MapY &map, Keys &out)
    {
      const Bytes a = Eval(src, from), b = Eval(src, to);
      out.push_back(Make(a, 0, at, map(from, RdF(a.data() + 0x10))));

      for (int k = 0; k < src.count; ++k)
      {
        const uint32_t f = Frame(src, k);

        if (f > from && f < to)
        {
          const uint8_t *key = src.keys.data() + size_t(k) * src.KeySize();
          out.push_back(Make(Bytes(key, key + src.KeySize()), 0, at + f - from, map(f, RdF(key + 0x10))));
        }
      }

      out.push_back(Make(b, 0, at + to - from, map(to, RdF(b.data() + 0x10))));
    }

    // Hold the source state at frame from at to until.
    void Hold(const Track &src, uint32_t frame, uint32_t at, uint32_t until, const MapY &map, Keys &out)
    {
      const Bytes k = Eval(src, frame);
      const float y = map(frame, RdF(k.data() + 0x10));
      out.push_back(Make(k, 0, at, y));
      out.push_back(Make(k, 0, until, y));
    }

    void SetKeys(Track &t, const Keys &keys)
    {
      t.keys.clear();

      for (const Bytes &k : keys)
        t.keys.insert(t.keys.end(), k.begin(), k.end());

      t.count = uint16_t(keys.size());
    }

    void Append(Track &t, const Keys &keys)
    {
      for (const Bytes &k : keys)
        t.keys.insert(t.keys.end(), k.begin(), k.end());

      t.count = uint16_t(t.count + keys.size());
    }
  }

  bool AddSettingsRow(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const SettingsRow &row, Bytes &out_dat, Bytes &out_rel, std::string &error)
  {
    Scene s;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : {row.row, row.bar, row.label})
    {
      if (s.used.count(h))
        return error = std::format("hash {:08X} in use (already added?)", h), false;
    }

    // Row parts: group, bar, label
    std::vector<std::vector<uint32_t>> parts;

    for (uint32_t g : kRows)
    {
      if (!s.objects.count(g) || s.objects[g].type != Tag("GROP") || s.objects[g].children.size() != 2)
        return error = std::format("row {:08X}", g), false;

      const auto &kids = s.objects[g].children;

      if (!s.objects.count(kids[0]) || !s.objects.count(kids[1]) || s.objects[kids[0]].type != Tag("TXTR") || s.objects[kids[1]].type != Tag("TEXT"))
        return error = std::format("row {:08X} parts", g), false;

      parts.push_back({g, kids[0], kids[1]});
    }

    // Validate cursor subtree tracks and frame limits.
    const std::set<uint32_t> highlight = {kChosenBar, kHighlight, kPointer};
    std::set<uint32_t> expected = highlight;

    for (const auto &p : parts)
      expected.insert(p.begin(), p.end());

    if (!s.objects.count(kCursor) || std::set<uint32_t>(s.objects[kCursor].children.begin(), s.objects[kCursor].children.end()).size() != 9)
      return error = "cursor group", false;

    expected.insert(kCursor);

    for (uint32_t h : expected)
    {
      if (!s.tracks.count(h) || s.tracks[h].count < 1)
        return error = std::format("object {:08X} has no keys", h), false;

      const Track &t = s.tracks[h];

      for (int k = 0; k < t.count; ++k)
      {
        if (Frame(t, k) > kLast)
          return error = std::format("object {:08X} keyed at {} (already added?)", h, Frame(t, k)), false;
      }
    }

    for (uint32_t c : s.objects[kCursor].children)
    {
      if (!expected.count(c))
        return error = std::format("unexpected object {:08X}", c), false;
    }

    const std::map<uint32_t, Track> orig = s.tracks;
    auto src = [&](int r, int p) -> const Track &
    { return orig.at(parts[r][p]); };

    // Row spacing: resting row 5 minus row 4 (group y = 0).
    float dy[3] = {0.0f, 0.0f, 0.0f};

    for (int p = 1; p < 3; ++p)
    {
      dy[p] = RdF(Eval(src(5, p), kIntroEnd).data() + 0x10) - RdF(Eval(src(4, p), kIntroEnd).data() + 0x10);

      if (!(dy[p] > 0.05f && dy[p] < 0.15f))
        return error = std::format("row spacing {:.3f}", dy[p]), false;
    }

    // Shift row positions down n rows; keep title positions.
    auto down = [](float d, int n) -> MapY
    { return [d, n](uint32_t, float y)
      { return y >= kTitleY ? y + float(n) * d : y; }; };
    const MapY same = [](uint32_t, float y)
    { return y; };
    const MapY bar_down = down(dy[1], 1);
    const MapY bar_down_until_half = [d = dy[1]](uint32_t f, float y)
    { return f < kWrapHalf && y >= kTitleY ? y + d : y; };

    // Clone SAVE / LOAD for EXTRAS (row 5).
    const uint32_t copies[3] = {row.row, row.bar, row.label};

    for (int p = 0; p < 3; ++p)
    {
      Object o = s.objects[parts[5][p]];
      o.order = s.next_order++;
      o.children.clear();

      if (p == 0)
        Wr32(o.blob.data(), copies[p]);
      else if (o.blob.size() >= 12)
        Wr32(o.blob.data() + 8, copies[p]);

      if (p == 2 && o.blob.size() >= 8)
        Wr32(o.blob.data() + 4, row.text);

      s.objects[copies[p]] = std::move(o);
      Track t = orig.at(parts[5][p]);
      t.order = s.next_order++;
      s.tracks[copies[p]] = std::move(t);
      s.used.insert(copies[p]);
    }

    s.objects[row.row].children = {row.bar, row.label};
    s.parent[row.bar] = row.row;
    s.parent[row.label] = row.row;
    InsertAfter(s, kRows[5], row.row);

    // Rows 0-4: keep existing keys; reuse row 5 states for new animations.
    for (int r = 0; r < 5; ++r)
    {
      for (int p = 0; p < 3; ++p)
      {
        Keys k;
        Hold(src(r, p), kOn5, kDown, kDown + kOn5 - kDown45, same, k);
        Copy(src(r, p), kOn5, kWrapEnd, kWrap, same, k);
        Copy(src(r, p), kChoose5, kChosen5, kChoose, same, k);
        Append(s.tracks[parts[r][p]], k);
      }
    }

    // EXTRAS: reuse row 4 animations shifted down, and stay normal during 6 -> 0.
    for (int p = 0; p < 3; ++p)
    {
      Keys k;
      Copy(src(4, p), kDown45, kOn5, kDown, down(dy[p], 1), k);
      Hold(src(5, p), kDown45, kWrap, kWrap + kWrapEnd - kOn5, same, k);
      Copy(src(4, p), kChoose5, kChosen5, kChoose, down(dy[p], 1), k);
      Append(s.tracks[copies[p]], k);
    }

    // SAVE / LOAD (row 6): shift row 5 keys down, stay unhighlighted on old navigation frames, and fade when EXTRAS is selected.
    for (int p = 0; p < 3; ++p)
    {
      const MapY down1 = down(dy[p], 1);
      Keys k;
      Copy(src(5, p), 0, kIntroEnd - 1, 0, down1, k);
      Hold(src(5, p), kIntroEnd, kIntroEnd, kWrapEnd, down1, k);
      Copy(src(5, p), kChosenStart, kChoose5 - 1, kChosenStart, down1, k);
      Copy(src(4, p), kChoose5, kChosen5, kChoose5, down(dy[p], 2), k);
      Copy(src(5, p), kChosen5 + 1, kLast, kChosen5 + 1, down1, k);
      Copy(src(5, p), kDown45, kOn5, kDown, down1, k);
      Copy(src(5, p), kOn5, kWrapEnd, kWrap, down1, k);
      Copy(src(5, p), kChoose5, kChosen5, kChoose, down1, k);
      Track &t = s.tracks[parts[5][p]];
      SetKeys(t, k);
    }

    // Shift highlight down one row; keep chosen bar fixed during navigation.
    for (uint32_t h : highlight)
    {
      Keys k;
      Copy(orig.at(h), kDown45, kOn5, kDown, h == kChosenBar ? same : bar_down, k);
      Copy(orig.at(h), kOn5, kWrapEnd, kWrap, h == kChosenBar ? same : bar_down_until_half, k);
      Copy(orig.at(h), kChoose5, kChosen5, kChoose, bar_down, k);
      Append(s.tracks[h], k);
    }

    // Add cursor keys for the script.
    {
      Track &t = s.tracks[kCursor];
      const Bytes key(t.Key(0), t.Key(0) + t.KeySize());
      const float y = RdF(key.data() + 0x10);
      Append(t, {Make(key, row.down_from, kDown, y), Make(key, row.down_to, kDown + kOn5 - kDown45, y), Make(key, row.wrap_from, kWrap, y), Make(key, row.wrap_to, kWrap + kWrapEnd - kOn5, y), Make(key, row.choose_from, kChoose, y), Make(key, row.choose_to, kChoose + kChosen5 - kChoose5, y)});
    }

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }
}