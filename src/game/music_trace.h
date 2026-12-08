#pragma once

#include <cstdint>

namespace sst::game::music
{
  // group 7's music natives are logged with the script's module and pc
  void OnNative(uint8_t *base, uint32_t id, uint32_t vm, uint32_t args, uint32_t types, uint32_t count);
}