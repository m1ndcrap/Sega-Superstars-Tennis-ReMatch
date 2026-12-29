// Skip excluded shadow casters before capture and D3D drawing to reduce CPU work.
// - Draws: the render thread publishes excluded draw keys; the game thread skips matching draws.
// - Objects: skip entire object calls that previously issued only excluded casters
//   (skinned objects included with sst_shadow_skip_skinned_objects).
// - Stats: object draw times, skipped calls, and dropped draws.

#pragma once

#include <cstdint>
#include <string>

struct PPCContext;

namespace sst::native::shadow_skip
{
  // Decision key based on court, game mode, and shadow quality
  uint64_t Generation();

  // Enabled for SHADOWS LOW / MEDIUM
  bool Enabled();

  uint64_t DrawKey(uint32_t rt0, uint32_t depth, uint32_t indices, uint32_t vs, uint32_t prim, uint32_t base_vertex, uint32_t start, uint32_t count, uint64_t generation);

  // Render thread: publish an excluded shadow caster
  void PublishDraw(uint64_t key, bool skinned);

  // Game thread: true skips capture and D3D drawing
  bool DropDraw(const uint8_t *base, uint32_t device, uint32_t prim, uint32_t base_vertex, uint32_t start, uint32_t count, const PPCContext &ctx);

  // Record other rendering commands during an object draw
  void NoteIssued();

  // Game thread: false skips the object draw
  bool Enter(uint32_t fn, const PPCContext &ctx, const uint8_t *base);
  void Exit();

  // Shadow map targets exempt from view culling
  void NoteShadowTarget(uint32_t rt0, uint32_t depth);

  // Frustum-test skinned objects using the scaled bounding sphere (sub_82174B70).
  // True skips objects outside the view.
  bool OutsideView(PPCContext &ctx, uint8_t *base);

  // Every mesh outside the camera's view (shadow map or scene): the engine's call would draw nothing (object_cull.h)
  bool WhollyOutside(const PPCContext &ctx, uint8_t *base);

  // Return 10-second stats and reset counters
  std::string TakeReport();
}