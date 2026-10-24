#include "tile_geometry_store.hpp"

#include "components.hpp"
#include "culling.hpp"
#include "gpu/allocator.hpp"
#include "tile_generator.hpp"
#include "tile_uv.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cassert>

namespace atl
{

void TileGeometryStore::init(entt::registry* registry, gpu::Allocator* allocator, std::size_t memoryBudgetBytes)
{
  assert(registry != nullptr);
  assert(allocator != nullptr);
  assert(registry_ == nullptr);
  assert(allocator_ == nullptr);
  registry_ = registry;
  allocator_ = allocator;
  memoryBudgetBytes_ = memoryBudgetBytes;
}

void TileGeometryStore::cleanup()
{
  assert(registry_ != nullptr);
  assert(allocator_ != nullptr);
  for (const auto& [_, entry] : entries_)
  {
    destroy(entry.entity);
  }
  entries_.clear();
  lru_.clear();
  residentBytes_ = 0;
}

void TileGeometryStore::setMemoryBudget(std::size_t bytes, std::uint64_t protectedSinceFrame)
{
  memoryBudgetBytes_ = bytes;
  static_cast<void>(evictToFit(0, protectedSinceFrame));
}

entt::entity TileGeometryStore::ensureExisting(NodeCoords coords, TimePoint now, std::uint64_t frame)
{
  assert(registry_ != nullptr);
  assert(allocator_ != nullptr);
  if (const auto found = entries_.find(coords); found != entries_.end())
  {
    return found->second.entity;
  }
  return createFlat(coords, now, frame);
}

entt::entity TileGeometryStore::findExisting(NodeCoords coords, std::uint64_t frame)
{
  const auto found = entries_.find(coords);
  if (found == entries_.end())
  {
    return entt::null;
  }
  touch(found->second, frame);
  return found->second.entity;
}

std::optional<GeometryView> TileGeometryStore::view(NodeCoords coords) const
{
  const auto found = entries_.find(coords);
  if (found == entries_.end())
  {
    return std::nullopt;
  }
  return GeometryView{
    .entity = found->second.entity,
    .heightSource = found->second.heightSource,
    .bounds = found->second.bounds,
    .horizonCullingPoint = found->second.horizonCullingPoint,
  };
}

void TileGeometryStore::touch(NodeCoords coords, std::uint64_t frame)
{
  const auto found = entries_.find(coords);
  if (found != entries_.end())
  {
    touch(found->second, frame);
  }
}

bool TileGeometryStore::hasHeightSource(NodeCoords coords, NodeCoords heightSource) const
{
  const auto found = entries_.find(coords);
  return found != entries_.end() && found->second.heightSource == heightSource;
}

bool TileGeometryStore::needsRebuild(NodeCoords coords, NodeCoords heightSource) const
{
  const auto found = entries_.find(coords);
  return found == entries_.end() || found->second.heightSource != heightSource;
}

bool TileGeometryStore::rebuildFromHeightfield(
  NodeCoords coords, NodeCoords heightSource, const HeightfieldTile& heightfield, TimePoint now, std::uint64_t frame)
{
  entt::entity entity = ensureExisting(coords, now, frame);
  if (entity == entt::null)
  {
    return false;
  }
  Entry& entry = entries_.at(coords);
  if (entry.heightSource == heightSource)
  {
    return true;
  }
  // Keep a coarser (or flat) buffer live until this complete replacement has been staged. On a
  // failure the old entity remains untouched, so terrain never flashes flat for a frame.
  if (!writeGeometry(entry, coords, heightSource, &heightfield, true))
  {
    return false;
  }
  entry.heightSource = heightSource;
  touch(entry, frame);
  return true;
}

TileGeometryStats TileGeometryStore::stats() const
{
  return {
    .count = entries_.size(),
    .residentBytes = residentBytes_,
    .budgetBytes = memoryBudgetBytes_,
    .evictions = evictions_,
    .capacityWaits = capacityWaits_,
  };
}

entt::entity TileGeometryStore::createFlat(NodeCoords coords, TimePoint now, std::uint64_t frame)
{
  if (!evictToFit(VERTEX_BUFFER_SIZE_PER_TILE, frame > 0 ? frame - 1 : 0))
  {
    ++capacityWaits_;
    return entt::null;
  }

  const gpu::BufferHandle vertexBuffer = allocator_->createVertexBuffer(VERTEX_BUFFER_SIZE_PER_TILE);
  if (vertexBuffer.buffer == nullptr)
  {
    return entt::null;
  }

  const entt::entity entity = registry_->create();
  registry_->emplace<component::Position>(entity, tileToECEF(coords.level, coords.x + 0.5, coords.y + 0.5));
  registry_->emplace<component::VertexBuffer>(entity, vertexBuffer.buffer);
  registry_->emplace<component::Texture>(entity, nullptr);
  registry_->emplace<component::UVTransform>(entity);
  registry_->emplace<component::BoundingSphere>(entity);
  registry_->emplace<component::HorizonCullingPoint>(entity);

  auto [entry, inserted] = entries_.try_emplace(coords, Entry{.entity = entity, .lastUsedFrame = frame});
  assert(inserted);
  lru_.push_front(coords);
  entry->second.lruIt = lru_.begin();
  if (!writeGeometry(entry->second, coords, std::nullopt, nullptr, false))
  {
    lru_.erase(entry->second.lruIt);
    entries_.erase(entry);
    destroy(entity);
    return entt::null;
  }
  residentBytes_ += VERTEX_BUFFER_SIZE_PER_TILE;
  static_cast<void>(now);
  return entity;
}

bool TileGeometryStore::writeGeometry(
  Entry& entry,
  NodeCoords coords,
  std::optional<NodeCoords> heightSource,
  const HeightfieldTile* heightfield,
  bool cycleBuffer)
{
  assert(heightSource.has_value() == (heightfield != nullptr));
  SDL_GPUBuffer* rawBuffer = registry_->get<component::VertexBuffer>(entry.entity).value;
  const gpu::BufferHandle handle{.buffer = rawBuffer, .size = VERTEX_BUFFER_SIZE_PER_TILE};
  std::span<std::byte> memory = allocator_->allocateBuffer(handle, cycleBuffer);
  if (memory.size() != VERTEX_BUFFER_SIZE_PER_TILE)
  {
    return false;
  }

  std::span<gpu::Vertex> vertices(reinterpret_cast<gpu::Vertex*>(memory.data()), NUM_VERTICES_PER_TILE);
  const ECEFCoords tileCenter = tileToECEF(coords.level, coords.x + 0.5, coords.y + 0.5);
  const double skirtHeight = std::min(
    4.0 * tileGeometricError(generateBoundingSphereLoose(coords.level, coords.x, coords.y).radius),
    MAX_SKIRT_HEIGHT_METERS);
  if (heightfield != nullptr)
  {
    const HeightfieldSampler sampler = {heightfield, calculateTileUVTransform(coords, *heightSource)};
    generateTileVertices(coords, tileCenter, vertices, &sampler, skirtHeight);
  }
  else
  {
    generateTileVertices(coords, tileCenter, vertices, nullptr, skirtHeight);
  }

  entry.bounds = generateTileBoundingSphere(vertices, tileCenter);
  entry.horizonCullingPoint = generateHorizonCullingPoint(vertices, tileCenter, entry.bounds);
  registry_->replace<component::BoundingSphere>(entry.entity, entry.bounds);
  registry_->replace<component::HorizonCullingPoint>(entry.entity, entry.horizonCullingPoint);
  return true;
}

bool TileGeometryStore::evictToFit(std::size_t incomingBytes, std::uint64_t protectedSinceFrame)
{
  if (incomingBytes > memoryBudgetBytes_)
  {
    return false;
  }
  const std::size_t target = memoryBudgetBytes_ - incomingBytes;
  while (residentBytes_ > target)
  {
    if (lru_.empty())
    {
      return false;
    }
    const NodeCoords coords = lru_.back();
    const auto found = entries_.find(coords);
    if (found == entries_.end() || found->second.lastUsedFrame >= protectedSinceFrame)
    {
      return false;
    }
    destroy(found->second.entity);
    lru_.pop_back();
    entries_.erase(found);
    residentBytes_ -= VERTEX_BUFFER_SIZE_PER_TILE;
    ++evictions_;
  }
  return true;
}

void TileGeometryStore::touch(Entry& entry, std::uint64_t frame)
{
  entry.lastUsedFrame = frame;
  lru_.splice(lru_.begin(), lru_, entry.lruIt);
  entry.lruIt = lru_.begin();
}

void TileGeometryStore::destroy(entt::entity entity)
{
  SDL_GPUBuffer* vertexBuffer = registry_->get<component::VertexBuffer>(entity).value;
  allocator_->releaseBuffer(vertexBuffer);
  registry_->destroy(entity);
}

} // namespace atl
