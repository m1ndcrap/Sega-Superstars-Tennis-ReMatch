#pragma once

// How much of each guest heap the game has reserved / committed and the span it uses (how much of the guest arena could be given back)
#include <string>

namespace sst::debug
{
  std::string GuestHeapSummary();
}