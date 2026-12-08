// Touch menus: message boxes

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  constexpr uint32_t kMsgBoxObjects[] = {0x00E1B870u, 0x0F7A2A2Bu, 0x11EAFAC9u, 0x14599E10u, 0x14D665FFu, 0x185F4DFCu, 0x1A5DF58Du, 0x1B2A7CC4u, 0x1CD57B5Du, 0x1DF4B4E5u, 0x1F625FE7u, 0x1FA4595Fu, 0x21DD167Cu, 0x261A55BFu, 0x2B038185u, 0x2BEF0231u, 0x31DBC73Cu, 0x347CB877u, 0x3A903F10u, 0x45F39C78u, 0x4B7EBDF1u, 0x4CAFC89Eu, 0x57367DC6u, 0x575C97C0u, 0x5783443Du, 0x57E04E91u, 0x5D566E93u, 0x6448414Au, 0x6515D8B6u, 0x65A9C777u, 0x68F4740Fu, 0x6A035637u, 0x6B0E40D6u, 0x6B864B74u, 0x6C15C357u, 0x6F0E259Cu, 0x6F0F2A53u, 0x73D3AB47u, 0x79212DBFu, 0x79F81EC8u, 0x7A1012ABu, 0x7F17FACDu, 0x8277772Au, 0x8371F4EEu, 0x862C07E3u, 0x888C8CEEu, 0x9473C2A4u, 0x94DEC91Au, 0x97E657C8u, 0x9B674E42u, 0xA38CD979u, 0xA771283Au, 0xA77ECF44u, 0xA80673A7u, 0xA9281133u, 0xAA113A1Au, 0xB20578BBu, 0xB4F7F193u, 0xB75BE62Du, 0xB99C0EE4u, 0xBB831909u, 0xBDE5F178u, 0xC07B6CF5u, 0xC70A69CEu, 0xC91B7347u, 0xCB90B8E3u, 0xCDB15C66u, 0xDA5D37EFu, 0xDD762784u, 0xDEAB91FDu, 0xE328DCC0u, 0xE9ED020Eu, 0xEE8DBA4Fu, 0xF14E196Du, 0xF2030978u, 0xF3C98164u, 0xFA19A551u, 0xFCD4FF90u, 0xFFBA97B1u};
  std::atomic<uint32_t> g_msgbox_module{0};

  // Option row groups by count (1-3), spacing 0.0555
  constexpr uint32_t kMsgBoxRowGroups[3][2] = {{0x57367DC6u, 0x1DF4B4E5u}, {0xB75BE62Du, 0xDA5D37EFu}, {0xC91B7347u, 0xB4F7F193u}};
  constexpr float kMsgBoxRowH = 0.053f, kMsgBoxX0 = 0.243f, kMsgBoxX1 = 0.758f;
  std::atomic<int64_t> g_msgbox_ms{0};
  std::atomic<int> g_msgbox_count{0};
  std::atomic<float> g_msgbox_top{0}; // Current row group origin
  std::atomic<int> g_msgbox_target{-1};
  std::atomic<int64_t> g_msgbox_job_ms{0};

  // Log visible object positions and alpha on open or selection change
  void MsgBoxDiag(PPCContext &ctx, uint8_t *base, uint32_t vm)
  {
    static int s_last = -100;
    static int64_t s_ms = 0;
    static int s_logs = 0;
    const int selected = Slot(base, vm, kMsgBoxSelected);
    const int64_t now = NowMs();
    const bool fresh = now - s_ms > 2000;
    s_ms = now;

    if ((!fresh && selected == s_last) || s_logs >= 40)
      return;

    s_last = selected;
    ++s_logs;
    std::string line;

    for (uint32_t h : kMsgBoxObjects)
    {
      const uint32_t state = ObjectState(ctx, base, h);

      if (!state || *GuestPtr(base, state + 0xB) == 0)
        continue;

      line += std::format(" {:08X}({:.3f},{:.3f},{})", h, LoadF(base, state + kStateX), LoadF(base, state + kStateY), *GuestPtr(base, state + 0xB));
    }

    REXLOG_INFO("[sst-touch] message box: {} options, layout {}, highlighted {}; objects:{}", Slot(base, vm, kMsgBoxCount), Slot(base, vm, kMsgBoxLayout), selected, line);
  }

  bool MsgBoxUp()
  {
    return g_msgbox_module.load(std::memory_order_relaxed) && NowMs() - g_msgbox_ms.load(std::memory_order_relaxed) < 500 && g_msgbox_count.load() > 0;
  }

  // Select the tapped option; ignore taps outside rows
  bool MsgBoxTap(float x, float y)
  {
    if (!MsgBoxUp())
      return false;

    const int count = g_msgbox_count.load();
    const float top = g_msgbox_top.load();
    int row = -1;

    // Taller rows on phones
    const float k = listrows::MsgBoxRowScale(count);

    for (int i = 0; i < count && x >= kMsgBoxX0 && x <= kMsgBoxX1; ++i)
    {
      const float row_top = top + listrows::MsgBoxRowTop(count, i);

      if (y >= row_top - 0.004f && y <= row_top + kMsgBoxRowH * k + 0.004f)
        row = i;
    }

    // Single option: tap anywhere to continue
    if (count == 1)
      row = 0;

    REXLOG_INFO("[sst-touch] message box: tap at {:.3f}, {:.3f} -> {}", x, y, row >= 0 ? std::format("option {}", row) : std::string("beside the options: nothing"));

    if (row >= 0)
    {
      g_msgbox_target = row;
      g_msgbox_job_ms = NowMs();
    }

    return true;
  }

  // Menu input (3:6): track rows and navigate to the tapped option
  void MsgBoxRead(PPCContext &ctx, uint8_t *base, uint32_t vm, uint32_t result)
  {
    touch::NoBackFrame(); // Hide Back during message boxes
    const int count = Slot(base, vm, kMsgBoxCount), selected = Slot(base, vm, kMsgBoxSelected);
    float top = 0;
    bool found = false; // Origin may be off-screen

    if (count >= 1 && count <= 3)
    {
      float ox = 0, oy = 0, ix = 0, iy = 0;
      const uint32_t inner = ObjectState(ctx, base, kMsgBoxRowGroups[count - 1][1]);

      if (inner && *GuestPtr(base, inner + 0xB) > 0 && ObjectXY(ctx, base, kMsgBoxRowGroups[count - 1][0], ox, oy) && ObjectXY(ctx, base, kMsgBoxRowGroups[count - 1][1], ix, iy))
      {
        top = oy + iy; // Row group origin
        found = true;
      }
    }

    g_msgbox_ms = NowMs();
    g_msgbox_count = found ? count : 0;
    g_msgbox_top = top;
    const int target = g_msgbox_target.load();

    if (target < 0 || Load32(base, result))
      return;

    if (NowMs() - g_msgbox_job_ms.load() > 3000 || target >= count)
    {
      g_msgbox_target = -1;
      return;
    }

    const uint32_t event = selected == target ? kSelect : selected < target ? kDown
                                                                            : kUp;

    if (event == kSelect)
      g_msgbox_target = -1;

    REXLOG_INFO("[sst-touch] message box: {} (highlighted {}, option {})", event == kSelect ? "select" : event == kDown ? "down"
                                                                                                                        : "up",
                selected, target);

    Store32(base, result, event);
    Store32(base, result + 4, kTypeHash);
  }
}