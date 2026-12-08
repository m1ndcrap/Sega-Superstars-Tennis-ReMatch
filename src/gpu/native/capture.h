// Captures hooked D3D calls under a lock and queues commands for the render thread. Copies device state, live vertex shader microcode, and modified textures and vertices.

#pragma once

#include "gpu/native/capture_state.h"

namespace sst::native::capture
{
  class Capture
  {
  public:
    explicit Capture(State &s);
    ~Capture();

    // Create a command, replacing any unsubmitted command
    Command &New(Command::Kind kind);

    void Submit();

    // Hand off the frame arena and keep the render thread within one frame
    void EndFrame();

    // Copy guest memory into the frame arena and overlay it
    void Range(uint32_t addr, uint32_t size);

    // Copy host bytes into the frame arena
    const uint8_t *Bytes(const void *data, size_t size);

    // Capture device changes and live vertex shader microcode
    void Device(uint32_t dev);

    // Check depth testing to distinguish 3D scenes from UI
    bool DepthTested(uint32_t dev) const;

    // Required vertex count from buffer start (0: too costly to check)
    uint32_t DrawVertices(uint32_t dev, const DrawCall &call) const;

    // Copy modified textures; UI draws also copy known textures within budget
    void Textures(uint32_t dev, bool ui);

    // Copy modified vertex buffers; UI vertex count (0: unknown)
    void Vertices(uint32_t dev, uint32_t vertices, bool ui, const DrawCall &call);

    // Measure capture stage duration
    struct Timer
    {
      uint64_t &ticks;
      uint64_t t0 = Ticks();
      ~Timer() { ticks += Ticks() - t0; }
    };

    Timer Time(CapturePerf::Part part) { return Timer{s_.perf.part_ticks[part]}; }

  private:
    void Overlay(uint32_t addr, uint32_t size, const uint8_t *data);
    void Flush();
    uint64_t ConstantChunks(uint32_t dev);
    void DeviceDelta(uint32_t dev, uint64_t compare);
    void Microcode(uint32_t vs);
    void RefreshWatched();

    // Texture capture
    struct TextureList;
    uint64_t HashTexture(const guest_watch::TextureRange &r);
    uint32_t TextureStamp(const guest_watch::TextureRange &r);
    void ArmTexture(const guest_watch::TextureRange &r);
    void CopyTextureRange(uint32_t phys, uint32_t size, TextureList &out);

    // Vertex capture
    struct VertexList;
    bool CopyWatchedVertices(uint32_t phys, uint32_t size, uint32_t watched_size, VertexList &out);
    void CopyVertices(uint32_t phys, uint32_t size, bool ui, uint32_t watched_size, VertexList &out);
    uint32_t Be32(uint32_t addr) const { return capture::Be32(s_.base, addr); }

    State &s_;
    std::lock_guard<std::mutex> lock_;
    uint64_t start_; // Start ticks
    Command cmd_;
  };
}