#pragma once

#include "math.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"

#include <glm/gtx/norm.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace atl
{

class TilePlanner
{
public:
  template <typename AssetView>
  TilePlan plan(
    std::span<const NodeCoords> leaves,
    const AssetView& assets,
    const glm::dvec3& cameraPosition,
    TimePoint now,
    std::uint32_t maxSourceLevel = std::numeric_limits<std::uint32_t>::max()) const
  {
    TilePlan output;
    output.visibleTiles.reserve(leaves.size());
    std::unordered_map<NodeCoords, TileRequest, NodeCoordsHasher> requests;

    for (const NodeCoords leaf : leaves)
    {
      const std::uint32_t targetLevel = std::min(leaf.level, maxSourceLevel);
      std::optional<NodeCoords> source;
      for (std::uint32_t level = targetLevel; level > 0; --level)
      {
        const NodeCoords candidate{level, leaf.x >> (leaf.level - level), leaf.y >> (leaf.level - level)};
        if (assets.isResident(candidate))
        {
          source = candidate;
          output.visibleTiles.push_back({.geometry = leaf, .textureSource = candidate});
          break;
        }
      }

      const std::uint32_t firstRequestedLevel = source.has_value() ? source->level + 1 : 1;
      const TileRequestClass requestClass =
        source.has_value() ? TileRequestClass::Refinement : TileRequestClass::Fallback;
      for (std::uint32_t level = firstRequestedLevel; level <= targetLevel; ++level)
      {
        const NodeCoords candidate{level, leaf.x >> (leaf.level - level), leaf.y >> (leaf.level - level)};
        if (!assets.canRequest(candidate, now))
        {
          continue;
        }

        const glm::dvec3 tileCenter = tileToECEF(candidate.level, candidate.x + 0.5, candidate.y + 0.5);
        const TileRequest request{candidate, requestClass, glm::distance2(cameraPosition, tileCenter)};
        const auto [it, inserted] = requests.try_emplace(candidate, request);
        if (!inserted)
        {
          it->second.distanceSq = std::min(it->second.distanceSq, request.distanceSq);
          if (request.requestClass == TileRequestClass::Fallback)
          {
            it->second.requestClass = TileRequestClass::Fallback;
          }
        }
      }
    }

    output.requests.reserve(requests.size());
    for (const auto& [_, request] : requests)
    {
      output.requests.push_back(request);
    }
    std::sort(
      output.requests.begin(),
      output.requests.end(),
      [](const TileRequest& lhs, const TileRequest& rhs)
      {
        if (lhs.requestClass != rhs.requestClass)
        {
          return lhs.requestClass == TileRequestClass::Fallback;
        }
        if (lhs.coords.level != rhs.coords.level)
        {
          // Both classes order deepest-first: the finest available source is the one that shows
          // detail, so a cold region's coarse fillers must not starve its deepest tiles behind
          // the front of the fetch queue (e.g. terrarium z12-15 arriving after a whole z1-z11 chain).
          return lhs.coords.level > rhs.coords.level;
        }
        if (lhs.distanceSq != rhs.distanceSq)
        {
          return lhs.distanceSq < rhs.distanceSq;
        }
        if (lhs.coords.x != rhs.coords.x)
        {
          return lhs.coords.x < rhs.coords.x;
        }
        return lhs.coords.y < rhs.coords.y;
      });

    return output;
  }
};

} // namespace atl
