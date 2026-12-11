// Touch menus: the main menu (categories and items)

#include "menu/touch/touch_menus_internal.h"


namespace sst::menu::touch_menus::detail
{
  std::atomic<bool> g_main_touched{true}; // (a tap on the main menu since it started: its highlight is shown again)
  std::atomic<uint32_t> g_main_module{0}; // the main menu script's module: its natives from its start hide the highlight
  constexpr float kMainBarHeight = 0.070f, kMainItemHalf = 0.021f, kMainTextToCentre = 0.013f;

  // Main menu: the item or category at (x, y)
  bool MainHit(PPCContext &ctx, uint8_t *base, uint32_t vm, float x, float y, Job &job)
  {
    MainMenuUnzoom(x, y); // (phones: the list is zoomed about its top left; its objects' positions are the unzoomed ones)
    const float f = MainMenuSpacing(); // (phones: the rows spread out - SpacePage scales the objects' offsets, these too)

    if (x < -0.3f || x > 0.6f)
      return false;

    const int level = Slot(base, vm, kMainLevel), open = Slot(base, vm, kMainCategory);

    // The open category's items
    if (level == 0 && open >= 0 && open < kMainCategoryCount)
    {
      const MainCategory &c = kMainCategories[open];
      float px, py;

      if (ObjectXY(ctx, base, c.parent, px, py))
      {
        for (int j = 0; j < c.item_count; ++j)
        {
          float gx, gy;

          if (!ObjectXY(ctx, base, c.items[j].group, gx, gy))
            continue;

          const float centre = py + gy + (c.items[j].text_y - kMainTextToCentre) * f;

          if (std::fabs(y - centre) <= kMainItemHalf)
          {
            job.kind = Kind::kMainItem;
            job.category = open;
            job.target = j;
            return true;
          }
        }
      }
    }

    for (int i = 0; i < kMainCategoryCount; ++i)
    {
      const MainCategory &c = kMainCategories[i];
      float px, py, rx, ry;

      if (!ObjectXY(ctx, base, c.parent, px, py) || !ObjectXY(ctx, base, c.row, rx, ry))
        continue;

      const float top = py + ry + c.bar_y * f;

      if (y >= top && y <= top + kMainBarHeight)
      {
        job.kind = Kind::kMainCategory;
        job.target = i;
        job.category = level == 0 ? open : -1; // (open: closed first)
        return true;
      }
    }

    return false;
  }

  // A category's place on screen (phones: QUICK PLAY, category 6, between MATCH and TOURNAMENT)
  int MainPos(int category)
  {
    if (!QuickPlayRow())
      return category;

    for (int i = 0; i < 7; ++i)
    {
      if (quit::kVisualOrder[i] == category)
        return i;
    }

    return category;
  }

  // Main menu, this frame's event for the job (0: none). Under g_mutex
  uint32_t MainEvent(uint8_t *base, uint32_t vm)
  {
    const int level = Slot(base, vm, kMainLevel), category = Slot(base, vm, kMainCategory), item = Slot(base, vm, kMainItem);

    if (++g_job.steps > 24)
      return Done("gave up"), 0;

    switch (g_job.kind)
    {
    case Kind::kBack:
      Done("Back");
      return kBack;

    case Kind::kMainCategory:
      // An open category closes first (tapping its own row only closes it)
      if (level == 0)
      {
        if (g_job.category == g_job.target)
          Done("closed");

        g_job.category = -1;
        return kBack;
      }

      if (category == g_job.target)
        return Done("selected"), kSelect;

      return MainPos(g_job.target) > MainPos(category) ? kDown : kUp;

    case Kind::kMainItem:
      if (level != 0 || category != g_job.category)
        return Done("item list closed"), 0;

      if (item == g_job.target)
        return Done("selected"), kSelect;

      return g_job.target > item ? kDown : kUp;

    default:
      return Done(nullptr), 0;
    }
  }
}
