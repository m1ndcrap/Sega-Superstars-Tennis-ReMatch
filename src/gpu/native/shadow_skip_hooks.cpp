// Object draw hooks for shadow_skip. Skip calls that previously drew only excluded court shadow casters.
// Mesh-draw wrappers: sub_822E4BE8, sub_822E4D78, sub_822E4E48.

#include "gpu/native/shadow_skip.h"

#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#define SST_OBJECT_DRAW_HOOK(ADDR)                                      \
  extern "C" void __imp__sub_##ADDR(PPCContext &__restrict, uint8_t *); \
  extern "C" REX_FUNC(sub_##ADDR)                                       \
  {                                                                     \
    if (0x##ADDR == 0x8212B550 && sst::native::shadow_skip::WhollyOutside(ctx, base)) \
      return;                                                           \
    if (!sst::native::shadow_skip::Enter(0x##ADDR, ctx, base))          \
      return;                                                           \
    __imp__sub_##ADDR(ctx, base);                                       \
    sst::native::shadow_skip::Exit();                                   \
  }

SST_OBJECT_DRAW_HOOK(8212B550)

// Skip skinned objects outside the engine's view
extern "C" void __imp__sub_8212B6E8(PPCContext &__restrict, uint8_t *);
extern "C" REX_FUNC(sub_8212B6E8)
{
  if (sst::native::shadow_skip::WhollyOutside(ctx, base))
    return;

  if (!sst::native::shadow_skip::Enter(0x8212B6E8, ctx, base))
    return;

  if (sst::native::shadow_skip::OutsideView(ctx, base))
  {
    sst::native::shadow_skip::Exit();
    return;
  }

  __imp__sub_8212B6E8(ctx, base);
  sst::native::shadow_skip::Exit();
}

SST_OBJECT_DRAW_HOOK(82124BA8)
SST_OBJECT_DRAW_HOOK(82124CF8)
SST_OBJECT_DRAW_HOOK(82124DE8)