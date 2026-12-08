#pragma once

#include <cstdint>
#include <string>

// Where the game loaded the court's GPU data (.gog); the renderer tells the court's draws from players' / ball's by it
namespace sst::court
{
  void NoteGogSize(uint32_t size);                   // court_detail.cpp: the game asked the size of the court's .gog
  void NoteAllocation(uint32_t size, uint32_t addr); // heap_guard.cpp: a block the game's allocator handed out
  bool InCourtData(uint32_t phys);                   // a guest physical address in the court's GPU data
  bool HaveCourtData();
  uint32_t CourtLoads(); // courts loaded so far: a new court's data may sit where the last one's was
  bool IsAfterburner();  // the court is After Burner's (its folder Afterburner)
  bool IsOutRun();       // the court loaded last is OutRun's (PalmBeach)

  // OutRun's or Super Monkey Ball's courts, whose trees are skinned and live in the court's data: COURT SHADOWS OFF counts only draws from outside it as characters there
  bool SkinnedScenery();

  // The .gog file whose GPU data holds a guest physical address ("characters\\sonic\\sonic", "" for none); GpuFileLoads changes when files load (stale caches); page_uniform: the whole 64 KB page has the same answer
  std::string GpuFileAt(uint32_t phys, bool *page_uniform = nullptr);
  void NoteGpuBlockFreed(uint32_t phys); // heap_guard.cpp: the game freed the block whose data starts at phys
  uint32_t GpuFileLoads();
}