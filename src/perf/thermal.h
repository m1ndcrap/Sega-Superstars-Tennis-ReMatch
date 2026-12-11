// VIDEO > THERMAL MODE: reduce load when the phone gets hot

#pragma once

namespace sst::perf::thermal
{
  // Thermal state: -1 unknown, 0 nominal, 1 fair, 2 serious, 3 critical. Updated every 2 s.
  int State();

  // Thermal limits: resolution cap, scene scale cap (%), and 30 FPS mode
  int LinesCap();
  int SceneScaleCap();
  bool Thirty();
}