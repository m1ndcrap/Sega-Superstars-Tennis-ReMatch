// Desktop Settings: add EXTRAS (row 5) before SAVE / LOAD (row 6) in options_settings

#include "menu/settings_row.h"
#include "menu/script_asm.h"

#include <cstring>
#include <initializer_list>

#include <format>

namespace sst::menu::settings_row
{
  using script::Asm;
  using script::ModuleSize;

  namespace
  {
    constexpr int16_t kSlotCursor = 0, kSlotTable5 = 5, kSlotChoose = 8, kSlotChosen = 9; // Slots 3: row count, 7: active cursor keys (slot 5 for five rows)
    constexpr uint32_t kCursorGlobal = 0x38CCCFAA;                                        // Saved Settings cursor + 1 (0: main menu)
    constexpr uint32_t kVideoScript = 0x4B585196, kSaveLoadScript = 0xECCE342A;
    constexpr uint8_t kOpEq = 20, kOpSub = 13;

    // Cursor keys per row; replace five-row wrap (4 <-> 0) with 6 <-> 0
    constexpr uint32_t kRowKeys[6] = {0xAFF91553, 0x417E03CC, 0xFFB6C545, 0x4318364C, 0x1D80CCB4, 0xFCC7C572};
    constexpr uint32_t kWrap5From = 0xE541F2FA, kWrap5To = 0x51A3216C;

    // Selection: kChooseKeys[k] -> kChosenKeys[k]; reverse on return
    constexpr uint32_t kChooseKeys[6] = {0x515F7A6B, 0x4847967B, 0xCB91F171, 0x5DB825C5, 0xCA550A60, 0x0F56D5B0};
    constexpr uint32_t kChosenKeys[6] = {0x0F8594C1, 0x1A5EFD65, 0xA6CFD5EE, 0x74C8189B, 0xC1A63931, 0x15DAF6B5};

    void Hash(Bytes &b, uint32_t h) { b.push_back(0x02), Put32(b, h); }

    Bytes Bytes32(std::initializer_list<int> head, uint32_t v)
    {
      Bytes b;

      for (int x : head)
        b.push_back(uint8_t(x));

      Put32(b, v);
      return b;
    }

    // Find all signature matches
    std::vector<uint32_t> FindAll(const uint8_t *m, uint32_t end, const std::vector<int> &sig)
    {
      std::vector<uint32_t> at;

      for (uint32_t p = 0x20; p + sig.size() <= end; ++p)
      {
        bool ok = true;

        for (size_t i = 0; i < sig.size() && ok; ++i)
          ok = sig[i] < 0 || m[p + i] == uint8_t(sig[i]);

        if (ok)
          at.push_back(p);
      }

      return at;
    }

    std::vector<int> Pattern(const Bytes &b)
    {
      return std::vector<int>(b.begin(), b.end());
    }

    // Build five-row cursor keys (slot 5) and selection keys (slots 8, 9)
    Bytes Table5()
    {
      Bytes b;

      for (int k = 0; k < 4; ++k)
        Hash(b, kRowKeys[k]), Hash(b, kRowKeys[k + 1]);

      Hash(b, kWrap5From), Hash(b, kWrap5To);
      b.push_back(0x22), Put32(b, 10), b.insert(b.end(), {0x27, 0x00, 0x05});
      return b;
    }

    Bytes Tables89()
    {
      Bytes b;

      for (uint32_t h : kChooseKeys)
        Hash(b, h);

      b.push_back(0x22), Put32(b, 6), b.insert(b.end(), {0x27, 0x00, 0x08});

      for (uint32_t h : kChosenKeys)
        Hash(b, h);

      b.push_back(0x22), Put32(b, 6), b.insert(b.end(), {0x27, 0x00, 0x09});
      return b;
    }
  }

  std::optional<Bytes> PatchScript(const uint8_t *m, size_t size, std::string &error)
  {
    const size_t msize = ModuleSize(m, size);

    if (!msize)
      return error = "not a script module", std::nullopt;

    const uint32_t functab = Rd32(m + 4), t2 = Rd32(m + 8), t3 = Rd32(m + 12), debug = Rd32(m + 28);

    if ((functab | t2 | t3 | debug) & 3)
      return error = "module layout", std::nullopt;

    if (t3 != t2 + 4 || Rd32(m + t2) != 0)
      return error = "module has globals", std::nullopt; // Globals must be empty

    // Require a unique match
    auto one = [&](const std::vector<int> &sig, const char *what, uint32_t &at) -> bool
    {
      const auto all = FindAll(m, functab, sig);

      if (all.size() != 1)
        return error = std::format("{} found {} times", what, all.size()), false;

      at = all[0];
      return true;
    };

    // pushi 6; stabs 3 (row count)
    const Bytes count = []
    {
      Bytes b = Bytes32({0x01}, 6);
      b.insert(b.end(), {0x27, 0x00, 0x03});
      return b;
    }();

    // Five-row check: pushabs 3; pushi 5; op eq; jf (table selection and both wraps, BAD62344)
    const std::vector<int> five_rows = {0x29, 0x00, 0x03, 0x01, 0x00, 0x00, 0x00, 0x05, 0x0D, 0x14, 0x14, -1, -1};

    // Restore cursor: pushgh 38CCCFAA; pushi 1; op sub; stabs 0
    Bytes start = Bytes32({0x2F}, kCursorGlobal);

    {
      const Bytes rest = Bytes32({0x01}, 1);
      start.insert(start.end(), rest.begin(), rest.end());
      start.insert(start.end(), {0x0D, kOpSub, 0x27, 0x00, 0x00});
    }

    // Exit row 5: dup 1; pushi 5; op eq; jf end; pushh saveload; pushh 0
    std::vector<int> exit5 = {0x07, 0x01, 0x01, 0x00, 0x00, 0x00, 0x05, 0x0D, 0x14, 0x14, -1, -1, 0x02};

    for (int i = 0; i < 4; ++i)
      exit5.push_back(int(uint8_t(kSaveLoadScript >> (24 - 8 * i))));

    uint32_t at_count, at_table5, at_tables89, at_start, at_exit5;

    if (!one(Pattern(count), "row count", at_count) || !one(Pattern(Table5()), "five-row keys", at_table5) || !one(Pattern(Tables89()), "chosen-row keys", at_tables89) ||
        !one(Pattern(start), "start row", at_start) || !one(exit5, "SAVE / LOAD start", at_exit5))
      return std::nullopt;

    std::vector<uint32_t> pick_wraps = FindAll(m, functab, five_rows);

    if (pick_wraps.size() != 3)
      return error = std::format("five-row checks found {} times", pick_wraps.size()), std::nullopt;

    // Exit jf target: pop cursor and return
    const uint32_t exit_end = uint32_t(int32_t(at_exit5 + 12) + int16_t(uint16_t(m[at_exit5 + 10] << 8 | m[at_exit5 + 11])));

    if (exit_end <= at_exit5 || exit_end >= functab || m[exit_end] != 0x18)
      return error = "Exit's end", std::nullopt;

    // New code: seven-row cursor and selection tables, starting row, and Exit cases 5/6
    Asm a(functab);
    const int table5 = a.label(), tables89 = a.label(), start_row = a.label(), not_extras = a.label(), not_saveload = a.label(), exit56 = a.label(), exit6 = a.label(), exit_done = a.label();

    a.here(table5);

    for (int k = 0; k < 5; ++k)
      a.pushh_raw(kRowKeys[k]), a.pushh_raw(kRowKeys[k + 1]);

    // New 5 -> 6 keys; row 6 uses wrap keys
    a.pushh_raw(kDownFrom);
    a.pushh_raw(kDownTo);
    a.pushh_raw(kWrapFrom);
    a.pushh_raw(kWrapTo);
    a.array(14);
    a.stabs(kSlotTable5);
    a.push0();
    a.ret();

    a.here(tables89);

    for (uint32_t h : kChooseKeys)
      a.pushh_raw(h);

    a.pushh_raw(kChooseFrom);
    a.array(7);
    a.stabs(kSlotChoose);

    for (uint32_t h : kChosenKeys)
      a.pushh_raw(h);

    a.pushh_raw(kChooseTo);
    a.array(7);
    a.stabs(kSlotChosen);
    a.push0();
    a.ret();

    // Restore cursor: kExtrasReturn -> 5, 6 -> 6, otherwise subtract 1
    a.here(start_row);
    a.pushgh(kCursorGlobal);
    a.pushi(kExtrasReturn);
    a.op(kOpEq);
    a.jump(0x14, not_extras);
    a.pushi(5);
    a.stabs(kSlotCursor);
    a.push0();
    a.ret();
    a.here(not_extras);
    a.pushgh(kCursorGlobal);
    a.pushi(6);
    a.op(kOpEq);
    a.jump(0x14, not_saveload);
    a.pushi(6);
    a.stabs(kSlotCursor);
    a.push0();
    a.ret();
    a.here(not_saveload);
    a.pushgh(kCursorGlobal);
    a.pushi(1);
    a.op(kOpSub);
    a.stabs(kSlotCursor);
    a.push0();
    a.ret();

    // Exit with cursor on stack: 5 -> EXTRAS, 6 -> SAVE / LOAD
    a.here(exit56);
    a.dup(1);
    a.pushi(5);
    a.op(kOpEq);
    a.jump(0x14, exit6);
    a.native(0x53, uint8_t(kNativeExtrasNext), 0);
    a.pop();
    a.pushh_raw(kVideoScript);
    a.pushh_raw(0);
    a.native(3, 1, 2);
    a.pop();
    a.jump(0x15, exit_done);
    a.here(exit6);
    a.dup(1);
    a.pushi(6);
    a.op(kOpEq);
    a.jump(0x14, exit_done);
    a.pushh_raw(kSaveLoadScript);
    a.pushh_raw(0);
    a.native(3, 1, 2);
    a.pop();
    a.here(exit_done);
    a.jump_abs(0x15, exit_end);

    Bytes fn;

    if (!a.finish(fn))
      return error = "function assembly", std::nullopt;

    while (fn.size() & 3)
      fn.push_back(0x11); // nop

    const uint32_t d1 = uint32_t(fn.size());

    // Module layout: original code | new code | function table, empty globals, debug info
    Bytes out(m, m + functab);
    out.insert(out.end(), fn.begin(), fn.end());
    out.insert(out.end(), m + functab, m + msize);

    // Replace len bytes at at with a call to target; pad with nops
    auto call_at = [&](uint32_t at, size_t len, uint32_t target) -> bool
    {
      Asm s(at);
      s.push0();
      s.call(0, target);
      s.pop();
      Bytes code;

      if (!s.finish(code) || code.size() > len)
        return false;

      code.resize(len, 0x11);
      std::copy(code.begin(), code.end(), out.begin() + at);
      return true;
    };

    if (!call_at(at_table5, Table5().size(), a.address(table5)) || !call_at(at_tables89, Tables89().size(), a.address(tables89)) ||
        !call_at(at_start, start.size(), a.address(start_row)))
      return error = "call patch", std::nullopt;

    // Set row count and three checks to 7; replace wrap keys with 6 <-> 0
    out[at_count + 4] = 7;

    for (uint32_t p : pick_wraps)
      out[p + 7] = 7;

    {
      int wraps = 0;

      for (uint32_t p = 0x20; p + 5 <= functab; ++p)
      {
        if (p >= at_table5 && p < at_table5 + Table5().size())
          continue;

        if (out[p] == 0x02 && (Rd32(out.data() + p + 1) == kWrap5From || Rd32(out.data() + p + 1) == kWrap5To))
        {
          Wr32(out.data() + p + 1, Rd32(out.data() + p + 1) == kWrap5From ? kWrapFrom : kWrapTo);
          ++wraps;
        }
      }

      if (wraps != 4)
        return error = std::format("wrap keys found {} times", wraps), std::nullopt;
    }

    // Replace Exit row 5 case with a jump to the new cases 5/6
    {
      Asm s(at_exit5);
      s.jump_abs(0x15, a.address(exit56));
      Bytes code;

      if (!s.finish(code))
        return error = "Exit patch", std::nullopt;

      code.resize(exit_end - at_exit5, 0x11);
      std::copy(code.begin(), code.end(), out.begin() + at_exit5);
    }

    // Relocate header and debug pointers
    Wr32(out.data() + 4, functab + d1);
    Wr32(out.data() + 8, t2 + d1);
    Wr32(out.data() + 12, t3 + d1);
    Wr32(out.data() + 28, debug + d1);
    const uint32_t first = Rd32(m + debug);

    for (uint32_t p = 0; p < first - debug; p += 4)
      Wr32(out.data() + debug + d1 + p, Rd32(m + debug + p) + d1);

    return out;
  }
}