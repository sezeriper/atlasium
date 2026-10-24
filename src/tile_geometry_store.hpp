#pragma once

#include "quadtree.hpp"
#include "terrarium.hpp"
#include "time.hpp"
#include "culling.hpp"

#include <entt/entt.hpp>

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <unordered_map>

namespace atl
{

namespace gpu
{
class Allocator;
}

struct TileGeometryStats
{
  std::size_t count = 0;
  std::size_t residentBytes = 0;
  std::size_t budgetBytes = 0;
  std::uint64_t evictions = 0;
  std::uint64_t capacityWaits = 0;
};

struct GeometryView
{
  entt::entity entity = entt::null;
  std::optional<NodeCoords> heightSource;
  BoundingSphere bounds;
  glm::dvec3 horizonCullingPoint{0.0};
};

// Main-thread ECS and vertex-buffer residency. It intentionally has no HeightfieldTile cache:
// field samples are supplied only for a rebuild and discarded by the caller immediately after.
class TileGeometryStore
{
public:
  static constexpr std::size_t CAPACITY = 8192;

  void init(entt::registry* registry, gpu::Allocator* allocator, std::size_t memoryBudgetBytes);
  void cleanup();
  void setMemoryBudget(std::size_t bytes, std::uint64_t protectedSinceFrame);

  entt::entity ensureExisting(NodeCoords coords, TimePoint now, std::uint64_t frame);
  entt::entity findExisting(NodeCoords coords, std::uint64_t frame);
  std::optional<GeometryView> view(NodeCoords coords) const;
  void touch(NodeCoords coords, std::uint64_t frame);
  bool hasHeightSource(NodeCoords coords, NodeCoords heightSource) const;
  bool needsRebuild(NodeCoords coords, NodeCoords heightSource) const;
  bool rebuildFromHeightfield(
    NodeCoords coords, NodeCoords heightSource, const HeightfieldTile& heightfield, TimePoint now, std::uint64_t frame);
  TileGeometryStats stats() const;

private:
  struct Entry
  {
    entt::entity entity = entt::null;
    std::optional<NodeCoords> heightSource;
    BoundingSphere bounds;
    glm::dvec3 horizonCullingPoint{0.0};
    std::uint64_t lastUsedFrame = 0;
    std::list<NodeCoords>::iterator lruIt{};
  };

  entt::entity createFlat(NodeCoords coords, TimePoint now, std::uint64_t frame);
  bool writeGeometry(
    Entry& entry,
    NodeCoords coords,
    std::optional<NodeCoords> heightSource,
    const HeightfieldTile* heightfield,
    bool cycleBuffer);
  bool evictToFit(std::size_t incomingBytes, std::uint64_t protectedSinceFrame);
  void touch(Entry& entry, std::uint64_t frame);
  void destroy(entt::entity entity);

  entt::registry* registry_ = nullptr;
  gpu::Allocator* allocator_ = nullptr;
  std::unordered_map<NodeCoords, Entry, NodeCoordsHasher> entries_;
  std::list<NodeCoords> lru_;
  std::size_t residentBytes_ = 0;
  std::size_t memoryBudgetBytes_ = 0;
  std::uint64_t evictions_ = 0;
  std::uint64_t capacityWaits_ = 0;
};

} // namespace atl
