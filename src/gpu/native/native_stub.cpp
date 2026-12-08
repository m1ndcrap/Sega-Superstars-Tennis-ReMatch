// Native renderer stubs for platforms without D3D12

#include "gpu/native/native.h"
#include "platform/cvars.h"

// The VIDEO page's SHADER QUALITY row sets it
SST_CVAR(bool, fast_shaders, false, "SHADER PRECISION: FAST (native renderer only)");

namespace sst::native
{
    void Initialize(rex::kernel::GuestAddressSpace &) {}
    void Shutdown() {}
    bool Active() { return false; }
    void OnCreateShader(const uint8_t *, uint32_t, uint32_t) {}
    void OnDrawIndexed(const uint8_t *, const HookArgs &) {}
    bool OnDrawIndexedHook(const uint8_t *, const HookArgs &, const PPCContext &) { return false; }
    bool SkipDroppedD3D() { return false; }
    void OnDraw(const uint8_t *, const HookArgs &) {}
    void OnDrawUP(const uint8_t *, const HookArgs &) {}
    void OnBeginVertices(const HookArgs &, uint32_t) {}
    void OnEndVertices(const uint8_t *, const HookArgs &) {}
    void OnDrawUPDone() {}
    void OnClear(const uint8_t *, const HookArgs &) {}
    void OnResolve(const uint8_t *, const HookArgs &) {}
    void OnResolveVariant(const uint8_t *, const HookArgs &) {}
    void OnSetPredication(const uint8_t *, const HookArgs &) {}
    void OnSwap() {}
}