// crash report

#pragma once

#include <cstdint>
#include <string>

namespace sst::debug
{
  void InstallCrashLog();

  // POSIX: the recompiled function an address is in ("sub_XXXXXXXX"), or its symbol / library+offset; "" when unknown
  std::string FunctionName(uintptr_t addr);
}