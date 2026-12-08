// Planet Superstar touch map

#include "menu/planet_map.h"

#include "input/touch_controls.h"
#include "menu/guest.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <mutex>

SST_CVAR_DECLARE(bool, touch_menus);
SST_CVAR(bool, planet_touch_map, true, "Touch controls, Planet Superstar's map: drag the map (the camera follows the finger) and tap a logo to open its missions; a controller keeps the game's own navigation");

extern "C" void __imp__sub_82246098(PPCContext &__restrict, uint8_t *);

namespace sst::menu::planet
{
  namespace
  {
    namespace touch = sst::input::touch;

    // Logo order (challengemap 0031b..00567); logo 15 cannot be selected
    constexpr int kLogos = 16, kPlanetLogo = 15;
    constexpr const char *kNames[kLogos] = {"sonic", "super_monkey_ball", "nights", "space_channel_5", "puyo", "jet_set", "golden_axe", "afterburner", "space_harrier", "samba", "curiens_mansion", "virtua_cop", "alex_kidd", "outrun", "chu_chu", "planet_superstar"};
    // Navigation links: left, right, up, down (-1: none)
    constexpr int8_t kNext[kLogos][4] = {{9, 3, 10, 15}, {12, 15, 9, -1}, {11, 7, -1, 3}, {0, 6, 2, 5}, {-1, 9, 8, 12}, {15, 14, 3, -1}, {3, -1, 7, 14}, {10, -1, 2, 6}, {-1, 10, 13, 4}, {4, 0, 13, 1}, {8, 7, 11, 0}, {13, 2, -1, 10}, {-1, 1, 4, -1}, {8, 11, -1, 9}, {5, -1, 6, -1}, {1, 5, 0, -1}};
    constexpr uint32_t kLeft = 0xF5BF6BF3, kRight = 0x5856F909, kUp = 0xB0A4EB7F, kDown = 0xA3AD84E1, kSelect = 0x2FAB294A;
    constexpr uint32_t kEvents[4] = {kLeft, kRight, kUp, kDown};
    constexpr const char *kEventNames[4] = {"left", "right", "up", "down"};
    constexpr uint32_t kTypeHash = 3;

    // Logo name hashes for navigation links
    constexpr uint32_t kNameHash[kLogos] = {0x4D046A03, 0x4648C2DB, 0x38A394ED, 0x6A5A325C, 0x68CBF5F4, 0xE0F5828C, 0xB50F8EFD, 0xC72B3B98, 0xAA8F93E6, 0x32D305A8, 0xC22E1B55, 0xC035D722, 0x5FE625D0, 0x1EF56CE1, 0x21DA5296, 0xF4FC8030};
    constexpr int16_t kSlotTable = 14; // [name, left, right, up, down] per logo

    // Object hashes (14:4): "_cam", "_loc" (look-at), "_logo", "_locked"
    constexpr uint32_t kCamHash[kLogos] = {0x91E86BD3, 0xFD4F277A, 0x8FB7A4DB, 0x1E58791C, 0x93B82545, 0x239B941A, 0x6F62D936, 0xEF268ED9, 0xFD8FBC27, 0x148A4CBE, 0x89D43551, 0xA95A97B6, 0x5CD6F02C, 0xC0265506, 0x7B93F9C7, 0xBB0660FB};
    constexpr uint32_t kLocHash[kLogos] = {0x77B06C6D, 0xCA507308, 0xC541243E, 0xAAE2F50D, 0xF298B691, 0x2584226B, 0xE981E9EB, 0x3CCDDD6B, 0x52AD9626, 0x8C33C46B, 0x557C1029, 0x9145BA0C, 0x935DFF88, 0x4154DB0A, 0x35CA226F, 0x3FAE3064};
    constexpr uint32_t kLogoHash[kLogos] = {0x79AA2F2A, 0xA9D401CC, 0xF2C43022, 0x8F525CD0, 0x1B126547, 0xAB9AA144, 0x67CFF51C, 0xAAB52582, 0x8BE0EB0A, 0x6BC74F88, 0x6206EC13, 0xBFC4BE12, 0x622DC11D, 0x0CA99168, 0xA04C2EE1, 0xE46E7D4B};
    constexpr uint32_t kLockedHash[kLogos] = {0xCB2E322E, 0xDD932E95, 0x2EFC58EB, 0x7D422D76, 0x2426618A, 0xFC28CA94, 0xD49490DB, 0x48FF5443, 0x8860B1B8, 0x778F08D9, 0x0EE850DB, 0x8198C2FA, 0x3C7A3C15, 0xD9F0A212, 0xBEFC3411, 0x92821EAD};

    // VM slots: 0 picked/leaving, 3 selected logo, 4 leave dialog
    constexpr int16_t kSlotPicked = 0, kSlotSelected = 3, kSlotLeaving = 4;
    constexpr uint32_t kVmModule = 8, kVmValues = 0xC;

    // MapScreenCamera offsets
    constexpr uint32_t kEye = 32, kAt = 48, kView = 64, kProj = 128, kAtTarget = 224, kEyeTarget = 256;

    constexpr float kTapRadius = 0.12f;    // Minimum tap radius (frame heights)
    constexpr float kTapRadiusMax = 0.25f; // Maximum tap radius (frame heights)
    constexpr float kTapWorldSize = 80.0f; // Logo height for depth-scaled hit testing (world units)
    constexpr float kDragStart = 0.03f;    // Drag threshold (frame heights)
    constexpr float kEdgeMargin = 0.08f;   // Margin around logo bounds (fraction of maximum span)
    constexpr int64_t kReadFreshMs = 400;  // Map input freshness (ms)
    constexpr float kFollowRadius = 0.22f; // Centre selection radius (frame heights)
    constexpr float kFollowMargin = 0.03f; // Minimum distance advantage to switch selection
    constexpr float kFlingWindow = 0.10f;  // Fling velocity sampling window (seconds)
    constexpr float kFlingMin = 0.35f;     // Minimum fling speed (eye distances/sec)
    constexpr float kFlingMax = 6.0f;      // Maximum fling speed (eye distances/sec)
    constexpr float kFlingStop = 0.05f;    // Fling stop speed (eye distances/sec)
    constexpr float kFlingDecay = 0.33f;   // Fling decay time constant (seconds)
    constexpr float kTurnMaxStep = 0.5f;   // Maximum rotation per frame (radians)

    struct Vec
    {
      float x = 0, y = 0, z = 0;
    };

    std::atomic<uint32_t> g_module{0};
    std::array<std::atomic<uint32_t>, kLogos> g_cam{}, g_loc{}, g_logo{};
    std::atomic<int64_t> g_read_ms{0};
    std::atomic<bool> g_map_idle{false}; // No logo picked or leave dialog at last read
    std::atomic<bool> g_reset{false};    // Reset camera drag when the script restarts

    // SDL thread: one finger pans, two rotate about their midpoint. Epoch tracks finger changes.
    struct Finger
    {
      bool down = false;
      float x = 0, y = 0;
    };

    struct Gesture
    {
      Finger finger[2];
      bool moved = false; // Dragged, not tapped
      float x0 = 0, y0 = 0;
      uint32_t epoch = 0;
    };

    struct TapRequest
    {
      bool pending = false;
      float fx = 0, fy = 0;
    };

    std::mutex g_mutex;
    Gesture g_gesture;
    TapRequest g_tap;

    // Selection goal: tapped logo or nearest logo on controller use
    std::atomic<int> g_goal{-1};
    std::atomic<int> g_follow{-1};   // Centred logo during drag
    std::atomic<int> g_selected{-1}; // Last script selection
    // Temporarily replace the left link for direct selection; restore on next read
    struct Relink
    {
      uint32_t vm = 0, at = 0, value = 0;
    };
    Relink g_relink;
    std::atomic<bool> g_goal_select{false};
    std::atomic<int64_t> g_goal_ms{0};

    // Game thread: drag state, saved targets and last view-projection matrix
    bool g_dragging = false;
    Vec g_saved_at, g_saved_eye;
    Finger g_applied[2]; // Last applied finger positions
    uint32_t g_applied_epoch = ~0u;
    bool g_was_down = false; // Finger down at last update
    struct Sample
    {
      double t = 0;
      float x = 0, z = 0;
    };
    std::array<Sample, 16> g_samples{}; // Look-at samples for fling velocity
    int g_sample_count = 0, g_sample_next = 0;
    bool g_fling = false;
    float g_fling_vx = 0, g_fling_vz = 0; // World units/sec
    double g_last_update = 0;
    float g_matrix[16] = {}, g_inverse[16] = {};
    bool g_matrix_valid = false, g_row_vectors = true;
    float g_aspect = 16.0f / 9.0f;

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    bool Enabled()
    {
      return sst::cvars::planet_touch_map.Get() && sst::cvars::touch_menus.Get() && touch::Supported();
    }

    bool TouchInUse()
    {
      return Enabled() && touch::Active();
    }

    std::atomic<int64_t> g_started_ms{0}; // Script start time

    bool MapUp()
    {
      const int64_t now = NowMs(), read = g_read_ms.load(std::memory_order_relaxed), started = g_started_ms.load(std::memory_order_relaxed);

      // Capture touches before the first input read (up to 5 s) to prevent queued navigation steps
      if (started && read < started && now - started < 5000)
        return true;

      return now - read < kReadFreshMs && g_map_idle.load(std::memory_order_relaxed);
    }

    float LoadF(uint8_t *base, uint32_t a) { return std::bit_cast<float>(Load32(base, a)); }
    void StoreF(uint8_t *base, uint32_t a, float v) { Store32(base, a, std::bit_cast<uint32_t>(v)); }

    Vec LoadVec(uint8_t *base, uint32_t a) { return {LoadF(base, a), LoadF(base, a + 4), LoadF(base, a + 8)}; }

    void StoreVec(uint8_t *base, uint32_t a, const Vec &v)
    {
      StoreF(base, a, v.x);
      StoreF(base, a + 4, v.y);
      StoreF(base, a + 8, v.z);
    }

    bool Finite(const Vec &v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

    bool GuestAddr(uint32_t a) { return a >= 0x10000u && a < 0xFFFF0000u; }

    // Object position: node at +56, world matrix at node +32, translation at matrix +48 (9:122 / 9:140)
    bool ObjectPos(uint8_t *base, uint32_t object, Vec &out)
    {
      if (!GuestAddr(object))
        return false;

      const uint32_t node = Load32(base, object + 56);

      if (!GuestAddr(node))
        return false;

      const uint32_t matrix = Load32(base, node + 32);

      if (!GuestAddr(matrix))
        return false;

      out = LoadVec(base, matrix + 48);
      return Finite(out) && std::fabs(out.x) < 1e6f && std::fabs(out.y) < 1e6f && std::fabs(out.z) < 1e6f;
    }

    int32_t Slot(uint8_t *base, uint32_t vm, int16_t slot)
    {
      const uint32_t values = Load32(base, vm + kVmValues);
      return values ? int32_t(Load32(base, values + 4 * uint32_t(slot))) : 0;
    }

    // 4 x 4 matrices (16 floats)
    void Multiply(const float *a, const float *b, float *out)
    {
      for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
          out[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    }

    bool Invert(const float *m, float *out)
    {
      float inv[16];
      inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
      inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
      inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
      inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
      inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
      inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
      inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
      inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
      inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
      inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
      inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
      inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
      inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
      inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
      inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
      inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

      const float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];

      if (!std::isfinite(det) || std::fabs(det) < 1e-20f)
        return false;

      for (int i = 0; i < 16; ++i)
        out[i] = inv[i] / det;

      return true;
    }

    // Transform a row (v M) or column (M v) vector
    void Transform(const float *m, bool row, const float *v, float *out)
    {
      for (int i = 0; i < 4; ++i)
        out[i] = row ? v[0] * m[i] + v[1] * m[4 + i] + v[2] * m[8 + i] + v[3] * m[12 + i] : m[i * 4] * v[0] + m[i * 4 + 1] * v[1] + m[i * 4 + 2] * v[2] + m[i * 4 + 3] * v[3];
    }

    // Project world point to frame coordinates (0..1); false if behind camera
    bool Project(const float *m, bool row, const Vec &p, float &sx, float &sy)
    {
      const float v[4] = {p.x, p.y, p.z, 1.0f};
      float c[4];
      Transform(m, row, v, c);

      if (!(c[3] > 1e-4f))
        return false;

      sx = 0.5f + 0.5f * c[0] / c[3];
      sy = 0.5f - 0.5f * c[1] / c[3];
      return std::isfinite(sx) && std::isfinite(sy);
    }

    // Intersect screen ray (0..1) with plane y = h
    bool Unproject(float sx, float sy, float h, Vec &out)
    {
      const float nx = sx * 2.0f - 1.0f, ny = 1.0f - sy * 2.0f;
      const float c0[4] = {nx, ny, 0.0f, 1.0f}, c1[4] = {nx, ny, 1.0f, 1.0f};
      float p0[4], p1[4];
      Transform(g_inverse, g_row_vectors, c0, p0);
      Transform(g_inverse, g_row_vectors, c1, p1);

      if (std::fabs(p0[3]) < 1e-8f || std::fabs(p1[3]) < 1e-8f)
        return false;

      const Vec a{p0[0] / p0[3], p0[1] / p0[3], p0[2] / p0[3]}, b{p1[0] / p1[3], p1[1] / p1[3], p1[2] / p1[3]};
      const float dy = b.y - a.y;

      if (std::fabs(dy) < 1e-6f)
        return false;

      const float t = (h - a.y) / dy;

      if (!(t > 0.0f) || !std::isfinite(t))
        return false;

      out = {a.x + (b.x - a.x) * t, h, a.z + (b.z - a.z) * t};
      return Finite(out);
    }

    // XZ bounds of logos and look-at points
    bool Area(uint8_t *base, float &x0, float &x1, float &z0, float &z1)
    {
      x0 = z0 = 1e30f;
      x1 = z1 = -1e30f;
      int count = 0;

      for (int i = 0; i < kLogos; ++i)
      {
        for (const uint32_t object : {g_loc[i].load(std::memory_order_relaxed), g_logo[i].load(std::memory_order_relaxed)})
        {
          Vec p;

          if (ObjectPos(base, object, p))
          {
            x0 = std::min(x0, p.x);
            x1 = std::max(x1, p.x);
            z0 = std::min(z0, p.z);
            z1 = std::max(z1, p.z);
            ++count;
          }
        }
      }

      if (count < 2)
        return false;

      const float margin = kEdgeMargin * std::max(x1 - x0, z1 - z0);
      x0 -= margin;
      x1 += margin;
      z0 -= margin;
      z1 += margin;
      return true;
    }

    // Nearest logo by XZ look-at distance
    int Nearest(uint8_t *base, const Vec &at)
    {
      int best = -1;
      float best_d = 1e30f;

      for (int i = 0; i < kLogos; ++i)
      {
        Vec p;

        if (!ObjectPos(base, g_loc[i].load(std::memory_order_relaxed), p))
          continue;

        const float d = (p.x - at.x) * (p.x - at.x) + (p.z - at.z) * (p.z - at.z);

        if (d < best_d)
        {
          best_d = d;
          best = i;
        }
      }

      return best;
    }

    // Nearest projected logo or look-at point within radius (frame 0..1); -1 if none
    int LogoAt(uint8_t *base, float fx, float fy, float &distance, float radius = kTapRadius)
    {
      int best = -1;
      distance = 1e30f;

      for (int i = 0; i < kLogos; ++i)
      {
        for (const uint32_t object : {g_logo[i].load(std::memory_order_relaxed), g_loc[i].load(std::memory_order_relaxed)})
        {
          Vec p;
          float sx, sy;

          if (!ObjectPos(base, object, p) || !Project(g_matrix, g_row_vectors, p, sx, sy))
            continue;

          const float dx = (sx - fx) * g_aspect, dy = sy - fy, d = std::sqrt(dx * dx + dy * dy);

          if (d < distance)
          {
            distance = d;
            best = i;
          }
        }
      }

      return distance <= radius ? best : -1;
    }

    // Hit test logos and look-at points using depth-scaled radii (0.12..0.25 frame heights); distance in radii
    int TappedLogo(uint8_t *base, float fx, float fy, float &distance, float &radius_out)
    {
      int best = -1;
      distance = 1e30f;
      radius_out = 0;

      for (int i = 0; i < kLogos; ++i)
      {
        for (const uint32_t object : {g_loc[i].load(std::memory_order_relaxed), g_logo[i].load(std::memory_order_relaxed)})
        {
          Vec p;
          float sx, sy, tx, ty;

          if (!ObjectPos(base, object, p) || !Project(g_matrix, g_row_vectors, p, sx, sy))
            continue;

          float radius = kTapRadius;

          if (Project(g_matrix, g_row_vectors, {p.x, p.y + kTapWorldSize, p.z}, tx, ty))
            radius = std::clamp(std::hypot((tx - sx) * g_aspect, ty - sy), kTapRadius, kTapRadiusMax);

          const float d = std::hypot((sx - fx) * g_aspect, sy - fy) / radius;

          if (d < distance)
          {
            distance = d;
            best = i;
            radius_out = radius;
          }
        }
      }

      return distance <= 1.0f ? best : -1;
    }

    // Follow the nearest centred logo during drag, with hysteresis
    void Follow(uint8_t *base)
    {
      float distance = 0;
      const int best = LogoAt(base, 0.5f, 0.5f, distance, kFollowRadius);

      if (best < 0)
        return;

      const int selected = g_selected.load(std::memory_order_relaxed);

      if (best != selected && selected >= 0 && selected < kLogos)
      {
        // Current selection's distance from centre
        float mine = 1e30f;

        for (const uint32_t object : {g_logo[selected].load(std::memory_order_relaxed), g_loc[selected].load(std::memory_order_relaxed)})
        {
          Vec p;
          float sx, sy;

          if (ObjectPos(base, object, p) && Project(g_matrix, g_row_vectors, p, sx, sy))
            mine = std::min(mine, std::hypot((sx - 0.5f) * g_aspect, sy - 0.5f));
        }

        if (mine < distance + kFollowMargin)
          return;
      }

      g_follow.store(best, std::memory_order_relaxed);
    }

    // Record look-at position for fling velocity
    void Record(double t, const Vec &at)
    {
      g_samples[g_sample_next] = {t, at.x, at.z};
      g_sample_next = (g_sample_next + 1) % int(g_samples.size());
      g_sample_count = std::min(g_sample_count + 1, int(g_samples.size()));
    }

    void SetGoal(int logo, bool select)
    {
      g_goal_select.store(select, std::memory_order_relaxed);
      g_goal_ms.store(NowMs(), std::memory_order_relaxed);
      g_goal.store(logo, std::memory_order_release);
    }

    // Restore script camera targets after dragging
    void EndDrag(uint8_t *base, uint32_t cam)
    {
      if (!g_dragging)
        return;

      g_dragging = false;
      g_fling = false;
      g_follow.store(-1, std::memory_order_relaxed);
      StoreVec(base, cam + kAtTarget, g_saved_at);
      StoreVec(base, cam + kEyeTarget, g_saved_eye);
    }

    // Array element {value, type}, using relative offset at +12; 0 if invalid
    uint32_t Element(uint8_t *base, uint32_t array, int index)
    {
      if (!GuestAddr(array) || index < 0)
        return 0;

      const uint32_t count = Load32(base, array + 8);

      if (count > 64 || uint32_t(index) >= count)
        return 0;

      return uint32_t(int32_t(array) + int32_t(Load32(base, array + 12))) + 8 * uint32_t(index);
    }

    // Temporarily redirect the left link from `from` to `to` to reuse native selection behavior; 0 on failure
    uint32_t Jump(uint8_t *base, uint32_t vm, int from, int to)
    {
      if (from < 0 || from >= kLogos || to < 0 || to >= kLogos || g_relink.at)
        return 0;

      const uint32_t types = Load32(base, vm + 0x10), values = Load32(base, vm + kVmValues);

      if (!types || !values || *GuestPtr(base, types + uint32_t(kSlotTable)) != 6)
        return 0;

      const uint32_t entry = Element(base, Load32(base, values + 4 * uint32_t(kSlotTable)), from);

      if (!entry || Load32(base, entry + 4) != 6)
        return 0;

      const uint32_t name = Element(base, Load32(base, entry), 0), left = Element(base, Load32(base, entry), 1);

      if (!left || !name || Load32(base, left + 4) != kTypeHash)
        return 0;

      g_relink = {vm, left, Load32(base, left)};
      Store32(base, left, kNameHash[to]);
      return kLeft;
    }

    // First event on the shortest navigation path (0: none)
    uint32_t FirstStep(int from, int to)
    {
      if (from < 0 || from >= kLogos || to < 0 || to >= kLogos)
        return 0;

      std::array<int, kLogos> first{};
      first.fill(-1);
      std::array<bool, kLogos> seen{};
      std::array<int, kLogos> queue{};
      int head = 0, tail = 0;
      seen[from] = true;
      queue[tail++] = from;

      while (head < tail)
      {
        const int n = queue[head++];

        for (int d = 0; d < 4; ++d)
        {
          const int next = kNext[n][d];

          if (next < 0 || seen[next])
            continue;

          seen[next] = true;
          first[next] = n == from ? d : first[n];

          if (next == to)
            return kEvents[first[next]];

          queue[tail++] = next;
        }
      }

      return 0;
    }
  }

  void ScriptStarted(uint32_t module)
  {
    g_module.store(module, std::memory_order_relaxed);
    g_started_ms.store(NowMs(), std::memory_order_relaxed);

    for (int i = 0; i < kLogos; ++i)
    {
      g_cam[i].store(0, std::memory_order_relaxed);
      g_loc[i].store(0, std::memory_order_relaxed);
      g_logo[i].store(0, std::memory_order_relaxed);
    }

    g_goal.store(-1, std::memory_order_relaxed);
    g_follow.store(-1, std::memory_order_relaxed);
    g_selected.store(-1, std::memory_order_relaxed);
    g_relink = {}; // Old table invalidated
    g_map_idle.store(false, std::memory_order_relaxed);
    g_read_ms.store(0, std::memory_order_relaxed);
    g_reset.store(true, std::memory_order_release);

    {
      std::lock_guard lock(g_mutex);
      g_gesture = {};
      g_tap = {};
    }
  }

  void ObjectFound(uint32_t module, uint32_t name_hash, uint32_t object)
  {
    if (!module || module != g_module.load(std::memory_order_relaxed) || !object)
      return;

    for (int i = 0; i < kLogos; ++i)
    {
      if (name_hash == kCamHash[i])
        g_cam[i].store(object, std::memory_order_relaxed);
      else if (name_hash == kLocHash[i])
        g_loc[i].store(object, std::memory_order_relaxed);
      else if (name_hash == kLogoHash[i] || name_hash == kLockedHash[i])
        g_logo[i].store(object, std::memory_order_relaxed);
    }
  }

  bool MapRead(uint8_t *base, uint32_t vm, uint32_t result)
  {
    if (!vm || !result)
      return false;

    const int64_t now = NowMs();
    const bool idle = !Slot(base, vm, kSlotPicked) && !Slot(base, vm, kSlotLeaving);
    g_read_ms.store(now, std::memory_order_relaxed);
    g_map_idle.store(idle, std::memory_order_relaxed);

    // Restore the previous navigation link
    if (g_relink.at)
    {
      if (g_relink.vm == vm)
        Store32(base, g_relink.at, g_relink.value);

      g_relink = {};
    }

    const int selected = Slot(base, vm, kSlotSelected);
    g_selected.store(selected, std::memory_order_relaxed);
    const int goal = g_goal.load(std::memory_order_acquire);

    // Select the centred logo during drag using native highlights
    if (goal < 0)
    {
      const int follow = g_follow.load(std::memory_order_relaxed);

      if (!idle || follow < 0 || follow == selected || Load32(base, result))
        return false;

      const uint32_t event = Jump(base, vm, selected, follow);

      if (!event)
        return false;

      REXLOG_INFO("[sst-planet] centred: {} selected (was {})", kNames[follow], selected >= 0 && selected < kLogos ? kNames[selected] : "?");
      Store32(base, result, event);
      Store32(base, result + 4, kTypeHash);
      return true;
    }

    if (!idle || now - g_goal_ms.load(std::memory_order_relaxed) > 4000)
    {
      g_goal.store(-1, std::memory_order_relaxed);
      REXLOG_INFO("[sst-planet] walk to {} dropped ({})", kNames[goal], idle ? "too long" : "the map is being left");
      return false;
    }

    if (Load32(base, result))
      return false; // Defer until the next read if an event is pending

    const int at = selected;
    uint32_t event = 0;

    if (at == goal)
    {
      g_goal.store(-1, std::memory_order_relaxed);

      if (g_goal_select.load(std::memory_order_relaxed) && goal != kPlanetLogo)
        event = kSelect;
    }
    else
    {
      event = Jump(base, vm, at, goal);

      if (!event)
        event = FirstStep(at, goal); // Fallback to navigation links

      if (!event)
      {
        g_goal.store(-1, std::memory_order_relaxed);
        REXLOG_INFO("[sst-planet] no walk from {} to {}", at, kNames[goal]);
      }
    }

    if (!event)
      return false;

    const int dir = event == kSelect ? -1 : int(std::find(std::begin(kEvents), std::end(kEvents), event) - std::begin(kEvents));
    REXLOG_INFO("[sst-planet] walk to {}: {} (on {})", kNames[goal], dir < 0 ? "select" : kEventNames[dir], at >= 0 && at < kLogos ? kNames[at] : "?");
    Store32(base, result, event);
    Store32(base, result + 4, kTypeHash);
    return true;
  }

  bool Pan(int slot, float fx, float fy, int phase)
  {
    if (slot < 0 || slot > 1)
      return false;

    std::lock_guard lock(g_mutex);
    Gesture &g = g_gesture;
    Finger &f = g.finger[slot];

    if (phase == 0)
    {
      if (!TouchInUse() || !MapUp())
        return false;

      // Start a new gesture
      if (!g.finger[0].down && !g.finger[1].down)
      {
        g.moved = false;
        g.x0 = fx;
        g.y0 = fy;
      }

      f = {true, fx, fy};
      g.moved = g.moved || (g.finger[0].down && g.finger[1].down); // Two fingers rotate, never tap
      ++g.epoch;
      return true;
    }

    if (!f.down)
      return false;

    if (phase == 2)
    {
      f.down = false;
      ++g.epoch;
      return g.moved;
    }

    f.x = fx;
    f.y = fy;

    if (!g.moved)
    {
      const float dx = (fx - g.x0) * touch::FrameAspect(), dy = fy - g.y0;
      g.moved = dx * dx + dy * dy > kDragStart * kDragStart;
    }

    return g.moved;
  }

  bool Tap(float lx, float fy)
  {
    if (!TouchInUse() || !MapUp())
      return false;

    const float aspect = touch::FrameAspect();
    std::lock_guard lock(g_mutex);
    g_tap = {true, 0.5f + (lx - 0.5f) * (16.0f / 9.0f) / aspect, fy};
    return true;
  }

  // Before camera update (sub_82246098): apply drag and hit-test taps using the last frame
  void BeforeUpdate(uint8_t *base, uint32_t cam)
  {
    if (g_reset.exchange(false, std::memory_order_acquire))
    {
      g_dragging = false;
      g_fling = false;
      g_matrix_valid = false;
    }

    if (!Enabled() || !MapUp())
    {
      g_dragging = false; // Return to game camera when map is inactive
      g_fling = false;
      return;
    }

    const bool touch_on = touch::Active();

    // Resume controller navigation at the nearest logo
    if (g_dragging && !touch_on)
    {
      const int nearest = Nearest(base, LoadVec(base, cam + kAt));
      EndDrag(base, cam);

      if (nearest >= 0)
      {
        SetGoal(nearest, false);
        REXLOG_INFO("[sst-planet] controller used: back to its navigation, centred on {}", kNames[nearest]);
      }

      return;
    }

    Gesture gesture;
    TapRequest tap;
    {
      std::lock_guard lock(g_mutex);
      gesture = g_gesture;
      tap = g_tap;
      g_tap.pending = false;
    }

    const double now = NowMs() / 1000.0;
    const float dt = float(std::clamp(now - g_last_update, 0.0, 0.1));
    g_last_update = now;
    const bool down = gesture.finger[0].down || gesture.finger[1].down;
    const bool lifted = g_was_down && !down;
    g_was_down = down;

    // Reset finger positions when the gesture changes
    const bool restart = gesture.epoch != g_applied_epoch;

    if (restart)
    {
      g_applied_epoch = gesture.epoch;
      g_applied[0] = gesture.finger[0];
      g_applied[1] = gesture.finger[1];
    }

    if (!touch_on || !g_matrix_valid)
      return;

    if (tap.pending)
    {
      float distance = 0, radius = 0;
      const int logo = TappedLogo(base, tap.fx, tap.fy, distance, radius);

      if (logo >= 0)
      {
        EndDrag(base, cam);
        SetGoal(logo, true);
        REXLOG_INFO("[sst-planet] tap at {:.3f}, {:.3f}: {} ({:.2f} of its {:.3f})", tap.fx, tap.fy, kNames[logo], distance, radius);
      }
      else
        REXLOG_INFO("[sst-planet] tap at {:.3f}, {:.3f}: no logo (nearest {:.2f} of its {:.3f} away)", tap.fx, tap.fy, distance, radius);

      return;
    }

    Vec eye = LoadVec(base, cam + kEye), at = LoadVec(base, cam + kAt);

    if (!Finite(eye) || !Finite(at))
      return;

    const float span = std::max(1.0f, std::sqrt((eye.x - at.x) * (eye.x - at.x) + (eye.z - at.z) * (eye.z - at.z) + (eye.y - at.y) * (eye.y - at.y)));

    // Touch stops a fling; releasing a fast drag starts one
    if (down)
      g_fling = false;
    else if (lifted && g_dragging && gesture.moved && g_sample_count >= 2)
    {
      const Sample &last = g_samples[(g_sample_next + g_samples.size() - 1) % g_samples.size()];
      const Sample *first = &last;

      for (int i = 2; i <= g_sample_count; ++i)
      {
        const Sample &sample = g_samples[(g_sample_next + g_samples.size() - i) % g_samples.size()];

        if (last.t - sample.t > kFlingWindow)
          break;

        first = &sample;
      }

      const double window = last.t - first->t;

      if (window > 0.02 && now - last.t < 0.06)
      {
        float vx = float((last.x - first->x) / window), vz = float((last.z - first->z) / window);
        const float speed = std::sqrt(vx * vx + vz * vz);

        if (speed > kFlingMax * span)
        {
          vx *= kFlingMax * span / speed;
          vz *= kFlingMax * span / speed;
        }

        if (speed > kFlingMin * span)
        {
          g_fling = true;
          g_fling_vx = vx;
          g_fling_vz = vz;
          REXLOG_INFO("[sst-planet] fling: {:.0f} a second ({:.1f} eye distances)", std::min(speed, kFlingMax * span), std::min(speed, kFlingMax * span) / span);
        }
      }
    }

    if (down && restart)
      g_sample_count = 0; // Reset velocity samples on finger change

    float dx = 0, dz = 0, turn = 0;
    Vec pivot = at;
    bool clamp_fling = false;

    if (g_fling && g_dragging && !down)
    {
      dx = g_fling_vx * dt;
      dz = g_fling_vz * dt;
      const float decay = std::exp(-dt / kFlingDecay);
      g_fling_vx *= decay;
      g_fling_vz *= decay;
      clamp_fling = true;

      if (std::sqrt(g_fling_vx * g_fling_vx + g_fling_vz * g_fling_vz) < kFlingStop * span)
        g_fling = false;
    }
    else if (down && gesture.moved && !restart)
    {
      const Finger *now_f = gesture.finger, *was = g_applied;
      const bool two = now_f[0].down && now_f[1].down;

      // Pan on the look-at plane; two fingers pan and rotate about their midpoint
      const float ax = two ? (was[0].x + was[1].x) * 0.5f : now_f[0].down ? was[0].x
                                                                          : was[1].x;
      const float ay = two ? (was[0].y + was[1].y) * 0.5f : now_f[0].down ? was[0].y
                                                                          : was[1].y;
      const float bx = two ? (now_f[0].x + now_f[1].x) * 0.5f : now_f[0].down ? now_f[0].x
                                                                              : now_f[1].x;
      const float by = two ? (now_f[0].y + now_f[1].y) * 0.5f : now_f[0].down ? now_f[0].y
                                                                              : now_f[1].y;
      Vec from, to;

      if (Unproject(ax, ay, at.y, from) && Unproject(bx, by, at.y, to))
      {
        dx = from.x - to.x;
        dz = from.z - to.z;
        pivot = from;
      }

      Vec w0, w1, n0, n1;

      if (two && Unproject(was[0].x, was[0].y, at.y, w0) && Unproject(was[1].x, was[1].y, at.y, w1) && Unproject(now_f[0].x, now_f[0].y, at.y, n0) && Unproject(now_f[1].x, now_f[1].y, at.y, n1))
      {
        const float before = std::atan2(w1.z - w0.z, w1.x - w0.x), after = std::atan2(n1.z - n0.z, n1.x - n0.x);
        turn = before - after;

        while (turn > 3.14159265f)
          turn -= 6.28318531f;

        while (turn < -3.14159265f)
          turn += 6.28318531f;

        turn = std::clamp(turn, -kTurnMaxStep, kTurnMaxStep);
      }

      g_applied[0] = gesture.finger[0];
      g_applied[1] = gesture.finger[1];
    }

    if (g_dragging)
      Follow(base);

    if (dx == 0 && dz == 0 && turn == 0)
    {
      if (down && g_dragging)
        Record(now, at);

      return;
    }

    if (!g_dragging)
    {
      g_dragging = true;
      g_saved_at = LoadVec(base, cam + kAtTarget);
      g_saved_eye = LoadVec(base, cam + kEyeTarget);
      g_goal.store(-1, std::memory_order_relaxed);
      g_sample_count = 0;
      REXLOG_INFO("[sst-planet] map dragged (looking at {:.0f}, {:.0f}, {:.0f})", at.x, at.y, at.z);
    }

    // Limit movement near the horizon
    const float step = std::sqrt(dx * dx + dz * dz);

    if (step > span)
    {
      dx *= span / step;
      dz *= span / step;
    }

    eye.x += dx;
    eye.z += dz;
    at.x += dx;
    at.z += dz;

    // Rotate eye and look-at around the vertical axis through the gesture midpoint
    if (turn != 0)
    {
      const float c = std::cos(turn), sn = std::sin(turn);
      const auto rotate = [&](Vec &v)
      {
        const float x = v.x - pivot.x, z = v.z - pivot.z;
        v.x = pivot.x + x * c - z * sn;
        v.z = pivot.z + x * sn + z * c;
      };
      rotate(eye);
      rotate(at);
    }

    // Clamp to logo bounds and stop fling velocity at edges
    float x0, x1, z0, z1;

    if (Area(base, x0, x1, z0, z1))
    {
      const float cx = std::clamp(at.x, x0, x1) - at.x, cz = std::clamp(at.z, z0, z1) - at.z;
      eye.x += cx;
      eye.z += cz;
      at.x += cx;
      at.z += cz;

      if (clamp_fling && cx != 0)
        g_fling_vx = 0;

      if (clamp_fling && cz != 0)
        g_fling_vz = 0;
    }

    StoreVec(base, cam + kEye, eye);
    StoreVec(base, cam + kAt, at);
    StoreVec(base, cam + kEyeTarget, eye);
    StoreVec(base, cam + kAtTarget, at);

    if (down)
      Record(now, at);
  }

  // Save new script targets during drag without moving the camera
  void TargetSet(uint8_t *base, uint32_t cam, uint32_t offset, bool after)
  {
    static Vec s_before;

    if (!after)
    {
      s_before = LoadVec(base, cam + offset);
      return;
    }

    if (!g_dragging)
      return;

    (offset == kAtTarget ? g_saved_at : g_saved_eye) = LoadVec(base, cam + offset);
    StoreVec(base, cam + offset, s_before);
  }

  // Cache view-projection and inverse for next frame's taps and drags
  void AfterUpdate(uint8_t *base, uint32_t cam)
  {
    if (!Enabled())
      return;

    float view[16], proj[16];

    for (int i = 0; i < 16; ++i)
    {
      view[i] = LoadF(base, cam + kView + 4 * i);
      proj[i] = LoadF(base, cam + kProj + 4 * i);
    }

    // Detect matrix convention by projecting the look-at point to frame centre
    const Vec at = LoadVec(base, cam + kAt);
    float rows[16], cols[16], sx, sy;
    Multiply(view, proj, rows);
    Multiply(proj, view, cols);
    bool row = true;

    if (Project(rows, true, at, sx, sy) && std::fabs(sx - 0.5f) < 0.05f && std::fabs(sy - 0.5f) < 0.05f)
      row = true;
    else if (Project(cols, false, at, sx, sy) && std::fabs(sx - 0.5f) < 0.05f && std::fabs(sy - 0.5f) < 0.05f)
      row = false;
    else
    {
      g_matrix_valid = false;
      return;
    }

    const float *m = row ? rows : cols;

    if (!Invert(m, g_inverse))
    {
      g_matrix_valid = false;
      return;
    }

    std::copy(m, m + 16, g_matrix);
    g_row_vectors = row;
    g_matrix_valid = true;

    if (std::fabs(proj[0]) > 1e-6f && std::isfinite(proj[5] / proj[0]))
      g_aspect = std::fabs(proj[5] / proj[0]);
  }
}

// MapScreenCamera update (vtable 821040F8 + 0x10; r3: camera)
extern "C" REX_FUNC(sub_82246098)
{
  const uint32_t cam = ctx.r3.u32;
  sst::menu::planet::BeforeUpdate(base, cam);
  __imp__sub_82246098(ctx, base);
  sst::menu::planet::AfterUpdate(base, cam);
}

// MapScreenCamera targets (vtable +0x18: look-at +224; +0x1C: eye +256). Defer 9:122 / 9:140 target changes during drag.
extern "C" void __imp__sub_82246080(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82246068(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_82246080)
{
  const uint32_t cam = ctx.r3.u32;
  sst::menu::planet::TargetSet(base, cam, 224, false);
  __imp__sub_82246080(ctx, base);
  sst::menu::planet::TargetSet(base, cam, 224, true);
}

extern "C" REX_FUNC(sub_82246068)
{
  const uint32_t cam = ctx.r3.u32;
  sst::menu::planet::TargetSet(base, cam, 256, false);
  __imp__sub_82246068(ctx, base);
  sst::menu::planet::TargetSet(base, cam, 256, true);
}