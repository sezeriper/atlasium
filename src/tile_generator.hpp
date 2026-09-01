#pragma once

#include "culling.hpp"
#include "gpu/vertex.hpp"
#include "math.hpp"
#include "terrarium.hpp"

#include <array>
#include <numbers>
#include <span>

namespace atl
{

/**
 * Generates a vertices for a given tile coordinate.
 * Calculates a grid of vertices with positions calculated based on the tile's location on the globe.
 * Vertex normals are derived from the displaced grid so they match the rendered geometry.
 * Writes the vertices to the provided span, which should have a size of NUM_VERTICES_PER_TILE to
 * accommodate the grid and, when skirtHeight > 0, the skirt ring of edge duplicates.
 */
constexpr gpu::Index GRID_RESOLUTION = 16;
constexpr std::size_t GRID_VERTEX_COUNT = (GRID_RESOLUTION + 1) * (GRID_RESOLUTION + 1);       // 289
constexpr std::size_t SKIRT_VERTEX_COUNT = 4 * (GRID_RESOLUTION + 1);                          // 68
constexpr std::size_t NUM_VERTICES_PER_TILE = GRID_VERTEX_COUNT + SKIRT_VERTEX_COUNT;          // 357
constexpr std::size_t TILE_NUM_GRID_INDICES = GRID_RESOLUTION * GRID_RESOLUTION * 6;           // 1536
constexpr std::size_t TILE_NUM_INDICES = TILE_NUM_GRID_INDICES + (SKIRT_VERTEX_COUNT - 4) * 6; // 1920
constexpr std::size_t VERTEX_BUFFER_SIZE_PER_TILE = NUM_VERTICES_PER_TILE * sizeof(gpu::Vertex);
inline constexpr double MAX_SKIRT_HEIGHT_METERS = 1000.0;

// Synthesized geometricError: one data texel of the tile (edge = center-to-corner * √2, 256 texels/edge).
// Shared by LOD selection and skirt sizing so both use one error definition.
constexpr double tileGeometricError(double radius)
{
  return radius * std::numbers::sqrt2 / static_cast<double>(TILE_PIXEL_WIDTH);
}
inline void generateTileVertices(
  const NodeCoords tile,
  const ECEFCoords tileCenter,
  std::span<gpu::Vertex> vertices,
  const HeightfieldSampler* heightSampler,
  double skirtHeight)
{
  const double coordx = static_cast<double>(tile.x);
  const double coordy = static_cast<double>(tile.y);

  const double n = glm::pow(2.0, tile.level);

  std::uint32_t h = tile.x * 374761393U + tile.y * 668265263U + tile.level * 314159265U;
  h = (h ^ (h >> 13)) * 1274126177U;
  glm::vec3 tileColor{((h >> 16) & 0xFF) / 255.0f, ((h >> 8) & 0xFF) / 255.0f, (h & 0xFF) / 255.0f};

  // Tile surface angular extents; the skirt ring offsets each edge vertex outward by 1e-5 of the
  // edge extent (Cesium's skirtOffsetPercentage).
  const double lonWestRad = (coordx / n) * 2.0 * PI - PI;
  const double lonEastRad = ((coordx + 1.0) / n) * 2.0 * PI - PI;
  const double lonWidthRad = lonEastRad - lonWestRad;
  const double latNorthRad = glm::atan(glm::sinh(PI * (1.0 - 2.0 * coordy / n)));
  const double latSouthRad = glm::atan(glm::sinh(PI * (1.0 - 2.0 * (coordy + 1.0) / n)));
  const double latHeightRad = latNorthRad - latSouthRad;

  // Pass 1: displaced grid positions. Normals must come from this displaced surface —
  // the geometry that is actually rendered — not the ellipsoid.
  const gpu::Index row = GRID_RESOLUTION + 1;
  std::array<glm::dvec3, GRID_VERTEX_COUNT> gridPositions{};
  for (gpu::Index i = 0; i <= GRID_RESOLUTION; ++i)
  {
    const double v = static_cast<double>(i) / GRID_RESOLUTION;
    const double lat = glm::atan(glm::sinh(PI * (1.0 - 2.0 * (coordy + v) / n)));

    for (gpu::Index j = 0; j <= GRID_RESOLUTION; ++j)
    {
      const double u = static_cast<double>(j) / GRID_RESOLUTION;
      const double lon = ((coordx + u) / n) * 2.0 * PI - PI;
      const double height = heightSampler != nullptr
                              ? static_cast<double>(heightSampler->sample(static_cast<float>(u), static_cast<float>(v)))
                              : 0.0;
      gridPositions[i * row + j] = ellipsoidToECEF(lat, lon, height) - tileCenter;
    }
  }

  // Surface normals from elevation slopes sampled one heightfield texel on either side of the
  // vertex (Cesium's computeVertexNormals): the tangent frame follows the displaced surface at
  // the data's own resolution, so lighting stays consistent from the coarsest tiles down. v
  // grows southward (v = 1 is the tile's south edge, as in Web Mercator), so the northward
  // tangent subtracts the v-increasing sample; cross(east, north) points outward. The sampled
  // height clamps at the tile edges (one-sided difference); a degenerate cliff fold falls back
  // to the geodetic normal.
  const auto gridNormal = [&](gpu::Index i, gpu::Index j) -> glm::dvec3
  {
    const double v = static_cast<double>(i) / GRID_RESOLUTION;
    const double u = static_cast<double>(j) / GRID_RESOLUTION;
    const double texelStepU =
      heightSampler != nullptr ? static_cast<double>(heightSampler->transform.scale.x) / HEIGHTFIELD_RESOLUTION : 0.0;
    const double texelStepV =
      heightSampler != nullptr ? static_cast<double>(heightSampler->transform.scale.y) / HEIGHTFIELD_RESOLUTION : 0.0;
    const auto pointAt = [&](double uu, double vv) -> glm::dvec3
    {
      const double lat = glm::atan(glm::sinh(PI * (1.0 - 2.0 * (coordy + vv) / n)));
      const double lon = ((coordx + uu) / n) * 2.0 * PI - PI;
      const double height =
        heightSampler != nullptr
          ? static_cast<double>(heightSampler->sample(static_cast<float>(uu), static_cast<float>(vv)))
          : 0.0;
      return ellipsoidToECEF(lat, lon, height) - tileCenter;
    };
    const glm::dvec3 dEast = pointAt(u + texelStepU, v) - pointAt(u - texelStepU, v);
    const glm::dvec3 dNorth = pointAt(u, v - texelStepV) - pointAt(u, v + texelStepV);
    const glm::dvec3 cross = glm::cross(dEast, dNorth);
    const double length = glm::length(cross);
    if (length < 1e-9)
    {
      const double lat = glm::atan(glm::sinh(PI * (1.0 - 2.0 * (coordy + v) / n)));
      const double lon = ((coordx + u) / n) * 2.0 * PI - PI;
      return geodeticNormal(lat, lon);
    }
    return cross / length;
  };

  // Pass 2: emit grid vertices with displaced-surface normals.
  for (gpu::Index i = 0; i <= GRID_RESOLUTION; ++i)
  {
    const double v = static_cast<double>(i) / GRID_RESOLUTION;

    for (gpu::Index j = 0; j <= GRID_RESOLUTION; ++j)
    {
      const double u = static_cast<double>(j) / GRID_RESOLUTION;
      const gpu::Index gridIndex = i * row + j;
      vertices[gridIndex] = gpu::Vertex{
        .position = glm::vec3(gridPositions[gridIndex]),
        .normal = glm::vec3(gridNormal(i, j)),
        .color = tileColor,
        .uv = glm::vec2{static_cast<float>(u), static_cast<float>(v)},
      };
    }
  }

  if (skirtHeight > 0.0)
  {
    // Skirt ring: duplicate each edge vertex, drop it by skirtHeight and offset it outward by 1e-5
    // of the tile extent. Mirrors Cesium HeightmapTessellator's edge walk — west south→north,
    // south east→west, east north→south, north west→east; each corner vertex gets one duplicate
    // per adjacent edge. Paired with the addSkirtIndices walk in generateTileIndices.
    constexpr double skirtOffsetPercentage = 1e-5;
    const std::array<gpu::Index, 4> edgeBase = {
      0, GRID_RESOLUTION + 1, 2 * (GRID_RESOLUTION + 1), 3 * (GRID_RESOLUTION + 1)};
    for (gpu::Index edge = 0; edge < 4; ++edge)
    {
      for (gpu::Index k = 0; k <= GRID_RESOLUTION; ++k)
      {
        double u = 0.0;
        double v = 0.0;
        switch (edge)
        {
          case 0: // west, south → north
            v = static_cast<double>(GRID_RESOLUTION - k) / GRID_RESOLUTION;
            break;
          case 1: // south, east → west
            u = static_cast<double>(GRID_RESOLUTION - k) / GRID_RESOLUTION;
            v = 1.0;
            break;
          case 2: // east, north → south
            u = 1.0;
            v = static_cast<double>(k) / GRID_RESOLUTION;
            break;
          default: // north, west → east
            u = static_cast<double>(k) / GRID_RESOLUTION;
            break;
        }

        const double lat = glm::atan(glm::sinh(PI * (1.0 - 2.0 * (coordy + v) / n)));
        const double lon = ((coordx + u) / n) * 2.0 * PI - PI;
        const double lonOffset = (edge == 0)   ? -skirtOffsetPercentage * lonWidthRad
                                 : (edge == 2) ? skirtOffsetPercentage * lonWidthRad
                                               : 0.0;
        const double latOffset = (edge == 3)   ? skirtOffsetPercentage * latHeightRad
                                 : (edge == 1) ? -skirtOffsetPercentage * latHeightRad
                                               : 0.0;
        const double height =
          (heightSampler != nullptr
             ? static_cast<double>(heightSampler->sample(static_cast<float>(u), static_cast<float>(v)))
             : 0.0) -
          skirtHeight;
        // The skirt duplicates a grid edge vertex; inherit its normal so the wall shades
        // continuously with the surface it hides.
        const gpu::Index gridRow = edge == 0   ? static_cast<gpu::Index>(GRID_RESOLUTION - k)
                                   : edge == 1 ? GRID_RESOLUTION
                                   : edge == 2 ? k
                                               : 0;
        const gpu::Index gridCol = edge == 0   ? 0
                                   : edge == 1 ? static_cast<gpu::Index>(GRID_RESOLUTION - k)
                                   : edge == 2 ? GRID_RESOLUTION
                                               : k;
        vertices[GRID_VERTEX_COUNT + edgeBase[edge] + k] = gpu::Vertex{
          .position = glm::vec3(ellipsoidToECEF(lat + latOffset, lon + lonOffset, height) - tileCenter),
          .normal = glm::vec3(gridNormal(gridRow, gridCol)),
          .color = tileColor,
          .uv = glm::vec2{static_cast<float>(u), static_cast<float>(v)},
        };
      }
    }
  }
}

inline BoundingSphere generateTileBoundingSphere(const std::span<gpu::Vertex>& vertices, const glm::dvec3& tileCenter)
{
  if (vertices.empty())
    return {tileCenter, 0.0};

  glm::vec3 minPos = vertices[0].position;
  glm::vec3 maxPos = vertices[0].position;

  for (const auto& v : vertices)
  {
    minPos = glm::min(minPos, v.position);
    maxPos = glm::max(maxPos, v.position);
  }

  glm::vec3 localCenter = (minPos + maxPos) * 0.5f;

  float maxDist = 0.0f;
  for (const auto& v : vertices)
  {
    float dist = glm::distance(v.position, localCenter);
    if (dist > maxDist)
    {
      maxDist = dist;
    }
  }

  return {tileCenter + glm::dvec3(localCenter), static_cast<double>(maxDist)};
}

inline BoundingSphere generateBoundingSphereLoose(std::uint32_t level, std::uint32_t x, std::uint32_t y)
{
  // 1. Get the mathematical center of the tile
  const glm::dvec3 center = tileToECEF(level, x + 0.5, y + 0.5);

  // 2. Get the 4 mathematical corners
  const glm::dvec3 c0 = tileToECEF(level, x, y);
  const glm::dvec3 c1 = tileToECEF(level, x + 1, y);
  const glm::dvec3 c2 = tileToECEF(level, x, y + 1);
  const glm::dvec3 c3 = tileToECEF(level, x + 1, y + 1);

  // 3. Find the maximum distance from the center to any corner
  const double r0 = glm::distance(center, c0);
  const double r1 = glm::distance(center, c1);
  const double r2 = glm::distance(center, c2);
  const double r3 = glm::distance(center, c3);

  const double maxRadius = std::max({r0, r1, r2, r3});

  return {center, maxRadius};
}

inline glm::dvec3 generateHorizonCullingPoint(
  const std::span<gpu::Vertex>& vertices, const glm::dvec3& tileCenter, const BoundingSphere& boundingSphere)
{
  if (vertices.empty())
  {
    return {};
  }

  // 1. Compute the scaled-space direction to the point.
  // Cesium recommends using the direction from the ellipsoid center to the bounding sphere center.
  const glm::dvec3 directionToPoint = boundingSphere.position;

  if (glm::length(directionToPoint) < 1e-10) // Guard against ZERO vector
  {
    return {};
  }

  glm::dvec3 scaledSpaceDirectionToPoint = glm::normalize(Ellipsoid::scaleToUnitSphere(directionToPoint));
  double resultMagnitude = 0.0;

  // 2. Iterate over all vertices to find the maximum scaled magnitude
  for (const auto& v : vertices)
  {
    // Convert local vertex position to ECEF by adding the tile center
    glm::dvec3 positionEcef = tileCenter + glm::dvec3(v.position);

    // --- Start of computeMagnitude equivalent ---
    glm::dvec3 scaledSpacePos = Ellipsoid::scaleToUnitSphere(positionEcef);
    double magnitudeSquared = glm::dot(scaledSpacePos, scaledSpacePos);
    double magnitude = std::sqrt(magnitudeSquared);
    glm::dvec3 direction = scaledSpacePos / magnitude;

    // For the purpose of this computation, points below the ellipsoid are considered to be on it instead.
    magnitudeSquared = std::max(1.0, magnitudeSquared);
    magnitude = std::max(1.0, magnitude);

    double cosAlpha = glm::dot(direction, scaledSpaceDirectionToPoint);
    double sinAlpha = glm::length(glm::cross(direction, scaledSpaceDirectionToPoint));
    double cosBeta = 1.0 / magnitude;
    double sinBeta = std::sqrt(magnitudeSquared - 1.0) * cosBeta;

    double denominator = (cosAlpha * cosBeta) - (sinAlpha * sinBeta);
    double candidateMagnitude = 1.0 / denominator;
    // --- End of computeMagnitude equivalent ---

    if (candidateMagnitude < 0.0)
    {
      // All points should face the same direction, but this one doesn't, so return nullopt (undefined).
      return {};
    }

    resultMagnitude = std::max(resultMagnitude, candidateMagnitude);
  }

  // 3. Convert the magnitude back to a point
  if (resultMagnitude <= 0.0 || std::isinf(resultMagnitude) || std::isnan(resultMagnitude))
  {
    return {};
  }

  return scaledSpaceDirectionToPoint * resultMagnitude;
}

inline glm::dvec3 generateHorizonCullingPointLoose(const BoundingSphere& boundingSphere)
{
  const glm::dvec3 directionToPoint = boundingSphere.position;

  if (glm::length(directionToPoint) < 1e-10) // Guard against ZERO vector
  {
    return {};
  }

  glm::dvec3 scaledSpaceDirectionToPoint = glm::normalize(Ellipsoid::scaleToUnitSphere(directionToPoint));
  double resultMagnitude = 0.0;

  const glm::dvec3& c = boundingSphere.position;
  const double r = boundingSphere.radius;

  // Generate 8 proxy points representing the AABB of the bounding sphere.
  // This perfectly encapsulates the sphere, ensuring conservative culling.
  const std::array<glm::dvec3, 8> proxyVertices = {
    c + glm::dvec3(r, r, r),
    c + glm::dvec3(r, r, -r),
    c + glm::dvec3(r, -r, r),
    c + glm::dvec3(r, -r, -r),
    c + glm::dvec3(-r, r, r),
    c + glm::dvec3(-r, r, -r),
    c + glm::dvec3(-r, -r, r),
    c + glm::dvec3(-r, -r, -r)};

  // Iterate over the 8 proxy corners to find the maximum scaled magnitude
  for (const auto& positionEcef : proxyVertices)
  {
    glm::dvec3 scaledSpacePos = Ellipsoid::scaleToUnitSphere(positionEcef);
    double magnitudeSquared = glm::dot(scaledSpacePos, scaledSpacePos);
    double magnitude = std::sqrt(magnitudeSquared);
    glm::dvec3 direction = scaledSpacePos / magnitude;

    // Points below the ellipsoid are considered to be on it.
    magnitudeSquared = std::max(1.0, magnitudeSquared);
    magnitude = std::max(1.0, magnitude);

    double cosAlpha = glm::dot(direction, scaledSpaceDirectionToPoint);
    double sinAlpha = glm::length(glm::cross(direction, scaledSpaceDirectionToPoint));
    double cosBeta = 1.0 / magnitude;
    double sinBeta = std::sqrt(magnitudeSquared - 1.0) * cosBeta;

    double denominator = (cosAlpha * cosBeta) - (sinAlpha * sinBeta);
    double candidateMagnitude = 1.0 / denominator;

    if (candidateMagnitude < 0.0)
    {
      return {};
    }

    resultMagnitude = std::max(resultMagnitude, candidateMagnitude);
  }

  if (resultMagnitude <= 0.0 || std::isinf(resultMagnitude) || std::isnan(resultMagnitude))
  {
    return {}; // Undefined if we computed NaN or infinity
  }

  return scaledSpaceDirectionToPoint * resultMagnitude;
}

/**
 * Generates indices for a tile grid based on the specified resolution.
 * The indices define two triangles for each quad in the grid, which will be used for rendering the tile.
 * The provided span should have a size of TILE_NUM_INDICES to accommodate all the indices.
 */
constexpr std::size_t TILE_INDEX_BUFFER_SIZE = TILE_NUM_INDICES * sizeof(gpu::Index);
inline void generateTileIndices(std::span<gpu::Index>& indices)
{
  std::size_t index = 0;
  for (gpu::Index i = 0; i < GRID_RESOLUTION; ++i)
  {
    for (gpu::Index j = 0; j < GRID_RESOLUTION; ++j)
    {
      gpu::Index topLeft = i * (GRID_RESOLUTION + 1) + j;
      gpu::Index topRight = topLeft + 1;
      gpu::Index bottomLeft = (i + 1) * (GRID_RESOLUTION + 1) + j;
      gpu::Index bottomRight = bottomLeft + 1;

      indices[index++] = topLeft;
      indices[index++] = bottomLeft;
      indices[index++] = topRight;

      indices[index++] = topRight;
      indices[index++] = bottomLeft;
      indices[index++] = bottomRight;
    }
  }

  // Skirt strips: one quad per edge segment between the grid edge vertices and their skirt
  // duplicates, in the edge order emitted by generateTileVertices. The walk, triangle pattern and
  // winding mirror Cesium's TerrainProvider.addSkirtIndices (validated there against backface
  // culling, and by the skirt test here): {prev, cur, sBase}, {sBase, cur, sBase+1}.
  const std::array<gpu::Index, 4> edgeBase = {
    0, GRID_RESOLUTION + 1, 2 * (GRID_RESOLUTION + 1), 3 * (GRID_RESOLUTION + 1)};
  std::array<std::array<gpu::Index, GRID_RESOLUTION + 1>, 4> edgeIndex{};
  for (gpu::Index k = 0; k <= GRID_RESOLUTION; ++k)
  {
    edgeIndex[0][k] = (GRID_RESOLUTION - k) * (GRID_RESOLUTION + 1);         // west: south → north
    edgeIndex[1][k] = (GRID_RESOLUTION + 1) * (GRID_RESOLUTION + 1) - 1 - k; // south: east → west
    edgeIndex[2][k] = k * (GRID_RESOLUTION + 1) + GRID_RESOLUTION;           // east: north → south
    edgeIndex[3][k] = k;                                                     // north: west → east
  }
  std::size_t offset = TILE_NUM_GRID_INDICES;
  for (gpu::Index edge = 0; edge < 4; ++edge)
  {
    const gpu::Index sBase = static_cast<gpu::Index>(GRID_VERTEX_COUNT + edgeBase[edge]); // 289, 306, 323, 340
    gpu::Index prev = edgeIndex[edge][0];
    for (gpu::Index k = 1; k <= GRID_RESOLUTION; ++k)
    {
      const gpu::Index cur = edgeIndex[edge][k];
      indices[offset++] = prev;
      indices[offset++] = cur;
      indices[offset++] = sBase + k - 1;
      indices[offset++] = sBase + k - 1;
      indices[offset++] = cur;
      indices[offset++] = sBase + k;
      prev = cur;
    }
  }
}

} // namespace atl
