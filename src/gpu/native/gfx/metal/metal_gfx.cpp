// Metal gfx backend
//
// D3D12 interface mapping:
// - Bindless tables: 8-byte MTLResourceIDs in sets 0-2; sampler IDs in set 3.
// - Residency: one MTLResidencySet for all buffers, textures and heaps, including indirect shader resources.
// - Hazards: untracked resources use encoder fences across barriers and command buffers; render targets stay tracked.
// - Render passes: one encoder per color/depth pair; full clears use load actions, rectangle clears use quads.
// - Pipelines: share MTLRenderPipelineState across depth/stencil/raster state variants.
// - Fences: completion handlers count finished submissions.

#include "gpu/native/gfx/metal/metal_gfx.h"
#include "gpu/native/gfx/metal/metal_shaders.h"
#include "gpu/native/gfx/metal/msl_pack.h"
#include "debug/exception_text.h"
#include "gpu/native/app_memory.h"
#include "gpu/app_background.h"
#include "platform/paths.h"

#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <objc/runtime.h>

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <xxhash.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <set>
#include <tuple>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <os/proc.h> // os_proc_available_memory
#define SST_METAL_IOS 1
#endif
#include <cstddef>
#include <mach/mach.h>
#include <malloc/malloc.h>
#include "debug/address_space.h"
#endif

// Defaults that differ between iPhones and Apple silicon Macs
#if defined(SST_METAL_IOS)
static constexpr bool kMetalPhone = true;
#else
static constexpr bool kMetalPhone = false;
#endif

SST_CVAR(bool, metal_deferred_clears, true, "Metal: a whole-target clear is done by the next render pass's load action on the target (no pass of its own)");
SST_CVAR(bool, metal_fragment_waits, true, "Metal: a render pass waits for earlier passes' texture writes before its fragment stage, not its vertex stage, so its vertex work (binning) overlaps theirs; buffer writes and draws whose vertex shader samples textures still wait before the vertex stage");
SST_CVAR(bool, metal_format_probe, false, "Metal: on the frames the renderer samples (1 in 32), time a frame-sized pass in each of a few render-target formats (RGB10A2, BGR10A2, RGBA8, RGBA16, RG11B10F, R32Uint), for the GPU-by-encoder log");
SST_CVAR(bool, metal_deferred_rect_clears, true, "Metal: rectangle clears of a colour target with no pass open on it are drawn at the start of the next pass on it (no load when they cover it all) instead of in a pass of their own");
SST_CVAR(bool, metal_archive_check, false, "Metal: write each new pipeline out in an archive of its own before adding it to the pipeline archive (runs 174-175: it never caught the pipelines that fail a save)");
SST_CVAR(bool, metal_fast_math_blits, true, "Metal: the renderer's own blit-layout shaders (present copy, FXAA, touch controls, fps counter) compiled with fast math (the game's translated shaders stay IEEE)");
SST_CVAR(std::string, metal_game_math, "relaxed", "Metal: the math mode of the game's translated shaders - relaxed (fast functions and reordering, infinities / NaNs kept) or precise (IEEE-safe; renderer.txt can say \"precise\")");
SST_CVAR(bool, metal_pipeline_archive, false, "Metal: keep compiled pipelines in MTLBinaryArchive files too (off: Metal's own shader cache only; run 180 crashed inside Metal writing one)");
SST_CVAR(bool, metal_lossy_textures, kMetalPhone, "Metal: lossy compression for sampled textures on A15 / M2 and later (about half the memory and sampling bandwidth); on by default on iPhones only - Macs sample BC textures as they are and have the memory; renderer.txt \"lossless\" turns it off");
SST_CVAR(bool, metal_carry_clears, true, "Metal: whole-target clears no render pass used by the end of a frame are kept for the next frame (done by the pass that uses the target, or by a barrier before it's read) instead of run as passes of their own");
SST_CVAR(bool, metal_discard_loads, true, "Metal: a render pass that starts by overwriting its whole target doesn't load the old contents into tile memory");
SST_CVAR(bool, metal_timestamps, true, "Metal: GPU timestamps for the profile log (per-pass GPU times; a sample at each encoder's start and end)");
SST_CVAR(bool, metal_dump_failed_shaders, true, "Metal: write the Metal source of shaders that fail to compile to cache/metal_failed (for bug reports)");
SST_CVAR(bool, metal_constant_space, true, "Metal: the game's shader constants (vertex / pixel / shared) are read through constant-address-space pointers instead of device ones - Apple GPUs keep those in a constant cache and preload uniformly-read ones; a shader that doesn't compile that way is compiled as before. renderer.txt \"device\" turns it off");
SST_CVAR(bool, metal_trim_varyings, true, "Metal: a game pipeline's vertex shader writes only the interpolators its pixel shader reads (XenosRecomp's vertex shaders declare 22 - 352 bytes a vertex for the tiler to store); a pipeline that doesn't build that way is made with them all. renderer.txt \"varyings\" turns it off");
SST_CVAR(bool, metal_constant_dynamic, false, "Metal: with sst_metal_constant_space, constants read at an offset computed in the shader (a bone index from the vertex) through constant-space pointers too; false: those stay device pointers (the constant cache serves differing addresses one at a time). renderer.txt \"dynamic\"");
SST_CVAR(bool, metal_vertex_probe, false, "Metal: on 1 frame in 32 (for 240 of them) the frame starts with 4 small passes of 150k synthetic vertices each - positions from the vertex index only; + 3 attributes fetched; + skinning from constant-space matrices; + from device ones - labelled \"vertex probe\" in the GPU-by-encoder log: the phone's own vertex rate to set the game's 9-15 ns a vertex against");
SST_CVAR(int32_t, metal_compile_jobs, kMetalPhone ? 2 : 4, "Metal: how many pipeline workers may be inside Apple's shader compiler at once (0: no limit; default 2 on iPhones, 4 on Macs). The render thread's own compiles (menus, HUD) never wait. Runs 184-188: the compiler aborted the app while 3 compiles ran, some taking 8-18 s");
SST_CVAR(int32_t, metal_big_shader_kb, 256, "Metal: a pipeline worker's compile whose Metal source is at least this many KB (a few of the game's shaders make 600-770 KB) takes every sst_metal_compile_jobs slot - runs alone (0: off)");
SST_CVAR(int32_t, metal_slow_compile_ms, 2000, "Metal: a shader / pipeline compile still running after this many ms has its Metal source written to cache/metal_slow and is logged (0: off)");

namespace sst::gfx::metal
{
  namespace
  {
    // Bytes per texel or 4x4 compressed block
    struct FormatInfo
    {
      MTL::PixelFormat mtl = MTL::PixelFormatInvalid;
      uint32_t bytes = 0;
      uint32_t block = 1;
      bool depth = false, stencil = false, bc = false;
      // Metal channel indices for logical RGBA
      uint8_t swizzle[4] = {0, 1, 2, 3};
    };

    FormatInfo Fmt(MTL::PixelFormat f, uint32_t bytes, uint32_t block = 1)
    {
      FormatInfo i;
      i.mtl = f;
      i.bytes = bytes;
      i.block = block;
      i.bc = block == 4;
      return i;
    }

    // Formats eligible for lossy compression
    bool LossyFormat(MTL::PixelFormat f)
    {
      switch (f)
      {
      case MTL::PixelFormatR8Unorm:
      case MTL::PixelFormatRG8Unorm:
      case MTL::PixelFormatRGBA8Unorm:
      case MTL::PixelFormatRGBA8Unorm_sRGB:
      case MTL::PixelFormatBGRA8Unorm:
      case MTL::PixelFormatBGRA8Unorm_sRGB:
        return true;

      // Only 8-bit UNORM; other lossy formats may abort.
      default:
        return false;
      }
    }

    FormatInfo DepthFmt(MTL::PixelFormat f, uint32_t bytes, bool stencil)
    {
      FormatInfo i = Fmt(f, bytes);
      i.depth = true;
      i.stencil = stencil;
      return i;
    }

    // DXGI to Metal formats; D32S8 replaces D24S8 on iOS.
    FormatInfo Format(DXGI_FORMAT f)
    {
      switch (f)
      {
      case DXGI_FORMAT_R32G32B32A32_TYPELESS:
      case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return Fmt(MTL::PixelFormatRGBA32Float, 16);
      case DXGI_FORMAT_R32G32B32A32_UINT:
        return Fmt(MTL::PixelFormatRGBA32Uint, 16);
      case DXGI_FORMAT_R32G32B32A32_SINT:
        return Fmt(MTL::PixelFormatRGBA32Sint, 16);
      case DXGI_FORMAT_R16G16B16A16_TYPELESS:
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return Fmt(MTL::PixelFormatRGBA16Float, 8);
      case DXGI_FORMAT_R16G16B16A16_UNORM:
        return Fmt(MTL::PixelFormatRGBA16Unorm, 8);
      case DXGI_FORMAT_R16G16B16A16_UINT:
        return Fmt(MTL::PixelFormatRGBA16Uint, 8);
      case DXGI_FORMAT_R16G16B16A16_SNORM:
        return Fmt(MTL::PixelFormatRGBA16Snorm, 8);
      case DXGI_FORMAT_R16G16B16A16_SINT:
        return Fmt(MTL::PixelFormatRGBA16Sint, 8);
      case DXGI_FORMAT_R32G32_TYPELESS:
      case DXGI_FORMAT_R32G32_FLOAT:
        return Fmt(MTL::PixelFormatRG32Float, 8);
      case DXGI_FORMAT_R32G32_UINT:
        return Fmt(MTL::PixelFormatRG32Uint, 8);
      case DXGI_FORMAT_R32G32_SINT:
        return Fmt(MTL::PixelFormatRG32Sint, 8);
      case DXGI_FORMAT_R32G8X24_TYPELESS:
      case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
      case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return DepthFmt(MTL::PixelFormatDepth32Float_Stencil8, 8, true);
      case DXGI_FORMAT_R10G10B10A2_TYPELESS:
      case DXGI_FORMAT_R10G10B10A2_UNORM:
        return Fmt(MTL::PixelFormatRGB10A2Unorm, 4);
      case DXGI_FORMAT_R10G10B10A2_UINT:
        return Fmt(MTL::PixelFormatRGB10A2Uint, 4);
      case DXGI_FORMAT_R11G11B10_FLOAT:
        return Fmt(MTL::PixelFormatRG11B10Float, 4);
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      case DXGI_FORMAT_R8G8B8A8_UNORM:
        return Fmt(MTL::PixelFormatRGBA8Unorm, 4);
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return Fmt(MTL::PixelFormatRGBA8Unorm_sRGB, 4);
      case DXGI_FORMAT_R8G8B8A8_UINT:
        return Fmt(MTL::PixelFormatRGBA8Uint, 4);
      case DXGI_FORMAT_R8G8B8A8_SNORM:
        return Fmt(MTL::PixelFormatRGBA8Snorm, 4);
      case DXGI_FORMAT_R8G8B8A8_SINT:
        return Fmt(MTL::PixelFormatRGBA8Sint, 4);
      case DXGI_FORMAT_R16G16_TYPELESS:
      case DXGI_FORMAT_R16G16_FLOAT:
        return Fmt(MTL::PixelFormatRG16Float, 4);
      case DXGI_FORMAT_R16G16_UNORM:
        return Fmt(MTL::PixelFormatRG16Unorm, 4);
      case DXGI_FORMAT_R16G16_UINT:
        return Fmt(MTL::PixelFormatRG16Uint, 4);
      case DXGI_FORMAT_R16G16_SNORM:
        return Fmt(MTL::PixelFormatRG16Snorm, 4);
      case DXGI_FORMAT_R16G16_SINT:
        return Fmt(MTL::PixelFormatRG16Sint, 4);
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_R32_FLOAT:
        return Fmt(MTL::PixelFormatR32Float, 4);
      case DXGI_FORMAT_D32_FLOAT:
        return DepthFmt(MTL::PixelFormatDepth32Float, 4, false);
      case DXGI_FORMAT_R32_UINT:
        return Fmt(MTL::PixelFormatR32Uint, 4);
      case DXGI_FORMAT_R32_SINT:
        return Fmt(MTL::PixelFormatR32Sint, 4);
      case DXGI_FORMAT_R24G8_TYPELESS:
      case DXGI_FORMAT_D24_UNORM_S8_UINT:
      case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
      case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return DepthFmt(MTL::PixelFormatDepth32Float_Stencil8, 8, true);
      case DXGI_FORMAT_R8G8_TYPELESS:
      case DXGI_FORMAT_R8G8_UNORM:
        return Fmt(MTL::PixelFormatRG8Unorm, 2);
      case DXGI_FORMAT_R8G8_UINT:
        return Fmt(MTL::PixelFormatRG8Uint, 2);
      case DXGI_FORMAT_R8G8_SNORM:
        return Fmt(MTL::PixelFormatRG8Snorm, 2);
      case DXGI_FORMAT_R8G8_SINT:
        return Fmt(MTL::PixelFormatRG8Sint, 2);
      case DXGI_FORMAT_R16_TYPELESS:
      case DXGI_FORMAT_R16_FLOAT:
        return Fmt(MTL::PixelFormatR16Float, 2);
      case DXGI_FORMAT_D16_UNORM:
        return DepthFmt(MTL::PixelFormatDepth16Unorm, 2, false);
      case DXGI_FORMAT_R16_UNORM:
        return Fmt(MTL::PixelFormatR16Unorm, 2);
      case DXGI_FORMAT_R16_UINT:
        return Fmt(MTL::PixelFormatR16Uint, 2);
      case DXGI_FORMAT_R16_SNORM:
        return Fmt(MTL::PixelFormatR16Snorm, 2);
      case DXGI_FORMAT_R16_SINT:
        return Fmt(MTL::PixelFormatR16Sint, 2);
      case DXGI_FORMAT_R8_TYPELESS:
      case DXGI_FORMAT_R8_UNORM:
      case DXGI_FORMAT_A8_UNORM:
        return Fmt(MTL::PixelFormatR8Unorm, 1);
      case DXGI_FORMAT_R8_UINT:
        return Fmt(MTL::PixelFormatR8Uint, 1);
      case DXGI_FORMAT_R8_SNORM:
        return Fmt(MTL::PixelFormatR8Snorm, 1);
      case DXGI_FORMAT_R8_SINT:
        return Fmt(MTL::PixelFormatR8Sint, 1);
      case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return Fmt(MTL::PixelFormatRGB9E5Float, 4);
      case DXGI_FORMAT_BC1_TYPELESS:
      case DXGI_FORMAT_BC1_UNORM:
        return Fmt(MTL::PixelFormatBC1_RGBA, 8, 4);
      case DXGI_FORMAT_BC1_UNORM_SRGB:
        return Fmt(MTL::PixelFormatBC1_RGBA_sRGB, 8, 4);
      case DXGI_FORMAT_BC2_TYPELESS:
      case DXGI_FORMAT_BC2_UNORM:
        return Fmt(MTL::PixelFormatBC2_RGBA, 16, 4);
      case DXGI_FORMAT_BC2_UNORM_SRGB:
        return Fmt(MTL::PixelFormatBC2_RGBA_sRGB, 16, 4);
      case DXGI_FORMAT_BC3_TYPELESS:
      case DXGI_FORMAT_BC3_UNORM:
        return Fmt(MTL::PixelFormatBC3_RGBA, 16, 4);
      case DXGI_FORMAT_BC3_UNORM_SRGB:
        return Fmt(MTL::PixelFormatBC3_RGBA_sRGB, 16, 4);
      case DXGI_FORMAT_BC4_TYPELESS:
      case DXGI_FORMAT_BC4_UNORM:
        return Fmt(MTL::PixelFormatBC4_RUnorm, 8, 4);
      case DXGI_FORMAT_BC4_SNORM:
        return Fmt(MTL::PixelFormatBC4_RSnorm, 8, 4);
      case DXGI_FORMAT_BC5_TYPELESS:
      case DXGI_FORMAT_BC5_UNORM:
        return Fmt(MTL::PixelFormatBC5_RGUnorm, 16, 4);
      case DXGI_FORMAT_BC5_SNORM:
        return Fmt(MTL::PixelFormatBC5_RGSnorm, 16, 4);
      case DXGI_FORMAT_BC6H_TYPELESS:
      case DXGI_FORMAT_BC6H_UF16:
        return Fmt(MTL::PixelFormatBC6H_RGBUfloat, 16, 4);
      case DXGI_FORMAT_BC6H_SF16:
        return Fmt(MTL::PixelFormatBC6H_RGBFloat, 16, 4);
      case DXGI_FORMAT_BC7_TYPELESS:
      case DXGI_FORMAT_BC7_UNORM:
        return Fmt(MTL::PixelFormatBC7_RGBAUnorm, 16, 4);
      case DXGI_FORMAT_BC7_UNORM_SRGB:
        return Fmt(MTL::PixelFormatBC7_RGBAUnorm_sRGB, 16, 4);
      case DXGI_FORMAT_B5G6R5_UNORM:
        return Fmt(MTL::PixelFormatB5G6R5Unorm, 2);
      case DXGI_FORMAT_B5G5R5A1_UNORM:
        return Fmt(MTL::PixelFormatBGR5A1Unorm, 2);
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8X8_TYPELESS:
      case DXGI_FORMAT_B8G8R8X8_UNORM:
        return Fmt(MTL::PixelFormatBGRA8Unorm, 4);
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return Fmt(MTL::PixelFormatBGRA8Unorm_sRGB, 4);
      case DXGI_FORMAT_B4G4R4A4_UNORM:
      {
        // MoltenVK A4R4G4B4: ABGR4 swizzled to G, B, A, R
        FormatInfo i = Fmt(MTL::PixelFormatABGR4Unorm, 2);
        i.swizzle[0] = 1, i.swizzle[1] = 2, i.swizzle[2] = 3, i.swizzle[3] = 0;
        return i;
      }
      default:
        return {};
      }
    }

    MTL::VertexFormat VertexFormat(DXGI_FORMAT f)
    {
      switch (f)
      {
      case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return MTL::VertexFormatFloat4;
      case DXGI_FORMAT_R32G32B32A32_UINT:
        return MTL::VertexFormatUInt4;
      case DXGI_FORMAT_R32G32B32A32_SINT:
        return MTL::VertexFormatInt4;
      case DXGI_FORMAT_R32G32B32_FLOAT:
        return MTL::VertexFormatFloat3;
      case DXGI_FORMAT_R32G32B32_UINT:
        return MTL::VertexFormatUInt3;
      case DXGI_FORMAT_R32G32B32_SINT:
        return MTL::VertexFormatInt3;
      case DXGI_FORMAT_R32G32_FLOAT:
        return MTL::VertexFormatFloat2;
      case DXGI_FORMAT_R32G32_UINT:
        return MTL::VertexFormatUInt2;
      case DXGI_FORMAT_R32G32_SINT:
        return MTL::VertexFormatInt2;
      case DXGI_FORMAT_R32_FLOAT:
        return MTL::VertexFormatFloat;
      case DXGI_FORMAT_R32_UINT:
        return MTL::VertexFormatUInt;
      case DXGI_FORMAT_R32_SINT:
        return MTL::VertexFormatInt;
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return MTL::VertexFormatHalf4;
      case DXGI_FORMAT_R16G16B16A16_UNORM:
        return MTL::VertexFormatUShort4Normalized;
      case DXGI_FORMAT_R16G16B16A16_SNORM:
        return MTL::VertexFormatShort4Normalized;
      case DXGI_FORMAT_R16G16B16A16_UINT:
        return MTL::VertexFormatUShort4;
      case DXGI_FORMAT_R16G16B16A16_SINT:
        return MTL::VertexFormatShort4;
      case DXGI_FORMAT_R16G16_FLOAT:
        return MTL::VertexFormatHalf2;
      case DXGI_FORMAT_R16G16_UNORM:
        return MTL::VertexFormatUShort2Normalized;
      case DXGI_FORMAT_R16G16_SNORM:
        return MTL::VertexFormatShort2Normalized;
      case DXGI_FORMAT_R16G16_UINT:
        return MTL::VertexFormatUShort2;
      case DXGI_FORMAT_R16G16_SINT:
        return MTL::VertexFormatShort2;
      case DXGI_FORMAT_R16_FLOAT:
        return MTL::VertexFormatHalf;
      case DXGI_FORMAT_R16_UNORM:
        return MTL::VertexFormatUShortNormalized;
      case DXGI_FORMAT_R16_SNORM:
        return MTL::VertexFormatShortNormalized;
      case DXGI_FORMAT_R16_UINT:
        return MTL::VertexFormatUShort;
      case DXGI_FORMAT_R16_SINT:
        return MTL::VertexFormatShort;
      case DXGI_FORMAT_R8G8B8A8_UNORM:
        return MTL::VertexFormatUChar4Normalized;
      case DXGI_FORMAT_R8G8B8A8_SNORM:
        return MTL::VertexFormatChar4Normalized;
      case DXGI_FORMAT_R8G8B8A8_UINT:
        return MTL::VertexFormatUChar4;
      case DXGI_FORMAT_R8G8B8A8_SINT:
        return MTL::VertexFormatChar4;
      case DXGI_FORMAT_B8G8R8A8_UNORM:
        return MTL::VertexFormatUChar4Normalized_BGRA;
      case DXGI_FORMAT_R8G8_UNORM:
        return MTL::VertexFormatUChar2Normalized;
      case DXGI_FORMAT_R8G8_SNORM:
        return MTL::VertexFormatChar2Normalized;
      case DXGI_FORMAT_R8G8_UINT:
        return MTL::VertexFormatUChar2;
      case DXGI_FORMAT_R8G8_SINT:
        return MTL::VertexFormatChar2;
      case DXGI_FORMAT_R8_UNORM:
        return MTL::VertexFormatUCharNormalized;
      case DXGI_FORMAT_R8_UINT:
        return MTL::VertexFormatUChar;
      case DXGI_FORMAT_R10G10B10A2_UNORM:
        return MTL::VertexFormatUInt1010102Normalized;
      case DXGI_FORMAT_R10G10B10A2_UINT:
        return MTL::VertexFormatUInt1010102Normalized; // Metal lacks integer 10:10:10:2; read normalized.
      case DXGI_FORMAT_R11G11B10_FLOAT:
        return MTL::VertexFormatFloatRG11B10;
      case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return MTL::VertexFormatFloatRGB9E5;
      default:
        return MTL::VertexFormatInvalid;
      }
    }

    uint32_t VertexFormatBytes(DXGI_FORMAT f)
    {
      const FormatInfo i = Format(f);

      switch (f)
      {
      case DXGI_FORMAT_R32G32B32_FLOAT:
      case DXGI_FORMAT_R32G32B32_UINT:
      case DXGI_FORMAT_R32G32B32_SINT:
        return 12;
      default:
        return i.bytes;
      }
    }

    MTL::BlendFactor BlendFactor(D3D12_BLEND b)
    {
      switch (b)
      {
      case D3D12_BLEND_ZERO:
        return MTL::BlendFactorZero;
      case D3D12_BLEND_ONE:
        return MTL::BlendFactorOne;
      case D3D12_BLEND_SRC_COLOR:
        return MTL::BlendFactorSourceColor;
      case D3D12_BLEND_INV_SRC_COLOR:
        return MTL::BlendFactorOneMinusSourceColor;
      case D3D12_BLEND_SRC_ALPHA:
        return MTL::BlendFactorSourceAlpha;
      case D3D12_BLEND_INV_SRC_ALPHA:
        return MTL::BlendFactorOneMinusSourceAlpha;
      case D3D12_BLEND_DEST_ALPHA:
        return MTL::BlendFactorDestinationAlpha;
      case D3D12_BLEND_INV_DEST_ALPHA:
        return MTL::BlendFactorOneMinusDestinationAlpha;
      case D3D12_BLEND_DEST_COLOR:
        return MTL::BlendFactorDestinationColor;
      case D3D12_BLEND_INV_DEST_COLOR:
        return MTL::BlendFactorOneMinusDestinationColor;
      case D3D12_BLEND_SRC_ALPHA_SAT:
        return MTL::BlendFactorSourceAlphaSaturated;
      case D3D12_BLEND_BLEND_FACTOR:
        return MTL::BlendFactorBlendColor;
      case D3D12_BLEND_INV_BLEND_FACTOR:
        return MTL::BlendFactorOneMinusBlendColor;
      case D3D12_BLEND_SRC1_COLOR:
        return MTL::BlendFactorSource1Color;
      case D3D12_BLEND_INV_SRC1_COLOR:
        return MTL::BlendFactorOneMinusSource1Color;
      case D3D12_BLEND_SRC1_ALPHA:
        return MTL::BlendFactorSource1Alpha;
      case D3D12_BLEND_INV_SRC1_ALPHA:
        return MTL::BlendFactorOneMinusSource1Alpha;
      case D3D12_BLEND(20):
        return MTL::BlendFactorBlendAlpha; // D3D12_BLEND_ALPHA_FACTOR
      case D3D12_BLEND(21):
        return MTL::BlendFactorOneMinusBlendAlpha; // D3D12_BLEND_INV_ALPHA_FACTOR
      default:
        return MTL::BlendFactorOne;
      }
    }

    MTL::BlendOperation BlendOp(D3D12_BLEND_OP op)
    {
      switch (op)
      {
      case D3D12_BLEND_OP_SUBTRACT:
        return MTL::BlendOperationSubtract;
      case D3D12_BLEND_OP_REV_SUBTRACT:
        return MTL::BlendOperationReverseSubtract;
      case D3D12_BLEND_OP_MIN:
        return MTL::BlendOperationMin;
      case D3D12_BLEND_OP_MAX:
        return MTL::BlendOperationMax;
      default:
        return MTL::BlendOperationAdd;
      }
    }

    // D3D12 comparison and stencil enums start at 1, in Metal order.
    MTL::CompareFunction Compare(D3D12_COMPARISON_FUNC f)
    {
      return f >= D3D12_COMPARISON_FUNC_NEVER && f <= D3D12_COMPARISON_FUNC_ALWAYS ? MTL::CompareFunction(uint32_t(f) - 1) : MTL::CompareFunctionAlways;
    }

    MTL::StencilOperation StencilOp(D3D12_STENCIL_OP op)
    {
      return op >= D3D12_STENCIL_OP_KEEP && op <= D3D12_STENCIL_OP_DECR ? MTL::StencilOperation(uint32_t(op) - 1) : MTL::StencilOperationKeep;
    }

    MTL::SamplerAddressMode AddressMode(D3D12_TEXTURE_ADDRESS_MODE m)
    {
      switch (m)
      {
      case D3D12_TEXTURE_ADDRESS_MODE_MIRROR:
        return MTL::SamplerAddressModeMirrorRepeat;
      case D3D12_TEXTURE_ADDRESS_MODE_CLAMP:
        return MTL::SamplerAddressModeClampToEdge;
      case D3D12_TEXTURE_ADDRESS_MODE_BORDER:
        return MTL::SamplerAddressModeClampToBorderColor;
      case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE:
        return MTL::SamplerAddressModeMirrorClampToEdge;
      default:
        return MTL::SamplerAddressModeRepeat;
      }
    }

    MTL::PrimitiveType Primitive(D3D_PRIMITIVE_TOPOLOGY t)
    {
      switch (t)
      {
      case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
        return MTL::PrimitiveTypePoint;
      case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
        return MTL::PrimitiveTypeLine;
      case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
        return MTL::PrimitiveTypeLineStrip;
      case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
        return MTL::PrimitiveTypeTriangleStrip;
      default:
        return MTL::PrimitiveTypeTriangle;
      }
    }

    MTL::TextureSwizzle Swizzle(uint32_t c, const FormatInfo &fi)
    {
      // Component mapping: 0-3 RGBA, 4 zero, 5 one
      if (c < 4)
        return MTL::TextureSwizzle(uint32_t(MTL::TextureSwizzleRed) + fi.swizzle[c]);

      return c == 4 ? MTL::TextureSwizzleZero : MTL::TextureSwizzleOne;
    }

    uint64_t Hash(const void *data, size_t size, uint64_t seed = 0)
    {
      return XXH3_64bits_withSeed(data, size, seed);
    }

    // Metal label string; caller manages its lifetime.
    NS::String *Str(std::string_view s)
    {
      const std::string z(s);
      return NS::String::alloc()->init(z.c_str(), NS::UTF8StringEncoding);
    }

    // Rewrite SPIRV-Cross push-constant device pointers to constant for Apple's constant cache. Keep dynamic offsets as device loads unless enabled; return empty if unchanged.
    std::string ConstantSpace(const std::string &src, bool dynamic)
    {
      static constexpr std::string_view kTargets[] = {"(g_PushConstants.", "(reinterpret_cast<ulong>(g_PushConstants."};
      static constexpr std::string_view kCasts[] = {"reinterpret_cast<device ", "as_type<device "};
      std::string out;
      size_t from = 0, done = 0;
      bool any = false;

      for (;;)
      {
        size_t best = std::string::npos, cast_len = 0;

        for (std::string_view c : kCasts)
        {
          const size_t at = src.find(c, from);

          if (at < best)
          {
            best = at;
            cast_len = c.size();
          }
        }

        if (best == std::string::npos)
          break;

        // Find the cast type's closing '>' and target expression.
        const size_t type_at = best + cast_len, gt = src.find('>', type_at);
        from = best + cast_len;

        if (gt == std::string::npos || gt - type_at > 32 || src[gt - 1] != '*')
          continue;

        bool target = false;

        for (std::string_view t : kTargets)
          target = target || src.compare(gt + 1, t.size(), t) == 0;

        if (!target)
          continue;

        // Literal offsets: g_PushConstants.Name or Name + 123ul
        if (!dynamic && src.compare(gt + 1, 17, "(g_PushConstants.") == 0)
        {
          size_t at = gt + 18;

          while (at < src.size() && (std::isalnum(static_cast<unsigned char>(src[at])) || src[at] == '_'))
            ++at;

          bool literal = at < src.size() && src[at] == ')';

          if (!literal && src.compare(at, 3, " + ") == 0)
          {
            size_t d = at + 3;

            while (d < src.size() && std::isdigit(static_cast<unsigned char>(src[d])))
              ++d;

            literal = d > at + 3 && src.compare(d, 3, "ul)") == 0;
          }

          if (!literal)
            continue;
        }

        const std::string_view type(src.data() + type_at, gt - type_at); // "float4*"
        const size_t device_at = best + cast_len - 7;                    // "device "

        // Rewrite the preceding device pointer declaration too.
        size_t decl = std::string::npos;
        const std::string decl_head = "device " + std::string(type) + " ";

        if (const size_t line = src.rfind('\n', best); line != std::string::npos)
        {
          const size_t first = src.find_first_not_of(" \t", line + 1);

          if (first != std::string::npos && first < best && src.compare(first, decl_head.size(), decl_head) == 0 && src.find(" = ", first) == best - 3)
            decl = first;
        }

        if (decl != std::string::npos && decl >= done)
        {
          out.append(src, done, decl - done);
          out += "constant ";
          done = decl + 7;
        }

        out.append(src, done, device_at - done);
        out += "constant ";
        done = device_at + 7;
        any = true;
      }

      if (!any)
        return {};

      out.append(src, done, std::string::npos);
      return out;
    }

    std::string ErrorText(NS::Error *e)
    {
      if (!e)
        return "(no error object)";

      NS::String *d = e->localizedDescription();
      return d && d->utf8String() ? std::string(d->utf8String()) : std::string("(no description)");
    }

    // Scoped autorelease pool to prevent object buildup on worker threads.
    struct Pool
    {
      NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
      ~Pool() { pool->release(); }
      Pool() = default;
      Pool(const Pool &) = delete;
      Pool &operator=(const Pool &) = delete;
    };

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    uint64_t AvailableMemory()
    {
#if defined(SST_METAL_IOS)
      return os_proc_available_memory();
#else
      return 0;
#endif
    }

    constexpr uint64_t kHeapBytes = 64ull << 20;
    constexpr uint32_t kStartHeaps = 6;             // Preallocate enough heaps for a court; later allocations can fail.
    constexpr uint64_t kMemorySpare = 192ull << 20; // Minimum headroom below iOS memory limit
    constexpr uint32_t kFencesPerList = 64;
    constexpr uint32_t kTimestampEncoders = 384; // encoders sampled per command list
    // Four samples per encoder: vertex and fragment start/end. Blits use first/last; overlapping passes need actual durations.
    constexpr uint32_t kSamplesPerEncoder = 4;

    namespace
    {
      std::string FormatName(uint16_t f); // Short pixel format name for logs

      // Presenter textures for output-pass statistics
      std::mutex g_outputs_mutex;
      std::vector<MTL::Texture *> g_outputs;

      bool IsOutput(MTL::Texture *t)
      {
        std::lock_guard lock(g_outputs_mutex);
        return t && std::find(g_outputs.begin(), g_outputs.end(), t) != g_outputs.end();
      }

      // Check whether rectangles cover the whole target.
      bool CoverAll(const std::vector<D3D12_RECT> &v, LONG w, LONG h)
      {
        std::vector<LONG> xs = {0, w}, ys = {0, h};

        for (const D3D12_RECT &r : v)
        {
          xs.push_back(std::clamp(r.left, LONG(0), w));
          xs.push_back(std::clamp(r.right, LONG(0), w));
          ys.push_back(std::clamp(r.top, LONG(0), h));
          ys.push_back(std::clamp(r.bottom, LONG(0), h));
        }

        std::sort(xs.begin(), xs.end());
        xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
        std::sort(ys.begin(), ys.end());
        ys.erase(std::unique(ys.begin(), ys.end()), ys.end());

        for (size_t i = 0; i + 1 < xs.size(); ++i)
        {
          for (size_t j = 0; j + 1 < ys.size(); ++j)
          {
            const bool covered = std::any_of(v.begin(), v.end(), [&](const D3D12_RECT &r)
                                             { return r.left <= xs[i] && r.top <= ys[j] && r.right >= xs[i + 1] && r.bottom >= ys[j + 1]; });

            if (!covered)
              return false;
          }
        }

        return true;
      }
    }

    class Dev;
    class MetalTimestampPool;

    thread_local bool t_compiler_threw = false; // Compiler threw during this thread's CreatePipeline.
    thread_local bool t_compile_worker = false;
    thread_local bool t_no_trim = false; // Retry with all vertex outputs.

    // Mark active shader compiles so crashes can trigger safe math on restart.
    struct CompileMarker
    {
      std::filesystem::path file;

      CompileMarker(const std::filesystem::path &dir, uint64_t vs, uint64_t ps, uint8_t math)
      {
        if (dir.empty()) // Skip early pipelines before OpenPipelineCache.
          return;

        static std::atomic<uint32_t> next{0};
        thread_local const uint32_t id = next.fetch_add(1);
        file = dir / std::format("metal_compiling_{}.txt", id);
        std::ofstream f(file, std::ios::trunc);
        f << std::format("{:x} {:x} {}\n", vs, ps, math);
      }

      ~CompileMarker()
      {
        if (!file.empty())
        {
          std::error_code ec;
          std::filesystem::remove(file, ec);
        }
      }
    };

    // Completion handler data: timestamp resolves, copies and encoders
    struct ListFinish
    {
      MTL::CounterSampleBuffer *samples = nullptr; // retained
      uint32_t sample_count = 0;

      struct Mapping
      {
        std::shared_ptr<MetalTimestampPool> pool;
        uint32_t index;
        uint32_t sample; // UINT32_MAX: none
      };

      struct Copy
      {
        std::shared_ptr<MetalTimestampPool> pool;
        uint32_t first, count;
        MTL::Buffer *dst; // retained
        uint64_t offset;
      };

      std::vector<Mapping> mappings;
      std::vector<Copy> copies;

      // Sampled encoder metadata for Dev::EncoderStats
      struct Encoder
      {
        uint8_t kind;                   // 0 render, 1 clear, 2 blit/copy, 3 output pass
        uint8_t color_load, depth_load; // MTL::LoadAction (Load reads target into tile memory)
        uint16_t w, h;
        uint16_t color_format, depth_format; // MTL::PixelFormat
        uint32_t draws;
        uint8_t label;         // PassLabel ID at encoder start
        uint32_t vertices = 0; // Vertices or indices drawn
        uint8_t vwait;         // Vertex wait: 1 buffer copies, 2 earlier texture-writing passes
      };

      std::vector<Encoder> encoders;
      bool main = false;                 // Main frame list, not uploads
      double gpu_start = 0, gpu_end = 0; // GPUStartTime / GPUEndTime (host seconds)
    };

    class MetalTexture final : public Texture
    {
    public:
      explicit MetalTexture(Dev &dev);
      ~MetalTexture() override;
      void SetName(std::string_view name) override;

      // Owned SRV view; reuse texture if unchanged.
      MTL::Texture *View(MTL::PixelFormat format, MTL::TextureType type, NS::Range levels, NS::Range slices, MTL::TextureSwizzleChannels swizzle, bool plain);

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_;
      MTL::Texture *texture = nullptr;
      uint64_t lossy_saved = 0;  // Bytes saved by lossy compression
      MTL::Heap *heap = nullptr; // Source heap (non-owning)
      FormatInfo format;
      MTL::TextureType type = MTL::TextureType2D;
      uint32_t width = 1, height = 1, depth = 1, mips = 1, layers = 1, samples = 1;
      bool volume = false, cube_compatible = false;
      uint64_t bytes = 0;

    private:
      std::mutex views_mutex_;
      std::vector<MTL::Texture *> views_;
    };

    class MetalBuffer final : public Buffer
    {
    public:
      explicit MetalBuffer(Dev &dev);
      ~MetalBuffer() override;
      void SetName(std::string_view name) override;

      const uint8_t *Map(size_t /*begin*/, size_t /*end*/) override
      {
        return buffer && heap != HeapType::kDefault ? static_cast<const uint8_t *>(buffer->contents()) : nullptr;
      }

      void Unmap() override {}

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_;
      MTL::Buffer *buffer = nullptr;
      HeapType heap = HeapType::kDefault;
    };

    // Share render state across encoder-state variants.
    struct RenderState
    {
      explicit RenderState(MTL::RenderPipelineState *s) : state(s) {}
      ~RenderState()
      {
        if (state)
          state->release();
      }
      RenderState(const RenderState &) = delete;
      RenderState &operator=(const RenderState &) = delete;

      MTL::RenderPipelineState *state = nullptr;
    };

    class MetalPipeline final : public Pipeline
    {
    public:
      std::shared_ptr<RenderState> render;     // Released via Dev::Retire
      MTL::DepthStencilState *depth = nullptr; // Owned by device cache
      MTL::CullMode cull = MTL::CullModeNone;
      MTL::Winding winding = MTL::WindingClockwise;
      MTL::DepthClipMode clip = MTL::DepthClipModeClip;
      MTL::TriangleFillMode fill = MTL::TriangleFillModeFill;
      float bias = 0, bias_slope = 0, bias_clamp = 0;
      bool strip_cut = false;
      bool vertex_input = false;
      Dev *dev = nullptr;
      std::shared_ptr<std::atomic<bool>> alive; // False after device destruction
      ~MetalPipeline() override;
    };

    class MetalTimestampPool final : public TimestampPool, public std::enable_shared_from_this<MetalTimestampPool>
    {
    public:
      explicit MetalTimestampPool(uint32_t n) : count(n), values(n, 0) {}
      uint32_t count;
      std::mutex mutex;
      std::vector<uint64_t> values;
    };

    // An RTV / DSV table entry
    struct TargetView
    {
      MTL::Texture *texture = nullptr; // Non-owning texture
      uint32_t level = 0, slice = 0, plane = 0;
      uint32_t width = 0, height = 0;
      MTL::PixelFormat format = MTL::PixelFormatInvalid;
      bool depth = false, stencil = false;
      uint32_t samples = 1;
    };

    class MetalCommandList;

    class Dev final : public Device
    {
    public:
      Dev(MTL::Device *device, MTL::CommandQueue *queue) : device_(device->retain()), queue_(queue->retain()) {}
      ~Dev() override;

      bool Initialize(std::string *why);

      Backend backend() const override { return Backend::kMetal; }
      ShaderFormat shader_format() const override { return ShaderFormat::kSpirv; }
      KernelLanguage kernel_language() const override { return KernelLanguage::kMsl; }

      TextureRef CreateTexture(const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE *clear) override;
      BufferRef CreateBuffer(uint64_t size, HeapType heap, D3D12_RESOURCE_STATES initial) override;
      uint64_t TextureBytes(const D3D12_RESOURCE_DESC &desc) override;
      void Footprints(const D3D12_RESOURCE_DESC &desc, uint32_t first, uint32_t count, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprints, uint32_t *rows, uint64_t *row_bytes, uint64_t *total) override;
      bool SupportsSamples(DXGI_FORMAT format, uint32_t samples) override;
      bool SupportsSampling(DXGI_FORMAT format) override;
      uint32_t MaxVolumeSize() const override { return 2048; }

      bool CreateTables(TableSizes &sizes) override;
      void WriteSrv(uint32_t slot, Texture &texture, const D3D12_SHADER_RESOURCE_VIEW_DESC &desc) override;
      void WriteSampler(uint32_t slot, const D3D12_SAMPLER_DESC &desc) override;
      void WriteRtv(uint32_t slot, Texture &texture, const D3D12_RENDER_TARGET_VIEW_DESC *desc) override;
      void WriteDsv(uint32_t slot, Texture &texture, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc) override;
      bool CreateLayouts() override { return srv_table_ && sampler_table_; }

      PipelineRef CreatePipeline(const PipelineDesc &desc, int32_t *error) override;
      std::unique_ptr<PipelineCache> OpenPipelineCache(const std::filesystem::path &path) override;

      TimestampPoolRef CreateTimestampPool(uint32_t count) override;
      uint64_t TimestampFrequency() override { return timestamp_frequency_; }

      std::unique_ptr<CommandList> CreateCommandList(uint32_t slots) override;
      uint64_t Submit(CommandList &list, CommandList *first) override;
      uint64_t CompletedFence() override { return completed_.load(std::memory_order_acquire); }
      void WaitFence(uint64_t value) override;
      uint64_t LastSubmitted() const override { return submitted_.load(std::memory_order_acquire); }

      void FreeReleased() override;
      std::string MemoryStats() override;
      // Allocated Metal memory minus reusable texture heap space.
      uint64_t GpuMemoryUsed() override
      {
        uint64_t free = 0;

        {
          std::lock_guard lock(heaps_mutex_);

          for (MTL::Heap *h : heaps_)
            free += h->size() - std::min<uint64_t>(h->size(), h->usedSize());
        }

        const uint64_t total = device_->currentAllocatedSize();
        return total - std::min(total, free);
      }
      std::string CompileStats() override;
      std::string SubmitStats() override;
      std::string EncoderStats() override;
      bool RunCompute(std::shared_ptr<ComputeRun> run) override;
      void *ComputeKernel(const std::string *source, std::string_view entry) override;

      // Record completed encoder timings for the GPU breakdown.
      void AddEncoderTimes(const ListFinish &finish, const MTL::CounterResultTimestamp *ts, size_t count);

      // For the objects and command lists
      MTL::Device *device() const { return device_; }
      MTL::CommandQueue *queue() const { return queue_; }
      MTL::Buffer *srv_table() const { return srv_table_; }
      MTL::Buffer *sampler_table() const { return sampler_table_; }
      uint32_t blit_sampler() const { return blit_sampler_slot_; }
      bool timestamps() const { return counter_set_ != nullptr; }
      MTL::CounterSet *counter_set() const { return counter_set_; }

      const TargetView &Rtv(uint32_t slot) const { return slot < rtvs_.size() ? rtvs_[slot] : kNoTarget; }
      const TargetView &Dsv(uint32_t slot) const { return slot < dsvs_.size() ? dsvs_[slot] : kNoTarget; }

      // Defer destruction until submitted and recording work finishes.
      void Retire(std::function<void()> destroy);

      // Track residency for indirectly accessed allocations.
      void MakeResident(MTL::Allocation *a);
      void Evict(MTL::Allocation *a);

      // Map GPU addresses to vertex/index buffers.
      void TrackBuffer(MetalBuffer *buffer);
      void ForgetBuffer(MetalBuffer *buffer);
      MetalBuffer *FindBuffer(GpuAddress address, uint64_t *offset);

      // Chain fence orders consecutive command buffers.
      MTL::Fence *chain_fence() const { return chain_fence_; }

      // Buffer copies update this fence; vertex stages wait on it when fragment-only waits are enabled.
      MTL::Fence *buffer_fence() const { return buffer_fence_; }

      // Pipeline archive management
      size_t SaveArchive();
      bool ArchiveDirty() const { return archive_dirty_; }
      size_t ArchiveBytes() const { return archive_bytes_; }

      // Rectangle clear pipelines by target formats and sample count.
      MTL::RenderPipelineState *ClearPipeline(MTL::PixelFormat color, MTL::PixelFormat depth, bool stencil, uint32_t samples, bool write_color);
      MTL::DepthStencilState *ClearDepthState(bool depth, bool stencil);

      // Completion handler marks nonzero fence values done.
      void Completed(uint64_t value, double gpu_ms);

      // GPU failure loses the frame's work.
      void Failed(const std::string &error)
      {
        const uint32_t n = gpu_errors_.fetch_add(1) + 1;

        if (n <= 10 || n % 100 == 0)
          REXLOG_ERROR("[sst-native] Metal: a command buffer failed on the GPU ({} so far): {}", n, error);
      }

      bool WarnOnce(uint64_t key)
      {
        std::lock_guard lock(warn_mutex_);
        return warned_.insert(key).second;
      }

      const std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    private:
      static inline const TargetView kNoTarget = {};

      void Collect();
      MTL::Function *Function(const ShaderCode &code, const MslRequest &request, std::string *error, uint64_t *inputs = nullptr);
      std::unordered_map<uint64_t, uint64_t> library_inputs_; // Library key -> fragment inputs (shaders_mutex_)

      // Async compute kernels by source and entry: 1 compiling, 2 ready, 3 failed.
      struct KernelEntry
      {
        std::atomic<int> state{1};
        MTL::ComputePipelineState *pso = nullptr;
      };

      std::mutex compute_mutex_;
      std::unordered_map<uint64_t, std::shared_ptr<KernelEntry>> compute_kernels_;
      std::shared_ptr<KernelEntry> Kernel(const std::string &source, std::string_view entry); // Starts compilation

    public:
      // GPU time for uploads and compute before the main frame.
      void AddPrepassTime(double gpu_ms)
      {
        std::lock_guard lock(stats_mutex_);
        st_pre_ms_ += gpu_ms;
        ++st_pre_count_;
      }

    private:
      double st_pre_ms_ = 0;
      uint64_t st_pre_count_ = 0;
      std::atomic<uint32_t> trimmed_pipelines_{0}, untrimmed_retries_{0};
      MTL::DepthStencilState *DepthState(const D3D12_DEPTH_STENCIL_DESC &d, bool has_depth, bool has_stencil);
      MTL::Texture *HeapTexture(MTL::TextureDescriptor *td, uint64_t size, MTL::Heap **from);
      MTL::Heap *NewHeap();
      void CalibrateTimestamps();

      MTL::Device *device_ = nullptr;
      MTL::CommandQueue *queue_ = nullptr;
      MTL::ResidencySet *residency_ = nullptr;
      std::mutex residency_mutex_;
      bool residency_dirty_ = false;
      MTL::Fence *chain_fence_ = nullptr;
      MTL::Fence *buffer_fence_ = nullptr;
      bool bc_ = false;

      std::atomic<uint64_t> submitted_{0}, completed_{0};
      std::atomic<uint32_t> gpu_errors_{0};
      std::mutex fence_mutex_;
      std::condition_variable fence_cv_;

      std::mutex garbage_mutex_;
      std::vector<std::pair<uint64_t, std::function<void()>>> garbage_;

      std::shared_mutex buffers_mutex_;
      std::map<GpuAddress, MetalBuffer *> buffers_;

      // Texture heaps (sampled textures)
      std::mutex heaps_mutex_;
      std::vector<MTL::Heap *> heaps_;
      std::atomic<int64_t> heap_full_ms_{-100000};
      std::atomic<uint32_t> memory_refusals_{0};

      // View tables
      std::mutex tables_mutex_;
      MTL::Buffer *srv_table_ = nullptr, *sampler_table_ = nullptr;
      uint32_t srv_count_ = 0, sampler_count_ = 0, blit_sampler_slot_ = 0;
      std::vector<MTL::SamplerState *> samplers_;
      std::vector<TargetView> rtvs_, dsvs_;
      MTL::Texture *dummy_ = nullptr;

      // Shaders and pipeline parts
      std::mutex shaders_mutex_;
      std::unordered_map<uint64_t, MTL::Library *> libraries_;  // Null: conversion or compile failed
      std::unordered_map<uint64_t, MTL::Function *> functions_; // Library key ^ specialization
      std::mutex states_mutex_;
      std::unordered_map<uint64_t, std::weak_ptr<RenderState>> render_states_;
      std::unordered_map<uint64_t, MTL::DepthStencilState *> depth_states_;
      std::mutex clear_mutex_;
      MTL::Library *clear_library_ = nullptr;
      std::unordered_map<uint64_t, MTL::RenderPipelineState *> clear_pipelines_;
      MTL::DepthStencilState *clear_depth_[4] = {};

      // Pipeline archive
      std::shared_mutex archive_mutex_;
      MTL::BinaryArchive *archive_ = nullptr;                      // Current session's new pipelines; saved to archive_save_path_.
      std::vector<MTL::BinaryArchive *> base_archives_;            // Read-only archives from earlier sessions
      NS::Array *archives_array_ = nullptr;                        // Combined archives for setBinaryArchives; rebuilt on changes.
      std::vector<MTL::RenderPipelineDescriptor *> archive_descs_; // Descriptors in insertion order, for rebuilding after save failures.
      std::string archive_prefix_;                                 // <stem>_metal
      uint32_t archive_segments_ = 0;                              // Archives saved this session
      void RebuildArchiveArray();
      std::filesystem::path archive_path_;                    // Startup archive; read-only because Metal loads lazily.
      std::filesystem::path archive_save_path_;               // Alternate archive written by SaveArchive
      std::atomic<uint32_t> archive_refused_{0};              // Pipelines rejected by ArchiveAccepts
      bool ArchiveAccepts(MTL::RenderPipelineDescriptor *rd); // Requires exclusive lock
      MTL::BinaryArchive *OpenArchive(const std::filesystem::path *file);
      std::atomic<bool> archive_dirty_{false};
      std::atomic<uint32_t> archive_added_{0}, archive_hits_{0};
      std::atomic<size_t> archive_bytes_{0};

      // Stats since last CompileStats / SubmitStats
      std::mutex stats_mutex_;
      uint32_t st_converted_ = 0, st_compiled_ = 0, st_pipelines_ = 0, st_shared_ = 0, st_failed_ = 0;
      double st_convert_ms_ = 0, st_compile_ms_ = 0, st_pipeline_ms_ = 0;
      uint32_t st_submits_ = 0, st_gpu_count_ = 0;
      double st_gpu_ms_ = 0, st_gpu_max_ = 0, st_commit_ms_ = 0;
      uint64_t pipelines_total_ = 0, shared_total_ = 0;

      // Per-encoder GPU stats grouped by kind, size, formats and loads.
      struct EncoderCost
      {
        double fragment_ms = 0; // Fragment (or full blit) time, apportioned across overlaps
        double vertex_ms = 0;   // Vertex duration; excluded from frame total due to overlap
        uint64_t count = 0, draws = 0, vertices = 0;
        double load_mb = 0, store_mb = 0;
        double raw_ms = 0;                   // Raw fragment duration, including overlaps
        double idle_ms = 0;                  // Idle time before fragment/blit start
        double vstart_ms = 0, fstart_ms = 0; // Stage start offsets from first frame stage
        uint64_t vstarts = 0, fstarts = 0;
        uint64_t vwait_copies = 0, vwait_passes = 0; // Vertex waits on in-frame copies or passes
      };

    public:
      void SetLabelName(uint8_t id, const char *name)
      {
        if (id < 16)
          label_names_[id].store(name, std::memory_order_relaxed);
      }

      // Track destroyed targets to validate carried clears; views do not retain textures.
      void TargetFreed(MTL::Texture *t)
      {
        std::lock_guard lock(freed_mutex_);

        if (freed_targets_.size() >= 256)
          freed_targets_.erase(freed_targets_.begin(), freed_targets_.begin() + 128);

        freed_targets_.push_back(t);
        ++freed_seq_;
      }

      uint64_t FreedSequence()
      {
        std::lock_guard lock(freed_mutex_);
        return freed_seq_;
      }

      bool AliveSince(MTL::Texture *t, uint64_t since)
      {
        std::lock_guard lock(freed_mutex_);
        const uint64_t n = freed_seq_ - since;

        if (n > freed_targets_.size())
          return false;

        return std::find(freed_targets_.end() - ptrdiff_t(n), freed_targets_.end(), t) == freed_targets_.end();
      }

      // Lazy scratch targets for FormatProbe (kProbeFormats)
      MTL::Texture *ProbeTexture(uint32_t i, uint32_t width, uint32_t height);

      // Vertex probe resources; null if creation failed.
      struct VertexProbeKit
      {
        MTL::RenderPipelineState *pipelines[4] = {};
        MTL::Buffer *vertices = nullptr, *matrices = nullptr;
        MTL::Texture *target = nullptr;
        bool failed = false;
      };
      VertexProbeKit vprobe_;
      VertexProbeKit *VertexProbe(bool free);

      bool ProbesRunning() const { return probes_ > 0 && probes_ <= 240; }

      bool CountProbe()
      {
        if (++probes_ <= 240)
          return true;

        if (probes_ == 241)
          ProbeTexture(UINT32_MAX, 0, 0); // Free probe textures

        probes_ = 241;
        return false;
      }

      std::atomic<uint64_t> buffer_bytes_{0}; // Total allocated buffer bytes
      std::filesystem::path cache_dir_;       // Pipeline cache directory for compile markers and safe math list

      // Read-only build-time MSL pack; log runtime conversions to cache/msl_requests.txt for the next pack.
      std::once_flag msl_pack_once_;
      mslpack::View msl_pack_;
      std::mutex msl_requests_mutex_;
      std::unordered_set<uint64_t> msl_requests_seen_;
      bool msl_requests_loaded_ = false;
      uint32_t st_msl_packed_ = 0; // stats_mutex_
      void OpenMslPack();
      bool MslFromPack(const ShaderCode &code, const MslRequest &request, MslResult &out);
      std::unordered_set<uint64_t> safe_math_; // Shaders requiring IEEE-safe math after compiler failures
      std::shared_mutex safe_mutex_;

      // Limit background compiles; track active jobs and dump slow MSL to cache/metal_slow.
    public:
      struct CompileStage
      {
        const char *what = "";
        ShaderCode code[2];
        MslRequest request[2];
        uint64_t ids[2] = {};
        uint8_t math = 0;
        uint32_t msl_kb = 0; // MSL source size in KB
      };

      class CompileScope
      {
      public:
        CompileScope(Dev &dev, const CompileStage &stage);
        ~CompileScope();
        CompileScope(const CompileScope &) = delete;
        CompileScope &operator=(const CompileScope &) = delete;

      private:
        Dev &dev_;
        int32_t slots_ = 0;
        uint64_t token_ = 0;
      };

      void CompileWorkerThread() override { t_compile_worker = true; }

      struct Inflight
      {
        std::chrono::steady_clock::time_point t0;
        const CompileStage *stage;
        bool reported = false;
      };

      std::mutex compile_mutex_;
      std::condition_variable compile_cv_;
      int32_t compile_busy_ = 0;
      int32_t big_waiting_ = 0;                       // Large compiles waiting for all slots; block new small jobs.
      std::unordered_map<uint64_t, uint32_t> msl_kb_; // Shader ID -> MSL KB (compile_mutex_)
      std::atomic<uint32_t> big_compiles_{0};
      std::unordered_map<uint64_t, Inflight> inflight_;
      uint64_t inflight_next_ = 1;
      std::thread watcher_;
      std::condition_variable watcher_cv_;
      bool watcher_quit_ = false;
      uint32_t slow_written_ = 0;

      void WatchCompiles();
      std::atomic<uint32_t> constant_space_libraries_{0}, constant_space_fallbacks_{0};

      bool SafeMath(uint64_t id)
      {
        std::shared_lock lock(safe_mutex_);
        return safe_math_.count(id) != 0;
      }

      void AddSafeMath(uint64_t vs, uint64_t ps)
      {
        std::unique_lock lock(safe_mutex_);
        safe_math_.insert(vs);

        if (ps)
          safe_math_.insert(ps);

        if (!cache_dir_.empty())
        {
          std::ofstream out(cache_dir_ / "metal_safe_math.txt", std::ios::app);
          out << std::format("{:x}\n", vs);

          if (ps)
            out << std::format("{:x}\n", ps);
        }
      }
      std::atomic<uint64_t> lossy_textures_{0}, lossy_saved_{0};
      bool lossy_ = false;

    private:
      MTL::Texture *probe_textures_[8] = {};
      uint32_t probe_w_ = 0, probe_h_ = 0, probes_ = 0;
      std::mutex freed_mutex_;
      std::vector<MTL::Texture *> freed_targets_;
      uint64_t freed_seq_ = 0;
      std::atomic<const char *> label_names_[16] = {};
      double enc_any_ms_ = 0, enc_cb_ms_ = 0, enc_gap_ms_ = 0, last_main_end_ = 0;
      uint64_t enc_gaps_ = 0;

      std::mutex enc_mutex_;
      std::unordered_map<uint64_t, EncoderCost> enc_costs_;
      uint64_t enc_frames_ = 0, enc_encoders_ = 0;
      double enc_busy_ms_ = 0, enc_span_ms_ = 0;

      // Timestamps
      MTL::CounterSet *counter_set_ = nullptr;
      uint64_t timestamp_frequency_ = 0;

      std::mutex warn_mutex_;
      std::unordered_set<uint64_t> warned_;
    };

    // objects

    MetalTexture::MetalTexture(Dev &dev) : dev_(dev), alive_(dev.alive) {}

    MetalTexture::~MetalTexture()
    {
      if (!*alive_)
        return;

      std::vector<MTL::Texture *> views;

      {
        std::lock_guard lock(views_mutex_);
        views.swap(views_);
      }

      Dev &dev = dev_;
      MTL::Texture *t = texture;
      const bool own_allocation = t && !heap;

      if (t && (t->usage() & MTL::TextureUsageRenderTarget))
        dev.TargetFreed(t);

      if (t && t->compressionType() == MTL::TextureCompressionTypeLossy)
      {
        dev.lossy_textures_.fetch_sub(1);
        dev.lossy_saved_.fetch_sub(lossy_saved);
      }

      dev.Retire([&dev, views = std::move(views), t, own_allocation]
                 {
        for (MTL::Texture *v : views)
          v->release();

        if (t)
        {
          if (own_allocation)
            dev.Evict(t);

          t->release();
        } });
    }

    void MetalTexture::SetName(std::string_view name)
    {
      if (!texture)
        return;

      NS::String *s = Str(name);
      texture->setLabel(s);
      s->release();
    }

    MTL::Texture *MetalTexture::View(MTL::PixelFormat fmt, MTL::TextureType view_type, NS::Range levels, NS::Range slices, MTL::TextureSwizzleChannels swizzle, bool plain)
    {
      if (plain)
        return texture;

      MTL::Texture *v = texture->newTextureView(fmt, view_type, levels, slices, swizzle);

      if (!v)
        return nullptr;

      std::lock_guard lock(views_mutex_);
      views_.push_back(v);
      return v;
    }

    MetalBuffer::MetalBuffer(Dev &dev) : dev_(dev), alive_(dev.alive) {}

    MetalBuffer::~MetalBuffer()
    {
      if (!*alive_)
        return;

      dev_.ForgetBuffer(this);
      Dev &dev = dev_;
      MTL::Buffer *b = buffer;

      if (b)
        dev_.buffer_bytes_.fetch_sub(b->allocatedSize());

      dev.Retire([&dev, b]
                 {
        if (b)
        {
          dev.Evict(b);
          b->release();
        } });
    }

    void MetalBuffer::SetName(std::string_view name)
    {
      if (!buffer)
        return;

      NS::String *s = Str(name);
      buffer->setLabel(s);
      s->release();
    }

    MetalPipeline::~MetalPipeline()
    {
      // Render state may still be in GPU use.
      if (dev && render && alive && *alive)
        dev->Retire([r = std::move(render)]() mutable
                    { r.reset(); });
    }

    // command list

    class MetalCommandList final : public CommandList
    {
    public:
      explicit MetalCommandList(Dev &dev) : dev_(dev), alive_(dev.alive) {}
      ~MetalCommandList() override;
      bool Create(uint32_t slots);

      void Begin(uint32_t slot, std::string_view name) override;
      void End() override;

      void Barrier(Texture &texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) override;
      void Barrier(Buffer &buffer, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) override;

      void ClearRtv(uint32_t rtv, const float color[4], const D3D12_RECT *rects, uint32_t rect_count) override;
      void ClearDsv(uint32_t dsv, D3D12_CLEAR_FLAGS flags, float depth, uint8_t stencil, const D3D12_RECT *rects, uint32_t rect_count) override;
      void DiscardNext(uint32_t rtv, const D3D12_RECT &covered) override;
      uint64_t DiscardedLoads() const override { return discarded_loads_; }
      void SetTargets(uint32_t rtv, uint32_t dsv) override;

      void SetViewport(const D3D12_VIEWPORT &v) override;
      void SetScissor(const D3D12_RECT &rect) override;
      void SetBlendFactor(const float factor[4]) override;

      void SetLayout(Layout layout) override;
      void SetPipeline(Pipeline &pipeline) override;
      void SetDrawConstants(GpuAddress vs, GpuAddress ps, GpuAddress shared) override;
      void SetBlitConstants(const int32_t *values, uint32_t count) override;
      void SetBlitSource(uint32_t srv) override;

      void SetVertexBuffer(uint32_t slot, GpuAddress address, uint32_t size, uint32_t stride) override;
      void SetIndexBuffer(GpuAddress address, uint32_t size, DXGI_FORMAT format) override;
      void SetTopology(D3D_PRIMITIVE_TOPOLOGY topology) override { topology_ = topology; }
      void Draw(uint32_t vertices, uint32_t first_vertex) override;
      void DrawIndexed(uint32_t indices, uint32_t first_index, int32_t base_vertex) override;

      void CopyBufferToTexture(Texture &dst, uint32_t subresource, Buffer &src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint) override;
      void CopyBuffer(Buffer &dst, uint64_t dst_offset, Buffer &src, uint64_t src_offset, uint64_t size) override;
      void CopyBufferAll(Buffer &dst, Buffer &src) override;

      void WriteTimestamp(TimestampPool &pool, uint32_t index) override;
      void ResolveTimestamps(TimestampPool &pool, uint32_t first, uint32_t count, Buffer &dst, uint64_t dst_offset) override;

      void Marker(std::string_view text) override;
      void Dispatch(void *kernel, const GpuAddress *buffers, uint32_t count, uint32_t threads, bool barrier) override;

      // Retained command buffer and completion data; Submit takes ownership.
      using Finish = ListFinish;

      MTL::CommandBuffer *TakeCommandBuffer(std::shared_ptr<Finish> *finish)
      {
        MTL::CommandBuffer *cb = cb_;
        cb_ = nullptr;
        *finish = std::move(finish_);
        finish_.reset();
        return cb;
      }

    private:
      // Encoders
      void BeginRendering(uint32_t rtv, uint32_t dsv);
      void EndEncoder();
      MTL::BlitCommandEncoder *Blit();
      MTL::ComputeCommandEncoder *Compute();
      void EncoderStarted(MTL::RenderCommandEncoder *render, MTL::BlitCommandEncoder *blit, MTL::ComputeCommandEncoder *compute = nullptr);
      MTL::Fence *NextFence();
      bool PrepareDraw();
      void ApplyState();
      void ClearInPass(const D3D12_RECT *rects, uint32_t count, const float *color, bool depth, float z, bool stencil, uint8_t s);

      // Starting encoder sample indices; UINT32_MAX means unsampled.
      uint32_t SampleStart() const { return encoders_ < kTimestampEncoders && samples_[slot_] ? kSamplesPerEncoder * encoders_ : UINT32_MAX; }

      // Current sampled encoder metadata
      void NoteEncoder(uint8_t kind, uint32_t w, uint32_t h, MTL::PixelFormat color, MTL::PixelFormat depth, MTL::LoadAction color_load, MTL::LoadAction depth_load);
      Finish::Encoder *cur_info_ = nullptr; // Null if open encoder is unsampled
      uint8_t label_ = 0;                   // PassLabel ID

    public:
      void PassLabel(uint8_t id, const char *name) override;
      void VertexReadsTextures() override { vertex_sync_next_ = true; }
      void SplitPass() override { EndEncoder(); }
      void FormatProbe(uint32_t width, uint32_t height, bool frame_end) override;
      void VertexProbe();

    private:
      void VertexSync();

    public:
    private:
      // Defer full clears to the next render pass's CLEAR load action.
      struct PendingClear
      {
        uint32_t view;
        bool depth;
        TargetView target;
        bool clear_depth, clear_stencil;
        float color[4];
        float z;
        uint8_t stencil;
      };

      PendingClear *FindClear(uint32_t view, bool depth);
      void RunClear(const PendingClear &c);
      void FlushClears(MTL::Texture *texture = nullptr);
      std::vector<PendingClear> pending_clears_;

      // Defer rectangle clears to next pass; skip load if they cover the target.
      struct PendingRects
      {
        uint32_t rtv;
        MTL::Texture *texture;
        float color[4];
        std::vector<D3D12_RECT> rects;
      };

      std::vector<PendingRects> pending_rects_;
      void RunRects(MTL::Texture *texture);      // Null: all textures
      std::vector<PendingClear> carried_clears_; // Clears carried from End to next Begin
      uint64_t carried_seq_ = 0;                 // FreedSequence when clears were carried

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_;
      uint32_t slot_ = 0;

      MTL::CommandBuffer *cb_ = nullptr;                  // retained
      MTL::RenderCommandEncoder *enc_ = nullptr;          // retained
      MTL::BlitCommandEncoder *blit_enc_ = nullptr;       // retained
      MTL::ComputeCommandEncoder *compute_enc_ = nullptr; // retained (Dispatch)
      bool compute_dispatched_ = false;
      bool any_encoder_ = false;

      // Barriers make the next encoder wait on outstanding fences.
      std::vector<MTL::Fence *> fences_;
      uint32_t next_fence_ = 0;
      MTL::Fence *cur_fence_ = nullptr; // Open encoder's fence
      std::vector<MTL::Fence *> unwaited_;
      std::vector<bool> unwaited_vertex_;       // Per-fence vertex wait flags (buffer writes or prior command buffer)
      std::vector<MTL::Fence *> frag_waited_;   // Fragment-only waits for the open render encoder
      std::vector<MTL::Fence *> vertex_fences_; // Vertex waits after barriers: chain fence and buffer copies
      bool cur_writes_buffers_ = false;         // Open blit wrote a buffer
      bool vertex_sync_next_ = false;           // Next vertex shader samples textures (VertexReadsTextures)
      uint8_t start_vwait_ = 0;                 // Starting encoder's in-frame vertex wait type
      bool barrier_pending_ = false;

      // Render pass
      uint32_t want_rtv_ = kNoView, want_dsv_ = kNoView;
      uint32_t cur_rtv_ = kNoView, cur_dsv_ = kNoView;
      uint32_t area_w_ = 0, area_h_ = 0;
      bool cur_depth_ = false, cur_stencil_ = false;
      MTL::PixelFormat cur_color_format_ = MTL::PixelFormatInvalid, cur_depth_format_ = MTL::PixelFormatInvalid;
      uint32_t cur_samples_ = 1;
      uint32_t discard_rtv_ = kNoView;
      uint64_t discarded_loads_ = 0;

      // Requested state; apply on changes or new encoders.
      MetalPipeline *pipeline_ = nullptr;
      bool blit_layout_ = false;
      GpuAddress draw_constants_[3] = {};
      int32_t blit_constants_[10] = {}; // 8 constants, source and sampler indices (BlitConstants)
      MTL::Viewport viewport_ = {0, 0, 1, 1, 0, 1};
      bool viewport_empty_ = false;
      D3D12_RECT scissor_ = {0, 0, 1, 1};
      float blend_[4] = {};
      D3D_PRIMITIVE_TOPOLOGY topology_ = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;

      struct VertexBinding
      {
        MTL::Buffer *buffer = nullptr;
        uint64_t offset = 0;
        uint32_t stride = 0;
      };

      VertexBinding vertex_[kVertexBufferSlots];
      uint32_t vertex_dirty_ = 0;
      MTL::Buffer *index_buffer_ = nullptr;
      uint64_t index_offset_ = 0;
      MTL::IndexType index_type_ = MTL::IndexTypeUInt16;

      // Applied encoder state; reset on new encoder.
      struct Applied
      {
        MetalPipeline *pipeline = nullptr;
        RenderState *render = nullptr;
        MTL::DepthStencilState *depth = nullptr;
        bool raster_known = false;
        MTL::CullMode cull = MTL::CullModeNone;
        MTL::Winding winding = MTL::WindingClockwise;
        MTL::DepthClipMode clip = MTL::DepthClipModeClip;
        MTL::TriangleFillMode fill = MTL::TriangleFillModeFill;
        float bias = 0, bias_slope = 0, bias_clamp = 0;
        bool viewport_known = false, scissor_known = false, blend_known = false, push_known = false;
        MTL::Viewport viewport = {};
        MTL::ScissorRect scissor = {};
        float blend[4] = {};
        uint8_t push[40] = {};
        uint32_t push_size = 0;
      } applied_;

      // Timestamps
      std::vector<MTL::CounterSampleBuffer *> samples_; // per slot (retained)
      uint32_t encoders_ = 0;                           // encoders started in this list
      std::shared_ptr<Finish> finish_;
      std::vector<std::pair<std::shared_ptr<MetalTimestampPool>, uint32_t>> next_start_; // Timestamps for the next encoder's start
      uint32_t last_end_sample_ = UINT32_MAX;
    };

    MetalCommandList::~MetalCommandList()
    {
      if (enc_)
      {
        enc_->endEncoding();
        enc_->release();
      }

      if (blit_enc_)
      {
        blit_enc_->endEncoding();
        blit_enc_->release();
      }

      if (compute_enc_)
      {
        compute_enc_->endEncoding();
        compute_enc_->release();
      }

      if (cb_)
        cb_->release();

      if (finish_ && finish_->samples)
        finish_->samples->release();

      if (!*alive_)
        return;

      // Fences and sample buffers may still be in GPU use.
      std::vector<MTL::Fence *> fences = std::move(fences_);
      std::vector<MTL::CounterSampleBuffer *> samples = std::move(samples_);
      dev_.Retire([fences = std::move(fences), samples = std::move(samples)]
                  {
        for (MTL::Fence *f : fences)
          f->release();

        for (MTL::CounterSampleBuffer *s : samples)
          if (s)
            s->release(); });
    }

    bool MetalCommandList::Create(uint32_t slots)
    {
      for (uint32_t i = 0; i < kFencesPerList; ++i)
      {
        MTL::Fence *f = dev_.device()->newFence();

        if (!f)
          return false;

        fences_.push_back(f);
      }

      samples_.assign(std::max(slots, 1u), nullptr);

      if (dev_.timestamps())
      {
        Pool pool;

        for (auto &s : samples_)
        {
          MTL::CounterSampleBufferDescriptor *d = MTL::CounterSampleBufferDescriptor::alloc()->init();
          d->setCounterSet(dev_.counter_set());
          d->setStorageMode(MTL::StorageModeShared);
          d->setSampleCount(kSamplesPerEncoder * kTimestampEncoders);
          NS::Error *error = nullptr;
          s = dev_.device()->newCounterSampleBuffer(d, &error);
          d->release();

          if (!s && dev_.WarnOnce(0x7173))
            REXLOG_WARN("[sst-native] Metal: no counter sample buffer ({}): no GPU timestamps", ErrorText(error));
        }
      }

      return true;
    }

    void MetalCommandList::Begin(uint32_t slot, std::string_view name)
    {
      Pool pool;
      slot_ = slot % uint32_t(samples_.size());

      if (cb_)
        cb_->release(); // Recorded but not submitted

      cb_ = dev_.queue()->commandBufferWithUnretainedReferences();

      if (cb_)
      {
        cb_->retain();

        if (!name.empty())
        {
          NS::String *s = Str(name);
          cb_->setLabel(s);
          s->release();
        }
      }

      enc_ = nullptr;
      blit_enc_ = nullptr;
      compute_enc_ = nullptr;
      any_encoder_ = false;
      unwaited_.clear();
      unwaited_vertex_.clear();
      frag_waited_.clear();
      vertex_sync_next_ = false;
      // Wait for prior texture writes at fragment stage and buffer copies at vertex stage to overlap frames.
      const bool fragment_waits = sst::cvars::metal_fragment_waits.Get() && dev_.buffer_fence();
      vertex_fences_.clear();
      unwaited_.push_back(dev_.chain_fence());
      unwaited_vertex_.push_back(!fragment_waits);

      if (fragment_waits)
      {
        unwaited_.push_back(dev_.buffer_fence());
        unwaited_vertex_.push_back(true);
      }
      barrier_pending_ = true;
      next_fence_ = 0;
      pending_clears_.clear();
      pending_rects_.clear();

      // Restore carried clears only for unchanged, live textures.
      for (const PendingClear &c : carried_clears_)
      {
        const TargetView &v = c.depth ? dev_.Dsv(c.view) : dev_.Rtv(c.view);

        if (v.texture && v.texture == c.target.texture && v.level == c.target.level && v.slice == c.target.slice && dev_.AliveSince(c.target.texture, carried_seq_))
          pending_clears_.push_back(c);
      }

      carried_clears_.clear();
      want_rtv_ = want_dsv_ = cur_rtv_ = cur_dsv_ = kNoView;
      discard_rtv_ = kNoView;
      pipeline_ = nullptr;
      blit_layout_ = false;
      std::memset(draw_constants_, 0, sizeof(draw_constants_));
      std::memset(blit_constants_, 0, sizeof(blit_constants_));
      viewport_ = {0, 0, 1, 1, 0, 1};
      viewport_empty_ = false;
      scissor_ = {0, 0, 1, 1};
      std::memset(blend_, 0, sizeof(blend_));
      topology_ = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;

      for (VertexBinding &b : vertex_)
        b = {};

      vertex_dirty_ = 0;
      index_buffer_ = nullptr;
      encoders_ = 0;
      next_start_.clear();
      last_end_sample_ = UINT32_MAX;
      finish_ = std::make_shared<Finish>();
      finish_->encoders.reserve(kTimestampEncoders); // Keep cur_info_ pointers stable.

      if (MTL::CounterSampleBuffer *s = samples_[slot_])
        finish_->samples = s->retain();
    }

    void MetalCommandList::End()
    {
      EndEncoder();

      // Carry unused clears to next frame; presenter output barriers flush them before external reads.
      carried_clears_.clear();

      // Run full clears before pending rectangle clears on the same texture.
      while (!pending_rects_.empty())
        FlushClears(pending_rects_.front().texture);

      if (sst::cvars::metal_carry_clears.Get())
      {
        carried_clears_.swap(pending_clears_);
        carried_seq_ = dev_.FreedSequence();
      }

      FlushClears();
      EndEncoder();

      // Final encoder waits on outstanding fences and updates the chain fence.
      if (cb_)
      {
        Pool pool;
        MTL::BlitCommandEncoder *b = cb_->blitCommandEncoder();

        if (b)
        {
          for (MTL::Fence *f : unwaited_)
            b->waitForFence(f);

          b->updateFence(dev_.chain_fence());
          b->endEncoding();
        }

        unwaited_.clear();
        unwaited_vertex_.clear();
      }

      // Resolve remaining timestamps at the final encoder's end.
      for (auto &[pool, index] : next_start_)
        finish_->mappings.push_back({pool, index, last_end_sample_});

      next_start_.clear();

      if (finish_)
        finish_->sample_count = std::min(encoders_, kTimestampEncoders) * kSamplesPerEncoder;
    }

    MTL::Fence *MetalCommandList::NextFence()
    {
      MTL::Fence *f = fences_[next_fence_++ % kFencesPerList];
      std::erase(vertex_fences_, f); // Remove fence before reuse by this encoder.

      // Wait on outstanding fences before reusing one.
      if (std::find(unwaited_.begin(), unwaited_.end(), f) != unwaited_.end())
        barrier_pending_ = true;

      return f;
    }

    void MetalCommandList::EncoderStarted(MTL::RenderCommandEncoder *render, MTL::BlitCommandEncoder *blit, MTL::ComputeCommandEncoder *compute)
    {
      any_encoder_ = true;
      cur_fence_ = NextFence(); // Choose fence before waits so reuse triggers all required waits.

      frag_waited_.clear();
      cur_writes_buffers_ = false;
      start_vwait_ = 0;

      // Wait for texture writes at fragment stage; buffer writes and prior command buffer at vertex stage. Vertex texture reads also wait at vertex stage.
      if (barrier_pending_)
      {
        const bool fragment_waits = sst::cvars::metal_fragment_waits.Get();

        for (size_t i = 0; i < unwaited_.size(); ++i)
        {
          MTL::Fence *f = unwaited_[i];

          if (unwaited_vertex_[i] && fragment_waits && std::find(vertex_fences_.begin(), vertex_fences_.end(), f) == vertex_fences_.end())
            vertex_fences_.push_back(f);

          if (compute)
          {
            compute->waitForFence(f);
          }
          else if (!render)
          {
            blit->waitForFence(f);
          }
          else if (fragment_waits && !unwaited_vertex_[i])
          {
            render->waitForFence(f, MTL::RenderStageFragment);
            frag_waited_.push_back(f);
          }
          else
          {
            render->waitForFence(f, MTL::RenderStageVertex);

            if (f != dev_.chain_fence() && f != dev_.buffer_fence())
              start_vwait_ |= 1;
          }
        }

        // Also wait on fences tracked in vertex_fences_.
        if (render && fragment_waits)
        {
          for (MTL::Fence *f : vertex_fences_)
          {
            if (std::find(unwaited_.begin(), unwaited_.end(), f) == unwaited_.end())
            {
              render->waitForFence(f, MTL::RenderStageVertex);

              if (f != dev_.chain_fence() && f != dev_.buffer_fence())
                start_vwait_ |= 1;
            }
          }
        }

        unwaited_.clear();
        unwaited_vertex_.clear();
        barrier_pending_ = false;
      }

      // Resolve timestamps at encoder start.
      const uint32_t s = SampleStart();

      for (auto &[pool, index] : next_start_)
        finish_->mappings.push_back({pool, index, s});

      next_start_.clear();
    }

    void MetalCommandList::EndEncoder()
    {
      if (!enc_ && !blit_enc_ && !compute_enc_)
        return;

      // Record encoder fence for the next barrier.
      MTL::Fence *f = cur_fence_;

      if (enc_)
      {
        enc_->updateFence(f, MTL::RenderStageVertex | MTL::RenderStageFragment);
        enc_->endEncoding();
        enc_->release();
        enc_ = nullptr;
        cur_rtv_ = cur_dsv_ = kNoView;
      }
      else if (compute_enc_)
      {
        // Compute writes also update the vertex-stage buffer fence.
        compute_enc_->updateFence(f);

        if (dev_.buffer_fence())
          compute_enc_->updateFence(dev_.buffer_fence());

        compute_enc_->endEncoding();
        compute_enc_->release();
        compute_enc_ = nullptr;
        cur_writes_buffers_ = true;
      }
      else
      {
        blit_enc_->updateFence(f);

        if (cur_writes_buffers_ && dev_.buffer_fence())
          blit_enc_->updateFence(dev_.buffer_fence());

        blit_enc_->endEncoding();
        blit_enc_->release();
        blit_enc_ = nullptr;
      }

      unwaited_.push_back(f);
      unwaited_vertex_.push_back(cur_writes_buffers_);
      cur_writes_buffers_ = false;
      frag_waited_.clear();

      // Ended encoder index: encoders_ - 1
      last_end_sample_ = encoders_ && encoders_ - 1 < kTimestampEncoders && samples_[slot_] ? kSamplesPerEncoder * (encoders_ - 1) + kSamplesPerEncoder - 1 : UINT32_MAX;
      cur_info_ = nullptr;
    }

    MTL::ComputeCommandEncoder *MetalCommandList::Compute()
    {
      if (compute_enc_)
        return compute_enc_;

      EndEncoder();

      if (!cb_)
        return nullptr;

      Pool pool;
      MTL::ComputeCommandEncoder *c = cb_->computeCommandEncoder(MTL::DispatchTypeConcurrent); // Dispatch barriers enforce ordering.

      if (!c)
        return nullptr;

      compute_enc_ = c->retain();
      barrier_pending_ = true; // Wait on prior work, including memexport output read by vertex decode.
      EncoderStarted(nullptr, nullptr, compute_enc_);
      compute_dispatched_ = false;
      ++encoders_;
      return compute_enc_;
    }

    void MetalCommandList::Dispatch(void *kernel, const GpuAddress *buffers, uint32_t count, uint32_t threads, bool barrier)
    {
      if (!kernel || !threads)
        return;

      MTL::Buffer *bound[8] = {};
      uint64_t offsets[8] = {};

      for (uint32_t i = 0; i < count && i < 8; ++i)
      {
        MetalBuffer *b = dev_.FindBuffer(buffers[i], &offsets[i]);

        if (!b || !b->buffer)
          return;

        bound[i] = b->buffer;
      }

      MTL::ComputeCommandEncoder *c = Compute();

      if (!c)
        return;

      auto *pso = static_cast<MTL::ComputePipelineState *>(kernel);

      // Concurrent dispatches wait only on dependencies (e.g. memexport before vertex decode).
      if (barrier && compute_dispatched_)
        c->memoryBarrier(MTL::BarrierScopeBuffers);

      compute_dispatched_ = true;
      c->setComputePipelineState(pso);

      for (uint32_t i = 0; i < count && i < 8; ++i)
        c->setBuffer(bound[i], offsets[i], i);

      const NS::UInteger width = std::min<NS::UInteger>(64, std::max<NS::UInteger>(1, pso->maxTotalThreadsPerThreadgroup()));
      c->dispatchThreads(MTL::Size::Make(threads, 1, 1), MTL::Size::Make(width, 1, 1));
    }

    MTL::BlitCommandEncoder *MetalCommandList::Blit()
    {
      if (blit_enc_)
        return blit_enc_;

      EndEncoder();

      if (!cb_)
        return nullptr;

      Pool pool;
      const uint32_t s = SampleStart();
      MTL::BlitCommandEncoder *b = nullptr;

      if (s != UINT32_MAX)
      {
        MTL::BlitPassDescriptor *d = MTL::BlitPassDescriptor::alloc()->init();
        MTL::BlitPassSampleBufferAttachmentDescriptor *a = d->sampleBufferAttachments()->object(0);
        a->setSampleBuffer(samples_[slot_]);
        a->setStartOfEncoderSampleIndex(s);
        a->setEndOfEncoderSampleIndex(s + kSamplesPerEncoder - 1);
        b = cb_->blitCommandEncoder(d);
        d->release();
      }
      else
      {
        b = cb_->blitCommandEncoder();
      }

      if (!b)
        return nullptr;

      blit_enc_ = b->retain();
      EncoderStarted(nullptr, blit_enc_);
      NoteEncoder(2, 0, 0, MTL::PixelFormatInvalid, MTL::PixelFormatInvalid, MTL::LoadActionDontCare, MTL::LoadActionDontCare);
      ++encoders_;
      return blit_enc_;
    }

    void MetalCommandList::Barrier(Texture &texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
      if (before == after)
        return;

      // Order subsequent work with a new encoder.
      EndEncoder();
      barrier_pending_ = true;

      // Flush deferred clears before texture reads, copies or presentation.
      constexpr uint32_t kTargetStates = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE;

      if (!(uint32_t(after) & kTargetStates) && (!pending_clears_.empty() || !pending_rects_.empty()))
      {
        auto &t = static_cast<MetalTexture &>(texture);

        if (t.texture)
        {
          FlushClears(t.texture);
          barrier_pending_ = true; // Readers must wait for the clear too.
        }
      }
    }

    void MetalCommandList::Barrier(Buffer & /*buffer*/, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
      if (before == after)
        return;

      EndEncoder();
      barrier_pending_ = true;
    }

    MetalCommandList::PendingClear *MetalCommandList::FindClear(uint32_t view, bool depth)
    {
      for (PendingClear &c : pending_clears_)
      {
        if (c.view == view && c.depth == depth)
          return &c;
      }

      return nullptr;
    }

    void MetalCommandList::BeginRendering(uint32_t rtv, uint32_t dsv)
    {
      const TargetView &c = dev_.Rtv(rtv);
      const TargetView &d = dev_.Dsv(dsv);
      const bool has_c = rtv != kNoView && c.texture, has_d = dsv != kNoView && d.texture;

      if ((!has_c && !has_d) || !cb_)
        return;

      EndEncoder();

      uint32_t w = UINT32_MAX, h = UINT32_MAX;

      if (has_c)
        w = std::min(w, c.width), h = std::min(h, c.height);

      if (has_d)
        w = std::min(w, d.width), h = std::min(h, d.height);

      // Flush clears for other views of textures used by this pass.
      {
        const auto other_view = [&](const PendingClear &p)
        { return (has_c && p.target.texture == c.texture && !(p.view == rtv && !p.depth)) || (has_d && p.target.texture == d.texture && !(p.view == dsv && p.depth)); };

        const auto other_rects = [&](const PendingRects &r)
        { return (has_c && r.texture == c.texture && r.rtv != rtv) || (has_d && r.texture == d.texture); };

        if (std::any_of(pending_clears_.begin(), pending_clears_.end(), other_view) || std::any_of(pending_rects_.begin(), pending_rects_.end(), other_rects))
        {
          if (has_c)
            FlushClears(c.texture);

          if (has_d)
            FlushClears(d.texture);

          EndEncoder();
        }
      }

      // Draw this view's deferred rectangles at pass start.
      std::vector<PendingRects> rects_here;

      if (has_c && !pending_rects_.empty())
      {
        for (const PendingRects &r : pending_rects_)
        {
          if (r.rtv == rtv && r.texture == c.texture)
            rects_here.push_back(r);
        }

        std::erase_if(pending_rects_, [&](const PendingRects &r)
                      { return r.rtv == rtv && r.texture == c.texture; });
      }

      Pool pool;
      MTL::RenderPassDescriptor *rp = MTL::RenderPassDescriptor::alloc()->init();
      const auto same = [&](const TargetView &t)
      { return t.width == w && t.height == h; };
      MTL::LoadAction color_load = MTL::LoadActionDontCare, depth_load = MTL::LoadActionDontCare; // For encoder statistics

      if (has_c)
      {
        MTL::RenderPassColorAttachmentDescriptor *a = rp->colorAttachments()->object(0);
        a->setTexture(c.texture);
        a->setLevel(c.level);
        a->setSlice(c.slice);
        a->setDepthPlane(c.plane);
        a->setLoadAction(MTL::LoadActionLoad);
        a->setStoreAction(MTL::StoreActionStore);

        if (PendingClear *p = FindClear(rtv, false))
        {
          if (same(c) && p->target.texture == c.texture && p->target.level == c.level && p->target.slice == c.slice && p->target.plane == c.plane)
          {
            a->setLoadAction(MTL::LoadActionClear);
            a->setClearColor(MTL::ClearColor(p->color[0], p->color[1], p->color[2], p->color[3]));
            pending_clears_.erase(pending_clears_.begin() + (p - pending_clears_.data()));
          }
          else
          {
            FlushClears(c.texture);
          }
        }
        else if (rtv == discard_rtv_ && same(c))
        {
          a->setLoadAction(MTL::LoadActionDontCare);
          ++discarded_loads_;
        }
        else if (!rects_here.empty() && same(c))
        {
          std::vector<D3D12_RECT> all;

          for (const PendingRects &r : rects_here)
            all.insert(all.end(), r.rects.begin(), r.rects.end());

          if (CoverAll(all, LONG(c.width), LONG(c.height)))
          {
            a->setLoadAction(MTL::LoadActionDontCare);
            ++discarded_loads_;
          }
        }

        color_load = a->loadAction();
      }

      discard_rtv_ = kNoView;

      if (has_d)
      {
        MTL::RenderPassDepthAttachmentDescriptor *a = rp->depthAttachment();
        a->setTexture(d.texture);
        a->setLevel(d.level);
        a->setSlice(d.slice);
        a->setLoadAction(MTL::LoadActionLoad);
        a->setStoreAction(MTL::StoreActionStore);
        MTL::RenderPassStencilAttachmentDescriptor *s = d.stencil ? rp->stencilAttachment() : nullptr;

        if (s)
        {
          s->setTexture(d.texture);
          s->setLevel(d.level);
          s->setSlice(d.slice);
          s->setLoadAction(MTL::LoadActionLoad);
          s->setStoreAction(MTL::StoreActionStore);
        }

        if (PendingClear *p = FindClear(dsv, true))
        {
          if (same(d) && p->target.texture == d.texture && p->target.level == d.level)
          {
            if (p->clear_depth)
            {
              a->setLoadAction(MTL::LoadActionClear);
              a->setClearDepth(p->z);
            }

            if (p->clear_stencil && s)
            {
              s->setLoadAction(MTL::LoadActionClear);
              s->setClearStencil(p->stencil);
            }

            pending_clears_.erase(pending_clears_.begin() + (p - pending_clears_.data()));
          }
          else
          {
            FlushClears(d.texture);
          }
        }

        depth_load = a->loadAction();
      }

      rp->setRenderTargetWidth(w);
      rp->setRenderTargetHeight(h);

      const uint32_t sample = SampleStart();

      if (sample != UINT32_MAX)
      {
        MTL::RenderPassSampleBufferAttachmentDescriptor *sa = rp->sampleBufferAttachments()->object(0);
        sa->setSampleBuffer(samples_[slot_]);
        sa->setStartOfVertexSampleIndex(sample);
        sa->setEndOfVertexSampleIndex(sample + 1);
        sa->setStartOfFragmentSampleIndex(sample + 2);
        sa->setEndOfFragmentSampleIndex(sample + 3);
      }

      MTL::RenderCommandEncoder *e = cb_->renderCommandEncoder(rp);
      rp->release();

      if (!e)
        return;

      enc_ = e->retain();
      EncoderStarted(enc_, nullptr);

      // Kind 3: presenter output pass
      NoteEncoder(has_c && IsOutput(c.texture) ? 3 : 0, w, h, has_c ? c.format : MTL::PixelFormatInvalid, has_d ? d.format : MTL::PixelFormatInvalid, color_load, depth_load);

      ++encoders_;
      cur_rtv_ = has_c ? rtv : kNoView;
      cur_dsv_ = has_d ? dsv : kNoView;
      area_w_ = w;
      area_h_ = h;
      cur_depth_ = has_d;
      cur_stencil_ = has_d && d.stencil;
      cur_color_format_ = has_c ? c.format : MTL::PixelFormatInvalid;
      cur_depth_format_ = has_d ? d.format : MTL::PixelFormatInvalid;
      cur_samples_ = has_c ? c.samples : d.samples;

      // Reapply all state on new encoder, starting with tables.
      applied_ = {};
      vertex_dirty_ = 0xFFFF;
      MTL::Buffer *tables[kTableBuffers] = {dev_.srv_table(), dev_.srv_table(), dev_.srv_table(), dev_.sampler_table()};
      const NS::UInteger offsets[kTableBuffers] = {0, 0, 0, 0};
      enc_->setVertexBuffers(tables, offsets, NS::Range::Make(0, kTableBuffers));
      enc_->setFragmentBuffers(tables, offsets, NS::Range::Make(0, kTableBuffers));

      for (const PendingRects &r : rects_here)
        ClearInPass(r.rects.data(), uint32_t(r.rects.size()), r.color, false, 0, false, 0);
    }

    void MetalCommandList::RunClear(const PendingClear &c)
    {
      // Standalone clear pass using load action
      if (!cb_)
        return;

      EndEncoder();
      Pool pool;
      MTL::RenderPassDescriptor *rp = MTL::RenderPassDescriptor::alloc()->init();

      if (!c.depth)
      {
        MTL::RenderPassColorAttachmentDescriptor *a = rp->colorAttachments()->object(0);
        a->setTexture(c.target.texture);
        a->setLevel(c.target.level);
        a->setSlice(c.target.slice);
        a->setDepthPlane(c.target.plane);
        a->setLoadAction(MTL::LoadActionClear);
        a->setStoreAction(MTL::StoreActionStore);
        a->setClearColor(MTL::ClearColor(c.color[0], c.color[1], c.color[2], c.color[3]));
      }
      else
      {
        MTL::RenderPassDepthAttachmentDescriptor *a = rp->depthAttachment();
        a->setTexture(c.target.texture);
        a->setLevel(c.target.level);
        a->setSlice(c.target.slice);
        a->setLoadAction(c.clear_depth ? MTL::LoadActionClear : MTL::LoadActionLoad);
        a->setStoreAction(MTL::StoreActionStore);
        a->setClearDepth(c.z);

        if (c.target.stencil)
        {
          MTL::RenderPassStencilAttachmentDescriptor *s = rp->stencilAttachment();
          s->setTexture(c.target.texture);
          s->setLevel(c.target.level);
          s->setSlice(c.target.slice);
          s->setLoadAction(c.clear_stencil ? MTL::LoadActionClear : MTL::LoadActionLoad);
          s->setStoreAction(MTL::StoreActionStore);
          s->setClearStencil(c.stencil);
        }
      }

      rp->setRenderTargetWidth(c.target.width);
      rp->setRenderTargetHeight(c.target.height);
      const uint32_t sample = SampleStart();

      if (sample != UINT32_MAX)
      {
        MTL::RenderPassSampleBufferAttachmentDescriptor *sa = rp->sampleBufferAttachments()->object(0);
        sa->setSampleBuffer(samples_[slot_]);
        sa->setStartOfVertexSampleIndex(sample);
        sa->setEndOfVertexSampleIndex(sample + 1);
        sa->setStartOfFragmentSampleIndex(sample + 2);
        sa->setEndOfFragmentSampleIndex(sample + 3);
      }

      MTL::RenderCommandEncoder *e = cb_->renderCommandEncoder(rp);
      rp->release();

      if (!e)
        return;

      enc_ = e->retain();
      EncoderStarted(enc_, nullptr);
      NoteEncoder(1, c.target.width, c.target.height, c.depth ? MTL::PixelFormatInvalid : c.target.format, c.depth ? c.target.format : MTL::PixelFormatInvalid, MTL::LoadActionClear, MTL::LoadActionClear);
      ++encoders_;
      EndEncoder();
    }

    namespace
    {
      // Draw a quad to force stores; R32Uint is clear-only (quad writes floats).
      constexpr MTL::PixelFormat kProbeFormats[] = {MTL::PixelFormatRGB10A2Unorm, MTL::PixelFormatBGR10A2Unorm, MTL::PixelFormatRGBA8Unorm, MTL::PixelFormatRGBA16Unorm, MTL::PixelFormatRG11B10Float, MTL::PixelFormatR32Uint};
    }

    MTL::Texture *Dev::ProbeTexture(uint32_t i, uint32_t width, uint32_t height)
    {
      if (width != probe_w_ || height != probe_h_)
      {
        for (MTL::Texture *&t : probe_textures_)
        {
          if (t)
            Retire([t]
                   { t->release(); });

          t = nullptr;
        }

        probe_w_ = width;
        probe_h_ = height;
      }

      if (i >= std::size(kProbeFormats))
        return nullptr;

      if (!probe_textures_[i])
      {
        Pool pool;
        MTL::TextureDescriptor *td = MTL::TextureDescriptor::texture2DDescriptor(kProbeFormats[i], width, height, false);
        td->setStorageMode(MTL::StorageModePrivate);
        td->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
        td->setHazardTrackingMode(MTL::HazardTrackingModeTracked); // Tracked like render targets
        probe_textures_[i] = device_->newTexture(td);
      }

      return probe_textures_[i];
    }

    void MetalCommandList::FormatProbe(uint32_t width, uint32_t height, bool frame_end)
    {
      // Format probe: half-height passes per format on 1 in 32 frames, with a clear and quad.
      if (!frame_end && cb_ && sst::cvars::metal_vertex_probe.Get())
        VertexProbe();

      if (!cb_ || !sst::cvars::metal_format_probe.Get() || SampleStart() == UINT32_MAX)
        return;

      // Free probe targets after 240 samples (~2 min).
      if (!frame_end && !dev_.CountProbe())
        return;

      // Probe all formats at frame start and RGBA8 again before presentation.
      if (frame_end && !dev_.ProbesRunning())
        return;

      const uint32_t h = std::max(height / 2, 1u);
      const uint8_t label = label_;
      PassLabel(frame_end ? 14 : 15, frame_end ? "format probe (frame end)" : "format probe (frame start)");

      // Draw a quad for valid frame-end timestamps.
      for (uint32_t i = frame_end ? 2u : 0u; i < (frame_end ? 3u : uint32_t(std::size(kProbeFormats))); ++i)
      {
        MTL::Texture *t = dev_.ProbeTexture(i, width, h);

        if (!t || SampleStart() == UINT32_MAX)
          continue;

        EndEncoder();
        Pool pool;
        MTL::RenderPassDescriptor *rp = MTL::RenderPassDescriptor::alloc()->init();
        MTL::RenderPassColorAttachmentDescriptor *a = rp->colorAttachments()->object(0);
        a->setTexture(t);
        a->setLoadAction(MTL::LoadActionClear);
        a->setStoreAction(MTL::StoreActionStore);
        a->setClearColor(MTL::ClearColor(0.1, 0.2, 0.3, 1.0));
        rp->setRenderTargetWidth(width);
        rp->setRenderTargetHeight(h);
        const uint32_t sample = SampleStart();
        MTL::RenderPassSampleBufferAttachmentDescriptor *sa = rp->sampleBufferAttachments()->object(0);
        sa->setSampleBuffer(samples_[slot_]);
        sa->setStartOfVertexSampleIndex(sample);
        sa->setEndOfVertexSampleIndex(sample + 1);
        sa->setStartOfFragmentSampleIndex(sample + 2);
        sa->setEndOfFragmentSampleIndex(sample + 3);
        MTL::RenderCommandEncoder *e = cb_->renderCommandEncoder(rp);
        rp->release();

        if (!e)
          continue;

        // Preserve pending barrier waits for the next real pass.
        const std::vector<MTL::Fence *> unwaited = unwaited_;
        const std::vector<bool> unwaited_vertex = unwaited_vertex_;
        const bool barrier = barrier_pending_;
        enc_ = e->retain();
        EncoderStarted(enc_, nullptr);
        unwaited_ = unwaited;
        unwaited_vertex_ = unwaited_vertex;
        barrier_pending_ = barrier;
        const bool quad = kProbeFormats[i] != MTL::PixelFormatR32Uint;
        NoteEncoder(quad ? 0 : 1, width, h, kProbeFormats[i], MTL::PixelFormatInvalid, MTL::LoadActionClear, MTL::LoadActionDontCare);
        ++encoders_;

        MTL::RenderPipelineState *ps = quad ? dev_.ClearPipeline(kProbeFormats[i], MTL::PixelFormatInvalid, false, 1, true) : nullptr;
        MTL::DepthStencilState *ds = quad ? dev_.ClearDepthState(false, false) : nullptr;

        if (ps && ds)
        {
          struct
          {
            float color[4];
            float z;
            float pad[3];
          } params = {{0.6f, 0.4f, 0.2f, 1.0f}, 0, {0, 0, 0}};

          enc_->setRenderPipelineState(ps);
          enc_->setDepthStencilState(ds);
          enc_->setCullMode(MTL::CullModeNone);
          enc_->setViewport(MTL::Viewport{0, 0, double(width), double(h), 0, 1});
          enc_->setVertexBytes(&params, sizeof(params), 0);
          enc_->setFragmentBytes(&params, sizeof(params), 0);
          enc_->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(3));

          if (cur_info_)
            ++cur_info_->draws;
        }

        EndEncoder();
      }

      label_ = label;
    }

    namespace
    {
      constexpr uint32_t kProbeVertices = 150000; // 50k tiny triangles in a wrapping 200x200 grid
      constexpr const char *kVertexProbeSource = R"(
#include <metal_stdlib>
using namespace metal;
struct Out { float4 pos [[position]]; };
struct In { float4 p [[attribute(0)]]; float4 w [[attribute(1)]]; uchar4 b [[attribute(2)]]; };
static float4 TriPos(uint vid)
{
  uint tri = vid / 3, corner = vid % 3;
  float x = float(tri % 200u) / 100.0 - 1.0, y = float((tri / 200u) % 200u) / 100.0 - 1.0;
  float2 o = corner == 0 ? float2(0.0) : (corner == 1 ? float2(0.012, 0.0) : float2(0.0, 0.012));
  return float4(x + o.x, y + o.y, 0.5, 1.0);
}
vertex Out probe_id(uint vid [[vertex_id]]) { Out o; o.pos = TriPos(vid); return o; }
vertex Out probe_fetch(In in [[stage_in]], uint vid [[vertex_id]])
{
  Out o; o.pos = TriPos(vid) + (in.p + in.w + float4(in.b)) * 1e-7; return o;
}
vertex Out probe_skin_constant(In in [[stage_in]], uint vid [[vertex_id]], constant float4 *m [[buffer(1)]])
{
  float4 acc = 0.0;
  for (int i = 0; i < 4; ++i) { uint b = (uint(in.b[i]) % 64u) * 3u; acc += in.w[i] * float4(dot(in.p, m[b]), dot(in.p, m[b + 1]), dot(in.p, m[b + 2]), 1.0); }
  Out o; o.pos = TriPos(vid) + acc * 1e-7; return o;
}
vertex Out probe_skin_device(In in [[stage_in]], uint vid [[vertex_id]], device const float4 *m [[buffer(1)]])
{
  float4 acc = 0.0;
  for (int i = 0; i < 4; ++i) { uint b = (uint(in.b[i]) % 64u) * 3u; acc += in.w[i] * float4(dot(in.p, m[b]), dot(in.p, m[b + 1]), dot(in.p, m[b + 2]), 1.0); }
  Out o; o.pos = TriPos(vid) + acc * 1e-7; return o;
}
fragment half4 probe_ps() { return half4(1.0h); }
)";
    } // namespace

    Dev::VertexProbeKit *Dev::VertexProbe(bool free)
    {
      VertexProbeKit &k = vprobe_;

      if (free)
      {
        for (auto *&p : k.pipelines)
        {
          if (p)
            p->release();

          p = nullptr;
        }

        if (k.vertices)
          k.vertices->release();

        if (k.matrices)
          k.matrices->release();

        if (k.target)
          k.target->release();

        k.vertices = k.matrices = nullptr;
        k.target = nullptr;
        k.failed = true;
        return nullptr;
      }

      if (k.failed)
        return nullptr;

      if (k.pipelines[0])
        return &k;

      Pool pool;
      NS::Error *err = nullptr;
      MTL::CompileOptions *options = MTL::CompileOptions::alloc()->init();
      options->setMathMode(MTL::MathModeFast);
      NS::String *source = Str(kVertexProbeSource);
      MTL::Library *lib = device_->newLibrary(source, options, &err);
      source->release();
      options->release();

      if (!lib)
      {
        REXLOG_WARN("[sst-native] Metal: vertex probe: {}", ErrorText(err));
        k.failed = true;
        return nullptr;
      }

      MTL::VertexDescriptor *vd = MTL::VertexDescriptor::alloc()->init();
      vd->attributes()->object(0)->setFormat(MTL::VertexFormatFloat4);
      vd->attributes()->object(0)->setOffset(0);
      vd->attributes()->object(0)->setBufferIndex(0);
      vd->attributes()->object(1)->setFormat(MTL::VertexFormatFloat4);
      vd->attributes()->object(1)->setOffset(16);
      vd->attributes()->object(1)->setBufferIndex(0);
      vd->attributes()->object(2)->setFormat(MTL::VertexFormatUChar4);
      vd->attributes()->object(2)->setOffset(32);
      vd->attributes()->object(2)->setBufferIndex(0);
      vd->layouts()->object(0)->setStride(48);

      const char *names[4] = {"probe_id", "probe_fetch", "probe_skin_constant", "probe_skin_device"};
      MTL::Function *ps = lib->newFunction(Str("probe_ps"));

      for (int i = 0; i < 4; ++i)
      {
        MTL::Function *vs = lib->newFunction(Str(names[i]));
        MTL::RenderPipelineDescriptor *rd = MTL::RenderPipelineDescriptor::alloc()->init();
        rd->setVertexFunction(vs);
        rd->setFragmentFunction(ps);
        rd->colorAttachments()->object(0)->setPixelFormat(MTL::PixelFormatR8Unorm);

        if (i > 0)
          rd->setVertexDescriptor(vd);

        err = nullptr;
        k.pipelines[i] = vs ? device_->newRenderPipelineState(rd, &err) : nullptr;
        rd->release();

        if (vs)
          vs->release();

        if (!k.pipelines[i])
          REXLOG_WARN("[sst-native] Metal: vertex probe {}: {}", names[i], ErrorText(err));
      }

      if (ps)
        ps->release();

      vd->release();
      lib->release();

      // Random positions/weights, bone indices modulo 64, 64 three-row matrices.
      k.vertices = device_->newBuffer(NS::UInteger(kProbeVertices) * 48, MTL::ResourceStorageModeShared);
      k.matrices = device_->newBuffer(64 * 3 * 16, MTL::ResourceStorageModeShared);
      MTL::TextureDescriptor *td = MTL::TextureDescriptor::texture2DDescriptor(MTL::PixelFormatR8Unorm, 256, 256, false);
      td->setUsage(MTL::TextureUsageRenderTarget);
      td->setStorageMode(MTL::StorageModePrivate);
      k.target = device_->newTexture(td);

      if (!k.vertices || !k.matrices || !k.target || !k.pipelines[0] || !k.pipelines[1] || !k.pipelines[2] || !k.pipelines[3])
      {
        VertexProbe(true);
        return nullptr;
      }

      uint32_t seed = 12345;
      auto rnd = [&]
      {
        seed = seed * 1664525u + 1013904223u;
        return seed;
      };
      uint8_t *v = static_cast<uint8_t *>(k.vertices->contents());

      for (uint32_t i = 0; i < kProbeVertices; ++i)
      {
        float *f = reinterpret_cast<float *>(v + size_t(i) * 48);

        for (int j = 0; j < 8; ++j)
          f[j] = float(rnd() & 0xFFFF) / 65536.0f;

        uint8_t *b = v + size_t(i) * 48 + 32;

        for (int j = 0; j < 4; ++j)
          b[j] = uint8_t(rnd() >> 8);
      }

      float *m = static_cast<float *>(k.matrices->contents());

      for (int i = 0; i < 64 * 3 * 4; ++i)
        m[i] = float(rnd() & 0xFFFF) / 65536.0f;

      REXLOG_INFO("[sst-native] Metal: vertex probe ready - 4 passes of {}k vertices on 1 frame in 32 (\"vertex probe\" in the GPU-by-encoder log)", kProbeVertices / 1000);
      return &k;
    }

    void MetalCommandList::VertexProbe()
    {
      if (SampleStart() == UINT32_MAX)
        return;

      if (!dev_.CountProbe())
      {
        dev_.VertexProbe(true);
        return;
      }

      Dev::VertexProbeKit *k = dev_.VertexProbe(false);

      if (!k)
        return;

      const uint8_t label = label_;
      static const char *kNames[4] = {"vertex probe: index only", "vertex probe: + 3 attributes", "vertex probe: + skinning, constant", "vertex probe: + skinning, device"};

      for (uint32_t i = 0; i < 4; ++i)
      {
        if (SampleStart() == UINT32_MAX)
          break;

        PassLabel(uint8_t(10 + i), kNames[i]);
        EndEncoder();
        Pool pool;
        MTL::RenderPassDescriptor *rp = MTL::RenderPassDescriptor::alloc()->init();
        MTL::RenderPassColorAttachmentDescriptor *a = rp->colorAttachments()->object(0);
        a->setTexture(k->target);
        a->setLoadAction(MTL::LoadActionClear);
        a->setStoreAction(MTL::StoreActionDontCare);
        a->setClearColor(MTL::ClearColor(0, 0, 0, 0));
        const uint32_t sample = SampleStart();
        MTL::RenderPassSampleBufferAttachmentDescriptor *sa = rp->sampleBufferAttachments()->object(0);
        sa->setSampleBuffer(samples_[slot_]);
        sa->setStartOfVertexSampleIndex(sample);
        sa->setEndOfVertexSampleIndex(sample + 1);
        sa->setStartOfFragmentSampleIndex(sample + 2);
        sa->setEndOfFragmentSampleIndex(sample + 3);
        MTL::RenderCommandEncoder *e = cb_->renderCommandEncoder(rp);
        rp->release();

        if (!e)
          continue;

        const std::vector<MTL::Fence *> unwaited = unwaited_;
        const std::vector<bool> unwaited_vertex = unwaited_vertex_;
        const bool barrier = barrier_pending_;
        enc_ = e->retain();
        EncoderStarted(enc_, nullptr);
        unwaited_ = unwaited;
        unwaited_vertex_ = unwaited_vertex;
        barrier_pending_ = barrier;
        NoteEncoder(0, 256, 256, MTL::PixelFormatR8Unorm, MTL::PixelFormatInvalid, MTL::LoadActionClear, MTL::LoadActionDontCare);
        ++encoders_;

        enc_->setRenderPipelineState(k->pipelines[i]);
        enc_->setCullMode(MTL::CullModeNone);
        enc_->setViewport(MTL::Viewport{0, 0, 256, 256, 0, 1});
        enc_->setVertexBuffer(k->vertices, 0, 0);
        enc_->setVertexBuffer(k->matrices, 0, 1);
        enc_->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(kProbeVertices));

        if (cur_info_)
        {
          ++cur_info_->draws;
          cur_info_->vertices += kProbeVertices;
        }

        EndEncoder();
      }

      label_ = label;
    }

    void MetalCommandList::VertexSync()
    {
      // Extend fragment waits to vertex stage; Metal applies waits to named stages throughout the encoder.
      if (vertex_sync_next_ && enc_)
      {
        for (MTL::Fence *f : frag_waited_)
          enc_->waitForFence(f, MTL::RenderStageVertex);

        if (!frag_waited_.empty() && cur_info_)
          cur_info_->vwait |= 2;

        frag_waited_.clear();
      }

      vertex_sync_next_ = false;
    }

    void MetalCommandList::PassLabel(uint8_t id, const char *name)
    {
      label_ = id & 15;
      dev_.SetLabelName(label_, name);
    }

    void MetalCommandList::NoteEncoder(uint8_t kind, uint32_t w, uint32_t h, MTL::PixelFormat color, MTL::PixelFormat depth, MTL::LoadAction color_load, MTL::LoadAction depth_load)
    {
      cur_info_ = nullptr;

      if (!finish_ || SampleStart() == UINT32_MAX)
        return;

      // Encoder index before increment
      finish_->encoders.resize(encoders_ + 1, Finish::Encoder{2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
      Finish::Encoder &e = finish_->encoders[encoders_];
      e = {kind, uint8_t(color_load), uint8_t(depth_load), uint16_t(std::min(w, 65535u)), uint16_t(std::min(h, 65535u)), uint16_t(color), uint16_t(depth), 0, label_, 0, start_vwait_};
      cur_info_ = &e;
    }

    void MetalCommandList::FlushClears(MTL::Texture *texture)
    {
      // Full clears precede later rectangles; newer full clears discard older rectangles.
      struct RectsAfter
      {
        MetalCommandList &list;
        MTL::Texture *texture;
        ~RectsAfter() { list.RunRects(texture); }
      } rects_after{*this, texture};

      if (pending_clears_.empty())
        return;

      const auto mine = [texture](const PendingClear &c)
      { return !texture || c.target.texture == texture; };

      if (std::none_of(pending_clears_.begin(), pending_clears_.end(), mine))
        return;

      std::vector<PendingClear> run;

      for (const PendingClear &c : pending_clears_)
      {
        if (mine(c))
          run.push_back(c);
      }

      std::erase_if(pending_clears_, mine);

      for (const PendingClear &c : run)
        RunClear(c);
    }

    void MetalCommandList::RunRects(MTL::Texture *texture)
    {
      if (pending_rects_.empty())
        return;

      const auto mine = [texture](const PendingRects &r)
      { return !texture || r.texture == texture; };

      std::vector<PendingRects> run;

      for (const PendingRects &r : pending_rects_)
      {
        if (mine(r))
          run.push_back(r);
      }

      if (run.empty())
        return;

      std::erase_if(pending_rects_, mine);

      for (size_t i = 0; i < run.size(); ++i)
      {
        // Batch consecutive clears of one view.
        if (i == 0 || run[i].rtv != run[i - 1].rtv || !enc_ || cur_rtv_ != run[i].rtv)
        {
          EndEncoder();
          BeginRendering(run[i].rtv, kNoView);
        }

        if (enc_ && cur_rtv_ == run[i].rtv)
          ClearInPass(run[i].rects.data(), uint32_t(run[i].rects.size()), run[i].color, false, 0, false, 0);
      }

      EndEncoder();
    }

    void MetalCommandList::SetTargets(uint32_t rtv, uint32_t dsv)
    {
      want_rtv_ = rtv;
      want_dsv_ = dsv;
    }

    namespace
    {
      bool WholeTarget(const D3D12_RECT *rects, uint32_t count, uint32_t w, uint32_t h)
      {
        if (!count)
          return true;

        for (uint32_t i = 0; i < count; ++i)
        {
          if (rects[i].left <= 0 && rects[i].top <= 0 && rects[i].right >= LONG(w) && rects[i].bottom >= LONG(h))
            return true;
        }

        return false;
      }
    }

    void MetalCommandList::DiscardNext(uint32_t rtv, const D3D12_RECT &covered)
    {
      const TargetView &tv = dev_.Rtv(rtv);
      const bool open = enc_ && cur_rtv_ == rtv, whole = tv.texture && WholeTarget(&covered, 1, tv.width, tv.height);
      discard_rtv_ = sst::cvars::metal_discard_loads.Get() && tv.texture && !open && whole ? rtv : kNoView;

      // Log initial reasons for copy-pass loads.
      if (tv.texture && discard_rtv_ != rtv)
      {
        static std::mutex m;
        static std::set<std::tuple<uint32_t, uint32_t, LONG, LONG, LONG, LONG, bool>> seen;
        std::lock_guard lock(m);

        if (seen.size() < 32 && seen.insert({tv.width, tv.height, covered.left, covered.top, covered.right, covered.bottom, open}).second)
          REXLOG_INFO("[sst-native] Metal: a copy into {}x{} {} loads it: it covers ({}, {}) - ({}, {}){}", tv.width, tv.height, FormatName(uint16_t(tv.format)), covered.left, covered.top, covered.right, covered.bottom,
                      open ? ", and the target's pass is still open" : "");
      }
    }

    void MetalCommandList::ClearRtv(uint32_t rtv, const float color[4], const D3D12_RECT *rects, uint32_t rect_count)
    {
      const TargetView &tv = dev_.Rtv(rtv);

      if (!tv.texture)
        return;

      const bool inside = enc_ && cur_rtv_ == rtv;

      if (!inside && WholeTarget(rects, rect_count, tv.width, tv.height))
      {
        PendingClear *p = FindClear(rtv, false);

        if (!p)
        {
          pending_clears_.push_back({rtv, false, tv, false, false, {}, 0, 0});
          p = &pending_clears_.back();
        }

        p->target = tv;
        std::memcpy(p->color, color, sizeof(p->color));

        // Discard rectangles overwritten by full clear.
        std::erase_if(pending_rects_, [&](const PendingRects &r)
                      { return r.rtv == rtv && r.texture == tv.texture; });

        if (!sst::cvars::metal_deferred_clears.Get())
          FlushClears(tv.texture);

        return;
      }

      if (!inside && rect_count && sst::cvars::metal_deferred_rect_clears.Get() && sst::cvars::metal_deferred_clears.Get())
      {
        PendingRects r = {rtv, tv.texture, {color[0], color[1], color[2], color[3]}, std::vector<D3D12_RECT>(rects, rects + rect_count)};
        pending_rects_.push_back(std::move(r));
        return;
      }

      if (!inside)
      {
        FlushClears(tv.texture);
        BeginRendering(rtv, kNoView);
      }

      if (enc_)
        ClearInPass(rects, rect_count, color, false, 0, false, 0);

      if (!inside)
        EndEncoder();
    }

    void MetalCommandList::ClearDsv(uint32_t dsv, D3D12_CLEAR_FLAGS flags, float depth, uint8_t stencil, const D3D12_RECT *rects, uint32_t rect_count)
    {
      const TargetView &d = dev_.Dsv(dsv);

      if (!d.texture)
        return;

      const bool clear_depth = (uint32_t(flags) & D3D12_CLEAR_FLAG_DEPTH) != 0;
      const bool clear_stencil = (uint32_t(flags) & D3D12_CLEAR_FLAG_STENCIL) != 0 && d.stencil;

      if (!clear_depth && !clear_stencil)
        return;

      const bool inside = enc_ && cur_dsv_ == dsv;

      if (!inside && WholeTarget(rects, rect_count, d.width, d.height))
      {
        PendingClear *p = FindClear(dsv, true);

        if (!p)
        {
          pending_clears_.push_back({dsv, true, d, false, false, {}, 0, 0});
          p = &pending_clears_.back();
        }

        // Preserve earlier clear of the other aspect.
        p->target = d;

        if (clear_depth)
          p->clear_depth = true, p->z = depth;

        if (clear_stencil)
          p->clear_stencil = true, p->stencil = stencil;

        if (!sst::cvars::metal_deferred_clears.Get())
          FlushClears(d.texture);

        return;
      }

      if (!inside)
      {
        FlushClears(d.texture);
        BeginRendering(kNoView, dsv);
      }

      if (enc_)
        ClearInPass(rects, rect_count, nullptr, clear_depth, depth, clear_stencil, stencil);

      if (!inside)
        EndEncoder();
    }

    void MetalCommandList::ClearInPass(const D3D12_RECT *rects, uint32_t count, const float *color, bool depth, float z, bool stencil, uint8_t s)
    {
      // Draw a quad per rectangle; Metal has no in-pass clear.
      MTL::RenderPipelineState *ps = dev_.ClearPipeline(cur_color_format_, cur_depth_format_, cur_stencil_, cur_samples_, color != nullptr);
      MTL::DepthStencilState *ds = dev_.ClearDepthState(depth && cur_depth_, stencil && cur_stencil_);

      if (!ps || !ds)
        return;

      struct
      {
        float color[4];
        float z;
        float pad[3];
      } params = {{0, 0, 0, 0}, std::clamp(z, 0.0f, 1.0f), {0, 0, 0}};

      if (color)
        std::memcpy(params.color, color, sizeof(params.color));

      enc_->setRenderPipelineState(ps);
      enc_->setDepthStencilState(ds);
      enc_->setStencilReferenceValue(s);
      enc_->setCullMode(MTL::CullModeNone);
      enc_->setDepthBias(0, 0, 0);
      enc_->setTriangleFillMode(MTL::TriangleFillModeFill);
      enc_->setViewport(MTL::Viewport{0, 0, double(area_w_), double(area_h_), 0, 1});
      enc_->setVertexBytes(&params, sizeof(params), 0);
      enc_->setFragmentBytes(&params, sizeof(params), 0);
      const D3D12_RECT all = {0, 0, LONG(area_w_), LONG(area_h_)};

      for (uint32_t i = 0; i < std::max(count, 1u); ++i)
      {
        const D3D12_RECT &r = count ? rects[i] : all;
        const LONG l = std::clamp<LONG>(r.left, 0, LONG(area_w_)), t = std::clamp<LONG>(r.top, 0, LONG(area_h_));
        const LONG rr = std::clamp<LONG>(r.right, 0, LONG(area_w_)), b = std::clamp<LONG>(r.bottom, 0, LONG(area_h_));

        if (rr <= l || b <= t)
          continue;

        enc_->setScissorRect(MTL::ScissorRect{NS::UInteger(l), NS::UInteger(t), NS::UInteger(rr - l), NS::UInteger(b - t)});
        enc_->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(3));
      }

      // Restore draw state before next draw; buffer 0 is the 2D table.
      MTL::Buffer *table = dev_.srv_table();
      enc_->setVertexBuffer(table, 0, 0);
      enc_->setFragmentBuffer(table, 0, 0);
      const bool push_known = applied_.push_known;
      const uint32_t push_size = applied_.push_size;
      uint8_t push[40];
      std::memcpy(push, applied_.push, sizeof(push));
      applied_ = {};
      applied_.push_known = push_known;
      applied_.push_size = push_size;
      std::memcpy(applied_.push, push, sizeof(push));
    }

    void MetalCommandList::SetViewport(const D3D12_VIEWPORT &v)
    {
      viewport_empty_ = !(v.Width > 0) || !(v.Height > 0);
      viewport_ = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, std::clamp(v.MinDepth, 0.0f, 1.0f), std::clamp(v.MaxDepth, 0.0f, 1.0f)};
    }

    void MetalCommandList::SetScissor(const D3D12_RECT &rect)
    {
      scissor_ = rect;
    }

    void MetalCommandList::SetBlendFactor(const float factor[4])
    {
      std::memcpy(blend_, factor, sizeof(blend_));
    }

    void MetalCommandList::SetLayout(Layout layout)
    {
      blit_layout_ = layout == Layout::kBlit;

      if (blit_layout_)
        blit_constants_[9] = int32_t(dev_.blit_sampler());
    }

    void MetalCommandList::SetPipeline(Pipeline &pipeline)
    {
      pipeline_ = static_cast<MetalPipeline *>(&pipeline);
    }

    void MetalCommandList::SetDrawConstants(GpuAddress vs, GpuAddress ps, GpuAddress shared)
    {
      draw_constants_[0] = vs;
      draw_constants_[1] = ps;
      draw_constants_[2] = shared;
    }

    void MetalCommandList::SetBlitConstants(const int32_t *values, uint32_t count)
    {
      std::memcpy(blit_constants_, values, std::min(count, 8u) * 4);
    }

    void MetalCommandList::SetBlitSource(uint32_t srv)
    {
      blit_constants_[8] = int32_t(srv);
    }

    void MetalCommandList::SetVertexBuffer(uint32_t slot, GpuAddress address, uint32_t /*size*/, uint32_t stride)
    {
      uint64_t offset = 0;
      MetalBuffer *b = dev_.FindBuffer(address, &offset);

      if (!b)
        return;

      const uint32_t i = std::min(slot, kVertexBufferSlots - 1);
      vertex_[i] = {b->buffer, offset, stride};
      vertex_dirty_ |= 1u << i;
    }

    void MetalCommandList::SetIndexBuffer(GpuAddress address, uint32_t /*size*/, DXGI_FORMAT format)
    {
      uint64_t offset = 0;
      MetalBuffer *b = dev_.FindBuffer(address, &offset);
      index_buffer_ = b ? b->buffer : nullptr;
      index_offset_ = offset;
      index_type_ = format == DXGI_FORMAT_R32_UINT ? MTL::IndexTypeUInt32 : MTL::IndexTypeUInt16;
    }

    bool MetalCommandList::PrepareDraw()
    {
      if (!pipeline_ || !pipeline_->render || viewport_empty_)
        return false;

      const uint32_t rtv = want_rtv_ != kNoView && dev_.Rtv(want_rtv_).texture ? want_rtv_ : kNoView;
      const uint32_t dsv = want_dsv_ != kNoView && dev_.Dsv(want_dsv_).texture ? want_dsv_ : kNoView;

      if (enc_ && (cur_rtv_ != rtv || cur_dsv_ != dsv))
        EndEncoder();

      if (!enc_)
        BeginRendering(rtv, dsv);

      if (!enc_)
        return false;

      // Clip scissors to target bounds; empty scissors draw nothing.
      const LONG l = std::clamp<LONG>(scissor_.left, 0, LONG(area_w_)), t = std::clamp<LONG>(scissor_.top, 0, LONG(area_h_));
      const LONG r = std::clamp<LONG>(scissor_.right, 0, LONG(area_w_)), b = std::clamp<LONG>(scissor_.bottom, 0, LONG(area_h_));

      if (r <= l || b <= t)
        return false;

      const MTL::ScissorRect sc = {NS::UInteger(l), NS::UInteger(t), NS::UInteger(r - l), NS::UInteger(b - t)};

      if (!applied_.scissor_known || std::memcmp(&sc, &applied_.scissor, sizeof(sc)) != 0)
      {
        enc_->setScissorRect(sc);
        applied_.scissor = sc;
        applied_.scissor_known = true;
      }

      ApplyState();
      return true;
    }

    void MetalCommandList::ApplyState()
    {
      MetalPipeline &p = *pipeline_;

      if (applied_.render != p.render.get())
      {
        enc_->setRenderPipelineState(p.render->state);
        applied_.render = p.render.get();
      }

      if (applied_.pipeline != &p)
      {
        applied_.pipeline = &p;

        if (applied_.depth != p.depth)
        {
          enc_->setDepthStencilState(p.depth);
          applied_.depth = p.depth;
        }

        if (!applied_.raster_known || applied_.cull != p.cull)
          enc_->setCullMode(p.cull);

        if (!applied_.raster_known || applied_.winding != p.winding)
          enc_->setFrontFacingWinding(p.winding);

        if (!applied_.raster_known || applied_.clip != p.clip)
          enc_->setDepthClipMode(p.clip);

        if (!applied_.raster_known || applied_.fill != p.fill)
          enc_->setTriangleFillMode(p.fill);

        if (!applied_.raster_known || applied_.bias != p.bias || applied_.bias_slope != p.bias_slope || applied_.bias_clamp != p.bias_clamp)
          enc_->setDepthBias(p.bias, p.bias_slope, p.bias_clamp);

        if (!applied_.raster_known)
          enc_->setStencilReferenceValue(0);

        applied_.cull = p.cull;
        applied_.winding = p.winding;
        applied_.clip = p.clip;
        applied_.fill = p.fill;
        applied_.bias = p.bias;
        applied_.bias_slope = p.bias_slope;
        applied_.bias_clamp = p.bias_clamp;
        applied_.raster_known = true;
      }

      if (!applied_.viewport_known || std::memcmp(&viewport_, &applied_.viewport, sizeof(viewport_)) != 0)
      {
        enc_->setViewport(viewport_);
        applied_.viewport = viewport_;
        applied_.viewport_known = true;
      }

      if (!applied_.blend_known || std::memcmp(blend_, applied_.blend, sizeof(blend_)) != 0)
      {
        enc_->setBlendColor(blend_[0], blend_[1], blend_[2], blend_[3]);
        std::memcpy(applied_.blend, blend_, sizeof(blend_));
        applied_.blend_known = true;
      }

      // Both shader stages share the push-constant slot.
      uint8_t push[40];
      uint32_t push_size;

      if (blit_layout_)
      {
        std::memcpy(push, blit_constants_, 40);
        push_size = 40;
      }
      else
      {
        std::memcpy(push, draw_constants_, 24);
        push_size = 24;
      }

      if (!applied_.push_known || applied_.push_size != push_size || std::memcmp(push, applied_.push, push_size) != 0)
      {
        enc_->setVertexBytes(push, push_size, kPushConstantBuffer);
        enc_->setFragmentBytes(push, push_size, kPushConstantBuffer);
        std::memcpy(applied_.push, push, push_size);
        applied_.push_size = push_size;
        applied_.push_known = true;
      }

      if (p.vertex_input && vertex_dirty_)
      {
        for (uint32_t i = 0; i < kVertexBufferSlots; ++i)
        {
          if ((vertex_dirty_ >> i) & 1)
          {
            const VertexBinding &v = vertex_[i];

            if (v.buffer)
              enc_->setVertexBuffer(v.buffer, v.offset, v.stride, kVertexBufferBase + i);
          }
        }

        vertex_dirty_ = 0;
      }
    }

    void MetalCommandList::Draw(uint32_t vertices, uint32_t first_vertex)
    {
      if (vertices && PrepareDraw())
      {
        VertexSync();
        enc_->drawPrimitives(Primitive(topology_), NS::UInteger(first_vertex), NS::UInteger(vertices));

        if (cur_info_)
        {
          ++cur_info_->draws;
          cur_info_->vertices += vertices;
        }
      }
    }

    void MetalCommandList::DrawIndexed(uint32_t indices, uint32_t first_index, int32_t base_vertex)
    {
      if (!indices || !index_buffer_ || !PrepareDraw())
        return;

      const uint64_t offset = index_offset_ + uint64_t(first_index) * (index_type_ == MTL::IndexTypeUInt32 ? 4 : 2);
      VertexSync();
      enc_->drawIndexedPrimitives(Primitive(topology_), NS::UInteger(indices), index_type_, index_buffer_, NS::UInteger(offset), NS::UInteger(1), NS::Integer(base_vertex), NS::UInteger(0));

      if (cur_info_)
      {
        ++cur_info_->draws;
        cur_info_->vertices += indices;
      }
    }

    void MetalCommandList::CopyBufferToTexture(Texture &dst, uint32_t subresource, Buffer &src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint)
    {
      auto &t = static_cast<MetalTexture &>(dst);
      auto &b = static_cast<MetalBuffer &>(src);

      if (!t.texture || !b.buffer)
        return;

      if (enc_)
        EndEncoder();

      FlushClears(t.texture);

      // Subresource indices use requested mip count, not reduced count.
      const uint32_t asked_mips = std::max<uint32_t>(t.desc.MipLevels, t.mips);
      const uint32_t mip = subresource % asked_mips, layer = subresource / asked_mips;

      if (mip >= t.mips)
        return;

      MTL::BlitCommandEncoder *e = Blit();

      if (!e)
        return;

      const uint32_t w = std::min(footprint.Footprint.Width, std::max(t.width >> mip, 1u));
      const uint32_t h = std::min(footprint.Footprint.Height, std::max(t.height >> mip, 1u));
      const uint32_t d = t.volume ? std::min(footprint.Footprint.Depth, std::max(t.depth >> mip, 1u)) : 1;
      const uint32_t block = std::max(t.format.block, 1u);
      const uint64_t rows = (uint64_t(footprint.Footprint.Height) + block - 1) / block;
      // Bytes per image only for 3D/array textures; otherwise zero.
      const bool arrayed = t.type == MTL::TextureType3D || t.type == MTL::TextureType2DArray;
      const uint64_t image = arrayed ? uint64_t(footprint.Footprint.RowPitch) * rows : 0;
      e->copyFromBuffer(b.buffer, NS::UInteger(footprint.Offset), NS::UInteger(footprint.Footprint.RowPitch), NS::UInteger(image), MTL::Size(w, h, d), t.texture,
                        NS::UInteger(t.volume ? 0 : layer), NS::UInteger(mip), MTL::Origin(0, 0, 0));
    }

    void MetalCommandList::CopyBuffer(Buffer &dst, uint64_t dst_offset, Buffer &src, uint64_t src_offset, uint64_t size)
    {
      auto &d = static_cast<MetalBuffer &>(dst);
      auto &s = static_cast<MetalBuffer &>(src);

      if (!size || !d.buffer || !s.buffer)
        return;

      if (MTL::BlitCommandEncoder *e = Blit())
      {
        e->copyFromBuffer(s.buffer, NS::UInteger(src_offset), d.buffer, NS::UInteger(dst_offset), NS::UInteger(size));
        cur_writes_buffers_ = true;
      }
    }

    void MetalCommandList::CopyBufferAll(Buffer &dst, Buffer &src)
    {
      CopyBuffer(dst, 0, src, 0, std::min(dst.size, src.size));
    }

    void MetalCommandList::WriteTimestamp(TimestampPool &pool, uint32_t index)
    {
      auto &p = static_cast<MetalTimestampPool &>(pool);

      if (index >= p.count || !finish_)
        return;

      // Timestamp completed work at last encoder end, or next start if empty.
      std::shared_ptr<MetalTimestampPool> ref = p.shared_from_this(); // Keep pool alive until completion handler fills it.
      EndEncoder();

      if (!any_encoder_)
        next_start_.push_back({ref, index});
      else
        finish_->mappings.push_back({ref, index, last_end_sample_});
    }

    void MetalCommandList::ResolveTimestamps(TimestampPool &pool, uint32_t first, uint32_t count, Buffer &dst, uint64_t dst_offset)
    {
      auto &p = static_cast<MetalTimestampPool &>(pool);
      auto &d = static_cast<MetalBuffer &>(dst);

      if (!count || first + count > p.count || !d.buffer || !finish_ || dst_offset + 8ull * count > d.size)
        return;

      std::shared_ptr<MetalTimestampPool> ref = p.shared_from_this();
      finish_->copies.push_back({ref, first, count, d.buffer->retain(), dst_offset});
    }

    void MetalCommandList::Marker(std::string_view text)
    {
      if (!enc_)
        return;

      NS::String *s = Str(text);
      enc_->insertDebugSignpost(s);
      s->release();
    }

    // device

    Dev::~Dev()
    {
      if (watcher_.joinable())
      {
        {
          std::lock_guard lock(compile_mutex_);
          watcher_quit_ = true;
        }

        watcher_cv_.notify_all();
        watcher_.join();
      }

      for (MTL::Texture *&t : probe_textures_)
      {
        if (t)
          t->release();

        t = nullptr;
      }

      // Release resources after GPU completion.
      WaitFence(LastSubmitted());
      *alive = false;

      {
        std::lock_guard lock(garbage_mutex_);

        for (auto &g : garbage_)
          g.second();

        garbage_.clear();
      }

      for (MTL::SamplerState *s : samplers_)
        if (s)
          s->release();

      for (auto &[k, l] : libraries_)
        if (l)
          l->release();

      for (auto &[k, f] : functions_)
        if (f)
          f->release();

      for (auto &[k, d] : depth_states_)
        if (d)
          d->release();

      for (auto &[k, p] : clear_pipelines_)
        if (p)
          p->release();

      for (MTL::DepthStencilState *d : clear_depth_)
        if (d)
          d->release();

      if (clear_library_)
        clear_library_->release();

      if (archive_)
        archive_->release();

      for (MTL::BinaryArchive *a : base_archives_)
        a->release();

      if (archives_array_)
        archives_array_->release();

      for (MTL::RenderPipelineDescriptor *d : archive_descs_)
        d->release();

      for (MTL::Heap *h : heaps_)
        h->release();

      for (MTL::Buffer *b : {srv_table_, sampler_table_})
        if (b)
          b->release();

      if (dummy_)
        dummy_->release();

      if (chain_fence_)
        chain_fence_->release();

      if (buffer_fence_)
        buffer_fence_->release();

      if (residency_)
        residency_->release();

      if (counter_set_)
        counter_set_->release();

      queue_->release();
      device_->release();
    }

    bool Dev::Initialize(std::string *why)
    {
      Pool pool;
      auto fail = [&](const char *reason)
      {
        if (why)
          *why = reason;

        return false;
      };

      if (!device_->supportsFamily(MTL::GPUFamilyMetal3))
        return fail("the GPU isn't Metal 3 (bindless argument buffers of resource IDs and buffer GPU addresses need it)");

      // Residency sets require iOS 18 / macOS 15; other features predate them.
      if (!class_respondsToSelector(object_getClass(reinterpret_cast<id>(device_)), sel_registerName("newResidencySetWithDescriptor:error:")))
        return fail("the OS has no Metal residency sets (iOS 18 / macOS 15 needed)");

      {
        MTL::ResidencySetDescriptor *rd = MTL::ResidencySetDescriptor::alloc()->init();
        rd->setInitialCapacity(4096);
        NS::String *label = Str("sst renderer");
        rd->setLabel(label);
        label->release();
        NS::Error *error = nullptr;
        residency_ = device_->newResidencySet(rd, &error);
        rd->release();

        if (!residency_)
        {
          REXLOG_ERROR("[sst-native] Metal: no residency set: {}", ErrorText(error));
          return fail("no residency set");
        }
      }

      chain_fence_ = device_->newFence();
      buffer_fence_ = device_->newFence();

      if (!chain_fence_)
        return fail("no fence");

      bc_ = device_->supportsBCTextureCompression();
      lossy_ = sst::cvars::metal_lossy_textures.Get() && device_->supportsFamily(MTL::GPUFamilyApple8);

#if !defined(SST_METAL_IOS)
      // macOS GPU memory limit: half of Metal's recommended working set, clamped to 1-4 GB
      {
        const uint64_t working_set = device_->recommendedMaxWorkingSetSize();
        const uint64_t high = std::clamp<uint64_t>(working_set / 2, 1024ull << 20, 4096ull << 20);
        sst::native::SetGpuMemoryHigh(high);
        REXLOG_INFO("[sst-native] Metal: GPU memory ceiling {} MB (Metal's recommended working set {} MB); BC textures {}", high >> 20, working_set >> 20, bc_ ? "sampled as they are" : "decoded on the CPU");
      }
#endif

      // Preallocate texture heaps; later iOS allocations can fail despite free memory.
      for (uint32_t i = 0; i < kStartHeaps; ++i)
      {
        if (MTL::Heap *h = NewHeap())
          heaps_.push_back(h);
      }

      CalibrateTimestamps();

      const char *name = device_->name() && device_->name()->utf8String() ? device_->name()->utf8String() : "?";
      REXLOG_INFO("[sst-native] Metal device: {} (Metal 3{}{}); {} texture heaps of {} MB made at start-up; GPU timestamps {}", name, bc_ ? ", BC textures" : ", no BC textures",
                  device_->supportsFamily(MTL::GPUFamilyApple8) ? ", Apple GPU family 8" : device_->supportsFamily(MTL::GPUFamilyApple7) ? ", Apple GPU family 7"
                                                                                                                                         : "",
                  heaps_.size(), kHeapBytes >> 20,
                  counter_set_ ? std::format("at {} MHz", timestamp_frequency_ / 1000000.0) : std::string("unavailable"));
      return true;
    }

    void Dev::CalibrateTimestamps()
    {
      if (!sst::cvars::metal_timestamps.Get() || !device_->supportsCounterSampling(MTL::CounterSamplingPointAtStageBoundary))
        return;

      NS::Array *sets = device_->counterSets();

      for (NS::UInteger i = 0; sets && i < sets->count(); ++i)
      {
        auto *set = sets->object<MTL::CounterSet>(i);

        if (set && set->name() && MTL::CommonCounterSetTimestamp && set->name()->isEqualToString(MTL::CommonCounterSetTimestamp))
        {
          counter_set_ = set->retain();
          break;
        }
      }

      if (!counter_set_)
        return;

      // Calibrate GPU ticks against steady clock.
      MTL::Timestamp c0 = 0, g0 = 0, c1 = 0, g1 = 0;
      const auto t0 = std::chrono::steady_clock::now();
      device_->sampleTimestamps(&c0, &g0);
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      device_->sampleTimestamps(&c1, &g1);
      const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

      if (g1 > g0 && seconds > 0)
        timestamp_frequency_ = uint64_t(double(g1 - g0) / seconds);

      if (!timestamp_frequency_)
      {
        counter_set_->release();
        counter_set_ = nullptr;
      }
    }

    MTL::Heap *Dev::NewHeap()
    {
      const uint64_t available = AvailableMemory();

      if (available && kHeapBytes + kMemorySpare > available)
        return nullptr;

      MTL::HeapDescriptor *hd = MTL::HeapDescriptor::alloc()->init();
      hd->setSize(kHeapBytes);
      hd->setStorageMode(MTL::StorageModePrivate);
      hd->setType(MTL::HeapTypeAutomatic);
      hd->setHazardTrackingMode(MTL::HazardTrackingModeUntracked);
      MTL::Heap *h = device_->newHeap(hd);
      hd->release();

      if (h)
        MakeResident(h);

      return h;
    }

    MTL::Texture *Dev::HeapTexture(MTL::TextureDescriptor *td, uint64_t size, MTL::Heap **from)
    {
      std::lock_guard lock(heaps_mutex_);
      const MTL::SizeAndAlign sa = device_->heapTextureSizeAndAlign(td);

      for (MTL::Heap *h : heaps_)
      {
        if (h->maxAvailableSize(sa.align) < sa.size)
          continue;

        if (MTL::Texture *t = h->newTexture(td))
        {
          *from = h;
          return t;
        }
      }

      // Retry failed heap allocation after 2 seconds.
      const int64_t now = NowMs();

      if (size > kHeapBytes / 2 || now - heap_full_ms_.load() < 2000)
        return nullptr;

      // Keep Metal below renderer memory limit (driver aborts at 820-910 MB); defer textures until space is freed.
      if (device_->currentAllocatedSize() + kHeapBytes > sst::native::GpuMemoryHigh())
      {
        heap_full_ms_.store(now);
        REXLOG_WARN("[sst-native] Metal: no new texture heap: Metal's total would pass {} MB - freeing textures not used lately", sst::native::GpuMemoryHigh() >> 20);
        return nullptr;
      }

      MTL::Heap *h = NewHeap();

      if (!h)
      {
        heap_full_ms_.store(now);
        REXLOG_WARN("[sst-native] Metal: the texture heaps are full and another can't be made: freeing textures not used lately");
        return nullptr;
      }

      heaps_.push_back(h);
      MTL::Texture *t = h->newTexture(td);

      if (t)
        *from = h;

      return t;
    }

    void Dev::MakeResident(MTL::Allocation *a)
    {
      if (!residency_ || !a)
        return;

      std::lock_guard lock(residency_mutex_);
      residency_->addAllocation(a);
      residency_dirty_ = true;
    }

    void Dev::Evict(MTL::Allocation *a)
    {
      if (!residency_ || !a)
        return;

      std::lock_guard lock(residency_mutex_);
      residency_->removeAllocation(a);
      residency_dirty_ = true;
    }

    void Dev::Retire(std::function<void()> destroy)
    {
      std::lock_guard lock(garbage_mutex_);
      garbage_.emplace_back(submitted_.load(std::memory_order_acquire) + 1, std::move(destroy));
    }

    void Dev::Collect()
    {
      const uint64_t done = CompletedFence();
      std::vector<std::function<void()>> ready;

      {
        std::lock_guard lock(garbage_mutex_);
        auto keep = garbage_.begin();

        for (auto it = garbage_.begin(); it != garbage_.end(); ++it)
        {
          if (it->first <= done)
          {
            ready.push_back(std::move(it->second));
          }
          else
          {
            if (keep != it)
              *keep = std::move(*it);

            ++keep;
          }
        }

        garbage_.erase(keep, garbage_.end());
      }

      if (ready.empty())
        return;

      Pool pool;

      for (auto &f : ready)
        f();
    }

    void Dev::FreeReleased()
    {
      WaitFence(LastSubmitted());
      std::vector<std::function<void()>> all;

      {
        std::lock_guard lock(garbage_mutex_);

        for (auto &g : garbage_)
          all.push_back(std::move(g.second));

        garbage_.clear();
      }

      Pool pool;

      for (auto &f : all)
        f();
    }

    void Dev::TrackBuffer(MetalBuffer *buffer)
    {
      if (!buffer->gpu)
        return;

      std::unique_lock lock(buffers_mutex_);
      buffers_[buffer->gpu] = buffer;
    }

    void Dev::ForgetBuffer(MetalBuffer *buffer)
    {
      if (!buffer->gpu)
        return;

      std::unique_lock lock(buffers_mutex_);
      auto it = buffers_.find(buffer->gpu);

      if (it != buffers_.end() && it->second == buffer)
        buffers_.erase(it);
    }

    MetalBuffer *Dev::FindBuffer(GpuAddress address, uint64_t *offset)
    {
      if (!address)
        return nullptr;

      std::shared_lock lock(buffers_mutex_);
      auto it = buffers_.upper_bound(address);

      if (it == buffers_.begin())
        return nullptr;

      --it;

      if (address >= it->first + it->second->size)
        return nullptr;

      *offset = address - it->first;
      return it->second;
    }

    TextureRef Dev::CreateTexture(const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES /*initial*/, const D3D12_CLEAR_VALUE * /*clear*/)
    {
      const bool rt = (uint32_t(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
      const bool ds = (uint32_t(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
      const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      FormatInfo fi = Format(desc.Format);

      // Typeless R32/R16 with depth-stencil flag use depth formats.
      if (ds && desc.Format == DXGI_FORMAT_R32_TYPELESS)
        fi = DepthFmt(MTL::PixelFormatDepth32Float, 4, false);

      if (ds && desc.Format == DXGI_FORMAT_R16_TYPELESS)
        fi = DepthFmt(MTL::PixelFormatDepth16Unorm, 2, false);

      if (fi.mtl == MTL::PixelFormatInvalid || (fi.bc && !bc_) || (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D && !volume))
      {
        if (WarnOnce(0x1C00000000000000ull ^ (uint64_t(desc.Format) << 8) ^ uint64_t(desc.Dimension)))
          REXLOG_WARN("[sst-native] Metal: no texture for DXGI format {} / dimension {}", uint32_t(desc.Format), uint32_t(desc.Dimension));

        return nullptr;
      }

      const uint32_t width = uint32_t(std::max<UINT64>(desc.Width, 1)), height = std::max(desc.Height, 1u);
      const uint32_t depth_or_layers = std::max<uint32_t>(desc.DepthOrArraySize, 1);
      const uint32_t samples = std::max(desc.SampleDesc.Count, 1u);
      uint32_t mips = desc.MipLevels;

      // Metal aborts the process (texture descriptor validation) on a texture over its size limits, so fail here like D3D12 does
      {
        const uint32_t limit = volume ? 2048u : 16384u;

        if (width > limit || height > limit || (volume && depth_or_layers > limit))
        {
          if (WarnOnce(0x1D00000000000000ull ^ (uint64_t(volume) << 48) ^ (uint64_t(width) << 24) ^ height))
            REXLOG_WARN("[sst-native] Metal: {} texture {}x{}x{} is over Metal's {} limit: not made", volume ? "3D" : "2D", width, height, depth_or_layers, limit);

          return nullptr;
        }
      }

      {
        uint32_t m = std::max({width, height, volume ? depth_or_layers : 1u});
        uint32_t full = 1;

        while (m > 1)
          m >>= 1, ++full;

        mips = !mips ? full : std::min(mips, full);
      }

      if (samples > 1)
        mips = 1;

      const uint32_t layers = volume ? 1 : depth_or_layers;
      MTL::TextureType type = volume ? MTL::TextureType3D : samples > 1 ? (layers > 1 ? MTL::TextureType2DMultisampleArray : MTL::TextureType2DMultisample)
                                                        : layers > 1    ? MTL::TextureType2DArray
                                                                        : MTL::TextureType2D;
      const bool cube = !volume && samples == 1 && layers >= 6 && layers % 6 == 0 && width == height;

      MTL::TextureUsage usage = MTL::TextureUsageShaderRead;

      if (rt || ds)
        usage |= MTL::TextureUsageRenderTarget;

      if (fi.stencil) // Read stencil via X32_Stencil8 view.
        usage |= MTL::TextureUsagePixelFormatView;

      Pool pool;
      MTL::TextureDescriptor *td = MTL::TextureDescriptor::alloc()->init();
      td->setTextureType(type);
      td->setPixelFormat(fi.mtl);
      td->setWidth(width);
      td->setHeight(height);
      td->setDepth(volume ? depth_or_layers : 1);
      td->setArrayLength(layers);
      td->setMipmapLevelCount(mips);
      td->setSampleCount(samples);
      td->setStorageMode(MTL::StorageModePrivate);
      td->setUsage(usage);

      // Tracked standalone render targets; untracked sampled textures from heaps.
      const bool heaped = !rt && !ds && samples == 1;
      td->setHazardTrackingMode(heaped ? MTL::HazardTrackingModeUntracked : MTL::HazardTrackingModeTracked);

      // Lossy sampled textures on Apple GPU family 8+ halve memory/bandwidth; renderer.txt "lossless" disables it.
      uint64_t lossless_size = 0;

      if (heaped && lossy_ && width >= 32 && height >= 32 && type == MTL::TextureType2D && !cube && LossyFormat(fi.mtl))
      {
        // Log first lossy texture per format/mip count before creation in case Metal aborts.
        static std::mutex seen_mutex;
        static std::set<std::pair<uint32_t, uint32_t>> seen;
        {
          std::lock_guard lock(seen_mutex);

          if (seen.insert({uint32_t(fi.mtl), mips}).second)
            REXLOG_INFO("[sst-native] Metal: first lossy-compressed texture of format {} ({}) with {} mips: {}x{}", FormatName(uint16_t(fi.mtl)), uint32_t(fi.mtl), mips, width, height);
        }

        lossless_size = device_->heapTextureSizeAndAlign(td).size;
        td->setCompressionType(MTL::TextureCompressionTypeLossy);
      }

      const MTL::SizeAndAlign sa = device_->heapTextureSizeAndAlign(td);

      auto t = std::make_shared<MetalTexture>(*this);
      MTL::Heap *heap = nullptr;

      if (heaped)
        t->texture = HeapTexture(td, sa.size, &heap);

      // Fall back to ordinary texture if lossy allocation fails.
      if (heaped && !t->texture && lossless_size)
      {
        static std::atomic<bool> logged{false};

        if (!logged.exchange(true))
          REXLOG_WARN("[sst-native] Metal: a {}x{} lossy-compressed texture couldn't be made in the heaps; made without lossy compression", width, height);

        td->setCompressionType(MTL::TextureCompressionTypeLossless);
        lossless_size = 0;
        t->texture = HeapTexture(td, device_->heapTextureSizeAndAlign(td).size, &heap);
      }

      if (t->texture && lossless_size)
      {
        lossy_textures_.fetch_add(1);
        lossy_saved_.fetch_add(lossless_size > sa.size ? lossless_size - sa.size : 0);
        t->lossy_saved = lossless_size > sa.size ? lossless_size - sa.size : 0;
      }

      if (!t->texture)
      {
        const uint64_t available = AvailableMemory();

        if (heaped && sa.size <= kHeapBytes / 2)
        {
          // Defer texture when heaps are full; renderer frees unused textures and retries.
          td->release();
          memory_refusals_.fetch_add(1);
          sst::native::ReportTextureShortage();
          return nullptr;
        }

        if (available && sa.size + kMemorySpare > available)
        {
          const uint32_t n = memory_refusals_.fetch_add(1) + 1;

          if (n <= 20 || n % 500 == 0)
            REXLOG_WARN("[sst-native] Metal: not making a {}x{}x{} texture (DXGI {}, {} KB): {} MB left before iOS's memory limit (refused {} so far)", width, height, depth_or_layers,
                        uint32_t(desc.Format), sa.size >> 10, available >> 20, n);

          td->release();
          sst::native::ReportTextureShortage();
          return nullptr;
        }

        t->texture = device_->newTexture(td);

        if (t->texture)
          MakeResident(t->texture);
      }

      td->release();

      if (!t->texture)
      {
        const uint32_t n = memory_refusals_.fetch_add(1) + 1;

        if (n <= 20 || n % 500 == 0)
          REXLOG_WARN("[sst-native] Metal: no {}x{}x{} texture (DXGI {}, {} mips, {} samples, {} KB) (refused {} so far)", width, height, depth_or_layers, uint32_t(desc.Format), mips, samples,
                      sa.size >> 10, n);

        sst::native::ReportTextureShortage();
        return nullptr;
      }

      t->heap = heap;
      t->desc = desc;
      t->format = fi;
      t->type = type;
      t->width = width;
      t->height = height;
      t->depth = volume ? depth_or_layers : 1;
      t->mips = mips;
      t->layers = layers;
      t->samples = samples;
      t->volume = volume;
      t->cube_compatible = cube;
      t->bytes = sa.size;
      return t;
    }

    BufferRef Dev::CreateBuffer(uint64_t size, HeapType heap, D3D12_RESOURCE_STATES /*initial*/)
    {
      MTL::ResourceOptions options = MTL::ResourceHazardTrackingModeUntracked;

      switch (heap)
      {
      case HeapType::kUpload:
        options |= MTL::ResourceStorageModeShared | MTL::ResourceCPUCacheModeWriteCombined;
        break;
      case HeapType::kReadback:
      case HeapType::kGpuOutput:
        options |= MTL::ResourceStorageModeShared;
        break;
      default:
        options |= MTL::ResourceStorageModePrivate;
        break;
      }

      if (size >= (1u << 20))
      {
        const uint64_t available = AvailableMemory();

        if (available && size + kMemorySpare > available)
        {
          const uint32_t n = memory_refusals_.fetch_add(1) + 1;

          if (n <= 20 || n % 500 == 0)
            REXLOG_WARN("[sst-native] Metal: not making a {} MB buffer: {} MB left before iOS's memory limit (refused {} so far)", size >> 20, available >> 20, n);

          return nullptr;
        }
      }

      MTL::Buffer *mb = device_->newBuffer(NS::UInteger(std::max<uint64_t>(size, 16)), options);

      if (mb)
        buffer_bytes_.fetch_add(mb->allocatedSize());

      if (!mb)
        return nullptr;

      auto b = std::make_shared<MetalBuffer>(*this);
      b->buffer = mb;
      b->size = size;
      b->heap = heap;
      b->gpu = mb->gpuAddress();

      if (heap == HeapType::kUpload)
        b->cpu = static_cast<uint8_t *>(mb->contents());

      MakeResident(mb);
      TrackBuffer(b.get());
      return b;
    }

    void Dev::Footprints(const D3D12_RESOURCE_DESC &desc, uint32_t first, uint32_t count, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprints, uint32_t *rows, uint64_t *row_bytes, uint64_t *total)
    {
      // D3D12 footprints: 256-byte row alignment, 512-byte subresource alignment.
      const FormatInfo fi = Format(desc.Format);
      const uint32_t bytes = std::max(fi.bytes, 1u), block = fi.block;
      const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      const uint32_t mips = std::max<uint32_t>(desc.MipLevels, 1);
      uint64_t offset = 0, end = 0;

      for (uint32_t i = 0; i < count; ++i)
      {
        const uint32_t mip = (first + i) % mips;
        const uint32_t w = std::max<uint32_t>(uint32_t(desc.Width) >> mip, 1), h = std::max<uint32_t>(desc.Height >> mip, 1);
        const uint32_t d = volume ? std::max<uint32_t>(uint32_t(desc.DepthOrArraySize) >> mip, 1) : 1;
        const uint32_t bw = (w + block - 1) / block, bh = (h + block - 1) / block;
        const uint32_t row = bw * bytes;
        const uint32_t pitch = (row + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~uint32_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
        offset = (offset + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);

        if (footprints)
        {
          footprints[i].Offset = offset;
          footprints[i].Footprint = {desc.Format, bw * block, bh * block, d, pitch};
        }

        if (rows)
          rows[i] = bh;

        if (row_bytes)
          row_bytes[i] = row;

        end = offset + uint64_t(pitch) * (uint64_t(bh) * d - 1) + row;
        offset += uint64_t(pitch) * bh * d;
      }

      if (total)
        *total = end;
    }

    uint64_t Dev::TextureBytes(const D3D12_RESOURCE_DESC &desc)
    {
      const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      const uint32_t subresources = std::max<uint32_t>(desc.MipLevels, 1) * (volume ? 1 : std::max<uint32_t>(desc.DepthOrArraySize, 1));
      uint64_t total = 0;
      Footprints(desc, 0, subresources, nullptr, nullptr, nullptr, &total);
      return total * std::max(desc.SampleDesc.Count, 1u);
    }

    bool Dev::SupportsSamples(DXGI_FORMAT format, uint32_t samples)
    {
      const FormatInfo fi = Format(format);

      if (fi.mtl == MTL::PixelFormatInvalid || fi.bc)
        return false;

      // Apple GPUs render to all listed color/depth formats except shared exponent.
      if (fi.mtl == MTL::PixelFormatRGB9E5Float && !device_->supportsFamily(MTL::GPUFamilyApple8))
        return false;

      return samples <= 1 || device_->supportsTextureSampleCount(samples);
    }

    bool Dev::SupportsSampling(DXGI_FORMAT format)
    {
      const FormatInfo fi = Format(format);
      return fi.mtl != MTL::PixelFormatInvalid && (!fi.bc || bc_);
    }

    bool Dev::CreateTables(TableSizes &sizes)
    {
      Pool pool;
      const uint32_t want_srv = std::max(sizes.srv, 1u), want_sampler = std::max(sizes.sampler, 1u);

      // Sampler limit: maxArgumentBufferSamplerCount distinct entries plus blit sampler.
      uint32_t cap = uint32_t(device_->maxArgumentBufferSamplerCount());

      if (!cap)
        cap = 1024;

      srv_count_ = want_srv;
      sampler_count_ = std::max(std::min(want_sampler + 1, cap), 2u);

      if (sampler_count_ < want_sampler + 1)
        REXLOG_WARN("[sst-native] Metal: sampler table lowered to the GPU's limit: {} samplers (asked {})", sampler_count_ - 1, want_sampler);

      sizes.srv = srv_count_;
      sizes.sampler = sampler_count_ - 1;
      blit_sampler_slot_ = sampler_count_ - 1;
      samplers_.assign(sampler_count_, nullptr);
      rtvs_.assign(sizes.rtv, TargetView{});
      dsvs_.assign(sizes.dsv, TargetView{});

      srv_table_ = device_->newBuffer(NS::UInteger(8) * srv_count_, MTL::ResourceStorageModeShared | MTL::ResourceCPUCacheModeWriteCombined | MTL::ResourceHazardTrackingModeUntracked);
      sampler_table_ = device_->newBuffer(NS::UInteger(8) * sampler_count_, MTL::ResourceStorageModeShared | MTL::ResourceCPUCacheModeWriteCombined | MTL::ResourceHazardTrackingModeUntracked);

      if (!srv_table_ || !sampler_table_)
      {
        REXLOG_ERROR("[sst-native] Metal: no table buffers ({} textures, {} samplers)", srv_count_, sampler_count_);
        return false;
      }

      // Initialize unused slots to 1x1 black to avoid stale-index faults.
      {
        MTL::TextureDescriptor *td = MTL::TextureDescriptor::alloc()->init();
        td->setTextureType(MTL::TextureType2D);
        td->setPixelFormat(MTL::PixelFormatRGBA8Unorm);
        td->setWidth(1);
        td->setHeight(1);
        td->setStorageMode(MTL::StorageModeShared);
        td->setUsage(MTL::TextureUsageShaderRead);
        dummy_ = device_->newTexture(td);
        td->release();

        if (dummy_)
        {
          const uint32_t black = 0xFF000000u;
          dummy_->replaceRegion(MTL::Region(0, 0, 1, 1), 0, &black, 4);
          MakeResident(dummy_);
          const MTL::ResourceID black_id = dummy_->gpuResourceID();
          auto *ids = static_cast<MTL::ResourceID *>(srv_table_->contents());

          for (uint32_t i = 0; i < srv_count_; ++i)
            ids[i] = black_id;
        }
      }

      // Linear clamp blit sampler also fills unused slots.
      D3D12_SAMPLER_DESC linear = {};
      linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      linear.MaxAnisotropy = 1;
      linear.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      linear.MaxLOD = D3D12_FLOAT32_MAX;
      WriteSampler(blit_sampler_slot_, linear);

      if (MTL::SamplerState *s = samplers_[blit_sampler_slot_])
      {
        auto *ids = static_cast<MTL::ResourceID *>(sampler_table_->contents());

        for (uint32_t i = 0; i < blit_sampler_slot_; ++i)
          ids[i] = s->gpuResourceID();
      }

      MakeResident(srv_table_);
      MakeResident(sampler_table_);
      REXLOG_INFO("[sst-native] Metal: bindless tables: {} textures, {} samplers", srv_count_, sampler_count_ - 1);
      return true;
    }

    void Dev::WriteSrv(uint32_t slot, Texture &texture, const D3D12_SHADER_RESOURCE_VIEW_DESC &desc)
    {
      auto &t = static_cast<MetalTexture &>(texture);

      if (slot >= srv_count_ || !t.texture)
        return;

      auto mip_range = [&](UINT most_detailed, UINT levels)
      {
        const uint32_t base = std::min<uint32_t>(most_detailed, t.mips - 1);
        const uint32_t count = levels == UINT(-1) || levels == 0 ? t.mips - base : std::min<uint32_t>(levels, t.mips - base);
        return NS::Range::Make(base, count);
      };

      MTL::PixelFormat format = t.format.mtl;

      // Preserve texture format; stencil views use X32_Stencil8.
      if (t.format.stencil && (desc.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT || desc.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT))
        format = MTL::PixelFormatX32_Stencil8;
      else if (desc.Format != DXGI_FORMAT_UNKNOWN && !t.format.depth && Format(desc.Format).mtl != t.format.mtl && WarnOnce((uint64_t(t.format.mtl) << 32) | uint32_t(desc.Format)))
        REXLOG_WARN("[sst-native] Metal: SRV format DXGI {} on a Metal format {} texture: using the texture's format", uint32_t(desc.Format), uint32_t(t.format.mtl));

      MTL::TextureType view_type = MTL::TextureType2D;
      NS::Range levels = NS::Range::Make(0, t.mips), slices = NS::Range::Make(0, 1);

      switch (desc.ViewDimension)
      {
      case D3D12_SRV_DIMENSION_TEXTURE2D:
        view_type = MTL::TextureType2D;
        levels = mip_range(desc.Texture2D.MostDetailedMip, desc.Texture2D.MipLevels);
        break;

      case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
      {
        levels = mip_range(desc.Texture2DArray.MostDetailedMip, desc.Texture2DArray.MipLevels);
        const uint32_t base = std::min(desc.Texture2DArray.FirstArraySlice, t.layers - 1);
        const uint32_t count = std::min(std::max(desc.Texture2DArray.ArraySize, 1u), t.layers - base);
        slices = NS::Range::Make(base, count);
        view_type = count > 1 ? MTL::TextureType2DArray : MTL::TextureType2D;
        break;
      }

      case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        view_type = MTL::TextureType2DMultisample;
        levels = NS::Range::Make(0, 1);
        break;

      case D3D12_SRV_DIMENSION_TEXTURE3D:
        view_type = MTL::TextureType3D;
        levels = mip_range(desc.Texture3D.MostDetailedMip, desc.Texture3D.MipLevels);
        break;

      case D3D12_SRV_DIMENSION_TEXTURECUBE:
        if (!t.cube_compatible)
        {
          if (WarnOnce(0xC0BE000000000000ull | (uint64_t(t.width) << 16) | t.layers))
            REXLOG_WARN("[sst-native] Metal: cube view of a {}x{}x{} texture that can't be a cube", t.width, t.height, t.layers);

          return;
        }

        view_type = MTL::TextureTypeCube;
        levels = mip_range(desc.TextureCube.MostDetailedMip, desc.TextureCube.MipLevels);
        slices = NS::Range::Make(0, 6);
        break;

      default:
        return;
      }

      if ((view_type == MTL::TextureType3D) != t.volume)
        return; // Also unsupported by D3D12.

      const UINT m = desc.Shader4ComponentMapping;
      const MTL::TextureSwizzleChannels swizzle(Swizzle(m & 7, t.format), Swizzle((m >> 3) & 7, t.format), Swizzle((m >> 6) & 7, t.format), Swizzle((m >> 9) & 7, t.format));
      const bool identity = swizzle.red == MTL::TextureSwizzleRed && swizzle.green == MTL::TextureSwizzleGreen && swizzle.blue == MTL::TextureSwizzleBlue && swizzle.alpha == MTL::TextureSwizzleAlpha;
      const bool plain = identity && format == t.format.mtl && view_type == t.type && levels.location == 0 && levels.length == t.mips && slices.location == 0 && (slices.length == t.layers || t.volume);

      Pool pool;
      MTL::Texture *view = t.View(format, view_type, levels, slices, swizzle, plain);

      if (!view)
      {
        if (WarnOnce(0x5E00000000000000ull ^ (uint64_t(view_type) << 40) ^ (uint64_t(format) << 16) ^ t.layers))
          REXLOG_WARN("[sst-native] Metal: no view (type {}, format {}) of a {}x{}x{} texture (type {}, {} mips)", uint32_t(view_type), uint32_t(format), t.width, t.height, t.layers, uint32_t(t.type), t.mips);

        return;
      }

      std::lock_guard lock(tables_mutex_);
      static_cast<MTL::ResourceID *>(srv_table_->contents())[slot] = view->gpuResourceID();
    }

    void Dev::WriteSampler(uint32_t slot, const D3D12_SAMPLER_DESC &desc)
    {
      if (slot >= sampler_count_)
        return;

      const uint32_t f = uint32_t(desc.Filter);
      const bool aniso = (f & 0x40) != 0;
      const uint32_t reduction = (f >> 7) & 3;
      Pool pool;
      MTL::SamplerDescriptor *sd = MTL::SamplerDescriptor::alloc()->init();
      sd->setMinFilter(((f >> 4) & 1) || aniso ? MTL::SamplerMinMagFilterLinear : MTL::SamplerMinMagFilterNearest);
      sd->setMagFilter(((f >> 2) & 1) || aniso ? MTL::SamplerMinMagFilterLinear : MTL::SamplerMinMagFilterNearest);
      sd->setMipFilter((f & 1) || aniso ? MTL::SamplerMipFilterLinear : MTL::SamplerMipFilterNearest);
      sd->setSAddressMode(AddressMode(desc.AddressU));
      sd->setTAddressMode(AddressMode(desc.AddressV));
      sd->setRAddressMode(AddressMode(desc.AddressW));
      sd->setMaxAnisotropy(aniso && desc.MaxAnisotropy > 1 ? std::clamp<NS::UInteger>(desc.MaxAnisotropy, 1, 16) : 1);
      sd->setCompareFunction(reduction == 1 ? Compare(desc.ComparisonFunc) : MTL::CompareFunctionNever);
      sd->setLodMinClamp(std::max(desc.MinLOD, 0.0f));
      sd->setLodMaxClamp(desc.MaxLOD >= 1000.0f ? 1000.0f : std::max(desc.MaxLOD, 0.0f));
      sd->setSupportArgumentBuffers(true);
      const float *bc = desc.BorderColor;
      sd->setBorderColor(bc[0] >= 0.5f && bc[1] >= 0.5f && bc[2] >= 0.5f ? MTL::SamplerBorderColorOpaqueWhite : bc[3] >= 0.5f ? MTL::SamplerBorderColorOpaqueBlack
                                                                                                                              : MTL::SamplerBorderColorTransparentBlack);

      if (desc.MipLODBias != 0 && WarnOnce(0xB1A5))
        REXLOG_INFO("[sst-native] Metal: samplers have no LOD bias (asked for {}): ignored", desc.MipLODBias);

      MTL::SamplerState *s = device_->newSamplerState(sd);
      sd->release();

      if (!s)
        return;

      MTL::SamplerState *old;

      {
        std::lock_guard lock(tables_mutex_);
        static_cast<MTL::ResourceID *>(sampler_table_->contents())[slot] = s->gpuResourceID();
        old = samplers_[slot];
        samplers_[slot] = s;
      }

      if (old)
        Retire([old]
               { old->release(); });
    }

    void Dev::WriteRtv(uint32_t slot, Texture &texture, const D3D12_RENDER_TARGET_VIEW_DESC *desc)
    {
      auto &t = static_cast<MetalTexture &>(texture);

      if (slot >= rtvs_.size() || !t.texture)
        return;

      uint32_t mip = 0, layer = 0, plane = 0;

      if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D)
      {
        mip = desc->Texture3D.MipSlice;
        plane = std::min(desc->Texture3D.FirstWSlice, std::max(t.depth >> std::min(mip, t.mips - 1), 1u) - 1);
      }
      else if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
      {
        mip = desc->Texture2DArray.MipSlice;
        layer = std::min(desc->Texture2DArray.FirstArraySlice, t.layers - 1);
      }
      else if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D)
      {
        mip = desc->Texture2D.MipSlice;
      }

      mip = std::min(mip, t.mips - 1);
      TargetView v;
      v.texture = t.texture;
      v.level = mip;
      v.slice = layer;
      v.plane = plane;
      v.width = std::max(t.width >> mip, 1u);
      v.height = std::max(t.height >> mip, 1u);
      v.format = t.format.mtl;
      v.samples = t.samples;
      std::lock_guard lock(tables_mutex_);
      rtvs_[slot] = v;
    }

    void Dev::WriteDsv(uint32_t slot, Texture &texture, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc)
    {
      auto &t = static_cast<MetalTexture &>(texture);

      if (slot >= dsvs_.size() || !t.texture || !t.format.depth)
        return;

      const uint32_t mip = desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ? std::min(desc->Texture2D.MipSlice, t.mips - 1) : 0;
      TargetView v;
      v.texture = t.texture;
      v.level = mip;
      v.width = std::max(t.width >> mip, 1u);
      v.height = std::max(t.height >> mip, 1u);
      v.format = t.format.mtl;
      v.depth = true;
      v.stencil = t.format.stencil;
      v.samples = t.samples;
      std::lock_guard lock(tables_mutex_);
      dsvs_[slot] = v;
    }

    void Dev::OpenMslPack()
    {
      const std::filesystem::path path = sst::paths::ResourceDir() / mslpack::kFile;
      const int fd = open(path.c_str(), O_RDONLY);

      if (fd < 0)
      {
        REXLOG_INFO("[sst-native] Metal: no MSL pack ({}): every shader converted from SPIR-V here", path.string());
        return;
      }

      struct stat st = {};
      void *p = MAP_FAILED;

      if (fstat(fd, &st) == 0 && st.st_size > 0)
        p = mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);

      close(fd);

      if (p == MAP_FAILED)
        return;

      // Lifetime read-only mapping; clean file-backed pages outside iOS memory limit.
      if (!msl_pack_.Open(p, size_t(st.st_size)))
      {
        munmap(p, size_t(st.st_size));
        REXLOG_WARN("[sst-native] Metal: the MSL pack {} is from another build (conversion version): shaders converted here instead", path.string());
        return;
      }

      REXLOG_INFO("[sst-native] Metal: MSL pack: {} shaders converted at build time ({:.1f} MB mapped)", msl_pack_.count(), double(st.st_size) / (1 << 20));
    }

    bool Dev::MslFromPack(const ShaderCode &code, const MslRequest &request, MslResult &out)
    {
      std::call_once(msl_pack_once_, [this]
                     { OpenMslPack(); });

      const uint64_t hash = mslpack::SpirvHash(code.data, code.size);
      const uint32_t flags = mslpack::RequestFlags(request, MslForIos());
      const uint64_t key = mslpack::Key(hash, flags, request.keep_outputs);

      // Record each runtime conversion for next MSL pack; blits come from build SPIR-V.
      if (!cache_dir_.empty())
      {
        std::lock_guard lock(msl_requests_mutex_);
        const std::filesystem::path file = cache_dir_ / mslpack::kRequestsFile;

        if (!msl_requests_loaded_)
        {
          msl_requests_loaded_ = true;
          std::ifstream in(file);
          std::string line;

          while (std::getline(in, line))
          {
            unsigned long long h = 0, keep = 0;
            unsigned f = 0;

            if (std::sscanf(line.c_str(), "%llx %x %llx", &h, &f, &keep) == 3)
              msl_requests_seen_.insert(mslpack::Key(h, f, keep));
          }
        }

        if (msl_requests_seen_.insert(key).second)
        {
          std::ofstream o(file, std::ios::app);
          o << std::format("{:016x} {:x} {:016x}\n", hash, flags, request.keep_outputs);
        }
      }

      if (msl_pack_.empty() || !msl_pack_.Get(key, code.size, out.entry, out.source))
        return false;

      out.inputs = request.vertex ? ~0ull : MslStageInputs(out.source);
      return true;
    }

    MTL::Function *Dev::Function(const ShaderCode &code, const MslRequest &request, std::string *error, uint64_t *inputs)
    {
      const uint64_t key = Hash(code.data, code.size, (request.vertex ? 1 : 0) | (request.color ? 2 : 0) | (request.depth ? 4 : 0) | (uint32_t(request.math) << 3)) ^
                           (request.keep_outputs != ~0ull ? (request.keep_outputs + 1) * 0xD6E8FEB86659FD93ull : 0);

      if (inputs)
        *inputs = ~0ull;
      const uint64_t fkey = key ^ (uint64_t(code.spec) * 0x9E3779B97F4A7C15ull) ^ 0x51;
      MTL::Library *library = nullptr;

      {
        std::lock_guard lock(shaders_mutex_);

        if (auto it = functions_.find(fkey); it != functions_.end())
        {
          if (inputs)
          {
            if (auto in = library_inputs_.find(key); in != library_inputs_.end())
              *inputs = in->second;
          }

          return it->second;
        }

        if (inputs)
        {
          if (auto in = library_inputs_.find(key); in != library_inputs_.end())
            *inputs = in->second;
        }

        if (auto it = libraries_.find(key); it != libraries_.end())
        {
          if (!it->second)
          {
            *error = "the shader failed to convert or compile earlier";
            return nullptr;
          }

          library = it->second;
        }
      }

      Pool pool;

      if (!library)
      {
        // Convert SPIR-V to MSL and compile outside lock.
        const auto t0 = std::chrono::steady_clock::now();
        MslResult packed;
        const bool from_pack = MslFromPack(code, request, packed);
        const MslResult msl = from_pack ? std::move(packed) : SpirvToMsl(code.data, code.size, request);
        const auto t1 = std::chrono::steady_clock::now();

        if (msl.source.empty())
        {
          *error = "SPIR-V to MSL: " + msl.error;
          std::lock_guard lock(shaders_mutex_);
          libraries_.emplace(key, nullptr);
          return nullptr;
        }

        if (!request.vertex)
        {
          if (inputs)
            *inputs = msl.inputs;

          std::lock_guard lock(shaders_mutex_);
          library_inputs_[key] = msl.inputs;
        }

        MTL::CompileOptions *options = MTL::CompileOptions::alloc()->init();
        options->setLanguageVersion(MTL::LanguageVersion3_0);
        // Fast math for blits; relaxed for game shaders (preserve Inf/NaN for D3D9 multiply and checks). Precise mode is IEEE-safe.
        options->setMathMode(request.math == 2 ? MTL::MathModeFast : request.math == 1 ? MTL::MathModeRelaxed
                                                                                       : MTL::MathModeSafe);
        options->setMathFloatingPointFunctions(request.math ? MTL::MathFloatingPointFunctionsFast : MTL::MathFloatingPointFunctionsPrecise);
        // Use constant address space for game constants (ConstantSpace).
        const std::string spaced = sst::cvars::metal_constant_space.Get() ? ConstantSpace(msl.source, sst::cvars::metal_constant_dynamic.Get()) : std::string();
        const bool use_spaced = !spaced.empty() && spaced != msl.source;
        NS::String *source = Str(use_spaced ? spaced : msl.source);

        // Replace non-ASCII bytes to avoid invalid UTF-8 and nil shader source.
        if (!source)
        {
          std::string clean = use_spaced ? spaced : msl.source;

          for (char &ch : clean)
          {
            if (static_cast<unsigned char>(ch) >= 0x80 || ch == 0)
              ch = '_';
          }

          if (WarnOnce(0x5EC0DE00ull ^ key))
            REXLOG_WARN("[sst-native] Metal: the Metal source of {} shader {:016X} isn't valid UTF-8; non-ASCII bytes replaced", request.vertex ? "vertex" : "pixel", key);

          source = Str(clean);
        }

        if (!source)
        {
          options->release();
          *error = "the Metal source couldn't be made into a string";
          std::lock_guard lock(shaders_mutex_);
          libraries_.emplace(key, nullptr);
          return nullptr;
        }

        NS::Error *err = nullptr;
        MTL::Library *lib = nullptr;

        // Compiler exceptions (e.g. bad_alloc) trigger safe-math retry.
        CompileStage stage;
        stage.what = request.vertex ? "vertex shader" : "pixel shader";
        stage.code[0] = code;
        stage.request[0] = request;
        stage.ids[0] = Hash(code.data, code.size, 0x5AFE);
        stage.math = request.math;
        stage.msl_kb = uint32_t(msl.source.size() >> 10);

        {
          std::lock_guard lock(compile_mutex_);
          msl_kb_[stage.ids[0]] = stage.msl_kb;
        }

        try
        {
          CompileScope scope(*this, stage);
          lib = device_->newLibrary(source, options, &err);

          // Retry original source if rewrite fails; log the error once.
          if (!lib && use_spaced)
          {
            if (WarnOnce(0xC0457A9Eull))
              REXLOG_WARN("[sst-native] Metal: a {} shader didn't compile with its constants in the constant address space (compiled as before): {}", request.vertex ? "vertex" : "pixel", ErrorText(err));

            constant_space_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            source->release();
            source = Str(msl.source);
            err = nullptr;

            if (source)
              lib = device_->newLibrary(source, options, &err);
          }
          else if (lib && use_spaced)
          {
            constant_space_libraries_.fetch_add(1, std::memory_order_relaxed);
          }
        }
        catch (const std::exception &e)
        {
          t_compiler_threw = true;
          REXLOG_WARN("[sst-native] Metal: the shader compiler threw ({}) compiling a {} shader", e.what(), request.vertex ? "vertex" : "pixel");
        }
        catch (...)
        {
          t_compiler_threw = true;
          REXLOG_WARN("[sst-native] Metal: the shader compiler threw ({}) compiling a {} shader", sst::debug::CurrentExceptionText(), request.vertex ? "vertex" : "pixel");
        }

        if (source)
          source->release();

        options->release();
        const auto t2 = std::chrono::steady_clock::now();

        {
          std::lock_guard lock(stats_mutex_);

          if (from_pack)
          {
            ++st_msl_packed_;
          }
          else
          {
            ++st_converted_;
            st_convert_ms_ += std::chrono::duration<double, std::milli>(t1 - t0).count();
          }

          ++st_compiled_;
          st_compile_ms_ += std::chrono::duration<double, std::milli>(t2 - t1).count();
        }

        if (!lib)
        {
          *error = "MSL compile: " + ErrorText(err);

          {
            std::lock_guard lock(stats_mutex_);
            ++st_failed_;
          }

          // Dump failed shader source for bug reports.
          if (sst::cvars::metal_dump_failed_shaders.Get())
          {
            std::error_code ec;
            const std::filesystem::path dir = sst::paths::DataDir() / "cache" / "metal_failed";
            std::filesystem::create_directories(dir, ec);
            std::ofstream f(dir / std::format("{:016X}.metal", key));
            f << "// " << *error << "\n"
              << msl.source;
          }

          std::lock_guard lock(shaders_mutex_);
          libraries_.emplace(key, nullptr);
          return nullptr;
        }

        std::lock_guard lock(shaders_mutex_);
        auto [it, fresh] = libraries_.emplace(key, lib);

        if (!fresh)
        {
          lib->release(); // Another thread compiled it first.
          library = it->second;
        }
        else
        {
          library = lib;
        }

        if (!library)
        {
          *error = "the shader failed to convert or compile";
          return nullptr;
        }
      }

      // Function constant 0 (g_SpecConstants) matches Vulkan specialization.
      MTL::FunctionConstantValues *values = MTL::FunctionConstantValues::alloc()->init();
      const uint32_t spec = code.spec;
      values->setConstantValue(&spec, MTL::DataTypeUInt, NS::UInteger(0));
      NS::String *entry = Str("main0");
      NS::Error *err = nullptr;
      MTL::Function *fn = library->newFunction(entry, values, &err);
      entry->release();
      values->release();

      if (!fn)
      {
        *error = "function: " + ErrorText(err);
        return nullptr;
      }

      std::lock_guard lock(shaders_mutex_);
      auto [it, fresh] = functions_.emplace(fkey, fn);

      if (!fresh)
      {
        fn->release();
        return it->second;
      }

      return fn;
    }

    MTL::DepthStencilState *Dev::DepthState(const D3D12_DEPTH_STENCIL_DESC &d, bool has_depth, bool has_stencil)
    {
      const bool depth_on = has_depth && d.DepthEnable;
      const bool stencil_on = has_stencil && d.StencilEnable;
      uint64_t key = (depth_on ? 1 : 0) | (depth_on && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL ? 2 : 0) | (uint64_t(depth_on ? d.DepthFunc : 0) << 2);

      if (stencil_on)
      {
        key |= 1ull << 8;
        key = Hash(&d.FrontFace, sizeof(d.FrontFace), key);
        key = Hash(&d.BackFace, sizeof(d.BackFace), key);
        key ^= (uint64_t(d.StencilReadMask) << 40) | (uint64_t(d.StencilWriteMask) << 48);
      }

      std::lock_guard lock(states_mutex_);

      if (auto it = depth_states_.find(key); it != depth_states_.end())
        return it->second;

      Pool pool;
      MTL::DepthStencilDescriptor *dd = MTL::DepthStencilDescriptor::alloc()->init();
      dd->setDepthCompareFunction(depth_on ? Compare(d.DepthFunc) : MTL::CompareFunctionAlways);
      dd->setDepthWriteEnabled(depth_on && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL);

      if (stencil_on)
      {
        auto make = [&](const D3D12_DEPTH_STENCILOP_DESC &o)
        {
          MTL::StencilDescriptor *s = MTL::StencilDescriptor::alloc()->init();
          s->setStencilFailureOperation(StencilOp(o.StencilFailOp));
          s->setDepthFailureOperation(StencilOp(o.StencilDepthFailOp));
          s->setDepthStencilPassOperation(StencilOp(o.StencilPassOp));
          s->setStencilCompareFunction(Compare(o.StencilFunc));
          s->setReadMask(d.StencilReadMask);
          s->setWriteMask(d.StencilWriteMask);
          return s;
        };

        MTL::StencilDescriptor *front = make(d.FrontFace), *back = make(d.BackFace);
        dd->setFrontFaceStencil(front);
        dd->setBackFaceStencil(back);
        front->release();
        back->release();
      }

      MTL::DepthStencilState *s = device_->newDepthStencilState(dd);
      dd->release();
      depth_states_.emplace(key, s);
      return s;
    }

    PipelineRef Dev::CreatePipeline(const PipelineDesc &desc, int32_t *error)
    {
      auto fail = [&](int32_t code) -> PipelineRef
      {
        if (error)
          *error = code;

        return nullptr;
      };

      if (!desc.vs)
        return fail(-1);

      const auto t0 = std::chrono::steady_clock::now();
      const bool color = desc.rtv != DXGI_FORMAT_UNKNOWN;
      const FormatInfo color_fmt = color ? Format(desc.rtv) : FormatInfo{};
      const FormatInfo depth_fmt = desc.dsv != DXGI_FORMAT_UNKNOWN ? Format(desc.dsv) : FormatInfo{};
      const bool has_depth = depth_fmt.depth;
      const D3D12_RENDER_TARGET_BLEND_DESC &b = desc.blend.RenderTarget[0];

      // Render state excludes depth/stencil/raster encoder state.
      uint64_t key = Hash(desc.vs.data, desc.vs.size, desc.vs.spec);

      if (desc.ps)
        key = Hash(desc.ps.data, desc.ps.size, key ^ (uint64_t(desc.ps.spec) << 32) ^ 0x5053);

      for (const InputElement &e : desc.inputs)
      {
        const uint32_t v[6] = {uint32_t(e.d3d.Format), e.d3d.InputSlot, e.d3d.AlignedByteOffset, uint32_t(e.d3d.InputSlotClass), e.location, e.d3d.InstanceDataStepRate};
        key = Hash(v, sizeof(v), key);
      }

      {
        const uint32_t v[16] = {uint32_t(color_fmt.mtl), uint32_t(depth_fmt.mtl), desc.samples, uint32_t(desc.topology), uint32_t(desc.blend.AlphaToCoverageEnable), uint32_t(b.BlendEnable), uint32_t(b.SrcBlend),
                                uint32_t(b.DestBlend), uint32_t(b.BlendOp), uint32_t(b.SrcBlendAlpha), uint32_t(b.DestBlendAlpha), uint32_t(b.BlendOpAlpha), uint32_t(b.RenderTargetWriteMask), 0, 0, 0};
        key = Hash(v, sizeof(v), key);
      }

      std::shared_ptr<RenderState> render;

      {
        std::lock_guard lock(states_mutex_);

        if (auto it = render_states_.find(key); it != render_states_.end())
          render = it->second.lock();
      }

      std::string why;

      if (!render)
      {
        uint8_t math = desc.layout == Layout::kBlit ? (sst::cvars::metal_fast_math_blits.Get() ? 2 : 0) : (sst::cvars::metal_game_math.Get() == "precise" ? 0 : 1);

        // Mark active compiles; shaders implicated in crashes use IEEE-safe math on restart (metal_safe_math.txt).
        const uint64_t vs_id = Hash(desc.vs.data, desc.vs.size, 0x5AFE), ps_id = desc.ps ? Hash(desc.ps.data, desc.ps.size, 0x5AFE) : 0;

        if (math == 1 && (SafeMath(vs_id) || (ps_id && SafeMath(ps_id))))
          math = 0;

        t_compiler_threw = false;

        CompileMarker marker(cache_dir_, vs_id, ps_id, math);
        MslRequest vr;
        vr.vertex = true;
        vr.math = math;

        // Trim game vertex outputs to fragment inputs; convert pixel shader first.
        const bool trim = desc.layout != Layout::kBlit && sst::cvars::metal_trim_varyings.Get() && !t_no_trim;

        if (trim)
        {
          uint64_t ps_inputs = 0;

          if (desc.ps)
          {
            MslRequest pre;
            pre.color = color;
            pre.depth = has_depth;
            pre.math = math;
            std::string ignored;

            if (!Function(desc.ps, pre, &ignored, &ps_inputs))
              ps_inputs = ~0ull; // Retry below to report the error.
          }

          vr.keep_outputs = ps_inputs;
        }

        MTL::Function *vs = Function(desc.vs, vr, &why);

        if (!vs)
        {
          REXLOG_ERROR("[sst-native] Metal: vertex shader ({} bytes): {}", desc.vs.size, why);

          if (t_compiler_threw && math == 1)
          {
            t_compiler_threw = false;
            AddSafeMath(vs_id, ps_id);
            REXLOG_WARN("[sst-native] Metal: shaders {:x} / {:x} compiled again with the IEEE-safe math", vs_id, ps_id);
            return CreatePipeline(desc, error);
          }

          return fail(-2);
        }

        MTL::Function *ps = nullptr;
        MslRequest pr;

        if (desc.ps)
        {
          pr.color = color;
          pr.depth = has_depth;
          pr.math = math;
          ps = Function(desc.ps, pr, &why);

          if (!ps)
          {
            REXLOG_ERROR("[sst-native] Metal: pixel shader ({} bytes, variant {:X}): {}", desc.ps.size, desc.ps.spec, why);

            if (t_compiler_threw && math == 1)
            {
              t_compiler_threw = false;
              AddSafeMath(vs_id, ps_id);
              REXLOG_WARN("[sst-native] Metal: shaders {:x} / {:x} compiled again with the IEEE-safe math", vs_id, ps_id);
              return CreatePipeline(desc, error);
            }

            return fail(-3);
          }
        }

        Pool pool;
        MTL::RenderPipelineDescriptor *rd = MTL::RenderPipelineDescriptor::alloc()->init();
        rd->setVertexFunction(vs);
        rd->setFragmentFunction(ps);

        // Map D3D12 vertex slots to Metal buffers 8-23; bind strides with buffers.
        if (!desc.inputs.empty())
        {
          MTL::VertexDescriptor *vd = MTL::VertexDescriptor::alloc()->init();
          std::unordered_map<uint32_t, uint32_t> next_offset; // D3D12_APPEND_ALIGNED_ELEMENT

          for (const InputElement &e : desc.inputs)
          {
            const uint32_t slot = std::min(e.d3d.InputSlot, kVertexBufferSlots - 1);
            const MTL::VertexFormat vf = VertexFormat(e.d3d.Format);
            uint32_t &next = next_offset[slot];
            const uint32_t offset = e.d3d.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? next : e.d3d.AlignedByteOffset;
            next = offset + VertexFormatBytes(e.d3d.Format);

            if (vf == MTL::VertexFormatInvalid)
            {
              if (WarnOnce(0xF0F0000000000000ull ^ uint32_t(e.d3d.Format)))
                REXLOG_WARN("[sst-native] Metal: no vertex format for DXGI {}", uint32_t(e.d3d.Format));

              continue;
            }

            MTL::VertexAttributeDescriptor *a = vd->attributes()->object(e.location);
            a->setFormat(vf);
            a->setOffset(offset);
            a->setBufferIndex(kVertexBufferBase + slot);
            MTL::VertexBufferLayoutDescriptor *l = vd->layouts()->object(kVertexBufferBase + slot);
            l->setStride(MTL::BufferLayoutStrideDynamic);
            l->setStepFunction(e.d3d.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA ? MTL::VertexStepFunctionPerInstance : MTL::VertexStepFunctionPerVertex);
            l->setStepRate(1);
          }

          rd->setVertexDescriptor(vd);
          vd->release();
        }

        if (color)
        {
          MTL::RenderPipelineColorAttachmentDescriptor *c = rd->colorAttachments()->object(0);
          c->setPixelFormat(color_fmt.mtl);
          c->setBlendingEnabled(b.BlendEnable);
          c->setSourceRGBBlendFactor(BlendFactor(b.SrcBlend));
          c->setDestinationRGBBlendFactor(BlendFactor(b.DestBlend));
          c->setRgbBlendOperation(BlendOp(b.BlendOp));
          c->setSourceAlphaBlendFactor(BlendFactor(b.SrcBlendAlpha));
          c->setDestinationAlphaBlendFactor(BlendFactor(b.DestBlendAlpha));
          c->setAlphaBlendOperation(BlendOp(b.BlendOpAlpha));
          const uint32_t m = b.RenderTargetWriteMask;
          MTL::ColorWriteMask wm = MTL::ColorWriteMaskNone;

          if (m & 1)
            wm |= MTL::ColorWriteMaskRed;

          if (m & 2)
            wm |= MTL::ColorWriteMaskGreen;

          if (m & 4)
            wm |= MTL::ColorWriteMaskBlue;

          if (m & 8)
            wm |= MTL::ColorWriteMaskAlpha;

          c->setWriteMask(wm);
        }

        if (has_depth)
        {
          rd->setDepthAttachmentPixelFormat(depth_fmt.mtl);

          if (depth_fmt.stencil)
            rd->setStencilAttachmentPixelFormat(depth_fmt.mtl);
        }

        rd->setRasterSampleCount(std::max(desc.samples, 1u));
        rd->setAlphaToCoverageEnabled(desc.blend.AlphaToCoverageEnable);
        rd->setInputPrimitiveTopology(desc.topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT ? MTL::PrimitiveTopologyClassPoint : desc.topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ? MTL::PrimitiveTopologyClassLine
                                                                                                                                                                                    : MTL::PrimitiveTopologyClassTriangle);
        NS::Error *err = nullptr;
        MTL::RenderPipelineState *state = nullptr;

        {
          // Reuse cached pipelines and archive newly compiled ones.
          std::shared_lock alock(archive_mutex_);

          if (archives_array_)
            rd->setBinaryArchives(archives_array_);

          CompileStage stage;
          stage.what = "pipeline";
          stage.code[0] = desc.vs;
          stage.request[0] = vr;
          stage.ids[0] = vs_id;
          stage.code[1] = desc.ps;
          stage.request[1] = pr;
          stage.ids[1] = ps_id;
          stage.math = math;

          {
            std::lock_guard lock(compile_mutex_);
            const auto vk = msl_kb_.find(vs_id), pk = desc.ps ? msl_kb_.find(ps_id) : msl_kb_.end();
            stage.msl_kb = (vk != msl_kb_.end() ? vk->second : 0) + (pk != msl_kb_.end() ? pk->second : 0);
          }

          const auto c0 = std::chrono::steady_clock::now();
          try
          {
            CompileScope scope(*this, stage);
            state = device_->newRenderPipelineState(rd, &err);
          }
          catch (const std::exception &e)
          {
            t_compiler_threw = true;
            REXLOG_WARN("[sst-native] Metal: the shader compiler threw ({}) making a render pipeline", e.what());
          }
          catch (...)
          {
            t_compiler_threw = true;
            REXLOG_WARN("[sst-native] Metal: the shader compiler threw ({}) making a render pipeline", sst::debug::CurrentExceptionText());
          }

          const double compile_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c0).count();
          alock.unlock();

          // Under 3 ms indicates a cache hit; skip archive insertion.
          if (state && archive_ && compile_ms >= 3.0)
          {
            std::unique_lock xlock(archive_mutex_);
            NS::Error *aerr = nullptr;

            // Test pipelines in separate archives to avoid poisoning later saves.
            if (sst::cvars::metal_archive_check.Get() && !ArchiveAccepts(rd))
            {
              ++archive_refused_;
            }
            else if (archive_->addRenderPipelineFunctions(rd, &aerr))
            {
              archive_dirty_ = true;
              ++archive_added_;
              archive_descs_.push_back(static_cast<MTL::RenderPipelineDescriptor *>(rd->copy()));
            }
            else if (WarnOnce(0xA4C41BE0))
            {
              REXLOG_WARN("[sst-native] Metal: a pipeline couldn't be added to the pipeline archive: {}", ErrorText(aerr));
            }
          }
          else if (state && archive_)
          {
            ++archive_hits_;
          }
        }

        rd->release();

        // Retry failed trimmed pipeline with all vertex outputs.
        if (!state && !t_compiler_threw && vr.keep_outputs != ~0ull)
        {
          if (WarnOnce(0x7F1A00000ull ^ vs_id ^ (ps_id << 1)))
            REXLOG_WARN("[sst-native] Metal: shaders {:x} / {:x} didn't make a pipeline with the vertex shader's unread outputs left out ({}); made with them all", vs_id, ps_id, ErrorText(err));

          untrimmed_retries_.fetch_add(1, std::memory_order_relaxed);
          t_no_trim = true;
          PipelineRef r = CreatePipeline(desc, error);
          t_no_trim = false;
          return r;
        }

        if (state && vr.keep_outputs != ~0ull)
          trimmed_pipelines_.fetch_add(1, std::memory_order_relaxed);

        // Persist safe math after relaxed-math exceptions and retry pipeline.
        if (!state && t_compiler_threw && math == 1)
        {
          t_compiler_threw = false;
          AddSafeMath(vs_id, ps_id);
          REXLOG_WARN("[sst-native] Metal: shaders {:x} / {:x} compiled again with the IEEE-safe math", vs_id, ps_id);
          return CreatePipeline(desc, error);
        }

        if (!state)
        {
          REXLOG_ERROR("[sst-native] Metal: render pipeline ({} inputs, colour {}, depth {}, {} samples): {}", desc.inputs.size(), uint32_t(color_fmt.mtl), uint32_t(depth_fmt.mtl), desc.samples,
                       ErrorText(err));

          std::lock_guard lock(stats_mutex_);
          ++st_failed_;
          return fail(-4);
        }

        render = std::make_shared<RenderState>(state);
        std::lock_guard lock(states_mutex_);
        render_states_[key] = render;

        if (render_states_.size() > 512 && (pipelines_total_ & 63) == 0)
          std::erase_if(render_states_, [](const auto &e)
                        { return e.second.expired(); });

        ++pipelines_total_;
        std::lock_guard slock(stats_mutex_);
        ++st_pipelines_;
        st_pipeline_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      }
      else
      {
        std::lock_guard lock(stats_mutex_);
        ++st_shared_;
        ++shared_total_;
      }

      auto p = std::make_shared<MetalPipeline>();
      p->dev = this;
      p->alive = alive;
      p->render = std::move(render);
      p->depth = DepthState(desc.depth, has_depth, depth_fmt.stencil);
      const D3D12_RASTERIZER_DESC &r = desc.raster;
      p->cull = r.CullMode == D3D12_CULL_MODE_FRONT ? MTL::CullModeFront : r.CullMode == D3D12_CULL_MODE_BACK ? MTL::CullModeBack
                                                                                                              : MTL::CullModeNone;
      p->winding = r.FrontCounterClockwise ? MTL::WindingCounterClockwise : MTL::WindingClockwise; // Double Y flip preserves D3D12 screen-space winding.
      p->clip = r.DepthClipEnable ? MTL::DepthClipModeClip : MTL::DepthClipModeClamp;
      p->fill = r.FillMode == D3D12_FILL_MODE_WIREFRAME ? MTL::TriangleFillModeLines : MTL::TriangleFillModeFill;
      p->bias = float(r.DepthBias);
      p->bias_slope = r.SlopeScaledDepthBias;
      p->bias_clamp = r.DepthBiasClamp;
      p->strip_cut = desc.strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
      p->vertex_input = !desc.inputs.empty();

      if (!p->depth)
        return fail(-5);

      if (error)
        *error = 0;

      return p;
    }

    MTL::RenderPipelineState *Dev::ClearPipeline(MTL::PixelFormat color, MTL::PixelFormat depth, bool stencil, uint32_t samples, bool write_color)
    {
      const uint64_t key = uint64_t(color) | (uint64_t(depth) << 16) | (uint64_t(stencil) << 32) | (uint64_t(samples) << 33) | (uint64_t(write_color) << 40);
      std::lock_guard lock(clear_mutex_);

      if (auto it = clear_pipelines_.find(key); it != clear_pipelines_.end())
        return it->second;

      Pool pool;

      if (!clear_library_)
      {
        static const char kSource[] = R"(#include <metal_stdlib>
using namespace metal;
struct ClearParams { float4 color; float z; float3 pad; };
struct ClearOut { float4 position [[position]]; };
vertex ClearOut clear_vs(uint id [[vertex_id]], constant ClearParams &p [[buffer(0)]])
{
  float2 uv = float2(float((id << 1) & 2), float(id & 2));
  ClearOut o;
  o.position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), p.z, 1.0);
  return o;
}
fragment float4 clear_ps(ClearOut in [[stage_in]], constant ClearParams &p [[buffer(0)]]) { return p.color; }
)";
        NS::String *source = Str(kSource);
        NS::Error *err = nullptr;
        clear_library_ = device_->newLibrary(source, nullptr, &err);
        source->release();

        if (!clear_library_)
        {
          REXLOG_ERROR("[sst-native] Metal: clear shaders: {}", ErrorText(err));
          clear_pipelines_.emplace(key, nullptr);
          return nullptr;
        }
      }

      NS::String *vn = Str("clear_vs"), *fn = Str("clear_ps");
      MTL::Function *vs = clear_library_->newFunction(vn);
      MTL::Function *ps = clear_library_->newFunction(fn);
      vn->release();
      fn->release();
      MTL::RenderPipelineDescriptor *rd = MTL::RenderPipelineDescriptor::alloc()->init();
      rd->setVertexFunction(vs);
      rd->setFragmentFunction(ps);

      if (color != MTL::PixelFormatInvalid)
      {
        rd->colorAttachments()->object(0)->setPixelFormat(color);
        rd->colorAttachments()->object(0)->setWriteMask(write_color ? MTL::ColorWriteMaskAll : MTL::ColorWriteMaskNone);
      }

      if (depth != MTL::PixelFormatInvalid)
      {
        rd->setDepthAttachmentPixelFormat(depth);

        if (stencil)
          rd->setStencilAttachmentPixelFormat(depth);
      }

      rd->setRasterSampleCount(std::max(samples, 1u));
      NS::Error *err = nullptr;
      MTL::RenderPipelineState *s = device_->newRenderPipelineState(rd, &err);
      rd->release();

      if (vs)
        vs->release();

      if (ps)
        ps->release();

      if (!s)
        REXLOG_ERROR("[sst-native] Metal: clear pipeline: {}", ErrorText(err));

      clear_pipelines_.emplace(key, s);
      return s;
    }

    MTL::DepthStencilState *Dev::ClearDepthState(bool depth, bool stencil)
    {
      const uint32_t i = (depth ? 1 : 0) | (stencil ? 2 : 0);
      std::lock_guard lock(clear_mutex_);

      if (clear_depth_[i])
        return clear_depth_[i];

      Pool pool;
      MTL::DepthStencilDescriptor *dd = MTL::DepthStencilDescriptor::alloc()->init();
      dd->setDepthCompareFunction(MTL::CompareFunctionAlways);
      dd->setDepthWriteEnabled(depth);

      if (stencil)
      {
        MTL::StencilDescriptor *s = MTL::StencilDescriptor::alloc()->init();
        s->setStencilCompareFunction(MTL::CompareFunctionAlways);
        s->setDepthStencilPassOperation(MTL::StencilOperationReplace);
        s->setStencilFailureOperation(MTL::StencilOperationReplace);
        s->setDepthFailureOperation(MTL::StencilOperationReplace);
        s->setReadMask(0xFF);
        s->setWriteMask(0xFF);
        dd->setFrontFaceStencil(s);
        dd->setBackFaceStencil(s);
        s->release();
      }

      clear_depth_[i] = device_->newDepthStencilState(dd);
      dd->release();
      return clear_depth_[i];
    }

    // Metal has its own shader cache; optional pipeline file is a binary archive.
    class MetalPipelineCache final : public PipelineCache
    {
    public:
      explicit MetalPipelineCache(Dev &dev) : dev_(dev) {}
      PipelineRef Load(const std::wstring &, const PipelineDesc &) override { return nullptr; }

      PipelineRef Create(const std::wstring &, const PipelineDesc &desc, int32_t *error) override
      {
        return dev_.CreatePipeline(desc, error);
      }

      size_t Save() override { return dev_.SaveArchive(); }
      bool Dirty() const override { return dev_.ArchiveDirty(); }
      size_t FileBytes() const override { return dev_.ArchiveBytes(); }

    private:
      Dev &dev_;
    };

    void Dev::RebuildArchiveArray()
    {
      // Requires exclusive lock
      std::vector<NS::Object *> all;

      for (MTL::BinaryArchive *a : base_archives_)
        all.push_back(a);

      if (archive_)
        all.push_back(archive_);

      if (archives_array_)
        archives_array_->release();

      archives_array_ = all.empty() ? nullptr : NS::Array::array(all.data(), NS::UInteger(all.size()))->retain();
    }

    std::unique_ptr<PipelineCache> Dev::OpenPipelineCache(const std::filesystem::path &path)
    {
      // Add shaders active during the last crash to metal_safe_math.txt.
      {
        cache_dir_ = path.parent_path();
        std::error_code mec;
        std::filesystem::create_directories(cache_dir_, mec);

        if (!watcher_.joinable())
          watcher_ = std::thread([this]
                                 { WatchCompiles(); });
        std::vector<std::string> found, died;

        for (const auto &entry : std::filesystem::directory_iterator(cache_dir_, mec))
        {
          if (entry.path().filename().string().rfind("metal_compiling_", 0) != 0)
            continue;

          std::ifstream f(entry.path());
          std::string vs, ps, math;

          if (f >> vs >> ps >> math)
          {
            const char *mode = math == "0" ? "IEEE-safe" : math == "1" ? "relaxed"
                                                                       : "fast";
            died.push_back(std::format("{} / {} ({} math)", vs, ps, mode));

            // Switch relaxed shaders to safe math; log others unchanged.
            if (math == "1")
            {
              found.push_back(vs);

              if (ps != "0")
                found.push_back(ps);
            }
          }

          f.close();
          std::filesystem::remove(entry.path(), mec);
        }

        if (!found.empty())
        {
          std::ofstream out(cache_dir_ / "metal_safe_math.txt", std::ios::app);

          for (const std::string &h : found)
            out << h << '\n';

          std::string list;

          for (const std::string &h : found)
            list += (list.empty() ? "" : ", ") + h;

          REXLOG_WARN("[sst-native] Metal: shaders {} compiled with the IEEE-safe math from now on (the app died compiling them with relaxed math)", list);
        }

        for (const std::string &d : died)
          REXLOG_WARN("[sst-native] Metal: the app died last time while Apple's compiler was compiling shaders {} (sources of compiles that ran long: cache/metal_slow)", d);

        std::ifstream in(cache_dir_ / "metal_safe_math.txt");
        std::string h;

        while (in >> h)
          safe_math_.insert(std::strtoull(h.c_str(), nullptr, 16));

        if (!safe_math_.empty())
          REXLOG_INFO("[sst-native] Metal: {} shaders compiled with the IEEE-safe math (metal_safe_math.txt: the compiler died on them before)", safe_math_.size());
      }

      // Keep previous archives read-only; save new pipelines separately (newest 32 files / 96 MB).
      const std::filesystem::path dir = path.parent_path();
      const std::string prefix = path.stem().string() + "_metal";
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);

      // Archive off by default due to Metal save crashes; delete files when disabled.
      if (!sst::cvars::metal_pipeline_archive.Get())
      {
        size_t removed = 0, kb = 0;

        // Both shader quality archive variants
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
        {
          const std::string name = entry.path().filename().string();

          if (name.rfind("pipelines_metal", 0) == 0 || name.rfind("pipelines_fast_metal", 0) == 0)
          {
            kb += size_t(entry.file_size(ec) >> 10);
            removed += std::filesystem::remove(entry.path(), ec) ? 1 : 0;
          }
        }

        REXLOG_INFO("[sst-native] Metal: pipeline archives off (Metal's own shader cache keeps pipelines between launches){}", removed ? std::format("; {} old archive files deleted ({} KB)", removed, kb) : std::string());
        return std::make_unique<MetalPipelineCache>(*this);
      }
      std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;

      for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
      {
        const std::string name = entry.path().filename().string();

        if (name.rfind(prefix, 0) == 0 && entry.path().extension() == ".bin")
          files.push_back({entry.last_write_time(ec), entry.path()});
        else if (name.rfind(prefix, 0) == 0 && (name.ends_with(".tmp") || name.ends_with(".probe")))
          std::filesystem::remove(entry.path(), ec);
      }

      std::sort(files.begin(), files.end(), [](const auto &x, const auto &y)
                { return x.first > y.first; });

      size_t kb = 0;
      std::unique_lock lock(archive_mutex_);

      for (size_t i = 0; i < files.size(); ++i)
      {
        MTL::BinaryArchive *a = i < 32 && kb < 96 * 1024 ? OpenArchive(&files[i].second) : nullptr;

        if (!a)
        {
          std::filesystem::remove(files[i].second, ec); // Remove older or unreadable archives.
          continue;
        }

        base_archives_.push_back(a);
        kb += size_t(std::filesystem::file_size(files[i].second, ec) >> 10);
      }

      const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      archive_path_.clear();
      archive_prefix_ = prefix;
      archive_save_path_ = dir / std::format("{}_s{}.bin", prefix, now);
      archive_ = OpenArchive(nullptr);
      RebuildArchiveArray();
      archive_bytes_ = 0;
      REXLOG_INFO("[sst-native] Metal: pipeline archives: {} from earlier sessions read ({} KB); this session's new pipelines go to {}{}", base_archives_.size(), kb,
                  archive_save_path_.filename().string(), archive_ ? "" : " - unavailable");
      return std::make_unique<MetalPipelineCache>(*this);
    }

    MTL::BinaryArchive *Dev::OpenArchive(const std::filesystem::path *file)
    {
      Pool pool;
      MTL::BinaryArchiveDescriptor *d = MTL::BinaryArchiveDescriptor::alloc()->init();

      if (file)
      {
        NS::String *ps = Str(file->string());
        d->setUrl(NS::URL::fileURLWithPath(ps));
        ps->release();
      }

      NS::Error *err = nullptr;
      MTL::BinaryArchive *a = device_->newBinaryArchive(d, &err);
      d->release();
      return a;
    }

    bool Dev::ArchiveAccepts(MTL::RenderPipelineDescriptor *rd)
    {
      Pool pool;
      MTL::BinaryArchive *probe = OpenArchive(nullptr);

      if (!probe)
        return false;

      NS::Error *err = nullptr;
      bool ok = probe->addRenderPipelineFunctions(rd, &err);

      if (ok)
      {
        const std::filesystem::path tmp = archive_save_path_.string() + ".probe";
        NS::String *ps = Str(tmp.string());
        ok = probe->serializeToURL(NS::URL::fileURLWithPath(ps), &err);
        ps->release();
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
      }

      probe->release();

      if (!ok)
      {
        static std::atomic<uint32_t> logged{0};

        if (logged.fetch_add(1) < 8)
        {
          MTL::Function *vs = rd->vertexFunction(), *fs = rd->fragmentFunction();
          REXLOG_WARN("[sst-native] Metal: a pipeline left out of the pipeline archive (Metal can't write it out; compiled each session): vertex {}, fragment {}, colour {}, depth {}, raster {}: {}",
                      vs && vs->name() ? vs->name()->utf8String() : "-", fs && fs->name() ? fs->name()->utf8String() : "none", int(rd->colorAttachments()->object(0)->pixelFormat()),
                      int(rd->depthAttachmentPixelFormat()), rd->rasterizationEnabled() ? "on" : "off", ErrorText(err));
        }
      }

      return ok;
    }

    size_t Dev::SaveArchive()
    {
      std::unique_lock lock(archive_mutex_);

      if (!archive_ || !archive_dirty_)
        return 0;

      Pool pool;
      const std::filesystem::path tmp = archive_save_path_.string() + ".tmp";
      std::error_code ec;
      archive_dirty_ = false; // Do not retry failed save every period.

      // Rebuild archive without the pipeline named in save error; retry up to 4 times.
      for (int attempt = 0; attempt < 5; ++attempt)
      {
        NS::String *ps = Str(tmp.string());
        NS::Error *err = nullptr;
        const bool ok = archive_->serializeToURL(NS::URL::fileURLWithPath(ps), &err);
        ps->release();

        if (ok)
        {
          std::filesystem::rename(tmp, archive_save_path_, ec);
          archive_bytes_ = std::filesystem::file_size(archive_save_path_, ec);
          REXLOG_INFO("[sst-native] Metal: pipeline archive {} saved: {} KB ({} pipelines in it; this session {} added, {} taken from the archives or Metal's cache, {} left out){}",
                      archive_save_path_.filename().string(), archive_bytes_.load() >> 10, archive_descs_.size(), archive_added_.load(), archive_hits_.load(), archive_refused_.load(),
                      attempt ? std::format(" after {} rebuild(s)", attempt) : std::string());

          // Start a fresh archive after saving; saved archive becomes read-only.
          if (MTL::BinaryArchive *fresh = OpenArchive(nullptr))
          {
            base_archives_.push_back(archive_);
            archive_ = fresh;

            for (MTL::RenderPipelineDescriptor *d : archive_descs_)
              d->release();

            archive_descs_.clear();
            const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            archive_save_path_ = archive_save_path_.parent_path() / std::format("{}_s{}_{}.bin", archive_prefix_, now, ++archive_segments_);
            RebuildArchiveArray();
          }

          return archive_bytes_;
        }

        std::filesystem::remove(tmp, ec);
        const std::string text = ErrorText(err);
        REXLOG_WARN("[sst-native] Metal: the pipeline archive couldn't be written: {}", text);

        // Pipeline number is zero-based insertion index.
        size_t bad = SIZE_MAX;
        const size_t at = text.find("pipeline no. '");

        if (at != std::string::npos)
        {
          const char *digits = text.c_str() + at + 14;
          char *end = nullptr;
          const unsigned long n = std::strtoul(digits, &end, 10);

          if (end != digits)
            bad = size_t(n);
        }

        MTL::BinaryArchive *a = OpenArchive(nullptr);

        if (!a)
          break;

        if (bad < archive_descs_.size())
        {
          MTL::Function *vs = archive_descs_[bad]->vertexFunction(), *fs = archive_descs_[bad]->fragmentFunction();
          REXLOG_INFO("[sst-native] Metal: pipeline archive: left out pipeline {} of {} (vertex {}, fragment {}, colour {}, depth {}); making it again", bad, archive_descs_.size(),
                      vs && vs->name() ? vs->name()->utf8String() : "-", fs && fs->name() ? fs->name()->utf8String() : "none", int(archive_descs_[bad]->colorAttachments()->object(0)->pixelFormat()),
                      int(archive_descs_[bad]->depthAttachmentPixelFormat()));
          archive_descs_[bad]->release();
          archive_descs_.erase(archive_descs_.begin() + ptrdiff_t(bad));
          ++archive_refused_;
        }
        else
        {
          // No index reported; restart with empty archive.
          for (MTL::RenderPipelineDescriptor *d : archive_descs_)
            d->release();

          archive_descs_.clear();
        }

        std::vector<MTL::RenderPipelineDescriptor *> kept;

        for (MTL::RenderPipelineDescriptor *d : archive_descs_)
        {
          NS::Error *aerr = nullptr;

          if (a->addRenderPipelineFunctions(d, &aerr))
            kept.push_back(d);
          else
            d->release();
        }

        archive_descs_.swap(kept);
        archive_->release();
        archive_ = a;
        RebuildArchiveArray();

        if (archive_descs_.empty())
          break;
      }

      return 0;
    }

    TimestampPoolRef Dev::CreateTimestampPool(uint32_t count)
    {
      if (!counter_set_ || !count)
        return nullptr;

      return std::make_shared<MetalTimestampPool>(count);
    }

    std::unique_ptr<CommandList> Dev::CreateCommandList(uint32_t slots)
    {
      auto list = std::make_unique<MetalCommandList>(*this);
      return list->Create(slots) ? std::move(list) : nullptr;
    }

    void Dev::Completed(uint64_t value, double gpu_ms)
    {
      {
        std::lock_guard lock(stats_mutex_);

        if (gpu_ms > 0)
        {
          st_gpu_ms_ += gpu_ms;
          st_gpu_max_ = std::max(st_gpu_max_, gpu_ms);
          ++st_gpu_count_;
        }
      }

      if (!value)
        return;

      {
        std::lock_guard lock(fence_mutex_);
        uint64_t now = completed_.load(std::memory_order_relaxed);

        // Queue completes in order, but handlers can run late.
        while (value > now && !completed_.compare_exchange_weak(now, value, std::memory_order_acq_rel))
        {
        }
      }

      fence_cv_.notify_all();
    }

    uint64_t Dev::Submit(CommandList &list, CommandList *first)
    {
      Pool pool;
      const uint64_t value = submitted_.load(std::memory_order_relaxed) + 1;
      const auto t0 = std::chrono::steady_clock::now();

      // Apply pending residency changes before submission.
      {
        std::lock_guard lock(residency_mutex_);

        if (residency_dirty_)
        {
          residency_->commit();
          residency_dirty_ = false;
        }
      }

      MetalCommandList *lists[2] = {first ? static_cast<MetalCommandList *>(first) : nullptr, static_cast<MetalCommandList *>(&list)};
      bool committed = false;

      for (int i = 0; i < 2; ++i)
      {
        if (!lists[i])
          continue;

        std::shared_ptr<MetalCommandList::Finish> finish;
        MTL::CommandBuffer *cb = lists[i]->TakeCommandBuffer(&finish);

        if (!cb)
          continue;

        if (finish)
          finish->main = i == 1;

        cb->useResidencySet(residency_);
        const uint64_t fence = i == 1 ? value : 0;
        Dev *dev = this;

        cb->addCompletedHandler([dev, fence, finish](MTL::CommandBuffer *done)
                                {
          const double gpu_ms = (done->GPUEndTime() - done->GPUStartTime()) * 1000.0;

          if (done->status() == MTL::CommandBufferStatusError)
          {
            NS::AutoreleasePool *ap = NS::AutoreleasePool::alloc()->init();
            dev->Failed(ErrorText(done->error()));
            ap->release();
          }

          // Resolve timestamps into pools and copy to readback buffers before fence completion.
          if (finish)
          {
            finish->gpu_start = done->GPUStartTime();
            finish->gpu_end = done->GPUEndTime();

            if (finish->samples && finish->sample_count && (!finish->mappings.empty() || !finish->encoders.empty()))
            {
              NS::AutoreleasePool *ap = NS::AutoreleasePool::alloc()->init();
              NS::Data *data = finish->samples->resolveCounterRange(NS::Range::Make(0, finish->sample_count));
              const auto *ts = data ? static_cast<const MTL::CounterResultTimestamp *>(data->mutableBytes()) : nullptr;
              const size_t n = data ? data->length() / sizeof(MTL::CounterResultTimestamp) : 0;

              // Missing stage sample: use encoder's other end or nearest earlier sample.
              const auto valid = [&](uint32_t i)
              { return ts && i < n && ts[i].timestamp != MTL::CounterErrorValue && ts[i].timestamp != 0; };

              for (const auto &m : finish->mappings)
              {
                uint64_t v = 0;
                uint32_t i = m.sample;

                // Missing encoder start/end: use fragment start or end as fallback.
                if (i != UINT32_MAX && !valid(i))
                {
                  const uint32_t base = i - i % kSamplesPerEncoder;
                  const uint32_t tries[2] = {base + 2, i % kSamplesPerEncoder ? base : base + kSamplesPerEncoder - 1};

                  for (uint32_t t : tries)
                  {
                    if (valid(t))
                    {
                      i = t;
                      break;
                    }
                  }
                }

                for (uint32_t j = i; i != UINT32_MAX && !valid(i) && j > 0;)
                  i = --j;

                if (i != UINT32_MAX && valid(i))
                  v = ts[i].timestamp;

                std::lock_guard lock(m.pool->mutex);

                if (m.index < m.pool->count)
                  m.pool->values[m.index] = v;
              }

              if (ts && !finish->encoders.empty())
                dev->AddEncoderTimes(*finish, ts, std::min<size_t>(n, finish->sample_count));

              ap->release();
            }

            for (const auto &c : finish->copies)
            {
              {
                std::lock_guard lock(c.pool->mutex);
                std::memcpy(static_cast<uint8_t *>(c.dst->contents()) + c.offset, c.pool->values.data() + c.first, 8ull * c.count);
              }

              c.dst->release();
            }

            if (finish->samples)
              finish->samples->release();
          }

          if (!fence)
            dev->AddPrepassTime(gpu_ms);

          dev->Completed(fence, gpu_ms); });

        {
          const sst::gpu::background::SubmitScope gate; // Block GPU submission in iOS background.
          cb->commit();
        }

        cb->release();
        committed = true;
      }

      submitted_.store(value, std::memory_order_release);

      // No submitted work owns this fence; mark complete.
      if (!committed)
        Completed(value, 0);

      {
        std::lock_guard lock(stats_mutex_);
        ++st_submits_;
        st_commit_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      }

      Collect();
      return value;
    }

    void Dev::WaitFence(uint64_t value)
    {
      if (!value || CompletedFence() >= value)
        return;

      std::unique_lock lock(fence_mutex_);
      const auto start = std::chrono::steady_clock::now();
      bool logged = false;

      while (CompletedFence() < value)
      {
        fence_cv_.wait_for(lock, std::chrono::milliseconds(10), [&]
                           { return CompletedFence() >= value; });

        if (!logged && std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
        {
          logged = true;
          REXLOG_ERROR("[sst-native] Metal: still waiting for the GPU to finish submission {} after 2 s (done: {})", value, CompletedFence());
        }
      }
    }

    std::string Dev::CompileStats()
    {
      std::lock_guard lock(stats_mutex_);
      std::string out;

      if (st_converted_)
        out += std::format("SPIR-V->MSL {} x {:.1f} ms", st_converted_, st_convert_ms_ / st_converted_);

      if (st_msl_packed_)
        out += std::format("{}{} from the MSL pack", out.empty() ? "" : ", ", st_msl_packed_);

      if (st_compiled_)
        out += std::format("{}MSL compile {} x {:.1f} ms", out.empty() ? "" : ", ", st_compiled_, st_compile_ms_ / st_compiled_);

      if (st_pipelines_)
        out += std::format("{}pipeline {} x {:.1f} ms", out.empty() ? "" : ", ", st_pipelines_, st_pipeline_ms_ / st_pipelines_);

      if (st_shared_)
        out += std::format("{}{} reused for other depth / raster states", out.empty() ? "" : ", ", st_shared_);

      if (st_failed_)
        out += std::format("{}{} FAILED (see the errors above; sources in cache/metal_failed)", out.empty() ? "" : ", ", st_failed_);

      // Constant-space compile and fallback totals since startup
      if (const uint32_t ok = constant_space_libraries_.load(std::memory_order_relaxed), back = constant_space_fallbacks_.load(std::memory_order_relaxed); ok || back)
        out += std::format("{}constant-space constants: {} shaders, {} compiled as before", out.empty() ? "" : ", ", ok, back);

      if (const uint32_t t = trimmed_pipelines_.load(std::memory_order_relaxed), u = untrimmed_retries_.load(std::memory_order_relaxed); t || u)
        out += std::format("{}vertex outputs trimmed to what the pixel shader reads: {} pipelines ({} made again untrimmed)", out.empty() ? "" : ", ", t, u);

      if (const uint32_t big = big_compiles_.load(std::memory_order_relaxed))
        out += std::format("{}{} big compiles run alone (since the start)", out.empty() ? "" : ", ", big);

      st_converted_ = st_compiled_ = st_pipelines_ = st_shared_ = st_failed_ = st_msl_packed_ = 0;
      st_convert_ms_ = st_compile_ms_ = st_pipeline_ms_ = 0;
      return out;
    }

    std::string Dev::SubmitStats()
    {
      std::lock_guard lock(stats_mutex_);
      std::string out;

      if (st_submits_)
        out += std::format("commit {} x {:.2f} ms", st_submits_, st_commit_ms_ / st_submits_);

      if (st_gpu_count_)
        out += std::format("{}GPU {} command buffers x {:.2f} ms (max {:.2f})", out.empty() ? "" : ", ", st_gpu_count_, st_gpu_ms_ / st_gpu_count_, st_gpu_max_);

      if (st_pre_count_)
        out += std::format("{}of them ahead of the frame (uploads, compute) {} x {:.3f} ms", out.empty() ? "" : ", ", st_pre_count_, st_pre_ms_ / st_pre_count_);

      st_submits_ = st_gpu_count_ = st_pre_count_ = 0;
      st_commit_ms_ = st_gpu_ms_ = st_gpu_max_ = st_pre_ms_ = 0;
      return out;
    }

    namespace
    {
      struct FormatInfo
      {
        const char *name;
        uint32_t bytes;
      };

      FormatInfo Format(uint16_t f)
      {
        switch (MTL::PixelFormat(f))
        {
        case MTL::PixelFormatR8Unorm:
          return {"R8", 1};
        case MTL::PixelFormatRG8Unorm:
          return {"RG8", 2};
        case MTL::PixelFormatR16Float:
          return {"R16F", 2};
        case MTL::PixelFormatR16Unorm:
          return {"R16", 2};
        case MTL::PixelFormatRG16Float:
          return {"RG16F", 4};
        case MTL::PixelFormatRG16Unorm:
          return {"RG16", 4};
        case MTL::PixelFormatR32Float:
          return {"R32F", 4};
        case MTL::PixelFormatR32Uint:
          return {"R32U", 4};
        case MTL::PixelFormatRGBA8Unorm:
          return {"RGBA8", 4};
        case MTL::PixelFormatRGBA8Unorm_sRGB:
          return {"RGBA8 sRGB", 4};
        case MTL::PixelFormatBGRA8Unorm:
          return {"BGRA8", 4};
        case MTL::PixelFormatRGB10A2Unorm:
          return {"RGB10A2", 4};
        case MTL::PixelFormatRG11B10Float:
          return {"RG11B10F", 4};
        case MTL::PixelFormatRGB9E5Float:
          return {"RGB9E5", 4};
        case MTL::PixelFormatRGBA16Unorm:
          return {"RGBA16", 8};
        case MTL::PixelFormatRGBA16Snorm:
          return {"RGBA16 snorm", 8};
        case MTL::PixelFormatRGBA16Float:
          return {"RGBA16F", 8};
        case MTL::PixelFormatRG32Float:
          return {"RG32F", 8};
        case MTL::PixelFormatRG32Uint:
          return {"RG32U", 8};
        case MTL::PixelFormatRGBA32Float:
          return {"RGBA32F", 16};
        case MTL::PixelFormatDepth16Unorm:
          return {"D16", 2};
        case MTL::PixelFormatDepth32Float:
          return {"D32", 4};
        case MTL::PixelFormatDepth24Unorm_Stencil8:
          return {"D24S8", 4};
        case MTL::PixelFormatDepth32Float_Stencil8:
          return {"D32S8", 5};
        case MTL::PixelFormatStencil8:
          return {"S8", 1};
        case MTL::PixelFormatInvalid:
          return {"", 0};
        default:
          return {nullptr, 4};
        }
      }

      std::string FormatName(uint16_t f)
      {
        const FormatInfo i = Format(f);
        return i.name ? std::string(i.name) : std::format("fmt{}", f);
      }

      // kind 2 bits, main list 1, colour load 1, depth load 1, width 14, height 14, formats 10 + 10 (Metal pixel formats are < 1024)
      uint64_t EncoderKey(const ListFinish::Encoder &e, bool main)
      {
        const bool cl = e.color_load == uint8_t(MTL::LoadActionLoad), dl = e.depth_load == uint8_t(MTL::LoadActionLoad);
        return uint64_t(e.kind & 3) | (uint64_t(main) << 2) | (uint64_t(cl) << 3) | (uint64_t(dl) << 4) | (uint64_t(e.w & 0x3FFF) << 5) | (uint64_t(e.h & 0x3FFF) << 19) |
               (uint64_t(e.color_format & 0x3FF) << 33) | (uint64_t(e.depth_format & 0x3FF) << 43) | (uint64_t(e.label & 15) << 53);
      }

      std::string EncoderLabel(uint64_t k)
      {
        const uint32_t kind = uint32_t(k & 3), w = uint32_t((k >> 5) & 0x3FFF), h = uint32_t((k >> 19) & 0x3FFF);
        const bool main = (k >> 2) & 1, cl = (k >> 3) & 1, dl = (k >> 4) & 1;
        const uint16_t cf = uint16_t((k >> 33) & 0x3FF), df = uint16_t((k >> 43) & 0x3FF);

        if (kind == 2)
          return main ? "copies / blits" : "uploads (texture copies)";

        std::string fmts = FormatName(cf);

        if (df)
          fmts += (fmts.empty() ? "" : "+") + FormatName(df);

        if (kind == 1)
          return std::format("clear {}x{} {}", w, h, fmts);

        if (kind == 3)
          fmts += " (output)";

        std::string loads;

        if (cl || dl)
          loads = std::format(" LOADS {}{}{}", cl ? "colour" : "", cl && dl ? "+" : "", dl ? "depth" : "");

        return std::format("{}x{} {}{}", w, h, fmts, loads);
      }
    }

    Dev::CompileScope::CompileScope(Dev &dev, const CompileStage &stage) : dev_(dev)
    {
      std::unique_lock lock(dev.compile_mutex_);
      const int32_t limit = sst::cvars::metal_compile_jobs.Get();

      // Limit background compiles; urgent render compiles bypass slots. Large jobs reserve all slots and block new small jobs.
      if (t_compile_worker && limit > 0)
      {
        const int32_t big_kb = sst::cvars::metal_big_shader_kb.Get();
        const bool big = big_kb > 0 && stage.msl_kb >= uint32_t(big_kb);
        const int32_t want = big ? limit : 1;

        if (big)
        {
          ++dev.big_waiting_;
          ++dev.big_compiles_;
        }

        dev.compile_cv_.wait(lock, [&]
                             { return dev.compile_busy_ + want <= limit && (big || dev.big_waiting_ == 0); });

        if (big)
          --dev.big_waiting_;

        dev.compile_busy_ += want;
        slots_ = want;
      }

      token_ = dev.inflight_next_++;
      dev.inflight_.emplace(token_, Inflight{std::chrono::steady_clock::now(), &stage, false});
    }

    Dev::CompileScope::~CompileScope()
    {
      bool reported = false;
      double secs = 0;
      uint64_t ids[2] = {};
      const char *what = "";

      {
        std::lock_guard lock(dev_.compile_mutex_);

        if (auto it = dev_.inflight_.find(token_); it != dev_.inflight_.end())
        {
          reported = it->second.reported;
          secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - it->second.t0).count();
          ids[0] = it->second.stage->ids[0];
          ids[1] = it->second.stage->ids[1];
          what = it->second.stage->what;
          dev_.inflight_.erase(it);
        }

        dev_.compile_busy_ -= slots_;
      }

      if (slots_)
        dev_.compile_cv_.notify_all();

      if (reported)
        REXLOG_WARN("[sst-native] Metal: the slow {} compile (shaders {:x} / {:x}) took {:.1f} s", what, ids[0], ids[1], secs);
    }

    // Dump slow compile sources to cache/metal_slow, up to 24 per session.
    void Dev::WatchCompiles()
    {
      std::unique_lock lock(compile_mutex_);

      while (!watcher_quit_)
      {
        watcher_cv_.wait_for(lock, std::chrono::milliseconds(500));

        const int32_t limit_ms = sst::cvars::metal_slow_compile_ms.Get();

        if (watcher_quit_ || limit_ms <= 0)
          continue;

        const auto now = std::chrono::steady_clock::now();

        for (auto &[token, f] : inflight_)
        {
          if (f.reported || now - f.t0 < std::chrono::milliseconds(limit_ms))
            continue;

          f.reported = true;

          // Copy SPIR-V under lock before CompileScope removes its record.
          const CompileStage &st = *f.stage;
          std::vector<uint8_t> spirv[2];
          MslRequest req[2] = {st.request[0], st.request[1]};
          const uint64_t ids[2] = {st.ids[0], st.ids[1]};
          const char *what = st.what;
          const uint8_t math = st.math;

          for (int i = 0; i < 2; ++i)
          {
            if (st.code[i])
              spirv[i].assign(st.code[i].data, st.code[i].data + st.code[i].size);
          }

          const bool write = slow_written_ < 24 && !cache_dir_.empty();
          slow_written_ += write ? 1 : 0;
          const std::filesystem::path dir = cache_dir_ / "metal_slow";
          const double secs = std::chrono::duration<double>(now - f.t0).count();
          lock.unlock();

          std::string name = "-";
          size_t msl_bytes = 0;

          if (write)
          {
            std::string text = std::format("// {} compile still running after {:.1f} s ({} math); shaders {:x} / {:x}\n", what, secs, math == 0 ? "IEEE-safe" : math == 1 ? "relaxed"
                                                                                                                                                                          : "fast",
                                           ids[0], ids[1]);

            for (int i = 0; i < 2; ++i)
            {
              if (spirv[i].empty())
                continue;

              const MslResult msl = SpirvToMsl(spirv[i].data(), spirv[i].size(), req[i]);
              msl_bytes += msl.source.size();
              text += std::format("\n// ---- {} shader {:x} ({} bytes of SPIR-V) ----\n", req[i].vertex ? "vertex" : "pixel", ids[i], spirv[i].size());
              text += msl.source.empty() ? "// (no MSL: " + msl.error + ")\n" : msl.source;
            }

            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            name = std::format("{}_{:x}_{:x}.metal", what[0] == 'p' && what[1] == 'i' ? "pipeline" : what[0] == 'v' ? "vs"
                                                                                                                    : "ps",
                               ids[0], ids[1]);
            std::ofstream out(dir / name, std::ios::trunc);
            out << text;
          }

          REXLOG_WARN("[sst-native] Metal: a {} compile has run for {:.1f} s (shaders {:x} / {:x}, {} math, {} KB of MSL){}", what, secs, ids[0], ids[1], math == 0 ? "IEEE-safe" : math == 1 ? "relaxed"
                                                                                                                                                                                              : "fast",
                      msl_bytes >> 10, write ? " - its source: cache/metal_slow/" + name : "");
          lock.lock();
          break; // Map may have changed; check remaining jobs next time.
        }
      }
    }

    void Dev::AddEncoderTimes(const ListFinish &f, const MTL::CounterResultTimestamp *ts, size_t count)
    {
      if (!timestamp_frequency_)
        return;

      const auto get = [&](size_t i) -> uint64_t
      { return i < count && ts[i].timestamp != MTL::CounterErrorValue ? ts[i].timestamp : 0; };

      const size_t n = std::min<size_t>(f.encoders.size(), count / kSamplesPerEncoder);
      const double tick_ms = 1000.0 / double(timestamp_frequency_);

      // Apportion overlapping fragment/blit intervals; charge idle time to next encoder.
      struct Event
      {
        uint64_t t;
        int32_t e; // Encoder + 1; negative for end
      };

      std::vector<Event> events;
      events.reserve(2 * n);
      std::vector<double> vertex(n, 0.0), share(n, 0.0), raw(n, 0.0), idle(n, 0.0);
      std::vector<uint64_t> vbegin(n, 0), fbegin(n, 0);
      std::vector<std::pair<uint64_t, uint64_t>> any; // All stage intervals for total active GPU time
      any.reserve(2 * n);
      uint64_t first = UINT64_MAX, last = 0;

      for (size_t e = 0; e < n; ++e)
      {
        const size_t b = kSamplesPerEncoder * e;
        const bool blit = f.encoders[e].kind == 2;
        const uint64_t a = get(blit ? b : b + 2), z = get(b + kSamplesPerEncoder - 1);

        if (!blit)
        {
          const uint64_t va = get(b), vz = get(b + 1);

          if (va && vz > va)
          {
            vbegin[e] = va;
            vertex[e] = double(vz - va) * tick_ms;
            any.push_back({va, vz});
            first = std::min(first, va);
          }
        }

        if (a && z > a)
        {
          events.push_back({a, int32_t(e + 1)});
          events.push_back({z, -int32_t(e + 1)});
          any.push_back({a, z});
          raw[e] = double(z - a) * tick_ms;
          fbegin[e] = a;
          first = std::min(first, a);
          last = std::max(last, z);
        }
      }

      std::sort(events.begin(), events.end(), [](const Event &x, const Event &y)
                { return x.t != y.t ? x.t < y.t : x.e < y.e; }); // Sort ends before starts at equal times.

      std::vector<uint32_t> active;
      double busy = 0;
      uint64_t prev = 0;

      for (const Event &ev : events)
      {
        if (ev.t > prev && prev)
        {
          const double dt = double(ev.t - prev) * tick_ms;

          if (!active.empty())
          {
            busy += dt;

            for (uint32_t e : active)
              share[e] += dt / double(active.size());
          }
          else if (ev.e > 0)
          {
            idle[uint32_t(ev.e - 1)] += dt;
          }
        }

        prev = ev.t;

        if (ev.e > 0)
          active.push_back(uint32_t(ev.e - 1));
        else
          std::erase(active, uint32_t(-ev.e - 1));
      }

      // Total active vertex or fragment time
      std::sort(any.begin(), any.end());
      double any_ms = 0;
      uint64_t run_a = 0, run_z = 0;

      for (const auto &[a, z] : any)
      {
        if (a > run_z)
        {
          any_ms += double(run_z - run_a) * tick_ms;
          run_a = a;
          run_z = z;
        }
        else
        {
          run_z = std::max(run_z, z);
        }
      }

      any_ms += double(run_z - run_a) * tick_ms;

      std::lock_guard lock(enc_mutex_);

      for (size_t e = 0; e < n; ++e)
      {
        const ListFinish::Encoder &x = f.encoders[e];
        EncoderCost &c = enc_costs_[EncoderKey(x, f.main)];
        c.fragment_ms += share[e];
        c.vertex_ms += vertex[e];
        c.raw_ms += raw[e];
        c.idle_ms += idle[e];
        ++c.count;
        c.draws += x.draws;
        c.vertices += x.vertices;
        c.vwait_copies += (x.vwait & 1) ? 1 : 0;
        c.vwait_passes += (x.vwait & 2) ? 1 : 0;

        if (first != UINT64_MAX && vbegin[e] >= first)
        {
          c.vstart_ms += double(vbegin[e] - first) * tick_ms;
          ++c.vstarts;
        }

        if (first != UINT64_MAX && fbegin[e] >= first)
        {
          c.fstart_ms += double(fbegin[e] - first) * tick_ms;
          ++c.fstarts;
        }

        if (x.kind != 2)
        {
          const double pixels = double(x.w) * double(x.h) / double(1 << 20);
          const uint32_t cb = Format(x.color_format).bytes, db = Format(x.depth_format).bytes;
          c.store_mb += pixels * (cb + db);
          c.load_mb += pixels * ((x.color_load == uint8_t(MTL::LoadActionLoad) ? cb : 0) + (x.depth_load == uint8_t(MTL::LoadActionLoad) ? db : 0));
        }
      }

      enc_encoders_ += n;

      if (f.main)
      {
        ++enc_frames_;
        enc_busy_ms_ += busy;
        enc_any_ms_ += any_ms;
        enc_span_ms_ += last > first && first != UINT64_MAX ? double(last - first) * tick_ms : 0.0;
        enc_cb_ms_ += f.gpu_end > f.gpu_start ? (f.gpu_end - f.gpu_start) * 1000.0 : 0.0;

        // Between frames: presenter GPU work or idle time
        if (last_main_end_ > 0 && f.gpu_start > 0)
        {
          const double gap = (f.gpu_start - last_main_end_) * 1000.0;

          if (gap > -50 && gap < 100)
          {
            enc_gap_ms_ += gap;
            ++enc_gaps_;
          }
        }

        if (f.gpu_end > 0)
          last_main_end_ = f.gpu_end;
      }
    }

    std::shared_ptr<Dev::KernelEntry> Dev::Kernel(const std::string &source, std::string_view entry)
    {
      const uint64_t key = XXH3_64bits(source.data(), source.size()) ^ (XXH3_64bits(entry.data(), entry.size()) * 31);
      std::shared_ptr<KernelEntry> k;

      {
        std::lock_guard lock(compute_mutex_);
        std::shared_ptr<KernelEntry> &slot = compute_kernels_[key];

        if (!slot)
        {
          // Compile kernels off render thread; retain device and kernel during compilation.
          slot = std::make_shared<KernelEntry>();
          MTL::Device *device = device_->retain();
          std::thread([device, k = slot, source = source, entry = std::string(entry)]
                      {
            Pool pool;
            const auto t0 = std::chrono::steady_clock::now();
            NS::Error *err = nullptr;
            MTL::CompileOptions *options = MTL::CompileOptions::alloc()->init();
            options->setMathMode(MTL::MathModeSafe);
            NS::String *text = Str(source);
            MTL::Library *lib = device->newLibrary(text, options, &err);
            text->release();
            options->release();
            MTL::ComputePipelineState *pso = nullptr;
            std::string error;

            if (lib)
            {
              NS::String *name = Str(entry);
              MTL::Function *fn = lib->newFunction(name);
              name->release();

              if (fn)
              {
                err = nullptr;
                pso = device->newComputePipelineState(fn, &err);

                if (!pso)
                  error = ErrorText(err);

                fn->release();
              }
              else
              {
                error = "no function " + entry;
              }

              lib->release();
            }
            else
            {
              error = ErrorText(err);
            }

            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

            if (pso)
              REXLOG_INFO("[sst-native] Metal: compute kernel {} ready ({:.0f} ms to compile, up to {} threads per group)", entry, ms, pso->maxTotalThreadsPerThreadgroup());
            else
              REXLOG_ERROR("[sst-native] Metal: compute kernel {} failed to compile: {}", entry, error);

            k->pso = pso;
            k->state.store(pso ? 2 : 3, std::memory_order_release);
            device->release(); })
              .detach();
        }

        k = slot;
      }

      return k;
    }

    void *Dev::ComputeKernel(const std::string *source, std::string_view entry)
    {
      if (!source || entry.empty())
        return nullptr;

      const std::shared_ptr<KernelEntry> k = Kernel(*source, entry);
      return k->state.load(std::memory_order_acquire) == 2 ? static_cast<void *>(k->pso) : nullptr; // Pipeline retained in compute_kernels_.
    }

    bool Dev::RunCompute(std::shared_ptr<ComputeRun> run)
    {
      if (!run || !run->source || !run->threads || run->entry.empty() || sst::gpu::background::InBackground())
        return false;

      const std::shared_ptr<KernelEntry> k = Kernel(*run->source, run->entry);

      if (k->state.load(std::memory_order_acquire) != 2)
        return false;

      Pool pool;
      const uint32_t counters = std::max<uint32_t>(1, run->counters);
      auto make = [&](const void *data, size_t size) -> MTL::Buffer *
      {
        const size_t n = std::max<size_t>(16, (size + 15) & ~size_t(15));
        MTL::Buffer *b = device_->newBuffer(n, MTL::ResourceStorageModeShared);

        if (b)
        {
          std::memset(b->contents(), 0, n);

          if (data && size)
            std::memcpy(b->contents(), data, size);
        }

        return b;
      };

      MTL::Buffer *params = make(run->params.data(), run->params.size() * 4);
      MTL::Buffer *input = make(run->input.data(), run->input.size());
      MTL::Buffer *output = make(run->output.data(), run->output.size());
      MTL::Buffer *stats = make(nullptr, size_t(counters) * 4);
      MTL::CommandBuffer *cb = (params && input && output && stats) ? queue_->commandBuffer() : nullptr;

      if (!cb)
      {
        for (MTL::Buffer *b : {params, input, output, stats})
          if (b)
            b->release();

        return false;
      }

      cb->retain();
      MTL::ComputeCommandEncoder *enc = cb->computeCommandEncoder();
      enc->setComputePipelineState(k->pso);
      enc->setBuffer(params, 0, 0);
      enc->setBuffer(input, 0, 1);
      enc->setBuffer(output, 0, 2);
      enc->setBuffer(stats, 0, 3);
      const NS::UInteger width = std::min<NS::UInteger>(64, std::max<NS::UInteger>(1, k->pso->maxTotalThreadsPerThreadgroup()));
      enc->dispatchThreads(MTL::Size::Make(run->threads, 1, 1), MTL::Size::Make(width, 1, 1));
      enc->endEncoding();

      cb->addCompletedHandler([run, params, input, output, stats](MTL::CommandBuffer *done)
                              {
        const bool ok = done->status() == MTL::CommandBufferStatusCompleted;
        std::string error;

        if (!ok)
        {
          NS::AutoreleasePool *ap = NS::AutoreleasePool::alloc()->init();
          error = ErrorText(done->error());
          ap->release();
        }

        const double gpu_ms = (done->GPUEndTime() - done->GPUStartTime()) * 1000.0;

        if (run->done)
          run->done(ok, ok ? static_cast<const uint8_t *>(output->contents()) : nullptr, ok ? static_cast<const uint32_t *>(stats->contents()) : nullptr, gpu_ms, error);

        params->release();
        input->release();
        output->release();
        stats->release(); });

      {
        const sst::gpu::background::SubmitScope gate; // Block GPU submission in iOS background.
        cb->commit();
      }

      cb->release();
      return true;
    }

    std::string Dev::EncoderStats()
    {
      std::lock_guard lock(enc_mutex_);

      if (!enc_frames_ || enc_costs_.empty())
        return {};

      const double frames = double(enc_frames_);
      std::vector<std::pair<uint64_t, EncoderCost>> v(enc_costs_.begin(), enc_costs_.end());
      double load = 0, store = 0, vertex = 0, idle = 0;

      for (const auto &[k, c] : v)
        load += c.load_mb, store += c.store_mb, vertex += c.vertex_ms, idle += c.idle_ms;

      std::sort(v.begin(), v.end(), [](const auto &x, const auto &y)
                { return x.second.fragment_ms + x.second.idle_ms > y.second.fragment_ms + y.second.idle_ms; });

      std::string out = std::format("{:.0f} frames, {:.1f} encoders each; command buffer {:.2f} ms (GPU start to end), gap to the next frame's {:.2f} ms; first pass start to last end {:.2f} ms: "
                                    "fragment / blit work {:.2f} ms, some stage of ours running {:.2f} ms, idle between passes {:.2f} ms; vertex stages {:.2f} ms (overlapping); "
                                    "tile memory traffic ~{:.1f} MB loaded + {:.1f} MB stored; top (label: size formats | fragment ms, overlaps shared out | fragment start to end | idle before | vertex ms | per frame | draws | vertices (k) | MB loaded / stored | vertex / fragment stage start, ms after the frame's first | vertex stage waited for copies / earlier passes, per frame):",
                                    frames, double(enc_encoders_) / frames, enc_cb_ms_ / frames, enc_gaps_ ? enc_gap_ms_ / double(enc_gaps_) : 0.0, enc_span_ms_ / frames,
                                    enc_busy_ms_ / frames, enc_any_ms_ / frames, idle / frames, vertex / frames, load / frames, store / frames);

      for (size_t i = 0; i < v.size() && i < 20; ++i)
      {
        const EncoderCost &c = v[i].second;
        const char *label = label_names_[(v[i].first >> 53) & 15].load(std::memory_order_relaxed);
        out += std::format(" {}: {} | {:.2f} | {:.2f} | {:.2f} | {:.2f} | x{:.1f} | {:.0f} | {:.0f} | {:.1f}/{:.1f} | {:.2f}/{:.2f} | {:.1f}/{:.1f};", label ? label : "-", EncoderLabel(v[i].first), c.fragment_ms / frames, c.raw_ms / frames, c.idle_ms / frames,
                           c.vertex_ms / frames, double(c.count) / frames, double(c.draws) / frames, double(c.vertices) / frames / 1000.0, c.load_mb / frames, c.store_mb / frames, c.vstarts ? c.vstart_ms / double(c.vstarts) : -1.0,
                           c.fstarts ? c.fstart_ms / double(c.fstarts) : -1.0, double(c.vwait_copies) / frames, double(c.vwait_passes) / frames);
      }

      enc_costs_.clear();
      enc_frames_ = enc_encoders_ = enc_gaps_ = 0;
      enc_busy_ms_ = enc_span_ms_ = enc_any_ms_ = enc_cb_ms_ = enc_gap_ms_ = 0;
      return out;
    }

    std::string Dev::MemoryStats()
    {
      uint64_t heap_used = 0;
      size_t heaps = 0;

      {
        std::lock_guard lock(heaps_mutex_);
        heaps = heaps_.size();

        for (MTL::Heap *h : heaps_)
          heap_used += h->usedSize();
      }

      const uint64_t total = device_->currentAllocatedSize(), buffers = buffer_bytes_.load(), heap_total = uint64_t(heaps) * kHeapBytes;
      std::string out = std::format("Metal: {} MB allocated (buffers {} MB, texture heaps {} MB, render targets and the rest {} MB); texture heaps {} x {} MB, {} MB used; residency set {} MB; lossy-compressed textures {} ({}, saving {} MB)",
                                    total >> 20, buffers >> 20, heap_total >> 20, total > buffers + heap_total ? (total - buffers - heap_total) >> 20 : 0, heaps, kHeapBytes >> 20, heap_used >> 20,
                                    residency_ ? residency_->allocatedSize() >> 20 : 0, lossy_textures_.load(), lossy_ ? "on" : "off", lossy_saved_.load() >> 20);

      {
        std::lock_guard lock(states_mutex_);
        out += std::format("; render pipelines {} made, {} reused for other depth / raster states", pipelines_total_, shared_total_);
      }

#if defined(SST_METAL_IOS)
      out += std::format("; {} MB left before iOS's memory limit", os_proc_available_memory() >> 20);
#endif
#if defined(__APPLE__)
      // Log iOS memory, C/C++ heap and address-space statistics.
      {
        task_vm_info_data_t vi = {};
        mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
        malloc_statistics_t ms = {};
        malloc_zone_statistics(nullptr, &ms);

        if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &n) == KERN_SUCCESS)
          out += std::format(" (footprint {} MB, of it malloc {} MB; address space {} MB in {} regions, up to {:#x})", vi.phys_footprint >> 20, ms.size_in_use >> 20,
                             vi.virtual_size >> 20, vi.region_count, n * sizeof(natural_t) >= offsetof(task_vm_info_data_t, max_address) + sizeof(vi.max_address) ? uint64_t(vi.max_address) : 0ull);

        // Walk regions every sixth report (~1 min); crash reports always include it.
        static uint32_t s_walks = 0;

        if (s_walks++ % 6 == 0)
          out += "; " + sst::debug::AddressSpaceSummary();
      }
#endif

      if (const uint32_t n = memory_refusals_.load())
        out += std::format(" ({} textures / buffers refused)", n);

      return out;
    }
  }

  std::unique_ptr<Device> CreateDevice(void *device, void *queue, std::string *why)
  {
    if (!device || !queue)
    {
      if (why)
        *why = "no Metal device / queue";

      return nullptr;
    }

    auto dev = std::make_unique<Dev>(static_cast<MTL::Device *>(device), static_cast<MTL::CommandQueue *>(queue));
    return dev->Initialize(why) ? std::move(dev) : nullptr;
  }

  uint64_t DeviceMemoryMB(void *device, std::string *name)
  {
    auto *d = static_cast<MTL::Device *>(device);

    if (!d)
      return 0;

    Pool pool;

    if (name)
      *name = d->name() ? d->name()->utf8String() : "Apple GPU";

    // Metal recommended resident memory budget for unified memory.
    return d->recommendedMaxWorkingSetSize() >> 20;
  }

  void *NativeTexture(Texture &texture)
  {
    auto *t = dynamic_cast<MetalTexture *>(&texture);

    if (t && t->texture)
    {
      std::lock_guard lock(g_outputs_mutex);

      if (std::find(g_outputs.begin(), g_outputs.end(), t->texture) == g_outputs.end())
      {
        if (g_outputs.size() >= 16)
          g_outputs.erase(g_outputs.begin());

        g_outputs.push_back(t->texture);
      }
    }

    return t ? static_cast<void *>(t->texture) : nullptr;
  }
}