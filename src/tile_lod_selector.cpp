#include "tile_lod_selector.hpp"

#include "culling.hpp"
#include "tile_generator.hpp"

#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/norm.hpp>

namespace atl
{

std::vector<NodeCoords> TileLodSelector::selectVisibleLeaves(const Camera& camera) const
{
  constexpr std::uint32_t MAX_DEPTH = 19;
  const glm::dvec3 cameraPosition = camera.position;
  const Frustum frustum = createFrustum(camera);

  QuadTree quadtree;
  quadtree.build(
    [cameraPosition, frustum](NodeCoords coords)
    {
      if (coords.level == MAX_DEPTH)
      {
        return false;
      }
      if (coords.level < 1)
      {
        return true;
      }

      const BoundingSphere boundingSphere = generateBoundingSphereLoose(coords.level, coords.x, coords.y);
      const glm::dvec3 horizonCullingPoint = generateHorizonCullingPointLoose(boundingSphere);
      if (isOccluded(cameraPosition, frustum, boundingSphere, horizonCullingPoint))
      {
        return false;
      }

      const double distanceSq = glm::distance2(cameraPosition, boundingSphere.position);
      return distanceSq <= boundingSphere.radius * boundingSphere.radius;
    });

  std::vector<NodeCoords> leaves;
  quadtree.traverseLeaves(
    [&leaves, cameraPosition, frustum](NodeCoords coords)
    {
      if (coords.level < 1)
      {
        return;
      }

      const BoundingSphere boundingSphere = generateBoundingSphereLoose(coords.level, coords.x, coords.y);
      const glm::dvec3 horizonCullingPoint = generateHorizonCullingPointLoose(boundingSphere);
      if (!isOccluded(cameraPosition, frustum, boundingSphere, horizonCullingPoint))
      {
        leaves.push_back(coords);
      }
    });
  return leaves;
}

} // namespace atl
