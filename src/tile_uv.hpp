#pragma once

#include "components.hpp"
#include "quadtree.hpp"

#include <cassert>
#include <cmath>

namespace atl
{

inline component::UVTransform calculateTileUVTransform(const NodeCoords& geometry, const NodeCoords& source)
{
  assert(source.level <= geometry.level);
  const std::uint32_t levelDiff = geometry.level - source.level;
  assert((geometry.x >> levelDiff) == source.x);
  assert((geometry.y >> levelDiff) == source.y);

  const float scale = std::ldexp(1.0f, -static_cast<int>(levelDiff));
  return {
    .scale = {scale, scale},
    .offset =
      {
        static_cast<float>(geometry.x - (source.x << levelDiff)) * scale,
        static_cast<float>(geometry.y - (source.y << levelDiff)) * scale,
      },
  };
}

} // namespace atl
