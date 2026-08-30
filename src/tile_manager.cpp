#include "tile_manager.hpp"

#include "components.hpp"
#include "culling.hpp"
#include "gpu/allocator.hpp"
#include "tile_generator.hpp"
#include "tile_uv.hpp"

#include <SDL3/SDL.h>

#include <cassert>
#include <cstring>

namespace atl
{

void TileManager::init(entt::registry* registry, gpu::Allocator* allocator, TileFetchConfig fetchConfig)
{
  assert(registry != nullptr);
  assert(allocator != nullptr);
  registry_ = registry;
  allocator_ = allocator;
  streamer_.init(allocator, TileDecodePool::defaultWorkerCount(), std::move(fetchConfig));
  streamer_.start();

  registry_->group<component::Position, component::VertexBuffer, component::Texture, component::UVTransform>();
}

void TileManager::cleanup()
{
  streamer_.stop();
  geometryCache_.clear([this](NodeCoords, entt::entity entity) { destroyGeometry(entity); });
}

void TileManager::update(const Camera& camera, TimePoint now)
{
  registry_->clear<component::Visible>();
  ++frame_;
  streamer_.drainResults(frame_, now);

  const std::vector<NodeCoords> leaves = lodSelector_.selectVisibleLeaves(camera);
  const TilePlan plan = planner_.plan(leaves, streamer_.assets(), camera.position, now);
  const Frustum frustum = createFrustum(camera);

  for (const PlannedTile& plannedTile : plan.visibleTiles)
  {
    const entt::entity entity = ensureGeometry(plannedTile.geometry, now);
    if (entity == entt::null)
    {
      SDL_LogError(
        SDL_LOG_CATEGORY_APPLICATION,
        "Failed to ensure geometry for tile %u,%u at level %u",
        plannedTile.geometry.x,
        plannedTile.geometry.y,
        plannedTile.geometry.level);
      continue;
    }

    const BoundingSphere boundingSphere = registry_->get<component::BoundingSphere>(entity).value;
    const glm::dvec3 horizonCullingPoint = registry_->get<component::HorizonCullingPoint>(entity).value;
    if (isOccluded(camera.position, frustum, boundingSphere, horizonCullingPoint))
    {
      continue;
    }

    assert(streamer_.assets().isResident(plannedTile.textureSource));
    const gpu::TextureHandle& sourceTexture = *streamer_.texture(plannedTile.textureSource);
    registry_->emplace_or_replace<component::Texture>(entity, sourceTexture.texture);
    registry_->emplace_or_replace<component::UVTransform>(
      entity, calculateTileUVTransform(plannedTile.geometry, plannedTile.textureSource));
    registry_->emplace<component::Visible>(entity);
    streamer_.touch(plannedTile.textureSource, frame_);
  }

  streamer_.submit(plan.requests, frame_, now);
  allocator_->upload();
  logStreamerStats(now);
}

entt::entity TileManager::ensureGeometry(NodeCoords coords, TimePoint now)
{
  const std::optional<entt::entity> cached = geometryCache_.get(coords, now);
  if (cached.has_value())
  {
    return *cached;
  }

  const gpu::BufferHandle vertexBuffer = allocator_->createVertexBuffer(VERTEX_BUFFER_SIZE_PER_TILE);
  if (vertexBuffer.buffer == nullptr)
  {
    return entt::null;
  }

  std::span<std::byte> vertexBufferMemory = allocator_->allocateBuffer(vertexBuffer);
  if (vertexBufferMemory.size() != VERTEX_BUFFER_SIZE_PER_TILE)
  {
    allocator_->releaseBuffer(vertexBuffer.buffer);
    return entt::null;
  }

  std::span<gpu::Vertex> vertices(reinterpret_cast<gpu::Vertex*>(vertexBufferMemory.data()), NUM_VERTICES_PER_TILE);
  const ECEFCoords tileCenter = tileToECEF(coords.level, coords.x + 0.5, coords.y + 0.5);
  generateTileVertices(coords, tileCenter, vertices);

  const entt::entity entity = registry_->create();
  registry_->emplace<component::Position>(entity, tileCenter);
  registry_->emplace<component::VertexBuffer>(entity, vertexBuffer.buffer);
  registry_->emplace<component::Texture>(entity, nullptr);
  registry_->emplace<component::UVTransform>(entity);

  const BoundingSphere boundingSphere = generateTileBoundingSphere(vertices, tileCenter);
  const glm::dvec3 horizonCullingPoint = generateHorizonCullingPoint(vertices, tileCenter, boundingSphere);
  registry_->emplace<component::BoundingSphere>(entity, boundingSphere);
  registry_->emplace<component::HorizonCullingPoint>(entity, horizonCullingPoint);

  const auto evicted = geometryCache_.insert(coords, entity, now);
  if (evicted.has_value())
  {
    if (registry_->all_of<component::Visible>(evicted->second))
    {
      SDL_LogWarn(
        SDL_LOG_CATEGORY_APPLICATION,
        "Evicting visible tile z=%u x=%u y=%u; LRU capacity (%zu) may thrash",
        evicted->first.level,
        evicted->first.x,
        evicted->first.y,
        CAPACITY);
    }
    destroyGeometry(evicted->second);
  }

  return entity;
}

void TileManager::destroyGeometry(entt::entity entity)
{
  SDL_GPUBuffer* vertexBuffer = registry_->get<component::VertexBuffer>(entity).value;
  allocator_->releaseBuffer(vertexBuffer);
  registry_->destroy(entity);
}

void TileManager::logStreamerStats(TimePoint now)
{
  static const TimePoint interval = static_cast<TimePoint>(frequency * 2.0);
  if (now - lastStatsLog_ < interval)
  {
    return;
  }

  lastStatsLog_ = now;
  const TileStreamerStats stats = streamer_.stats();
  constexpr double MEBIBYTE = 1024.0 * 1024.0;
  SDL_Log(
    "TileStreamer: submitted=%llu loaded=%llu failures=%llu queue_drops=%llu stale=%llu upload_failures=%llu "
    "outstanding=%zu resident=%zu texture_mib=%.1f decoded_queue_mib=%.1f",
    static_cast<unsigned long long>(stats.submitted),
    static_cast<unsigned long long>(stats.loaded),
    static_cast<unsigned long long>(stats.failures),
    static_cast<unsigned long long>(stats.queueDrops),
    static_cast<unsigned long long>(stats.staleResults),
    static_cast<unsigned long long>(stats.uploadFailures),
    stats.outstanding,
    stats.resident,
    static_cast<double>(stats.textureBytes) / MEBIBYTE,
    static_cast<double>(stats.decodedQueueBytes) / MEBIBYTE);
  SDL_Log(
    "Tiles network: requests=%llu bytes=%.1f MiB cacheWrites=%llu cacheHits=%llu notFound=%llu",
    static_cast<unsigned long long>(stats.networkRequests),
    static_cast<double>(stats.networkBytes) / MEBIBYTE,
    static_cast<unsigned long long>(stats.cacheWrites),
    static_cast<unsigned long long>(stats.cacheHits),
    static_cast<unsigned long long>(stats.notFound));
}

} // namespace atl
