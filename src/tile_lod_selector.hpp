#pragma once

#include "camera.hpp"
#include "quadtree.hpp"

#include <vector>

namespace atl
{

class TileLodSelector
{
public:
  std::vector<NodeCoords> selectVisibleLeaves(const Camera& camera) const;
};

} // namespace atl
