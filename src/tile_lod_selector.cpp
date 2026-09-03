#include "tile_lod_selector.hpp"

#include "culling.hpp"
#include "lru_cache.hpp"
#include "mapbox_tiles.hpp"
#include "terrarium.hpp"
#include "tile_generator.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"

#include <glm/gtx/norm.hpp>

#include <cassert>
#include <cstddef>
#include <cstdint>

namespace atl
{

namespace
{

constexpr double MAX_SCREEN_SPACE_ERROR_PX = 8.0;
constexpr double MIN_DISTANCE_METERS = 1e-4; // div-by-zero guard; mirrors CesiumMath.EPSILON7 clamping

// Projected error, in pixels, of a tile with intrinsic geometricError when viewed from distance under camera.
// Mirrors Cesium's Cesium3DTile.getScreenSpaceError perspective formula; zero-error tiles never refine further.
static double computeScreenSpaceError(double geometricErrorMeters, double distanceMeters, const Camera& camera)
{
  if (geometricErrorMeters <= 0.0)
  {
    return 0.0; // leaves have no further detail; mirror Cesium's geometryError==0 shortcut
  }
  const double sseDenominator = 2.0 * glm::tan(0.5 * glm::radians(static_cast<double>(camera.fov)));
  return (geometricErrorMeters * camera.viewportHeight) /
         (glm::max(distanceMeters, MIN_DISTANCE_METERS) * sseDenominator);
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
  const double lonCenter = ((static_cast<double>(coords.x) + 0.5) / glm::pow(2.0, coords.level)) * 2.0 * PI - PI;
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

} // namespace

std::vector<NodeCoords> TileLodSelector::selectVisibleLeaves(const Camera& camera) const
{
  assert(camera.viewportHeight > 0.0f);
  // Geometry refinement bottom: keep it at the imagery tileset maximum so texture sources as deep
  // as MAPBOX_DEFAULT_MAX_ZOOM are reachable (the planner requests up to the leaf level, and the
  // fetch pool refuses anything above maxNetworkZoom).
  constexpr std::uint32_t MAX_DEPTH = MAPBOX_DEFAULT_MAX_ZOOM;
  const glm::dvec3 cameraPosition = camera.position;
  const Frustum frustum = createFrustum(camera);

  QuadTree quadtree;
  quadtree.build(
    [cameraPosition, frustum, &camera](NodeCoords coords)
    {
      if (coords.level == MAX_DEPTH)
      {
        return false;
      }
      if (coords.level < 1)
      {
        return true;
      }

      const LooseCullingVolume volume = looseCullingVolume(coords, now());
      if (isOccluded(cameraPosition, frustum, volume.paddedSphere, volume.horizonCullingPoint))
      {
        return false;
      }

      // TileBoundingSphere.distanceToCamera: distance to the nearest point of the sphere; 0 = inside → hard refine.
      const double distance =
        glm::max(0.0, glm::distance(cameraPosition, volume.sphere.position) - volume.sphere.radius);
      const double geometricError = tileGeometricError(volume.sphere.radius);
      return computeScreenSpaceError(geometricError, distance, camera) > MAX_SCREEN_SPACE_ERROR_PX;
    });

  std::vector<NodeCoords> leaves;
  quadtree.traverseLeaves(
    [&leaves, cameraPosition, frustum](NodeCoords coords)
    {
      if (coords.level < 1)
      {
        return;
      }

      const LooseCullingVolume volume = looseCullingVolume(coords, now());
      if (!isOccluded(cameraPosition, frustum, volume.paddedSphere, volume.horizonCullingPoint))
      {
        leaves.push_back(coords);
      }
    });

  return leaves;
}

} // namespace atl
