#include "tile_lod_selector.hpp"

#include "culling.hpp"
#include "lru_cache.hpp"
#include "math.hpp"
#include "tile_generator.hpp"
#include "time.hpp"

#include <glm/gtx/norm.hpp>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace atl
{

namespace
{

constexpr double MIN_DISTANCE_METERS = 1e-4; // div-by-zero guard; mirrors CesiumMath.EPSILON7 clamping

// Projected error, in pixels, of a tile with intrinsic geometricError when viewed from distance under camera.
// Mirrors Cesium's Cesium3DTile.getScreenSpaceError perspective formula; zero-error tiles never refine further.
static double computeScreenSpaceError(double geometricErrorMeters, double distanceMeters, double projectionScale)
{
  if (geometricErrorMeters <= 0.0)
  {
    return 0.0; // leaves have no further detail; mirror Cesium's geometryError==0 shortcut
  }
  return geometricErrorMeters * projectionScale / glm::max(distanceMeters, MIN_DISTANCE_METERS);
}

struct LooseCullingVolume
{
  BoundingSphere sphere;       // unpadded loose sphere; SSE refinement math must use this one
  BoundingSphere paddedSphere; // sphere + TERRAIN_MAX_HEIGHT_METERS: displaced peaks stay visible
  glm::dvec3 horizonCullingPoint;
};

// The loose culling sphere for a tile is *separable*: for a fixed latitude band (zoom, y) the
// horizontal radius, Z coordinate, and sphere radius are identical across every longitude x
// (verified bit-identical over 32 longitudes). Only the horizontal direction rotates with the
// tile's center longitude. So we cache the latitude-band scalars once and build each tile's sphere
// from a single cos/sin of the center longitude instead of recomputing 5 ellipsoid corners.
struct LatBandKey
{
  std::uint32_t level;
  std::uint32_t y;
};
inline bool operator==(const LatBandKey& a, const LatBandKey& b) { return a.level == b.level && a.y == b.y; }
struct LatBandKeyHasher
{
  std::size_t operator()(const LatBandKey& k) const
  {
    // Fold into a NodeCoords and reuse the Morton+splitmix hash (x unused).
    return NodeCoordsHasher{}({k.level, 0u, k.y});
  }
};

struct LatBandScalars
{
  double xyRadius = 0.0; // N(lat)·cos(lat) at the tile's center latitude
  double z = 0.0;        // N(lat)·(1-e²)·sin(lat) at the center latitude
  double radius = 0.0;   // loose sphere radius, equal across all longitudes
};

// Computes the latitude-band scalars at a reference longitude (x within the band) and caches them.
LatBandScalars latBandScalars(std::uint32_t level, std::uint32_t y, TimePoint now)
{
  thread_local LRUCache<LatBandKey, LatBandScalars, 4096, LatBandKeyHasher, 16> cache;
  if (const auto cached = cache.get({level, y}, now); cached.has_value())
  {
    return *cached;
  }

  // Build the sphere at x=0 (any longitude gives the same xyRadius/z/radius), extract the scalars.
  const BoundingSphere sphere = generateBoundingSphereLoose(level, 0, y);
  LatBandScalars scalars{
    .xyRadius = glm::length(glm::dvec2(sphere.position.x, sphere.position.y)),
    .z = sphere.position.z,
    .radius = sphere.radius,
  };
  cache.insert({level, y}, scalars, now);
  return scalars;
}

// Reconstructs the loose culling volume cheaply: latitude-band scalars (cached once per (zoom, y))
// plus a per-tile cos/sin of the center longitude. Horizon point is derived from the sphere.
LooseCullingVolume buildLooseCullingVolume(NodeCoords coords, TimePoint now)
{
  const LatBandScalars band = latBandScalars(coords.level, coords.y, now);
  const double lonCenter = std::ldexp(static_cast<double>(coords.x) + 0.5, -static_cast<int>(coords.level)) * 2.0 * PI - PI;
  const glm::dvec3 center{band.xyRadius * glm::cos(lonCenter), band.xyRadius * glm::sin(lonCenter), band.z};
  const BoundingSphere sphere{center, band.radius};
  return LooseCullingVolume{
    sphere, {sphere.position, sphere.radius + TERRAIN_MAX_HEIGHT_METERS}, generateHorizonCullingPointLoose(sphere)};
}

// Shared culling volume for a quadtree node. A coord-keyed cache returns the completed volume
// immediately on the repeated per-frame (refine + emit) calls; a miss is built cheaply from the
// cached latitude-band scalars.
LooseCullingVolume looseCullingVolume(NodeCoords coords, TimePoint now)
{
  thread_local LRUCache<NodeCoords, LooseCullingVolume, 8192, NodeCoordsHasher, 16> cache;
  if (const auto cached = cache.get(coords, now); cached.has_value())
  {
    return *cached;
  }
  LooseCullingVolume volume = buildLooseCullingVolume(coords, now);
  cache.insert(coords, volume, now);
  return volume;
}

NodeCoords ancestorAtLevel(NodeCoords coords, std::uint32_t level)
{
  assert(level >= 1 && level <= coords.level);
  const std::uint32_t shift = coords.level - level;
  return {level, coords.x >> shift, coords.y >> shift};
}

template <NodeCoords TileRenderSelection::* Target>
void limitSourceTargets(
  std::vector<NodeCoords>& targets,
  std::vector<TileRenderSelection>& renderTiles,
  std::size_t maxSourceTiles,
  const glm::dvec3& cameraPosition,
  TimePoint cacheNow)
{
  if (targets.size() <= maxSourceTiles)
  {
    return;
  }

  // First guarantee complete coverage with the deepest uniform ancestor level that fits.
  // Then spend every remaining slot on exact desired targets, nearest first. Overlapping base
  // ancestors and exact descendants are intentional: far render tiles retain coarse coverage
  // while near tiles approach the requested SSE. Render geometry remains unchanged.
  std::vector<NodeCoords> desiredTargets = std::move(targets);
  std::uint32_t baseLevel = 1;
  for (const NodeCoords target : desiredTargets)
  {
    baseLevel = std::max(baseLevel, target.level);
  }

  std::unordered_set<NodeCoords, NodeCoordsHasher> baseTargets;
  baseTargets.reserve(desiredTargets.size());
  for (;;)
  {
    baseTargets.clear();
    for (const NodeCoords target : desiredTargets)
    {
      baseTargets.insert(ancestorAtLevel(target, std::min(target.level, baseLevel)));
    }
    if (baseTargets.size() <= maxSourceTiles || baseLevel == 1)
    {
      break;
    }
    --baseLevel;
  }
  assert(baseTargets.size() <= maxSourceTiles);

  struct RankedTarget
  {
    NodeCoords coords;
    double distanceSq;
  };
  std::vector<RankedTarget> rankedTargets;
  rankedTargets.reserve(desiredTargets.size());
  for (const NodeCoords target : desiredTargets)
  {
    const LooseCullingVolume volume = looseCullingVolume(target, cacheNow);
    rankedTargets.push_back({target, glm::distance2(cameraPosition, volume.sphere.position)});
  }
  const auto closer = [](const RankedTarget& lhs, const RankedTarget& rhs)
  {
    if (lhs.distanceSq != rhs.distanceSq)
    {
      return lhs.distanceSq < rhs.distanceSq;
    }
    if (lhs.coords.level != rhs.coords.level)
    {
      return lhs.coords.level > rhs.coords.level;
    }
    if (lhs.coords.x != rhs.coords.x)
    {
      return lhs.coords.x < rhs.coords.x;
    }
    return lhs.coords.y < rhs.coords.y;
  };

  std::unordered_set<NodeCoords, NodeCoordsHasher> admittedTargets = std::move(baseTargets);
  const std::size_t remainingSlots = maxSourceTiles - admittedTargets.size();
  std::vector<RankedTarget> exactCandidates;
  exactCandidates.reserve(rankedTargets.size());
  for (const RankedTarget ranked : rankedTargets)
  {
    const NodeCoords base = ancestorAtLevel(ranked.coords, std::min(ranked.coords.level, baseLevel));
    if (ranked.coords != base)
    {
      exactCandidates.push_back(ranked);
    }
  }
  if (exactCandidates.size() > remainingSlots)
  {
    std::nth_element(
      exactCandidates.begin(), exactCandidates.begin() + static_cast<std::ptrdiff_t>(remainingSlots),
      exactCandidates.end(), closer);
    exactCandidates.resize(remainingSlots);
  }
  std::unordered_set<NodeCoords, NodeCoordsHasher> selectedExact;
  selectedExact.reserve(exactCandidates.size());
  for (const RankedTarget selected : exactCandidates)
  {
    selectedExact.insert(selected.coords);
    admittedTargets.insert(selected.coords);
  }

  std::unordered_map<NodeCoords, NodeCoords, NodeCoordsHasher> assignments;
  assignments.reserve(desiredTargets.size());
  for (const NodeCoords target : desiredTargets)
  {
    const NodeCoords base = ancestorAtLevel(target, std::min(target.level, baseLevel));
    NodeCoords admitted = base;
    if (selectedExact.contains(target))
    {
      admitted = target;
    }
    assignments.emplace(target, admitted);
  }

  targets.reserve(admittedTargets.size());
  for (const NodeCoords target : admittedTargets)
  {
    targets.push_back(target);
  }
  std::sort(
    targets.begin(),
    targets.end(),
    [](const NodeCoords lhs, const NodeCoords rhs)
    {
      if (lhs.level != rhs.level)
      {
        return lhs.level < rhs.level;
      }
      if (lhs.x != rhs.x)
      {
        return lhs.x < rhs.x;
      }
      return lhs.y < rhs.y;
    });

  for (TileRenderSelection& renderTile : renderTiles)
  {
    const auto assignment = assignments.find(renderTile.*Target);
    assert(assignment != assignments.end());
    renderTile.*Target = assignment->second;
  }
}

} // namespace

namespace
{

void selectDesiredTiles(
  const Camera& camera,
  TileLodPolicy imageryPolicy,
  TileLodPolicy terrainPolicy,
  TimePoint cacheNow,
  TileLodSelection& selection)
{
  const glm::dvec3 cameraPosition = camera.position;
  const Frustum frustum = createFrustum(camera);
  const double projectionScale =
    camera.viewportHeight / (2.0 * glm::tan(0.5 * glm::radians(static_cast<double>(camera.fov))));
  selection.renderTiles.clear();
  selection.imageryTargets.clear();
  selection.terrainTargets.clear();

  auto visit = [&](
                 auto&& self,
                 NodeCoords coords,
                 std::optional<NodeCoords> imageryTarget,
                 std::optional<NodeCoords> terrainTarget) -> bool
  {
    if (coords.level == 0)
    {
      bool emitted = false;
      for (std::uint32_t y = 0; y < 2; ++y)
      {
        for (std::uint32_t x = 0; x < 2; ++x)
        {
          emitted |= self(self, {1, x, y}, std::nullopt, std::nullopt);
        }
      }
      return emitted;
    }

    const LooseCullingVolume volume = looseCullingVolume(coords, cacheNow);
    if (isOccluded(cameraPosition, frustum, volume.paddedSphere, volume.horizonCullingPoint))
    {
      return false;
    }

    // TileBoundingSphere.distanceToCamera: distance to the nearest point of the sphere; 0 = inside → hard refine.
    const double distance = glm::max(0.0, glm::distance(cameraPosition, volume.sphere.position) - volume.sphere.radius);
    const double sse = computeScreenSpaceError(tileGeometricError(volume.sphere.radius), distance, projectionScale);
    const bool imageryStops =
      imageryTarget.has_value() || coords.level == imageryPolicy.maxLevel || sse <= imageryPolicy.maxScreenSpaceErrorPx;
    const bool terrainStops =
      terrainTarget.has_value() || coords.level == terrainPolicy.maxLevel || sse <= terrainPolicy.maxScreenSpaceErrorPx;
    const bool imageryTargetStarts = imageryStops && !imageryTarget.has_value();
    const bool terrainTargetStarts = terrainStops && !terrainTarget.has_value();
    const NodeCoords selectedImagery = imageryTarget.value_or(coords);
    const NodeCoords selectedTerrain = terrainTarget.value_or(coords);

    if (imageryStops && terrainStops)
    {
      selection.renderTiles.push_back(
        {.geometry = coords, .imageryTarget = selectedImagery, .terrainTarget = selectedTerrain});
      if (imageryTargetStarts)
      {
        selection.imageryTargets.push_back(coords);
      }
      if (terrainTargetStarts)
      {
        selection.terrainTargets.push_back(coords);
      }
      return true;
    }

    bool emitted = false;
    for (std::uint32_t y = 0; y < 2; ++y)
    {
      for (std::uint32_t x = 0; x < 2; ++x)
      {
        // Carry the ORIGINAL stop node onward: imageryStops is true for carried stops too, and
        // re-basing to the current (deeper) node would make render tiles reference a target that
        // was never recorded or requested — every source lookup would miss and the tile is skipped.
        emitted |= self(
          self,
          {coords.level + 1, coords.x * 2 + x, coords.y * 2 + y},
          imageryStops ? std::optional<NodeCoords>(imageryTarget.value_or(coords)) : imageryTarget,
          terrainStops ? std::optional<NodeCoords>(terrainTarget.value_or(coords)) : terrainTarget);
      }
    }

    if (imageryTargetStarts)
    {
      selection.imageryTargets.push_back(coords);
    }
    if (terrainTargetStarts)
    {
      selection.terrainTargets.push_back(coords);
    }
    return emitted;
  };

  visit(visit, {0, 0, 0}, std::nullopt, std::nullopt);
}

} // namespace

TileLodSelection TileLodSelector::selectVisibleTiles(
  const Camera& camera, TileLodPolicy imageryPolicy, TileLodPolicy terrainPolicy) const
{
  TileLodSelection output;
  selectVisibleTiles(camera, imageryPolicy, terrainPolicy, output);
  return output;
}

void TileLodSelector::selectVisibleTiles(
  const Camera& camera, TileLodPolicy imageryPolicy, TileLodPolicy terrainPolicy, TileLodSelection& output) const
{
  assert(camera.viewportHeight > 0.0f);
  assert(std::isfinite(imageryPolicy.maxScreenSpaceErrorPx) && imageryPolicy.maxScreenSpaceErrorPx > 0.0);
  assert(std::isfinite(terrainPolicy.maxScreenSpaceErrorPx) && terrainPolicy.maxScreenSpaceErrorPx > 0.0);
  assert(imageryPolicy.maxLevel >= 1 && imageryPolicy.maxLevel <= 31);
  assert(terrainPolicy.maxLevel >= 1 && terrainPolicy.maxLevel <= 31);
  assert(imageryPolicy.maxSourceTiles >= 4);
  assert(terrainPolicy.maxSourceTiles >= 4);

  const TimePoint cacheNow = now();
  selectDesiredTiles(camera, imageryPolicy, terrainPolicy, cacheNow, output);
  limitSourceTargets<&TileRenderSelection::imageryTarget>(
    output.imageryTargets, output.renderTiles, imageryPolicy.maxSourceTiles, camera.position, cacheNow);
  limitSourceTargets<&TileRenderSelection::terrainTarget>(
    output.terrainTargets, output.renderTiles, terrainPolicy.maxSourceTiles, camera.position, cacheNow);
}

} // namespace atl
