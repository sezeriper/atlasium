#include "tile_io_test_support.hpp"

namespace atl::test
{

void testTerrarium()
{
  expect(decodeTerrarium(128, 0, 0) == 0.0f, "terrarium midpoint encodes zero height");
  expect(decodeTerrarium(0, 0, 0) == -32768.0f, "terrarium minimum decodes to -32768");

  std::vector<std::byte> rgba(TILE_RGBA_BYTES);
  for (std::uint32_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    for (std::uint32_t x = 0; x < HEIGHTFIELD_RESOLUTION; ++x)
    {
      encodeTerrariumPixel(&rgba[(y * HEIGHTFIELD_RESOLUTION + x) * 4], static_cast<float>(x));
    }
  }
  const HeightfieldTile field = buildHeightfield(rgba);
  expect(
    std::abs(field.heights[0 * HEIGHTFIELD_RESOLUTION + 0] - 0.0f) < 0.002f &&
      std::abs(field.heights[0 * HEIGHTFIELD_RESOLUTION + 200] - 200.0f) < 0.004f &&
      std::abs(field.heights[123 * HEIGHTFIELD_RESOLUTION + 17] - 17.0f) < 0.004f,
    "terrarium gradient round-trips within 1/256 m");
  expect(field.size == HEIGHTFIELD_BYTES, "heightfield exposes its payload byte size");

  encodeTerrariumPixel(&rgba[(41 * HEIGHTFIELD_RESOLUTION + 7) * 4], -500.0f);
  const HeightfieldTile clamped = buildHeightfield(rgba);
  expect(clamped.heights[41 * HEIGHTFIELD_RESOLUTION + 7] == 0.0f, "sub-zero heights clamp to sea level");

  const component::UVTransform identity = calculateTileUVTransform(node(3, 5, 6), node(3, 5, 6));
  const HeightfieldSampler sampler{&field, identity};
  expect(
    std::abs(sampler.sample(50.5f / 256.0f, 100.5f / 256.0f) - 50.0f) < 0.004f,
    "identity sampler returns the exact texel at texel centers");
  expect(
    std::abs(sampler.sample(1.0f / 256.0f, 1.0f / 256.0f) - 0.5f) < 0.004f,
    "identity sampler bilinearly interpolates between texels");

  const component::UVTransform ancestor = calculateTileUVTransform(node(3, 5, 6), node(1, 1, 1));
  const HeightfieldSampler ancestorSampler{&field, ancestor};
  expect(
    std::abs(ancestorSampler.sample(1.0f / 128.0f, 0.5f) - 64.0f) < 0.004f,
    "ancestor transform samples the expected subregion texel");
}

void testTileDisplacement()
{
  const NodeCoords tile = node(1, 0, 0);
  const ECEFCoords tileCenter = tileToECEF(tile.level, tile.x + 0.5, tile.y + 0.5);
  std::vector<gpu::Vertex> flat(NUM_VERTICES_PER_TILE);
  std::vector<gpu::Vertex> displaced(NUM_VERTICES_PER_TILE);
  generateTileVertices(tile, tileCenter, flat, nullptr, 0.0);

  HeightfieldTile field;
  field.heights.assign(HEIGHTFIELD_VALUE_COUNT, 1000.0f);
  const HeightfieldSampler sampler{&field, calculateTileUVTransform(tile, tile)};
  generateTileVertices(tile, tileCenter, displaced, &sampler, 0.0);

  float maxAlongError = 0.0f;
  float maxPerpError = 0.0f;
  for (std::size_t i = 0; i < GRID_VERTEX_COUNT; ++i)
  {
    const glm::vec3 delta = displaced[i].position - flat[i].position;
    const glm::vec3 normal = displaced[i].normal; // unit geodetic normal
    const float along = glm::dot(delta, normal);
    maxAlongError = std::max(maxAlongError, std::abs(along - 1000.0f));
    maxPerpError = std::max(maxPerpError, glm::length(delta - normal * along));
  }
  // Positions are floats at ~6.4e6 m scale (0.5 m ulp), so the ±1000 m check allows 2 m of rounding.
  expect(maxAlongError <= 2.0f, "constant 1000 m heightfield displaces vertices 1000 m");
  expect(maxPerpError <= 2.0f, "displacement has no tangential component");

  const BoundingSphere flatSphere = generateTileBoundingSphere(std::span(flat.data(), GRID_VERTEX_COUNT), tileCenter);
  const BoundingSphere displacedSphere =
    generateTileBoundingSphere(std::span(displaced.data(), GRID_VERTEX_COUNT), tileCenter);
  const glm::dvec3 centerDelta = displacedSphere.position - flatSphere.position;
  const double centerDistance = glm::length(centerDelta);
  const glm::dvec3 centerNormal = glm::normalize(
    glm::dvec3(
      tileCenter.x / SEMI_MAJOR_SQUARED, tileCenter.y / SEMI_MAJOR_SQUARED, tileCenter.z / SEMI_MINOR_SQUARED));
  // Level-1 tiles span ~half the globe, so the AABB-based sphere center shifts along the average
  // of the extreme vertex normals, not the center normal (measured 2026-08 on node(1,0,0):
  // center shifts 706 m at 0.93 alignment; the sphere radius grows 1224 m for a 1000 m displacement).
  expect(displacedSphere.radius > flatSphere.radius + 900.0, "displaced bounding sphere grows to cover raised terrain");
  expect(
    centerDistance > 500.0 && centerDistance < 950.0 && glm::dot(glm::normalize(centerDelta), centerNormal) > 0.90,
    "displaced bounding sphere moves outward with the terrain");
}

void testTileSkirt()
{
  expect(
    NUM_VERTICES_PER_TILE == GRID_VERTEX_COUNT + 4 * (GRID_RESOLUTION + 1) &&
      TILE_NUM_INDICES == TILE_NUM_GRID_INDICES + (SKIRT_VERTEX_COUNT - 4) * 6,
    "skirt constants keep 357 vertices and 1920 indices per tile");

  const NodeCoords tile = node(1, 0, 0);
  const ECEFCoords tileCenter = tileToECEF(tile.level, tile.x + 0.5, tile.y + 0.5);
  HeightfieldTile field;
  field.heights.assign(HEIGHTFIELD_VALUE_COUNT, 1000.0f);
  const HeightfieldSampler sampler{&field, calculateTileUVTransform(tile, tile)};

  // The skirtHeight 0 call supplies the parent grid reference; the 50 m call must leave the grid
  // vertices bit-identical and append the skirt ring.
  std::vector<gpu::Vertex> flat(NUM_VERTICES_PER_TILE);
  std::vector<gpu::Vertex> skirted(NUM_VERTICES_PER_TILE);
  generateTileVertices(tile, tileCenter, flat, &sampler, 0.0);
  generateTileVertices(tile, tileCenter, skirted, &sampler, 50.0);

  bool gridIdentical = true;
  for (std::size_t i = 0; i < GRID_VERTEX_COUNT; ++i)
  {
    gridIdentical = gridIdentical && flat[i].position == skirted[i].position && flat[i].normal == skirted[i].normal &&
                    flat[i].uv == skirted[i].uv;
  }
  expect(gridIdentical, "skirt emission writes the grid vertices unchanged");

  // West edge, k = 0: skirt index 289 duplicates grid vertex 272 (south-west corner). The west
  // walk runs south→north, so the parent of skirt vertex 290 is grid vertex 255.
  const gpu::Vertex& gridVertex = flat[272];
  const gpu::Vertex& skirtVertex = skirted[289];
  const glm::vec3 offset = skirtVertex.position - gridVertex.position;
  const glm::vec3 gridNormal = gridVertex.normal; // unit geodetic normal; displacement-test convention
  expect(
    std::abs(glm::dot(offset, gridNormal) + 50.0f) <= 2.0f, "skirt duplicate drops 50 m below its grid edge vertex");
  const glm::vec3 tangential = offset - glm::dot(offset, gridNormal) * gridNormal;
  const float tangentialLength = glm::length(tangential);
  // Level-1 tiles span π radians; 1e-5 of the arc at the equator ≈ 200 m (measured 2026-08: 200.4 m).
  expect(
    tangentialLength > 0.0f && tangentialLength < 250.0f, "skirt duplicate offsets outward 1e-5 of the tile extent");
  // Outward is west at this edge: the neighbor grid vertex (16,1) lies east of (16,0).
  const glm::vec3 eastward = flat[273].position - gridVertex.position;
  expect(glm::dot(tangential, eastward) < 0.0f, "west-edge skirt offsets west, out of the tile");
  expect(skirtVertex.uv == gridVertex.uv, "skirt duplicate keeps the parent grid vertex UVs");

  std::vector<gpu::Index> indexData(TILE_NUM_INDICES);
  std::span<gpu::Index> indices(indexData);
  generateTileIndices(indices);
  expect(
    std::all_of(indexData.begin(), indexData.end(), [](gpu::Index i) { return i < NUM_VERTICES_PER_TILE; }),
    "all skirt indices reference existing vertices");
  expect(
    indexData[1536] == 272 && indexData[1537] == 255 && indexData[1538] == 289 && indexData[1539] == 289 &&
      indexData[1540] == 255 && indexData[1541] == 290,
    "west skirt strip matches the Cesium addSkirtIndices walk");
  // Winding: the first west triangle (272, 255, 289) must face outward. Its normal tilts off the
  // outward drop plane by the offset/drop ratio at level 1 (200 m vs 50 m); measured
  // dot(normal, tangential) ≈ 0.24 (2026-08). Half that is still far from back-facing.
  const glm::vec3 triNormal = glm::cross(skirted[255].position - skirted[272].position, offset);
  expect(
    glm::dot(glm::normalize(triNormal), glm::normalize(tangential)) > 0.12f,
    "west skirt triangle faces outward from the tile");
}

void testTileNormals()
{
  // Displaced-surface normals: a ramp rising 10 m per texel east must tilt the surface normal
  // west of the geodetic normal, and the tilt must match the slope of the generated positions.
  const NodeCoords tile = node(15, 16384, 16384); // equatorial tile, ~1.2 km wide
  const ECEFCoords tileCenter = tileToECEF(tile.level, tile.x + 0.5, tile.y + 0.5);
  std::vector<gpu::Vertex> flat(NUM_VERTICES_PER_TILE);
  std::vector<gpu::Vertex> ramped(NUM_VERTICES_PER_TILE);
  generateTileVertices(tile, tileCenter, flat, nullptr, 0.0);

  HeightfieldTile field;
  field.heights.resize(HEIGHTFIELD_VALUE_COUNT);
  for (std::uint32_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    for (std::uint32_t x = 0; x < HEIGHTFIELD_RESOLUTION; ++x)
    {
      field.heights[y * HEIGHTFIELD_RESOLUTION + x] = static_cast<float>(x) * 10.0f;
    }
  }
  const HeightfieldSampler sampler{&field, calculateTileUVTransform(tile, tile)};
  generateTileVertices(tile, tileCenter, ramped, &sampler, 0.0);

  // Center grid vertex and its east/west grid neighbors (the normal's central-difference pair).
  const std::size_t centerRow = 8 * (GRID_RESOLUTION + 1);
  const gpu::Vertex& centerFlat = flat[centerRow + 8];
  const gpu::Vertex& centerRamped = ramped[centerRow + 8];
  const gpu::Vertex& flatEast = flat[centerRow + 9];
  const gpu::Vertex& flatWest = flat[centerRow + 7];
  const gpu::Vertex& rampedEast = ramped[centerRow + 9];
  const gpu::Vertex& rampedWest = ramped[centerRow + 7];

  const double coordx = static_cast<double>(tile.x);
  const double coordy = static_cast<double>(tile.y);
  const double n = glm::pow(2.0, tile.level);
  const double v = 0.5;
  const double u = 0.5;
  const double lat = glm::atan(glm::sinh(PI * (1.0 - 2.0 * (coordy + v) / n)));
  const double lon = ((coordx + u) / n) * 2.0 * PI - PI;
  const glm::dvec3 geodetic = geodeticNormal(lat, lon);

  const glm::dvec3 flatNormal = glm::normalize(glm::dvec3(centerFlat.normal));
  expect(glm::dot(flatNormal, geodetic) > 0.999, "flat geometry keeps ellipsoid-aligned normals");

  const glm::dvec3 rampedNormal = glm::normalize(glm::dvec3(centerRamped.normal));
  // Expected tilt derived from the generated geometry: rise over run on the central-difference pair.
  const glm::dvec3 eastStep = glm::dvec3(flatEast.position) - glm::dvec3(flatWest.position);
  const double run = glm::length(eastStep);
  const double rise = glm::dot(glm::dvec3(rampedEast.position) - glm::dvec3(rampedWest.position), geodetic);
  const double expectedDot = run / std::sqrt(run * run + rise * rise);
  expect(
    std::abs(glm::dot(rampedNormal, geodetic) - expectedDot) < 0.05,
    "ramped normal tilts to match the displaced-surface slope");
  const glm::dvec3 tangential = rampedNormal - geodetic * glm::dot(rampedNormal, geodetic);
  const glm::dvec3 eastUnit = eastStep / run;
  expect(glm::dot(tangential, eastUnit) < -0.5 * glm::length(tangential), "ramp rising east tilts the normal west");
}

} // namespace atl::test
