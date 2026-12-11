// Scene patches: menu rows, list arrows, layout transforms and scroll thumb texture

#include "menu/scene_format.h"
#include "menu/scene_patches.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>

#include <format>

namespace sst::menu::scenes
{
  using namespace scene;

  // Add QUIT below OPTIONS (SSTMainMenu.DAT, scene 83D07B85; see scene_patches.h)
  bool AddMainMenuRow(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const MainMenuRow &row, Bytes &out_dat, Bytes &out_rel, std::string &error)
  {
    // Xbox LIVE template: parent group -> animated row and highlight groups
    constexpr uint32_t kLiveParent = 0x244E79C8, kLiveRow = 0xDE3CBB75, kLiveHighlight = 0x028A51FF;
    constexpr uint32_t kOptionsParent = 0xADD85F3F; // Last category: OPTIONS
    constexpr uint32_t kCursorBar = 0x67B9D635;     // One key per category (script table labels)
    constexpr uint32_t kDescription = 0xC2B6DFEA;   // Description panel
    constexpr uint32_t kOptionsBarLabel = 0xD90AE79C;
    constexpr uint32_t kScene = 0x83D07B85;
    Scene s;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : {kLiveParent, kLiveRow, kLiveHighlight, kOptionsParent, kCursorBar, kDescription})
    {
      if (!s.objects.count(h) || !s.tracks.count(h))
        return error = std::format("object {:08X} missing", h), false;
    }

    if (s.objects.count(row.parent))
      return error = "already added", false;

    auto key_y = [&](uint32_t h, int k = 0)
    { return RdF(s.tracks[h].Key(k) + 0x10); };

    // Row spacing: OPTIONS y minus Xbox LIVE y
    const float dy = key_y(kOptionsParent) - key_y(kLiveParent);

    if (!(dy > 0.05f && dy < 0.1f))
      return error = std::format("row spacing {:.3f}", dy), false;

    // Find the OPTIONS cursor key; append a key below it
    Track &bar = s.tracks[kCursorBar];
    int bar_options = -1;

    for (int k = 0; k < bar.count; ++k)
    {
      if (Rd32(bar.Key(k)) == kOptionsBarLabel)
        bar_options = k;
    }

    if (bar_options < 0 || bar.kind != 0)
      return error = "cursor bar keys", false;

    // Clone the Xbox LIVE subtree with new hashes
    std::vector<uint32_t> new_hashes = {row.parent, row.row, row.highlight};

    for (uint32_t i = 0; i < 8; ++i)
      new_hashes.push_back(row.first_child + i);

    for (uint32_t h : new_hashes)
    {
      if (s.used.count(h))
        return error = std::format("hash {:08X} in use", h), false;
    }

    uint32_t next_child = row.first_child;

    std::function<bool(uint32_t, uint32_t)> clone = [&](uint32_t from, uint32_t to) -> bool
    {
      Object o = s.objects[from];
      o.order = s.next_order++;
      const bool at8 = o.type == Tag("TEXT") || o.type == Tag("TXTR");

      if (o.blob.size() < (at8 ? 12u : 4u))
        return false;

      Wr32(o.blob.data() + (at8 ? 8 : 0), to);

      if (o.type == Tag("TEXT"))
        Wr32(o.blob.data() + 4, row.text);

      std::vector<uint32_t> kids = o.children;
      o.children.clear();
      s.objects[to] = std::move(o);
      s.used.insert(to);

      if (s.tracks.count(from))
      {
        Track t = s.tracks[from];
        t.order = s.next_order++;
        s.tracks[to] = std::move(t);
      }

      for (uint32_t k : kids)
      {
        uint32_t nk;

        if (k == kLiveRow)
          nk = row.row;
        else if (k == kLiveHighlight)
          nk = row.highlight;
        else if (next_child < row.first_child + 8)
          nk = next_child++;
        else
          return false;

        if (!s.objects.count(k) || !clone(k, nk))
          return false;

        s.objects[to].children.push_back(nk);
        s.parent[nk] = to;
      }

      return true;
    };

    if (!clone(kLiveParent, row.parent))
      return error = "clone", false;

    // Category cursor bar and arrow keys (script table 5, SUPERSTARS .. OPTIONS)
    constexpr uint32_t kCatBar[6] = {0xCA9E6A3Du, 0x20AAC806u, 0x371AE929u, 0xABBB57EDu, 0xCA79BD03u, 0xD90AE79Cu};
    constexpr uint32_t kArrow = 0xE516A484;
    constexpr uint32_t kParents[6] = {0xB8D5494Fu, 0x64A6FB1Bu, 0x4158933Fu, 0x512FBE5Bu, kLiveParent, kOptionsParent};

    auto bar_key = [&](uint32_t object, uint32_t label) -> int
    {
      Track &t = s.tracks[object];

      for (int k = 0; k < t.count; ++k)
      {
        if (Rd32(t.Key(k)) == label)
          return k;
      }

      return -1;
    };

    if (row.after_match)
    {
      // Insert after MATCH; shift TOURNAMENT through OPTIONS and their cursor keys down one row
      if (!s.objects.count(kArrow) || !s.tracks.count(kArrow) || s.tracks[kArrow].kind != 0)
        return error = "arrow keys", false;

      for (uint32_t h : kParents)
      {
        if (!s.tracks.count(h))
          return error = std::format("row {:08X} missing", h), false;
      }

      int bk[6], ak = bar_key(kArrow, kCatBar[2]);

      for (int c = 0; c < 6; ++c)
      {
        bk[c] = bar_key(kCursorBar, kCatBar[c]);

        if (bk[c] < 0)
          return error = "cursor bar labels", false;
      }

      if (ak < 0)
        return error = "arrow labels", false;

      const float row_dy = key_y(kCursorBar, bk[2]) - key_y(kCursorBar, bk[1]);
      const float bar_y = key_y(kCursorBar, bk[2]), arrow_y = key_y(kArrow, ak);

      // TOURNAMENT and Xbox LIVE row bars
      constexpr uint32_t kTournBar = 0xABB3CE04, kLiveBar = 0x78E76AFD;
      float parent_y = key_y(kLiveParent) + (key_y(kCursorBar, bk[2]) - key_y(kCursorBar, bk[4]));

      if (s.tracks.count(kTournBar) && s.tracks.count(kLiveBar))
        parent_y = key_y(kParents[2]) + key_y(kTournBar) - key_y(kLiveBar);

      if (!(row_dy > 0.05f && row_dy < 0.1f))
        return error = std::format("bar spacing {:.3f}", row_dy), false;

      {
        Track &t = s.tracks[row.parent];

        for (int k = 0; k < t.count; ++k)
          WrF(t.Key(k) + 0x10, parent_y);
      }

      for (int c = 2; c < 6; ++c)
      {
        Track &t = s.tracks[kParents[c]];

        for (int k = 0; k < t.count; ++k)
          WrF(t.Key(k) + 0x10, RdF(t.Key(k) + 0x10) + row_dy);

        WrF(bar.Key(bk[c]) + 0x10, RdF(bar.Key(bk[c]) + 0x10) + row_dy);
      }

      Track &arrow = s.tracks[kArrow];
      uint32_t arrow_last = 0;

      for (int k = 0; k < arrow.count; ++k)
      {
        arrow_last = std::max(arrow_last, Rd32(arrow.Key(k) + 4));

        if (k >= ak)
          WrF(arrow.Key(k) + 0x10, RdF(arrow.Key(k) + 0x10) + row_dy);
      }

      // Copy cursor bar and arrow keys at the original TOURNAMENT position
      for (auto [t, from, y] : {std::tuple{&bar, bk[2], bar_y}, std::tuple{&arrow, ak, arrow_y}})
      {
        Bytes key(t->Key(from), t->Key(from) + t->KeySize());
        uint32_t last_frame = 0;

        for (int k = 0; k < t->count; ++k)
          last_frame = std::max(last_frame, Rd32(t->Key(k) + 4));

        Wr32(key.data(), row.bar_label);
        Wr32(key.data() + 4, last_frame + 1);
        WrF(key.data() + 0x10, y);
        t->keys.insert(t->keys.end(), key.begin(), key.end());
        ++t->count;
      }
    }
    else
    {
      // One row below OPTIONS
      Track &t = s.tracks[row.parent];

      for (int k = 0; k < t.count; ++k)
        WrF(t.Key(k) + 0x10, key_y(kOptionsParent) + dy);
    }

    // OPTIONS push distance from description keys: closed 1F47BC9D, open 6893313A
    float options_shift = row.options_shift;

    {
      Track &t = s.tracks[kDescription];
      float closed = -1, open = -1;

      for (int k = 0; k < t.count; ++k)
      {
        if (Rd32(t.Key(k)) == 0x1F47BC9Du)
          closed = RdF(t.Key(k) + 0x10);

        if (Rd32(t.Key(k)) == 0x6893313Au)
          open = RdF(t.Key(k) + 0x10);
      }

      if (closed >= 0 && open > closed + 0.05f && open < closed + 0.4f)
        options_shift = open - closed;

      // Avoid a gap: use the two-item push (EBD48B4C) plus 0.041 for both row and panel
      float two = -1;

      for (int k = 0; k < t.count; ++k)
      {
        if (Rd32(t.Key(k)) == 0xEBD48B4Cu)
          two = RdF(t.Key(k) + 0x10) - closed;
      }

      if (closed >= 0 && two > 0.05f && two + 0.041f < options_shift)
      {
        options_shift = two + 0.041f;

        for (int k = 0; k < t.count; ++k)
        {
          if (Rd32(t.Key(k)) == 0x6893313Au)
            WrF(t.Key(k) + 0x10, closed + options_shift);
        }
      }
    }

    // Append OPTIONS push keys: from y 0 to y shift, after existing animations
    {
      Track &t = s.tracks[row.row];

      if (t.kind != 0 || !t.count)
        return error = "row keys", false;

      Bytes key(t.Key(0), t.Key(0) + t.KeySize());

      for (int k = 0; k < t.count; ++k)
      {
        if (RdF(t.Key(k) + 0x10) == 0.0f)
          key.assign(t.Key(k), t.Key(k) + t.KeySize());
      }

      for (auto [label, frame, y] : {std::tuple{row.options_from, 40u, 0.0f}, std::tuple{row.options_to, 50u, options_shift}})
      {
        Wr32(key.data(), label);
        Wr32(key.data() + 4, frame);
        WrF(key.data() + 0x10, y);
        t.keys.insert(t.keys.end(), key.begin(), key.end());
        ++t.count;
      }
    }

    // Append cursor key below OPTIONS (after-MATCH key already added)
    if (!row.after_match)
    {
      Bytes key(bar.Key(bar_options), bar.Key(bar_options) + bar.KeySize());
      uint32_t last_frame = 0;

      for (int k = 0; k < bar.count; ++k)
        last_frame = std::max(last_frame, Rd32(bar.Key(k) + 4));

      const float bar_dy = key_y(kCursorBar, bar_options) - key_y(kCursorBar, std::max(bar_options - 1, 0));
      Wr32(key.data(), row.bar_label);
      Wr32(key.data() + 4, last_frame + 1);
      WrF(key.data() + 0x10, key_y(kCursorBar, bar_options) + (bar_dy > 0.05f && bar_dy < 0.1f ? bar_dy : dy));
      bar.keys.insert(bar.keys.end(), key.begin(), key.end());
      ++bar.count;
    }

    // Move all description keys down one row
    {
      Track &t = s.tracks[kDescription];

      for (int k = 0; k < t.count; ++k)
        WrF(t.Key(k) + 0x10, RdF(t.Key(k) + 0x10) + dy);
    }

    // Register the new row as a top-level scene object
    bool listed = false;

    for (SceneEntry &se : s.scenes)
    {
      if (se.hash == kScene && std::find(se.list.begin(), se.list.end(), kLiveParent) != se.list.end())
      {
        se.list.push_back(row.parent);
        std::sort(se.list.begin(), se.list.end());
        listed = true;
      }
    }

    if (!listed)
      return error = "scene list", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool AddSubTexture(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t from, uint32_t to, float u0, float u1, float v0, float v1, Bytes &out_dat, Bytes &out_rel, std::string &error)
  {
    Scene s;

    if (!Parse(dat, dat_size, s, error))
      return false;

    if (!s.ptex.count(from))
      return error = std::format("texture {:08X} missing", from), false;

    if (s.ptex.count(to) || s.used.count(to))
      return error = "already added", false;

    const Ptex &t = s.ptex.at(from);
    const float tu0 = t.uv[0], tu1 = t.uv[2], tv0 = t.uv[1], tv1 = t.uv[5]; // UV corners: TL, TR, BR

    auto u = [&](float f)
    { return tu0 + (tu1 - tu0) * f; };

    auto v = [&](float f)
    { return tv0 + (tv1 - tv0) * f; };

    Ptex n = t;
    n.uv[0] = n.uv[6] = u(u0);
    n.uv[2] = n.uv[4] = u(u1);
    n.uv[1] = n.uv[3] = v(v0);
    n.uv[5] = n.uv[7] = v(v1);
    s.ptex[to] = n;
    s.used.insert(to);
    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool SpacePage(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t page, float factor, float pivot, Bytes &out_dat, Bytes &out_rel, std::string &error)
  {
    Scene s;

    if (!Parse(dat, dat_size, s, error))
      return false;

    const SceneEntry *entry = nullptr;

    for (const SceneEntry &se : s.scenes)
    {
      if (se.hash == page)
        entry = &se;
    }

    if (!entry)
      return error = std::format("page {:08X} missing", page), false;

    std::set<uint32_t> done;

    std::function<void(uint32_t, int)> walk = [&](uint32_t h, int depth)
    {
      if (depth > 16 || !done.insert(h).second)
        return;

      if (auto t = s.tracks.find(h); t != s.tracks.end() && t->second.kind != 1)
      {
        for (int k = 0; k < t->second.count; ++k)
        {
          const float y = RdF(t->second.Key(k) + 0x10) * factor;
          WrF(t->second.Key(k) + 0x10, depth == 0 ? y + pivot * (1.0f - factor) : y);
        }
      }

      if (auto o = s.objects.find(h); o != s.objects.end())
        for (uint32_t c : o->second.children)
          walk(c, depth + 1);
    };

    for (uint32_t h : entry->list)
      walk(h, 0);

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool ShiftObjects(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float dx, Bytes &out_dat, Bytes &out_rel, std::string &error, int &moved)
  {
    Scene s;
    moved = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : objects)
    {
      auto t = s.tracks.find(h);

      if (t == s.tracks.end() || t->second.kind == 1)
        continue;

      for (int k = 0; k < t->second.count; ++k)
        WrF(t->second.Key(k) + 0xC, RdF(t->second.Key(k) + 0xC) + dx);

      ++moved;
    }

    if (!moved)
      return error = "none of the objects", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool ScaleTexts(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t page, const std::vector<uint32_t> &fonts, float scale, float dx, Bytes &out_dat, Bytes &out_rel, std::string &error, int &scaled)
  {
    Scene s;
    scaled = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    const SceneEntry *entry = nullptr;

    for (const SceneEntry &se : s.scenes)
    {
      if (se.hash == page)
        entry = &se;
    }

    if (!entry)
      return error = std::format("page {:08X} missing", page), false;

    std::function<void(uint32_t, int)> walk = [&](uint32_t h, int depth)
    {
      auto o = s.objects.find(h);

      if (o == s.objects.end() || depth > 16)
        return;

      if (o->second.type == Tag("TEXT") && o->second.blob.size() >= 4 && std::find(fonts.begin(), fonts.end(), Rd32(o->second.blob.data())) != fonts.end())
      {
        if (auto t = s.tracks.find(h); t != s.tracks.end() && t->second.kind == 0)
        {
          for (int k = 0; k < t->second.count; ++k)
          {
            WrF(t->second.Key(k) + 0xC, RdF(t->second.Key(k) + 0xC) + dx);
            WrF(t->second.Key(k) + 0x14, RdF(t->second.Key(k) + 0x14) * scale);
            WrF(t->second.Key(k) + 0x18, RdF(t->second.Key(k) + 0x18) * scale);
          }

          ++scaled;
        }
      }

      for (uint32_t c : o->second.children)
        walk(c, depth + 1);
    };

    for (uint32_t h : entry->list)
      walk(h, 0);

    if (!scaled)
      return error = "no texts", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool ShiftObjectsY(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float dy, Bytes &out_dat, Bytes &out_rel, std::string &error, int &moved)
  {
    Scene s;
    moved = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : objects)
    {
      auto t = s.tracks.find(h);

      if (t == s.tracks.end() || t->second.kind == 1)
        continue;

      for (int k = 0; k < t->second.count; ++k)
        WrF(t->second.Key(k) + 0x10, RdF(t->second.Key(k) + 0x10) + dy);

      ++moved;
    }

    if (!moved)
      return error = "none of the objects", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool ScaleObjects(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float scale, float pivot_x, float pivot_y, bool about_pivot, Bytes &out_dat, Bytes &out_rel, std::string &error, int &scaled)
  {
    Scene s;
    scaled = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : objects)
    {
      auto t = s.tracks.find(h);

      if (t == s.tracks.end() || t->second.kind == 1)
        continue;

      for (int k = 0; k < t->second.count; ++k)
      {
        uint8_t *key = t->second.Key(k);
        const float x = RdF(key + 0xC), y = RdF(key + 0x10), sx = RdF(key + 0x14), sy = RdF(key + 0x18);

        if (about_pivot)
        {
          // Keep the child-space pivot fixed on screen
          WrF(key + 0xC, x + sx * pivot_x * (1.0f - scale));
          WrF(key + 0x10, y + sy * pivot_y * (1.0f - scale));
        }
        else
        {
          // Scale about a pivot in parent space
          WrF(key + 0xC, pivot_x + (x - pivot_x) * scale);
          WrF(key + 0x10, pivot_y + (y - pivot_y) * scale);
        }

        WrF(key + 0x14, sx * scale);
        WrF(key + 0x18, sy * scale);
      }

      ++scaled;
    }

    if (!scaled)
      return error = "none of the objects", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool StretchChildrenY(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &groups, float factor, Bytes &out_dat, Bytes &out_rel, std::string &error, int &stretched)
  {
    Scene s;
    stretched = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t g : groups)
    {
      auto o = s.objects.find(g);

      if (o == s.objects.end())
        continue;

      for (uint32_t c : o->second.children)
      {
        auto t = s.tracks.find(c);

        if (t == s.tracks.end() || t->second.kind == 1)
          continue;

        for (int k = 0; k < t->second.count; ++k)
        {
          WrF(t->second.Key(k) + 0x10, RdF(t->second.Key(k) + 0x10) * factor);
          WrF(t->second.Key(k) + 0x18, RdF(t->second.Key(k) + 0x18) * factor);
        }

        ++stretched;
      }
    }

    if (!stretched)
      return error = "no children", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool ScaleHeights(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float factor, Bytes &out_dat, Bytes &out_rel, std::string &error, int &scaled)
  {
    Scene s;
    scaled = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : objects)
    {
      auto t = s.tracks.find(h);

      if (t == s.tracks.end() || t->second.kind == 1)
        continue;

      for (int k = 0; k < t->second.count; ++k)
        WrF(t->second.Key(k) + 0x18, RdF(t->second.Key(k) + 0x18) * factor);

      ++scaled;
    }

    if (!scaled)
      return error = "no objects", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool RemapRectsY(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, const std::function<void(uint32_t object, uint32_t type, float &top, float &height)> &f, Bytes &out_dat, Bytes &out_rel, std::string &error, int &edited)
  {
    Scene s;
    edited = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : objects)
    {
      auto t = s.tracks.find(h);
      auto o = s.objects.find(h);

      if (t == s.tracks.end() || o == s.objects.end() || t->second.kind == 1)
        continue;

      const uint32_t type = o->second.type;
      const bool sized = type == Tag("TXTR") || type == Tag("GORD");
      const float pivot = type == Tag("TXTR") && o->second.blob.size() >= 0x34 ? RdF(o->second.blob.data() + 0x30) : 0.0f;
      const float base_h = t->second.h;

      for (int k = 0; k < t->second.count; ++k)
      {
        uint8_t *key = t->second.Key(k);
        const float y = RdF(key + 0x10), sy = RdF(key + 0x18);
        float top = sized ? y + pivot * (1.0f - sy) : y, height = sized ? base_h * sy : 0.0f;
        const float was = height;
        f(h, type, top, height);

        if (sized && base_h != 0.0f && was != 0.0f)
        {
          const float nsy = height / base_h;
          WrF(key + 0x18, nsy);
          WrF(key + 0x10, top - pivot * (1.0f - nsy));
        }
        else
          WrF(key + 0x10, top);
      }

      ++edited;
    }

    if (!edited)
      return error = "none of the objects", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool WidenObjectsX(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float factor, float pivot_x, Bytes &out_dat, Bytes &out_rel, std::string &error, int &widened)
  {
    Scene s;
    widened = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : objects)
    {
      auto t = s.tracks.find(h);

      if (t == s.tracks.end() || t->second.kind == 1)
        continue;

      for (int k = 0; k < t->second.count; ++k)
      {
        uint8_t *key = t->second.Key(k);
        WrF(key + 0xC, pivot_x + (RdF(key + 0xC) - pivot_x) * factor);
        WrF(key + 0x14, RdF(key + 0x14) * factor);
      }

      ++widened;
    }

    if (!widened)
      return error = "none of the objects", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool StretchRight(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &pages, float lo, float hi, float dx, float scissor_dx, Bytes &out_dat, Bytes &out_rel, std::string &error, int &stretched)
  {
    Scene s;
    stretched = 0;

    if (!Parse(dat, dat_size, s, error))
      return false;

    std::function<void(uint32_t, int, float)> walk = [&](uint32_t h, int depth, float parent_x)
    {
      auto o = s.objects.find(h);

      if (o == s.objects.end() || depth > 16)
        return;

      auto t = s.tracks.find(h);
      const bool keyed = t != s.tracks.end() && t->second.kind != 1 && t->second.count > 0;
      const float x = keyed ? parent_x + t->second.X(0) : parent_x;

      if (keyed && o->second.type == Tag("GORD") && t->second.w > 1e-4f)
      {
        // Rectangle right edge at first key: x + sx * w
        const float sx = t->second.Sx(0), right = x + sx * t->second.w;

        if (sx > 0.0f && right >= lo && right <= hi)
        {
          for (int k = 0; k < t->second.count; ++k)
            WrF(t->second.Key(k) + 0x14, RdF(t->second.Key(k) + 0x14) + dx / t->second.w);

          ++stretched;
        }
      }
      else if (keyed && o->second.type == Tag("SCIS") && scissor_dx != 0.0f)
      {
        // Scissor bounds: x .. x + sx
        for (int k = 0; k < t->second.count; ++k)
          WrF(t->second.Key(k) + 0x14, RdF(t->second.Key(k) + 0x14) + scissor_dx);

        ++stretched;
      }

      for (uint32_t c : o->second.children)
        walk(c, depth + 1, x);
    };

    for (const SceneEntry &se : s.scenes)
    {
      if (std::find(pages.begin(), pages.end(), se.hash) == pages.end())
        continue;

      for (uint32_t h : se.list)
        walk(h, 0, 0.0f);
    }

    if (!stretched)
      return error = "nothing to stretch", false;

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool ScalePage(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t page, uint32_t wrapper, float scale, float pivot_x, float pivot_y, Bytes &out_dat, Bytes &out_rel, std::string &error)
  {
    Scene s;

    if (!Parse(dat, dat_size, s, error))
      return false;

    if (s.used.count(wrapper) || s.objects.count(wrapper))
      return error = "already scaled", false;

    SceneEntry *entry = nullptr;

    for (SceneEntry &se : s.scenes)
    {
      if (se.hash == page)
        entry = &se;
    }

    if (!entry || entry->list.empty())
      return error = std::format("page {:08X} missing", page), false;

    // Copy the first suitable group and transform its first key
    uint32_t from = 0;

    for (uint32_t h : entry->list)
    {
      auto o = s.objects.find(h);
      auto t = s.tracks.find(h);

      if (o != s.objects.end() && o->second.type == Tag("GROP") && t != s.tracks.end() && t->second.kind == 0 && t->second.count >= 1 && o->second.blob.size() >= 4)
      {
        from = h;
        break;
      }
    }

    if (!from)
      return error = "no group to copy", false;

    Object o = s.objects[from];
    o.order = s.next_order++;
    Wr32(o.blob.data(), wrapper);
    o.children = entry->list;

    Track t = s.tracks[from];
    t.order = s.next_order++;
    t.keys.resize(t.KeySize());
    t.count = 1;
    Wr32(t.Key(0) + 4, 0);                                  // Frame 0
    WrF(t.Key(0) + 0xC, pivot_x * (1.0f - scale));          // x
    WrF(t.Key(0) + 0x10, pivot_y * (1.0f - scale));         // y
    WrF(t.Key(0) + 0x14, scale);                            // scale x
    WrF(t.Key(0) + 0x18, scale);                            // scale y
    std::fill(t.Key(0) + 8, t.Key(0) + 0xC, uint8_t(0xFF)); // Opaque white; ignore the template fade

    for (uint32_t h : entry->list)
      s.parent[h] = wrapper;

    s.objects[wrapper] = std::move(o);
    s.tracks[wrapper] = std::move(t);
    s.used.insert(wrapper);
    entry->list = {wrapper};
    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  bool AddListCarets(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const ListCarets &carets, Bytes &out_dat, Bytes &out_rel, std::string &error)
  {
    // GENERAL scene 6A94D0C1: row 0 / 3 arrow templates and top-level row
    constexpr uint32_t kRow0 = 0xE2906172, kLeft0 = 0x01F961FE, kRight0 = 0x91A8461D;
    constexpr uint32_t kRow3 = 0x171A6630, kLeft3 = 0x7FD5AEAE;
    constexpr uint32_t kPageRow = 0xDA2F6C3D;
    Scene s;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : {kRow0, kLeft0, kRight0, kRow3, kLeft3, kPageRow})
      if (!s.objects.count(h) || !s.tracks.count(h))
        return error = std::format("object {:08X} missing", h), false;

    if (s.used.count(carets.up) || s.used.count(carets.down))
      return error = "already added", false;

    Track &left0 = s.tracks[kLeft0];

    if (left0.kind != 0 || !left0.count || s.tracks[kLeft3].kind != 0 || s.tracks[kRight0].kind != 0)
      return error = "arrow keys", false;

    // Last arrow key gives resting position relative to its row group
    auto last = [&](uint32_t h) -> uint8_t *
    {
      Track &t = s.tracks[h];
      return t.Key(t.count - 1);
    };

    auto group_y = [&](uint32_t h)
    { return RdF(s.tracks[h].Key(0) + 0x10); };

    const float sx = RdF(last(kLeft0) + 0x14), sy = RdF(last(kLeft0) + 0x18);
    const float bw = left0.w * sx, bh = left0.h * sy; // Scaled arrow bounds

    // Sprite pivot at blob +0x2C / +0x30; centre = key + pivot + scale * (half size - pivot)

    const float px = RdF(s.objects[kLeft0].blob.data() + 0x2C), py = RdF(s.objects[kLeft0].blob.data() + 0x30);

    auto centre = [&](float key, float pivot, float size, float scale)
    { return key + pivot + scale * (size / 2 - pivot); };

    const float sx_right = RdF(last(kRight0) + 0x14);
    const float x_left = centre(RdF(last(kLeft0) + 0xC), px, left0.w, sx), x_right = centre(RdF(last(kRight0) + 0xC), px, left0.w, sx_right);
    const float y0 = centre(group_y(kRow0) + RdF(last(kLeft0) + 0x10), py, left0.h, sy), y3 = centre(group_y(kRow3) + RdF(last(kLeft3) + 0x10), py, left0.h, sy);
    const float spacing = (y3 - y0) / 3;

    if (!(bw > 0.005f && bw < 0.05f && bh > 0.005f && bh < 0.08f && spacing > 0.04f && spacing < 0.15f && x_right > x_left))
      return error = std::format("layout (box {:.3f} x {:.3f}, spacing {:.3f})", bw, bh, spacing), false;

    // Centre between value arrows, just above row 0 / below row 3; rotate left arrow 90 degrees for up
    const float cx = (x_left + x_right) / 2;

    const struct
    {
      uint32_t h;
      float cy, rot;
    } kCarets[] = {{carets.up, y0 - spacing * 0.55f, 1.5707964f}, {carets.down, y3 + spacing * 0.55f, -1.5707964f}};

    for (const auto &c : kCarets)
    {
      Object o = s.objects[kLeft0];
      o.order = s.next_order++;
      Wr32(o.blob.data() + 8, c.h);
      s.objects[c.h] = std::move(o);
      s.used.insert(c.h);
      Track t = left0;
      t.order = s.next_order++;
      Bytes key(last(kLeft0), last(kLeft0) + t.KeySize());
      t.keys.clear();
      t.count = 0;

      for (auto [label, frame, alpha] : {std::tuple{carets.hide, 0u, 0x00u}, std::tuple{carets.show, 10u, 0xFFu}})
      {
        Wr32(key.data(), label);
        Wr32(key.data() + 4, frame);
        Wr32(key.data() + 8, carets.colour | alpha);
        WrF(key.data() + 0xC, cx - px - sx * (left0.w / 2 - px));
        WrF(key.data() + 0x10, c.cy - py - sy * (left0.h / 2 - py));
        WrF(key.data() + 0x20, c.rot);
        t.keys.insert(t.keys.end(), key.begin(), key.end());
        ++t.count;
      }

      s.tracks[c.h] = std::move(t);
      InsertAfter(s, kPageRow, c.h);
    }

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }

  // Settings > GENERAL: fifth row (scene_patches.h)
  bool AddGeneralRow(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const GeneralRow &row, Bytes &out_dat, Bytes &out_rel, std::string &error)
  {
    // Cursor group: four row bars and highlight (bar and pointer)
    constexpr uint32_t kCursor = 0xAF90E2C8, kMarker = 0xEEFC6790, kPointer = 0x935E2B2E;
    constexpr uint32_t kBars[4] = {0xE2906172, 0x0995353F, 0xDBC25D8D, 0x171A6630};
    constexpr uint32_t kLabel3 = 0x0DD05B3A;                        // SPEED label
    constexpr uint32_t kValues3 = 0x74D374C2, kValue3 = 0x9BCCFC3F; // SPEED value row and value 0 text
    // Cursor frames: row 2 at 61, row 3 at 70, pointer faded at 74
    constexpr uint32_t kRow2Frame = 61, kRow3Frame = 70, kFadedFrame = 74, kIntroEnd = 43;
    constexpr uint32_t kFrom = 400, kFadeOut = 404, kFadeIn = 405, kTo = 409;
    Scene s;

    if (!Parse(dat, dat_size, s, error))
      return false;

    for (uint32_t h : {kCursor, kMarker, kPointer, kBars[0], kBars[1], kBars[2], kBars[3], kLabel3, kValues3, kValue3})
    {
      if (!s.objects.count(h) || !s.tracks.count(h))
        return error = std::format("object {:08X} missing", h), false;
    }

    for (uint32_t h : {row.bar, row.values, row.label, row.value})
    {
      if (s.used.count(h))
        return error = std::format("hash {:08X} in use (already added?)", h), false;
    }

    // Interpolate a track key at the requested frame
    auto eval = [&](const Track &t, uint32_t frame) -> Bytes
    {
      const size_t n = t.KeySize();
      int a = -1, b = -1;

      for (int k = 0; k < t.count; ++k)
      {
        const uint32_t f = Rd32(t.keys.data() + k * n + 4);

        if (f <= frame && (a < 0 || f >= Rd32(t.keys.data() + a * n + 4)))
          a = k;

        if (f > frame && (b < 0 || f < Rd32(t.keys.data() + b * n + 4)))
          b = k;
      }

      if (a < 0)
        a = b;

      Bytes key(t.keys.data() + a * n, t.keys.data() + (a + 1) * n);

      if (b < 0 || b == a)
        return key;

      const uint8_t *kb = t.keys.data() + b * n;
      const float fa = float(Rd32(key.data() + 4)), fb = float(Rd32(kb + 4));
      const float u = fb > fa ? (float(frame) - fa) / (fb - fa) : 0.0f;

      for (size_t off : {0xCu, 0x10u, 0x14u, 0x18u})
        WrF(key.data() + off, RdF(key.data() + off) + u * (RdF(kb + off) - RdF(key.data() + off)));

      for (size_t c = 8; c < 12; ++c)
        key[c] = uint8_t(std::lround(key[c] + u * (int(kb[c]) - int(key[c]))));

      return key;
    };

    auto make = [](Bytes key, uint32_t label, uint32_t frame, float dy) -> Bytes
    {
      Wr32(key.data(), label);
      Wr32(key.data() + 4, frame);
      WrF(key.data() + 0x10, RdF(key.data() + 0x10) + dy);
      return key;
    };

    auto append = [](Track &t, const Bytes &key)
    {
      t.keys.insert(t.keys.end(), key.begin(), key.end());
      ++t.count;
    };

    auto max_frame = [](const Track &t)
    {
      uint32_t m = 0;

      for (int k = 0; k < t.count; ++k)
        m = std::max(m, Rd32(t.keys.data() + k * t.KeySize() + 4));

      return m;
    };

    std::function<void(uint32_t, std::vector<uint32_t> &)> subtree = [&](uint32_t h, std::vector<uint32_t> &out)
    {
      out.push_back(h);

      for (uint32_t c : s.objects[h].children)
      {
        if (s.objects.count(c))
          subtree(c, out);
      }
    };

    // Row spacing from highlights 3 and 2
    const float dy = RdF(eval(s.tracks[kMarker], kRow3Frame).data() + 0x10) - RdF(eval(s.tracks[kMarker], kRow2Frame).data() + 0x10);

    if (!(dy > 0.05f && dy < 0.15f))
      return error = std::format("row spacing {:.3f}", dy), false;

    // Cursor subtree: kind-0 keys before the new frames
    std::vector<uint32_t> cursor_tree;
    subtree(kCursor, cursor_tree);

    for (uint32_t h : cursor_tree)
    {
      if (s.tracks.count(h) && (s.tracks[h].kind != 0 || max_frame(s.tracks[h]) >= kFrom))
        return error = std::format("cursor keys ({:08X})", h), false;
    }

    // Clone SPEED bar and values; use supplied hashes for script objects, new hashes for others
    std::map<uint32_t, uint32_t> copies; // original -> copy

    std::function<uint32_t(uint32_t)> clone = [&](uint32_t from) -> uint32_t
    {
      const uint32_t to = from == kBars[3] ? row.bar : from == kValues3 ? row.values
                                                   : from == kLabel3    ? row.label
                                                   : from == kValue3    ? row.value
                                                                        : s.NewHash(from);

      s.used.insert(to);
      copies[from] = to;
      Object o = s.objects[from];
      o.order = s.next_order++;
      const bool at8 = o.type == Tag("TEXT") || o.type == Tag("TXTR");

      if (o.blob.size() >= (at8 ? 12u : 4u))
        Wr32(o.blob.data() + (at8 ? 8 : 0), to);

      std::vector<uint32_t> kids = o.children;
      o.children.clear();
      s.objects[to] = std::move(o);

      if (s.tracks.count(from))
      {
        Track t = s.tracks[from];
        t.order = s.next_order++;
        s.tracks[to] = std::move(t);
      }

      for (uint32_t k : kids)
      {
        if (!s.objects.count(k))
          continue;

        const uint32_t nk = clone(k);
        s.objects[to].children.push_back(nk);
        s.parent[nk] = to;
      }

      return to;
    };

    clone(kBars[3]);
    clone(kValues3);

    // Remap scissor references to cloned objects
    for (auto [from, to] : copies)
    {
      Object &o = s.objects[to];

      if ((o.type == Tag("TEXT") || o.type == Tag("TXTR")) && o.blob.size() >= 16)
      {
        if (auto it = copies.find(Rd32(o.blob.data() + 0xC)); it != copies.end())
          Wr32(o.blob.data() + 0xC, it->second);
      }
    }

    // Shift copies down one row; retain SPEED intro, add highlight transition, preserve value timeline
    for (auto [from, to] : copies)
    {
      if (!s.tracks.count(to) || from == kBars[3] || from == kValues3)
        continue;

      Track &t = s.tracks[to];
      const Track &orig = s.tracks[from];
      const bool bar_part = s.parent.count(from) && std::find(cursor_tree.begin(), cursor_tree.end(), from) != cursor_tree.end();

      if (!bar_part || orig.count < 2)
      {
        for (int k = 0; k < t.count; ++k)
          WrF(t.Key(k) + 0x10, RdF(t.Key(k) + 0x10) + dy);

        continue;
      }

      Track nt = t;
      nt.keys.clear();
      nt.count = 0;

      for (int k = 0; k < orig.count; ++k)
      {
        const Bytes key(orig.keys.data() + k * orig.KeySize(), orig.keys.data() + (k + 1) * orig.KeySize());

        if (Rd32(key.data() + 4) < kIntroEnd)
          append(nt, make(key, Rd32(key.data()), Rd32(key.data() + 4), dy));
      }

      const Bytes normal = eval(orig, kRow2Frame), lit = eval(orig, kRow3Frame);
      append(nt, make(normal, row.cursor_from, kIntroEnd, dy));
      append(nt, make(normal, row.cursor_from, kFrom, dy));
      append(nt, make(lit, row.cursor_to, kTo, dy));
      t = std::move(nt);
    }

    // Keep rows 0-2 normal, unhighlight SPEED and fade the cursor to the new row
    for (int r = 0; r < 4; ++r)
    {
      std::vector<uint32_t> tree;
      subtree(kBars[r], tree);

      for (uint32_t h : tree)
      {
        if (!s.tracks.count(h) || s.tracks[h].count < 2)
          continue;

        Track &t = s.tracks[h];
        const Bytes at70 = eval(t, kRow3Frame);
        append(t, make(at70, row.cursor_from, kFrom, 0));
        append(t, make(r == 3 ? eval(t, kRow2Frame) : at70, row.cursor_to, kTo, 0));
      }
    }

    for (uint32_t h : {kMarker, kPointer})
    {
      Track &t = s.tracks[h];
      const Bytes lit = eval(t, kRow3Frame), faded = eval(t, kFadedFrame);
      append(t, make(lit, row.cursor_from, kFrom, 0));
      append(t, make(faded, row.cursor_from, kFadeOut, 0));
      append(t, make(faded, row.cursor_to, kFadeIn, dy));
      append(t, make(lit, row.cursor_to, kTo, dy));
    }

    {
      Track &t = s.tracks[kCursor];
      const Bytes key(t.Key(0), t.Key(0) + t.KeySize());
      append(t, make(key, row.cursor_from, kFrom, 0));
      append(t, make(key, row.cursor_to, kTo, 0));
    }

    // Insert bar and value row after SPEED, keeping the bar under the highlight
    InsertAfter(s, kBars[3], row.bar);
    InsertAfter(s, kValues3, row.values);

    return Finish(s, rel, rel_size, out_dat, out_rel, error);
  }
}