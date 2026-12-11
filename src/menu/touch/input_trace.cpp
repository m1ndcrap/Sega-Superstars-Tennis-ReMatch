// Touch menus: input read tracing for diagnostics

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  // Diagnostics: while match results runs, which scripts read input (module, pc, native) and their non-zero answers, to find the script behind the post-match menu
  std::mutex g_trace_mutex;
  std::set<uint64_t> g_trace_seen;
  int g_trace_answers = 0;

  void TraceInput(uint8_t *base, uint32_t id, uint32_t vm, uint32_t result, uint32_t arg0, uint32_t arg1, bool after)
  {
    if (!sst::cvars::touch_diagnostics.Get() || !g_res_module.load(std::memory_order_relaxed) || !vm || (id != kNativeInput && id != kNativePlayerInput && id != kNativeChannelInput))
      return;

    const uint32_t module = Load32(base, vm + kVmModule), pc = Load32(base, vm + 4) - module;
    std::lock_guard lock(g_trace_mutex);

    if (!after)
    {
      if (g_trace_seen.size() < 64 && g_trace_seen.insert((uint64_t(module) << 32) ^ (uint64_t(pc) << 12) ^ id).second)
        REXLOG_INFO("[sst-touch] input read: module {:08X}{} pc {:05X} native {}:{} (args {:08X} {:08X})", module, module == g_res_module.load() ? " (match results)" : "", pc, id >> 8, id & 0xFF, arg0, arg1);

      return;
    }

    const uint32_t v = result ? Load32(base, result) : 0;

    if (v && g_trace_answers < 150)
    {
      ++g_trace_answers;
      REXLOG_INFO("[sst-touch] input answer: module {:08X} pc {:05X} native {}:{} (args {:08X} {:08X}) = {:08X} (type {})", module, pc, id >> 8, id & 0xFF, arg0, arg1, v, Load32(base, result + 4));
    }
  }

  // Diagnostics (sst_touch_trace_unknown): input reads of scripts no touch screen handles yet
  std::set<uint64_t> g_unknown_seen;
  int g_unknown_answers = 0;

  void TraceUnknown(uint8_t *base, uint32_t id, uint32_t vm, uint32_t result, uint32_t arg0, uint32_t arg1, bool after)
  {
    if (!sst::cvars::touch_trace_unknown.Get() || (id >> 8) != 3 || !vm)
      return;

    const uint32_t module = Load32(base, vm + kVmModule), pc = Load32(base, vm + 4) - module;

    if (module == g_hud_module.load(std::memory_order_relaxed) || module == g_loading_module.load(std::memory_order_relaxed))
      return;

    {
      std::lock_guard lock(g_mutex);

      if (g_modules.count(module))
        return;
    }

    std::lock_guard lock(g_trace_mutex);

    if (!after)
    {
      if (g_unknown_seen.size() < 300 && g_unknown_seen.insert((uint64_t(module) << 32) ^ (uint64_t(pc) << 12) ^ id).second)
        REXLOG_INFO("[sst-touch] unknown screen input read: module {:08X} pc {:05X} native {}:{} (args {:08X} {:08X})", module, pc, id >> 8, id & 0xFF, arg0, arg1);

      return;
    }

    const uint32_t v = result ? Load32(base, result) : 0;

    if (v && g_unknown_answers < 400)
    {
      ++g_unknown_answers;
      REXLOG_INFO("[sst-touch] unknown screen input answer: module {:08X} pc {:05X} native {}:{} (args {:08X} {:08X}) = {:08X} (type {})", module, pc, id >> 8, id & 0xFF, arg0, arg1, v, Load32(base, result + 4));
    }
  }
}