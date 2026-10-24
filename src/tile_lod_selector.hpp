#pragma once

#include "camera.hpp"
#include "quadtree.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace atl
{

struct TileLodPolicy
{
  double maxScreenSpaceErrorPx;
  std::uint32_t maxLevel;
  std::size_t maxSourceTiles = std::numeric_limits<std::size_t>::max();
};

struct TileRenderSelection
{
  NodeCoords geometry;
  NodeCoords imageryTarget;
  NodeCoords terrainTarget;
};

struct TileLodSelection
{
  std::vector<TileRenderSelection> renderTiles;
  std::vector<NodeCoords> imageryTargets;
  std::vector<NodeCoords> terrainTargets;
};

class TileLodSelector
{
public:
  TileLodSelection selectVisibleTiles(
    const Camera& camera, TileLodPolicy imageryPolicy, TileLodPolicy terrainPolicy) const;
  void selectVisibleTiles(
    const Camera& camera, TileLodPolicy imageryPolicy, TileLodPolicy terrainPolicy, TileLodSelection& output) const;
};

} // namespace atl
