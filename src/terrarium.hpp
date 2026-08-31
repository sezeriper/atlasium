#pragma once

#include "components.hpp"
#include "tile_streaming_types.hpp"

#include <glm/glm.hpp>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace atl
{

inline constexpr std::uint32_t TERRARIUM_MAX_ZOOM = 15; // terrarium coverage cap (geodata doc §4.3)
inline constexpr std::string_view TERRARIUM_URL_TEMPLATE =
  "https://s3.amazonaws.com/elevation-tiles-prod/terrarium/{z}/{x}/{y}.png";
inline constexpr std::string_view TERRARIUM_ATTRIBUTION_TEXT = "Terrain: AWS Terrain Tiles (Tilezen)";
constexpr double TERRAIN_MAX_HEIGHT_METERS = 8900.0; // terrarium valid-range max (doc §4.2)
constexpr std::uint32_t HEIGHTFIELD_RESOLUTION = TILE_PIXEL_WIDTH; // 256
constexpr std::size_t HEIGHTFIELD_VALUE_COUNT = HEIGHTFIELD_RESOLUTION * HEIGHTFIELD_RESOLUTION;
constexpr std::size_t HEIGHTFIELD_BYTES = HEIGHTFIELD_VALUE_COUNT * sizeof(float);

inline float decodeTerrarium(std::uint8_t r, std::uint8_t g, std::uint8_t b)
{
  return (static_cast<float>(r) * 256.0f + static_cast<float>(g) + static_cast<float>(b) / 256.0f) - 32768.0f;
}

struct HeightfieldTile
{
  std::vector<float> heights; // row-major y*256+x, meters, <=0 clamped to 0 (ocean/no-data)
  Uint32 size = static_cast<Uint32>(HEIGHTFIELD_BYTES); // TileAssetStore payload byte accounting
  bool noData = false; // 404 → zero-filled marker: heights are all zero and carry no real terrain
};

inline HeightfieldTile buildHeightfield(std::span<const std::byte> rgba)
{
  assert(rgba.size() == TILE_RGBA_BYTES);
  HeightfieldTile tile;
  tile.heights.resize(HEIGHTFIELD_VALUE_COUNT);
  for (std::size_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    for (std::size_t x = 0; x < HEIGHTFIELD_RESOLUTION; ++x)
    {
      const std::size_t offset = (y * HEIGHTFIELD_RESOLUTION + x) * 4;
      const std::uint8_t r = std::to_integer<std::uint8_t>(rgba[offset + 0]);
      const std::uint8_t g = std::to_integer<std::uint8_t>(rgba[offset + 1]);
      const std::uint8_t b = std::to_integer<std::uint8_t>(rgba[offset + 2]);
      const float height = decodeTerrarium(r, g, b);
      tile.heights[y * HEIGHTFIELD_RESOLUTION + x] = height <= 0.0f ? 0.0f : height;
    }
  }
  return tile;
}

inline HeightfieldTile makeZeroHeightfield() // 404 → sea level
{
  HeightfieldTile tile;
  tile.heights.assign(HEIGHTFIELD_VALUE_COUNT, 0.0f);
  tile.noData = true;
  return tile;
}

struct HeightfieldSampler
{
  const HeightfieldTile* tile = nullptr;
  component::UVTransform transform; // leaf→source mapping from calculateTileUVTransform

  // (u,v)∈[0,1]² leaf-local; bilinear over the 256×256 grid. Row 0 = north = PNG row 0.
  float sample(float u, float v) const
  {
    assert(tile != nullptr);
    const float su = u * transform.scale.x + transform.offset.x;
    const float sv = v * transform.scale.y + transform.offset.y;
    const float texelX = std::clamp(
      su * static_cast<float>(HEIGHTFIELD_RESOLUTION) - 0.5f,
      0.0f,
      static_cast<float>(HEIGHTFIELD_RESOLUTION) - 1.0f);
    const float texelY = std::clamp(
      sv * static_cast<float>(HEIGHTFIELD_RESOLUTION) - 0.5f,
      0.0f,
      static_cast<float>(HEIGHTFIELD_RESOLUTION) - 1.0f);
    const std::uint32_t x0 = static_cast<std::uint32_t>(texelX);
    const std::uint32_t y0 = static_cast<std::uint32_t>(texelY);
    const std::uint32_t x1 = std::min(x0 + 1u, HEIGHTFIELD_RESOLUTION - 1u);
    const std::uint32_t y1 = std::min(y0 + 1u, HEIGHTFIELD_RESOLUTION - 1u);
    const float fx = texelX - static_cast<float>(x0);
    const float fy = texelY - static_cast<float>(y0);
    const float h00 = tile->heights[y0 * HEIGHTFIELD_RESOLUTION + x0];
    const float h01 = tile->heights[y0 * HEIGHTFIELD_RESOLUTION + x1];
    const float h10 = tile->heights[y1 * HEIGHTFIELD_RESOLUTION + x0];
    const float h11 = tile->heights[y1 * HEIGHTFIELD_RESOLUTION + x1];
    const float top = h00 + (h01 - h00) * fx;
    const float bottom = h10 + (h11 - h10) * fx;
    return top + (bottom - top) * fy;
  }
};

} // namespace atl
