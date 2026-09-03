#pragma once

#include "elevation_streamer.hpp"
#include "lru_cache.hpp"
#include "mapbox_tiles.hpp"
#include "tile_lod_selector.hpp"
#include "tile_planner.hpp"
#include "tile_streamer.hpp"

#include <entt/entt.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace atl
{

namespace gpu
{
class Allocator;
}

class Camera;

struct GeometryEntry
{
  entt::entity entity = entt::null;
  std::optional<NodeCoords> heightSource; // elevation source baked into the vertices; rebuild when it changes
};

// Deepest resident ancestor-or-self of `source` carrying real elevation data. Zero-filled (no-data)
// heightfields are skipped: a 404 is a terminal known-missing record at the leaf, but its ancestors
// still carry true terrain heights — baking the leaf from zeros sinks it below real-height neighbors.
// Returns nullopt when no real data exists anywhere up the chain (fully uncovered region).
std::optional<NodeCoords> resolveElevationSource(
  const TileAssetStore<HeightfieldTile>& assets, const NodeCoords& source);

struct TileManagerConfig
{
  TileFetchConfig imageryFetch;
  TileFetchConfig elevationFetch = terrariumFetchConfig();
  TileLodPolicy imageryDetail{
    .maxScreenSpaceErrorPx = 8.0,
    .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM,
    .maxSourceTiles = TileStreamer::MAX_SOURCE_TILES,
  };
  TileLodPolicy terrainDetail{
    .maxScreenSpaceErrorPx = 4.0,
    .maxLevel = TERRARIUM_MAX_ZOOM,
    .maxSourceTiles = ElevationStreamer::MAX_SOURCE_TILES,
  };
};

class TileManager
{
public:
  static constexpr std::size_t CAPACITY = 8192;

  void init(entt::registry* registry, gpu::Allocator* allocator, TileManagerConfig config = {});
  void setDetailSse(double imagerySse, double terrainSse);
  void cleanup();
  void update(const Camera& camera, TimePoint now);
  TileStreamerStats stats() const { return imageryStreamer_.stats(); }
  ElevationStreamerStats elevationStats() const { return elevationStreamer_.stats(); }

private:
  entt::entity ensureGeometry(NodeCoords coords, TimePoint now, const NodeCoords* heightSource);
  void destroyGeometry(entt::entity entity);
  void logStreamerStats(TimePoint now);

  entt::registry* registry_ = nullptr;
  gpu::Allocator* allocator_ = nullptr;
  TileLodSelector lodSelector_;
  TilePlanner planner_;
  TileStreamer imageryStreamer_;
  ElevationStreamer elevationStreamer_;
  TileLodPolicy imageryDetail_;
  TileLodPolicy terrainDetail_;
  std::uint64_t frame_ = 0;
  TimePoint lastStatsLog_ = 0;
  LRUCache<NodeCoords, GeometryEntry, CAPACITY, NodeCoordsHasher, 16> geometryCache_;
};

} // namespace atl
