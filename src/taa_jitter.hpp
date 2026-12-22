// The camera's jitter while DLSS runs (docs/recon.md, "Stage 3, round 4" and "The order of the jitter"). The game jitters
// through the first 8 points of the Halton(2, 3) series, enough for its TAA and for DLAA. While DLSS upscales, so few leave
// a dot pattern on static detail, and a cycle longer than the DLSS model's memory makes thin distant detail shimmer in step
// with it. So the add-on brings its own positions (ChooseJitter in addon.cpp).
//
// The position is Halton(counter + 1) - 0.5 of the TAA filter's counter (+0x124), which goes up by one at every TAA and
// starts again at the cycle length (+0x64). The filter (GXBS::GXAntiAliasingFilter) copies its settings from the area's
// graphics parameters every frame (0x141AD8F90) unless its byte +0x8 is set. So the add-on sets that byte and a cycle of
// 2048 points, and writes the counter after every TAA. Afterwards it clears the byte, and the game's settings apply again.
// The filters are found in the heaps by their vtable, which the add-on looks up through the game's RTTI because game
// updates move it (0x142F242B8 in 2.7.1.0, 0x142F26558 in 2.7.2.0).
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace erdlss {

// Point `index` (from 1) of the Halton series with this base, from 0 to 1.
float Halton(uint32_t index, uint32_t base);

// Positions for the camera, one per frame, as numbers in the game's series (from 1): the points closest to the places wanted,
// all within 0.02 render pixels. CheckJitterSets in tests/regressions.cpp has the recipes.
namespace jitter_sets {
// On slanted lines: no two of the twelve share a row or a column, and at 50% every output pixel holds three.
inline constexpr uint32_t kSlanted12[] = {1328, 1786, 1711, 738, 1145, 71, 1041, 556, 1668, 211, 1454, 813};
// Even grids, columns x rows. The camera changes halves sideways every frame and goes down row by row.
inline constexpr uint32_t kGrid4x4[] = {516,  901,  70,   455, 1144, 1285, 1670, 327,
                                        1528, 1913, 1542, 379, 644,  1785, 1594, 1159};
inline constexpr uint32_t kGrid6x3[] = {552, 553,  770,  579, 1174, 1175, 40,   41,   66,
                                        67,  662, 1335, 1256, 201, 1660, 1661, 1254, 1255};
inline constexpr uint32_t kGrid6x4[] = {840,  1225, 1852, 131,  1974, 1495, 232,  617, 1218, 253, 1366, 1751,
                                        1576, 25,   1346, 1731, 982,  151,  1832, 489, 1468, 637, 374,  1623};
}  // namespace jitter_sets

class TaaJitter {
 public:
  static constexpr uint32_t kSeries = 2047;  // the highest number a position can have

  ~TaaJitter();
  // Once per frame: the camera goes through these positions, again and again, or with none through the game's own. Starts a
  // background search for the TAA filters the first time it is needed (and again if they disappear).
  void Apply(std::span<const uint32_t> numbers);
  // At the TAA, once the counter has been read for this frame: chooses the next frame's position.
  void Advance();
  // After how many TAAs the jitter repeats.
  uint32_t steps() const { return steps_.load(std::memory_order_relaxed); }
  std::string status() const;
  // The first TAA filter's jitter counter (+0x124), cycle length (+0x64) and its two-frames-per-position flag (+0x10).
  bool ReadCounter(uint32_t* counter, uint32_t* phases, bool* doubled) const;
  // The filter class's vtable in a mapped eldenring.exe image (the running game's, or a file mapped as an image by
  // the regression checks), or 0 unless its RTTI names exactly one.
  static uintptr_t FindVtable(const uint8_t* module);

 private:
  void Search();
  static bool IsTaaFilter(uintptr_t filter, uintptr_t vtable);

  mutable std::mutex mutex_;
  std::vector<uintptr_t> filters_;  // TAA filters found by the last search
  std::thread search_;
  std::atomic<bool> searching_{false};
  bool held_ = false;  // the filters' settings are held
  std::vector<uint32_t> numbers_;  // the positions to go through
  size_t step_ = 0;
  static constexpr uint32_t kGameSteps = 8;
  std::atomic<uint32_t> steps_{kGameSteps};
  uint64_t searches_ = 0;
  uintptr_t vtable_ = 0;            // written by the first search
  bool vtable_searched_ = false;
};

}  // namespace erdlss
