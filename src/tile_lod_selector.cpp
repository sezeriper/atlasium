#include "tile_lod_selector.hpp"

#include "culling.hpp"
#include "terrarium.hpp"
#include "tile_generator.hpp"
#include "tile_streaming_types.hpp"

#include <glm/gtx/norm.hpp>

#include <cassert>

namespace atl
{

namespace
{

constexpr double MAX_SCREEN_SPACE_ERROR_PX = 32.0; // calibrated: 16.0 (Cesium default) made the flyby ≈40 s; 32.0 ≈23 s, floors keep ≥2x margin
constexpr double MIN_DISTANCE_METERS = 1e-4;        // div-by-zero guard; mirrors CesiumMath.EPSILON7 clamping

// Projected error, in pixels, of a tile with intrinsic geometricError when viewed from distance under camera.
// Mirrors Cesium's Cesium3DTile.getScreenSpaceError perspective formula; zero-error tiles never refine further.
static double computeScreenSpaceError(double geometricErrorMeters, double distanceMeters, const Camera& camera)
{
  if (geometricErrorMeters <= 0.0)
  {
    return 0.0; // leaves have no further detail; mirror Cesium's geometryError==0 shortcut
  }
  const double sseDenominator = 2.0 * glm::tan(0.5 * glm::radians(static_cast<double>(camera.fov)));
  return (geometricErrorMeters * camera.viewportHeight)
    / (glm::max(distanceMeters, MIN_DISTANCE_METERS) * sseDenominator);
}

struct LooseCullingVolume
{
  BoundingSphere sphere;        // unpadded loose sphere; SSE refinement math must use this one
  BoundingSphere paddedSphere;  // sphere + TERRAIN_MAX_HEIGHT_METERS: displaced peaks stay visible
  glm::dvec3 horizonCullingPoint;
};

// Shared culling volume for a quadtree node. Only occlusion tests use paddedSphere — padding the
// SSE inputs would over-refine.
LooseCullingVolume looseCullingVolume(NodeCoords coords)
{
  const BoundingSphere sphere = generateBoundingSphereLoose(coords.level, coords.x, coords.y);
  return {
    sphere,
    {sphere.position, sphere.radius + TERRAIN_MAX_HEIGHT_METERS},
    generateHorizonCullingPointLoose(sphere)};
}

} // namespace

std::vector<NodeCoords> TileLodSelector::selectVisibleLeaves(const Camera& camera) const
{
  assert(camera.viewportHeight > 0.0f);
  constexpr std::uint32_t MAX_DEPTH = 19;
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

      const LooseCullingVolume volume = looseCullingVolume(coords);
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

      const LooseCullingVolume volume = looseCullingVolume(coords);
      if (!isOccluded(cameraPosition, frustum, volume.paddedSphere, volume.horizonCullingPoint))
      {
        leaves.push_back(coords);
      }
    });
  return leaves;
}

} // namespace atl
