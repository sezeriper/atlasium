#pragma once

#include "math.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"

#include <glm/gtx/norm.hpp>

#include <algorithm>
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
    std::span<const NodeCoords> targets, const AssetView& assets, const glm::dvec3& cameraPosition, TimePoint now) const
  {
    TilePlan output;
    plan(targets, assets, cameraPosition, now, output);
    return output;
  }

  template <typename AssetView>
  void plan(
    std::span<const NodeCoords> targets,
    const AssetView& assets,
    const glm::dvec3& cameraPosition,
    TimePoint now,
    TilePlan& output) const
  {
    output.resolvedSources.clear();
    output.requests.clear();
    output.resolvedSources.reserve(targets.size());
    std::unordered_map<TileKey, TileRequest, TileKeyHasher> requests;

    for (const NodeCoords target : targets)
    {
      std::optional<NodeCoords> source;
      for (std::uint32_t level = target.level; level > 0; --level)
      {
        const NodeCoords candidate{level, target.x >> (target.level - level), target.y >> (target.level - level)};
        if (assets.isResident(candidate))
        {
          source = candidate;
          output.resolvedSources.push_back({.target = target, .source = candidate});
          break;
        }
      }

      const std::uint32_t firstRequestedLevel = source.has_value() ? source->level + 1 : 1;
      const TileRequestClass requestClass =
        source.has_value() ? TileRequestClass::Refinement : TileRequestClass::Fallback;
      for (std::uint32_t level = firstRequestedLevel; level <= target.level; ++level)
      {
        const NodeCoords candidate{level, target.x >> (target.level - level), target.y >> (target.level - level)};
        if (!assets.canRequest(candidate, now))
        {
          continue;
        }

        const TileRequest request{candidate, requestClass, 0.0};
        const auto [it, inserted] = requests.try_emplace(tileKey(candidate), request);
        if (!inserted)
        {
          if (request.requestClass == TileRequestClass::Fallback)
          {
            it->second.requestClass = TileRequestClass::Fallback;
          }
        }
      }
    }

    std::sort(
      output.resolvedSources.begin(), output.resolvedSources.end(),
      [](const ResolvedTileSource& lhs, const ResolvedTileSource& rhs)
      { return tileKey(lhs.target) < tileKey(rhs.target); });

    output.requests.reserve(requests.size());
    for (auto& [_, request] : requests)
    {
      const glm::dvec3 tileCenter = tileToECEF(request.coords.level, request.coords.x + 0.5, request.coords.y + 0.5);
      request.distanceSq = glm::distance2(cameraPosition, tileCenter);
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

  }
};

} // namespace atl
