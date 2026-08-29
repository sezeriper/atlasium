#pragma once

#include "lru_cache.hpp"
#include "tile_lod_selector.hpp"
#include "tile_planner.hpp"
#include "tile_streamer.hpp"

#include <entt/entt.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace atl
{

namespace gpu
{
class Allocator;
}

class Camera;

class TileManager
{
public:
  static constexpr std::size_t CAPACITY = 8192;

  void init(entt::registry* registry, gpu::Allocator* allocator, std::filesystem::path tileRoot = {});
  void cleanup();
  void update(const Camera& camera, TimePoint now);
  TileStreamerStats stats() const { return streamer_.stats(); }

private:
  entt::entity ensureGeometry(NodeCoords coords, TimePoint now);
  void destroyGeometry(entt::entity entity);
  void logStreamerStats(TimePoint now);

  entt::registry* registry_ = nullptr;
  gpu::Allocator* allocator_ = nullptr;
  TileLodSelector lodSelector_;
  TilePlanner planner_;
  TileStreamer streamer_;
  std::uint64_t frame_ = 0;
  TimePoint lastStatsLog_ = 0;
  LRUCache<NodeCoords, entt::entity, CAPACITY, NodeCoordsHasher, 16> geometryCache_;
};

} // namespace atl
