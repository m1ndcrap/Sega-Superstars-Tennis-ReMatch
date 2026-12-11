#ifdef __spirv__
struct BlitConstants { int4 offset; int4 rect; uint src_index; uint smp_index; };
[[vk::push_constant]] BlitConstants g_blit;
#define offset g_blit.offset
#define rect g_blit.rect
#ifdef BLIT_MS
[[vk::binding(0, 0)]] Texture2DMS<float4> g_textures[];
#else
[[vk::binding(0, 0)]] Texture2D<float4> g_textures[];
#endif
[[vk::binding(0, 3)]] SamplerState g_samplers[];
#define src g_textures[g_blit.src_index]
#define lin g_samplers[g_blit.smp_index]
#else
cbuffer C : register(b0) { int4 offset; int4 rect; };
#ifdef BLIT_MS
Texture2DMS<float4> src : register(t0);
#else
Texture2D<float4> src : register(t0);
#endif
SamplerState lin : register(s0);
#endif
