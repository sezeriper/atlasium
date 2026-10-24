#pragma once

#include "elevation_streamer.hpp"
#include "imagery_streamer.hpp"
#include "mapbox_tiles.hpp"
#include "tile_geometry_store.hpp"
#include "tile_lod_selector.hpp"
#include "tile_memory.hpp"
#include "tile_planner.hpp"
#include "tile_render_resolver.hpp"

#include <entt/entt.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace atl
{

namespace gpu
{
class Allocator;
}

class Camera;

struct TileManagerConfig
{
  TileFetchConfig imageryFetch;
  TileFetchConfig elevationFetch = terrariumFetchConfig();
  TileMemoryConfig memory;
  TileLodPolicy imageryDetail{
    .maxScreenSpaceErrorPx = 8.0,
    .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM,
    .maxSourceTiles = std::numeric_limits<std::size_t>::max(),
  };
  TileLodPolicy terrainDetail{
    .maxScreenSpaceErrorPx = 4.0,
    .maxLevel = TERRARIUM_MAX_ZOOM,
    .maxSourceTiles = std::numeric_limits<std::size_t>::max(),
  };
};

struct TileManagerStats
{
  TileStreamStats imagery;
  TileStreamStats terrain;
  TileGeometryStats geometry;
  TileMemoryBudget memory;
};

class TileManager
{
public:
  static constexpr std::size_t CAPACITY = TileGeometryStore::CAPACITY;

  void init(entt::registry* registry, gpu::Allocator* allocator, TileManagerConfig config = {});
  void setDetailSse(double imagerySse, double terrainSse);
  void cleanup();
  void handleMemoryPressure();
  void update(const Camera& camera, TimePoint now);
  TileManagerStats stats() const
  {
    return {
      .imagery = imageryStreamer_.stats(),
      .terrain = elevationStreamer_.stats(),
      .geometry = geometryStore_.stats(),
      .memory = memoryBudget_,
    };
  }

private:
  void updateVisibleGeometry(
    const TileLodSelection& selection,
    const TilePlan& imageryPlan,
    const TilePlan& elevationPlan,
    const Camera& camera,
    TimePoint now);
  void logStreamerStats(TimePoint now);

  entt::registry* registry_ = nullptr;
  gpu::Allocator* allocator_ = nullptr;
  TileLodSelector lodSelector_;
  TilePlanner planner_;
  TileLodSelection selection_;
  TilePlan imageryPlan_;
  TilePlan elevationPlan_;
  TileRenderResolver renderResolver_;
  std::vector<TileRenderDesired> desiredRenderTiles_;
  std::vector<TileRenderBinding> usablePreviousRenderTiles_;
  std::vector<TileRenderBinding> resolvedRenderTiles_;
  ImageryStreamer imageryStreamer_;
  ElevationStreamer elevationStreamer_;
  TileGeometryStore geometryStore_;
  TileLodPolicy imageryDetail_;
  TileLodPolicy terrainDetail_;
  TileMemoryBudget memoryBudget_;
  std::unordered_map<NodeCoords, std::unordered_set<NodeCoords, NodeCoordsHasher>, NodeCoordsHasher> pendingRebuilds_;
  std::unordered_map<NodeCoords, NodeCoords, NodeCoordsHasher> pendingSourceByGeometry_;
  // The render partition is residency-gated independently from the desired LOD partition. Each
  // active geometry remembers the imagery source whose binding remains valid while a parent/child
  // replacement is still being prepared.
  std::vector<TileRenderBinding> activeRenderTiles_;
  std::uint64_t frame_ = 0;
  TimePoint lastStatsLog_ = 0;
};

} // namespace atl
