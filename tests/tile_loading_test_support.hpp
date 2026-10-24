#pragma once

#include "camera.hpp"
#include "components.hpp"
#include "elevation_streamer.hpp"
#include "imagery_streamer.hpp"
#include "mapbox_tiles.hpp"
#include "math.hpp"
#include "terrarium.hpp"
#include "tile_asset_store.hpp"
#include "tile_decode_pool.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_generator.hpp"
#include "tile_lod_selector.hpp"
#include "tile_manager.hpp"
#include "tile_planner.hpp"
#include "tile_streaming_types.hpp"
#include "tile_uv.hpp"

#include <SDL3/SDL.h>
#include <curl/curl.h>
#include <turbojpeg.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace atl::test
{

inline int failures = 0;

inline void expect(bool condition, std::string_view message)
{
  if (!condition)
  {
    ++failures;
    std::cerr << "FAILED: " << message << '\n';
  }
}

inline NodeCoords node(std::uint32_t level, std::uint32_t x, std::uint32_t y) { return {level, x, y}; }

inline std::uint32_t maxLeafLevel(const std::vector<NodeCoords>& leaves)
{
  std::uint32_t maxLevel = 0;
  for (const NodeCoords& coords : leaves)
  {
    maxLevel = std::max(maxLevel, coords.level);
  }
  return maxLevel;
}

inline std::optional<NodeCoords> resolvedSourceFor(const TilePlan& plan, NodeCoords target)
{
  return plan.sourceFor(target);
}

void testPlanner();
void testTileKey();
void testTileRenderResolver();
void testRetryClassification();
void testTileMemoryBudget();
void testAssetStore();
void testUV();
void testLodSse();
void testEarthCamera();
void testDecodePool();
void testMapboxUrl();
void testFetchPoolCache();
void testFetchPoolMissingOffline();
void testFetchPoolMaxZoom();
void testFetchPoolCurlFileUrl();
void testFetchPoolCacheRetention();
void testFetchPoolStop();
void testTerrarium();
void testTileDisplacement();
void testTileSkirt();
void testTileNormals();
void testElevationStreamer();
void testFlyby();

} // namespace atl::test
