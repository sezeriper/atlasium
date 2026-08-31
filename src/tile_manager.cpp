#include "tile_manager.hpp"

#include "components.hpp"
#include "culling.hpp"
#include "gpu/allocator.hpp"
#include "tile_generator.hpp"
#include "tile_uv.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cassert>
#include <cstring>
#include <unordered_map>

namespace atl
{

std::optional<NodeCoords> resolveElevationSource(
  const TileAssetStore<HeightfieldTile>& assets, const NodeCoords& source)
{
  for (std::uint32_t level = source.level; level > 0; --level)
  {
    const NodeCoords candidate{level, source.x >> (source.level - level), source.y >> (source.level - level)};
    const HeightfieldTile* field = assets.payload(candidate);
    if (field != nullptr && !field->noData)
    {
      return candidate;
    }
  }
  return std::nullopt;
}

void TileManager::init(
  entt::registry* registry, gpu::Allocator* allocator, TileFetchConfig fetchConfig,
  TileFetchConfig elevationConfig)
{
  assert(registry != nullptr);
  assert(allocator != nullptr);
  registry_ = registry;
  allocator_ = allocator;
  streamer_.init(allocator, TileDecodePool::defaultWorkerCount(), std::move(fetchConfig));
  streamer_.start();
  elevationStreamer_.init(2, std::move(elevationConfig));
  elevationStreamer_.start();

  registry_->group<component::Position, component::VertexBuffer, component::Texture, component::UVTransform>();
}

void TileManager::cleanup()
{
  streamer_.stop();
  elevationStreamer_.stop();
  geometryCache_.clear([this](NodeCoords, GeometryEntry entry) { destroyGeometry(entry.entity); });
}

void TileManager::update(const Camera& camera, TimePoint now)
{
  registry_->clear<component::Visible>();
  ++frame_;
  streamer_.drainResults(frame_, now);
  elevationStreamer_.drainResults(frame_, now);

  const std::vector<NodeCoords> leaves = lodSelector_.selectVisibleLeaves(camera);
  const TilePlan plan = planner_.plan(leaves, streamer_.assets(), camera.position, now);
  const TilePlan elevationPlan =
    planner_.plan(leaves, elevationStreamer_.assets(), camera.position, now, TERRARIUM_MAX_ZOOM);
  const Frustum frustum = createFrustum(camera);

  std::unordered_map<NodeCoords, NodeCoords, NodeCoordsHasher> heightSources;
  heightSources.reserve(elevationPlan.visibleTiles.size());
  for (const PlannedTile& planned : elevationPlan.visibleTiles)
  {
    heightSources.emplace(planned.geometry, planned.textureSource);
  }

  for (const PlannedTile& plannedTile : plan.visibleTiles)
  {
    const auto heightEntry = heightSources.find(plannedTile.geometry);
    std::optional<NodeCoords> heightSource;
    if (heightEntry != heightSources.end())
    {
      // Touch the planned source regardless of resolution: no-data markers are terminal known-missing
      // records that must stay resident so they are not re-fetched on every LRU cycle.
      elevationStreamer_.touch(heightEntry->second, frame_);
      heightSource = resolveElevationSource(elevationStreamer_.assets(), heightEntry->second);
      if (heightSource.has_value() && *heightSource != heightEntry->second)
      {
        elevationStreamer_.touch(*heightSource, frame_);
      }
    }
    const NodeCoords* usedHeightSource = heightSource.has_value() ? &*heightSource : nullptr;
    const entt::entity entity = ensureGeometry(plannedTile.geometry, now, usedHeightSource);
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

  streamer_.submit(plan.requests, now);
  elevationStreamer_.submit(elevationPlan.requests, now);
  allocator_->upload();
  logStreamerStats(now);
}

entt::entity TileManager::ensureGeometry(NodeCoords coords, TimePoint now, const NodeCoords* heightSource)
{
  const std::optional<GeometryEntry> cached = geometryCache_.get(coords, now);
  if (
    cached.has_value() && cached->heightSource.has_value() == (heightSource != nullptr) &&
    (heightSource == nullptr || *cached->heightSource == *heightSource))
  {
    return cached->entity;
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
  // Cesium HeightmapTerrainData: skirt = min(4 * levelMaxError, 1000 m), with levelMaxError being the
  // same synthesized one-texel geometricError the LOD selector refines on. Added to every tile,
  // flat fallbacks included — the flat-vs-terrain LOD boundary is exactly where cracks appear.
  const double skirtHeight = std::min(
    4.0 * tileGeometricError(generateBoundingSphereLoose(coords.level, coords.x, coords.y).radius),
    MAX_SKIRT_HEIGHT_METERS);
  if (heightSource != nullptr)
  {
    assert(elevationStreamer_.assets().isResident(*heightSource));
    const HeightfieldTile* field = elevationStreamer_.heightfield(*heightSource);
    assert(field != nullptr);
    const HeightfieldSampler sampler = {field, calculateTileUVTransform(coords, *heightSource)};
    generateTileVertices(coords, tileCenter, vertices, &sampler, skirtHeight);
  }
  else
  {
    generateTileVertices(coords, tileCenter, vertices, nullptr, skirtHeight);
  }

  const entt::entity entity = registry_->create();
  registry_->emplace<component::Position>(entity, tileCenter);
  registry_->emplace<component::VertexBuffer>(entity, vertexBuffer.buffer);
  registry_->emplace<component::Texture>(entity, nullptr);
  registry_->emplace<component::UVTransform>(entity);

  // Bounding sphere and horizon-culling point iterate the full span including skirts: the outward
  // offset (1e-5 of the tile extent) and drop only enlarge the sphere, so culling stays
  // conservative. Cesium excludes skirts from its OBB; accepted difference.
  const BoundingSphere boundingSphere = generateTileBoundingSphere(vertices, tileCenter);
  const glm::dvec3 horizonCullingPoint = generateHorizonCullingPoint(vertices, tileCenter, boundingSphere);
  registry_->emplace<component::BoundingSphere>(entity, boundingSphere);
  registry_->emplace<component::HorizonCullingPoint>(entity, horizonCullingPoint);

  const auto evicted = geometryCache_.insert(
    coords,
    GeometryEntry{
      .entity = entity,
      .heightSource = heightSource != nullptr ? std::optional<NodeCoords>(*heightSource) : std::nullopt},
    now);
  if (evicted.has_value())
  {
    if (registry_->all_of<component::Visible>(evicted->second.entity))
    {
      SDL_LogWarn(
        SDL_LOG_CATEGORY_APPLICATION,
        "Evicting visible tile z=%u x=%u y=%u; LRU capacity (%zu) may thrash",
        evicted->first.level,
        evicted->first.x,
        evicted->first.y,
        CAPACITY);
    }
    destroyGeometry(evicted->second.entity);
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
    "outstanding=%zu resident=%zu texture_mib=%.1f",
    static_cast<unsigned long long>(stats.submitted),
    static_cast<unsigned long long>(stats.loaded),
    static_cast<unsigned long long>(stats.failures),
    static_cast<unsigned long long>(stats.queueDrops),
    static_cast<unsigned long long>(stats.staleResults),
    static_cast<unsigned long long>(stats.uploadFailures),
    stats.outstanding,
    stats.resident,
    static_cast<double>(stats.textureBytes) / MEBIBYTE);
  SDL_Log(
    "Tiles network: requests=%llu bytes=%.1f MiB cacheWrites=%llu cacheHits=%llu notFound=%llu",
    static_cast<unsigned long long>(stats.networkRequests),
    static_cast<double>(stats.networkBytes) / MEBIBYTE,
    static_cast<unsigned long long>(stats.cacheWrites),
    static_cast<unsigned long long>(stats.cacheHits),
    static_cast<unsigned long long>(stats.notFound));
  const ElevationStreamerStats elevation = elevationStreamer_.stats();
  SDL_Log(
    "ElevationStreamer: submitted=%llu loaded=%llu zero_filled=%llu failures=%llu queue_drops=%llu stale=%llu "
    "outstanding=%zu resident=%zu heightfield_mib=%.1f",
    static_cast<unsigned long long>(elevation.submitted),
    static_cast<unsigned long long>(elevation.loaded),
    static_cast<unsigned long long>(elevation.zeroFilled),
    static_cast<unsigned long long>(elevation.failures),
    static_cast<unsigned long long>(elevation.queueDrops),
    static_cast<unsigned long long>(elevation.staleResults),
    elevation.outstanding,
    elevation.resident,
    static_cast<double>(elevation.residentBytes) / MEBIBYTE);
  SDL_Log(
    "Elevation network: requests=%llu bytes=%.1f MiB cacheWrites=%llu cacheHits=%llu notFound=%llu",
    static_cast<unsigned long long>(elevation.networkRequests),
    static_cast<double>(elevation.networkBytes) / MEBIBYTE,
    static_cast<unsigned long long>(elevation.cacheWrites),
    static_cast<unsigned long long>(elevation.cacheHits),
    static_cast<unsigned long long>(elevation.notFound));
}

} // namespace atl
