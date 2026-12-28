// Fast cache for recent map lookups, indexed by the key's low bits.
// Call Forget() when an entry is erased and Clear() when the map is cleared.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace sst::native
{
  template <typename V, size_t N>
  class FrontCache
  {
    static_assert((N & (N - 1)) == 0);

  public:
    V *Find(uint64_t key) const
    {
      const Slot &s = slots_[key & (N - 1)];
      return s.key == key ? s.value : nullptr;
    }

    void Put(uint64_t key, V *value) { slots_[key & (N - 1)] = {key, value}; }

    void Forget(uint64_t key)
    {
      if (Slot &s = slots_[key & (N - 1)]; s.key == key)
        s = {};
    }

    void Clear() { slots_.fill({}); }

  private:
    struct Slot
    {
      uint64_t key = 0;
      V *value = nullptr;
    };

    std::array<Slot, N> slots_{};
  };
}