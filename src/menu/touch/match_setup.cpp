// Touch menus: match setup rows and player placement

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  constexpr float kPosRowHalf = 0.046f, kPosLeft = -0.02f, kPosRight = 0.56f, kPosArrowL = 0.175f, kPosArrowR = 0.40f;

  // Placement slots: player (11), count (12), player -> place (4), place -> player (5, -1: free), marker keys (13)
  constexpr int16_t kPlacePlayer = 11, kPlaceCount = 12, kPlaceOf = 4, kPlacePlayerAt = 5, kPlaceKeys = 13;
  struct PlaceKey
  {
    uint32_t key;
    float dx, dy;
  };
  constexpr PlaceKey kPlaceMarks[5] = {{0xAFF91553u, 0, 0}, {0xFBC94A42u, 0, 0}, {0x417E03CCu, -0.182f, -0.231f}, {0xFFB6C545u, -0.031f, -0.380f}, {0x4318364Cu, -0.182f, -0.519f}};
  constexpr float kPlaceDiscX = 0.809f, kPlaceDiscY = 0.7385f;                                        // Disc centre at (0, 0)
  constexpr float kPlaceTapRadius = 0.075f;                                                           // Frame heights
  constexpr float kCourtPicX0 = 0.48f, kCourtPicX1 = 0.94f, kCourtPicY0 = 0.14f, kCourtPicY1 = 0.83f; // Placement area
  constexpr float kCourtX0 = 0.09f, kCourtX1 = 0.47f, kCourtY0 = 0.13f, kCourtY1 = 0.39f;             // COURTS row preview

  // Detect tapped row and action
  bool PosHit(float x, float y, Job &job)
  {
    job.kind = Kind::kPosRow;
    job.action = 0;

    if (x >= kCourtX0 && x <= kCourtX1 && y >= kCourtY0 && y <= kCourtY1)
    {
      // Left / right third changes court
      const float third = (kCourtX1 - kCourtX0) / 3.0f;
      job.target = 0;
      job.action = x < kCourtX0 + third ? kLeft : x > kCourtX1 - third ? kRight
                                                                       : 0;
      return true;
    }

    if (x < kPosLeft || x > kPosRight)
      return false;

    int best = -1;

    for (int r = 0; r < kPosRows; ++r)
    {
      if (std::fabs(y - kPosRowY[r]) <= kPosRowHalf && (best < 0 || std::fabs(y - kPosRowY[r]) < std::fabs(y - kPosRowY[best])))
        best = r;
    }

    for (int r = best; r >= 0 && r == best; ++r)
    {
      job.target = r;

      // Cycle values or select OK
      if (r == kPosOk)
        job.action = kSelect;
      else
        job.action = x < kPosArrowL ? kLeft : kRight;

      return true;
    }

    return false;
  }

  // Next setup event (0: none). Under g_mutex
  uint32_t PosEvent(uint8_t *base, uint32_t vm)
  {
    if (++g_job.steps > 16)
      return Done("gave up"), 0;

    switch (g_job.kind)
    {
    case Kind::kBack:
      Done("Back");
      return kBack;

    case Kind::kSelect:
      Done("select");
      return kSelect;

    case Kind::kPlace:
    {
      const int player = Slot(base, vm, kPlacePlayer);
      const int at = ArrayInt(base, vm, kPlaceOf, player);

      if (at == g_job.target)
        return Done("on the place"), 0;

      return kUp; // Next free place
    }

    case Kind::kPosRow:
    {
      const int row = Slot(base, vm, kPosRow);

      if (row == g_job.target)
      {
        const uint32_t action = g_job.action;
        Done("done");
        return action;
      }

      return g_job.target > row ? kDown : kUp;
    }

    default:
      return Done(nullptr), 0;
    }
  }

  // Available places and ring positions (layout x, frame y). -1 if not placing
  int PlaceSpots(uint8_t *base, uint32_t vm, int places[4], float xs[4], float ys[4], int &current)
  {
    const int player = Slot(base, vm, kPlacePlayer), count = Slot(base, vm, kPlaceCount);
    current = -1;

    if (player < 0 || player > 3 || (count != 2 && count != 4))
      return -1;

    const int at = ArrayInt(base, vm, kPlaceOf, player);
    int n = 0;

    for (int place = 0; place < count; ++place)
    {
      const int who = ArrayInt(base, vm, kPlacePlayerAt, place);

      if (who != -1 && who != player && place != at)
        continue; // Occupied by another player

      const uint32_t e = ArrayElem(base, vm, kPlaceKeys, place * 3);
      const uint32_t key = e ? Load32(base, e) : 0;
      const PlaceKey *k = nullptr;

      for (const PlaceKey &c : kPlaceMarks)
        k = c.key == key ? &c : k;

      if (!k)
        continue;

      if (place == at)
        current = n;

      places[n] = place;
      xs[n] = kPlaceDiscX + k->dx;
      ys[n] = kPlaceDiscY + k->dy;
      ++n;
    }

    return n;
  }

  // Tap a ring to move, or the current ring / outside the court to confirm
  bool PlaceHit(uint8_t *base, uint32_t vm, float x, float y, Job &job)
  {
    int places[4], current = -1;
    float xs[4], ys[4];
    const int n = PlaceSpots(base, vm, places, xs, ys, current);
    constexpr float kLayoutToHeights = 16.0f / 9.0f;
    int best = -1;
    float best_d = kPlaceTapRadius;

    for (int i = 0; i < n; ++i)
    {
      const float dx = (x - xs[i]) * kLayoutToHeights, dy = y - ys[i], d = std::sqrt(dx * dx + dy * dy);

      if (d < best_d)
        best = i, best_d = d;
    }

    if (best >= 0 && best != current)
    {
      job.kind = Kind::kPlace;
      job.target = places[best];
      return true;
    }

    if (best < 0 && n > 0 && x >= kCourtPicX0 && x <= kCourtPicX1 && y >= kCourtPicY0 && y <= kCourtPicY1)
    {
      REXLOG_INFO("[sst-touch] match setup: tap at {:.3f}, {:.3f} on the court, on no place", x, y);
      return false;
    }

    job.kind = Kind::kSelect;
    return true;
  }
}