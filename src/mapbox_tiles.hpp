#pragma once

#include "quadtree.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace atl
{

inline constexpr std::string_view MAPBOX_TILESET_ID = "mapbox.satellite";
// Tileset coverage per docs.mapbox.com/data/tilesets/reference/mapbox-satellite: global to z16,
// regional (metro) to z18, select cities to z21+ — z21 is the native maximum. Outside coverage
// deep tiles 404 → retryable NotFound (gap), never a hard failure; the LOD selector only requests
// deep tiles when the camera is close enough for refinement.
inline constexpr std::uint32_t MAPBOX_DEFAULT_MAX_ZOOM = 21;
inline constexpr std::string_view MAPBOX_ATTRIBUTION_TEXT = "\u00A9 Mapbox \u00A9 Maxar";

inline std::string mapboxTileUrl(std::string_view tilesetId, std::string_view accessToken, NodeCoords coords)
{
  return "https://api.mapbox.com/v4/" + std::string(tilesetId) + "/" + std::to_string(coords.level) + "/" +
         std::to_string(coords.x) + "/" + std::to_string(coords.y) + ".jpg90?access_token=" + std::string(accessToken);
}

inline std::string substituteUrlTemplate(
  std::string_view urlTemplate, NodeCoords coords, std::string_view tilesetId, std::string_view accessToken)
{
  std::string url(urlTemplate);
  const std::array<std::pair<std::string_view, std::string>, 5> replacements{{
    {"{z}", std::to_string(coords.level)},
    {"{x}", std::to_string(coords.x)},
    {"{y}", std::to_string(coords.y)},
    {"{tileset}", std::string(tilesetId)},
    {"{token}", std::string(accessToken)},
  }};
  for (const auto& [placeholder, value] : replacements)
  {
    if (const std::size_t pos = url.find(placeholder); pos != std::string::npos)
    {
      url.replace(pos, placeholder.size(), value);
    }
  }
  return url;
}

} // namespace atl
