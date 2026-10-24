#include "tile_manager.hpp"

#include "components.hpp"
#include "culling.hpp"
#include "gpu/allocator.hpp"
#include "tile_uv.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <optional>
#include <utility>

namespace atl
{

namespace
{
constexpr double MEBIBYTES_D = 1024.0 * 1024.0;

template <typename Stats>
void logNetworkStats(const char* label, const Stats& stats)
{
  SDL_Log(
    "%s network: requests=%llu bytes=%.1f MiB cacheWrites=%llu cacheHits=%llu notFound=%llu",
    label,
    static_cast<unsigned long long>(stats.networkRequests),
    static_cast<double>(stats.networkBytes) / MEBIBYTES_D,
    static_cast<unsigned long long>(stats.cacheWrites),
    static_cast<unsigned long long>(stats.cacheHits),
    static_cast<unsigned long long>(stats.notFound));
}
} // namespace

void TileManager::init(entt::registry* registry, gpu::Allocator* allocator, TileManagerConfig config)
{
  assert(registry != nullptr);
  assert(allocator != nullptr);
  registry_ = registry;
  allocator_ = allocator;
  memoryBudget_ = resolveTileMemoryBudget(config.memory.totalBytes);
  allocator_->setStagingBudget(memoryBudget_.stagingBytes);
  imageryStreamer_.setMemoryBudget(memoryBudget_.imageryBytes);
  const std::size_t decodeBudgetPerSource =
    std::max<std::size_t>(TILE_RGBA_BYTES, (memoryBudget_.transientBytes - memoryBudget_.stagingBytes) / 2);
  imageryStreamer_.setDecodeResultBudget(decodeBudgetPerSource);
  elevationStreamer_.setDecodeResultBudget(decodeBudgetPerSource);
  imageryDetail_ = config.imageryDetail;
  terrainDetail_ = config.terrainDetail;
  imageryDetail_.maxSourceTiles = std::min(imageryDetail_.maxSourceTiles, imageryStreamer_.sourceCapacity());
  terrainDetail_.maxSourceTiles = std::min(
    terrainDetail_.maxSourceTiles,
    std::min(ElevationStreamer::MAX_SOURCE_TILES, memoryBudget_.geometryBytes / VERTEX_BUFFER_SIZE_PER_TILE));
  SDL_Log(
    "Tile memory: total=%.1f MiB managed imagery=%.1f MiB geometry=%.1f MiB transient=%.1f MiB staging=%.1f MiB",
    static_cast<double>(memoryBudget_.totalBytes) / MEBIBYTES_D,
    static_cast<double>(memoryBudget_.imageryBytes) / MEBIBYTES_D,
    static_cast<double>(memoryBudget_.geometryBytes) / MEBIBYTES_D,
    static_cast<double>(memoryBudget_.transientBytes) / MEBIBYTES_D,
    static_cast<double>(memoryBudget_.stagingBytes) / MEBIBYTES_D);
  SDL_Log(
    "Tile detail: imagerySSE=%.1f maxLevel=%u maxSources=%zu "
    "terrainSSE=%.1f maxLevel=%u maxSources=%zu",
    imageryDetail_.maxScreenSpaceErrorPx,
    imageryDetail_.maxLevel,
    imageryDetail_.maxSourceTiles,
    terrainDetail_.maxScreenSpaceErrorPx,
    terrainDetail_.maxLevel,
    terrainDetail_.maxSourceTiles);
  imageryStreamer_.init(allocator, TileDecodePool::defaultWorkerCount(), std::move(config.imageryFetch));
  imageryStreamer_.start();
  elevationStreamer_.init(2, std::move(config.elevationFetch));
  elevationStreamer_.start();
  geometryStore_.init(registry, allocator, memoryBudget_.geometryBytes);

  registry_->group<component::Position, component::VertexBuffer, component::Texture, component::UVTransform>();
}

void TileManager::setDetailSse(double imagerySse, double terrainSse)
{
  assert(std::isfinite(imagerySse) && imagerySse > 0.0);
  assert(std::isfinite(terrainSse) && terrainSse > 0.0);
  imageryDetail_.maxScreenSpaceErrorPx = imagerySse;
  terrainDetail_.maxScreenSpaceErrorPx = terrainSse;
}

void TileManager::cleanup()
{
  imageryStreamer_.stop();
  elevationStreamer_.stop();
  activeRenderTiles_.clear();
  geometryStore_.cleanup();
}

void TileManager::handleMemoryPressure()
{
  const std::size_t floor = 512ull * 1024ull * 1024ull;
  const std::size_t reduced = std::max(floor, memoryBudget_.totalBytes * 3 / 4);
  if (reduced >= memoryBudget_.totalBytes)
  {
    return;
  }
  memoryBudget_ = resolveTileMemoryBudget(reduced, 0);
  allocator_->setStagingBudget(memoryBudget_.stagingBytes);
  imageryStreamer_.setMemoryBudget(memoryBudget_.imageryBytes);
  imageryStreamer_.trimInactive(frame_ > 0 ? frame_ - 1 : 0);
  geometryStore_.setMemoryBudget(memoryBudget_.geometryBytes, frame_ > 0 ? frame_ - 1 : 0);
  imageryDetail_.maxSourceTiles = std::min(imageryDetail_.maxSourceTiles, imageryStreamer_.sourceCapacity());
  terrainDetail_.maxSourceTiles = std::min(
    terrainDetail_.maxSourceTiles,
    std::min(ElevationStreamer::MAX_SOURCE_TILES, memoryBudget_.geometryBytes / VERTEX_BUFFER_SIZE_PER_TILE));
  SDL_LogWarn(
    SDL_LOG_CATEGORY_APPLICATION,
    "Low memory: tile pools reduced to %.1f MiB; active resources remain protected",
    static_cast<double>(memoryBudget_.totalBytes) / MEBIBYTES_D);
}

void TileManager::update(const Camera& camera, TimePoint now)
{
  ++frame_;
  imageryStreamer_.drainResults(frame_, now);
  elevationStreamer_.drainResults(now);
  elevationStreamer_.drainDecoded(
    now,
    [this, now](NodeCoords source, const HeightfieldTile& field)
    {
      const auto pending = pendingRebuilds_.find(source);
      if (pending == pendingRebuilds_.end())
      {
        return;
      }
      auto geometries = std::move(pending->second);
      pendingRebuilds_.erase(pending);
      for (const NodeCoords geometry : geometries)
      {
        const auto expected = pendingSourceByGeometry_.find(geometry);
        if (expected == pendingSourceByGeometry_.end() || expected->second != source)
        {
          continue;
        }
        if (geometryStore_.rebuildFromHeightfield(geometry, source, field, now, frame_))
        {
          pendingSourceByGeometry_.erase(expected);
        }
      }
    });

  lodSelector_.selectVisibleTiles(camera, imageryDetail_, terrainDetail_, selection_);
  planner_.plan(selection_.imageryTargets, imageryStreamer_, camera.position, now, imageryPlan_);
  planner_.plan(selection_.terrainTargets, elevationStreamer_, camera.position, now, elevationPlan_);

  updateVisibleGeometry(selection_, imageryPlan_, elevationPlan_, camera, now);

  imageryStreamer_.submit(imageryPlan_.requests, now);
  elevationStreamer_.submit(elevationPlan_.requests, now);
  allocator_->upload();
  logStreamerStats(now);
}

void TileManager::updateVisibleGeometry(
  const TileLodSelection& selection,
  const TilePlan& imageryPlan,
  const TilePlan& elevationPlan,
  const Camera& camera,
  TimePoint now)
{
  const Frustum frustum = createFrustum(camera);
  desiredRenderTiles_.clear();
  desiredRenderTiles_.reserve(selection.renderTiles.size());
  const auto cancelPendingRebuild = [this](NodeCoords geometry)
  {
    const auto expected = pendingSourceByGeometry_.find(geometry);
    if (expected == pendingSourceByGeometry_.end())
    {
      return;
    }
    const auto group = pendingRebuilds_.find(expected->second);
    if (group != pendingRebuilds_.end())
    {
      group->second.erase(geometry);
      if (group->second.empty())
      {
        pendingRebuilds_.erase(group);
      }
    }
    pendingSourceByGeometry_.erase(expected);
  };

  for (const TileRenderSelection& renderTile : selection.renderTiles)
  {
    const std::optional<NodeCoords> imagerySource = imageryPlan.sourceFor(renderTile.imageryTarget);
    const std::optional<NodeCoords> heightSource = elevationPlan.sourceFor(renderTile.terrainTarget);

    TileRenderDesired desired{.geometry = renderTile.geometry};
    desired.imagerySource = imagerySource;

    // Geometry is useful only once imagery has at least an ancestor binding. Until then the
    // previous active partition supplies coverage and avoids filling the geometry pool with
    // unrenderable placeholders during cold startup.
    if (!desired.imagerySource.has_value())
    {
      desiredRenderTiles_.push_back(desired);
      continue;
    }

    const entt::entity entity = geometryStore_.ensureExisting(renderTile.geometry, now, frame_);
    if (entity == entt::null)
    {
      SDL_LogError(
        SDL_LOG_CATEGORY_APPLICATION,
        "Failed to ensure geometry for tile %u,%u at level %u",
        renderTile.geometry.x,
        renderTile.geometry.y,
        renderTile.geometry.level);
      desiredRenderTiles_.push_back(desired);
      continue;
    }

    if (heightSource.has_value() && geometryStore_.needsRebuild(renderTile.geometry, *heightSource))
    {
      if (
        const auto expected = pendingSourceByGeometry_.find(renderTile.geometry);
        expected != pendingSourceByGeometry_.end() && expected->second != *heightSource)
      {
        cancelPendingRebuild(renderTile.geometry);
      }
      pendingSourceByGeometry_.insert_or_assign(renderTile.geometry, *heightSource);
      pendingRebuilds_[*heightSource].insert(renderTile.geometry);
    }
    else
    {
      // A completed replacement or a newly selected fallback invalidates any older decode that
      // could otherwise overwrite the currently correct geometry when it finishes late.
      cancelPendingRebuild(renderTile.geometry);
    }

    const bool geometryReady =
      !heightSource.has_value() || geometryStore_.hasHeightSource(renderTile.geometry, *heightSource);
    bool occluded = false;
    if (geometryReady)
    {
      const std::optional<GeometryView> geometry = geometryStore_.view(renderTile.geometry);
      assert(geometry.has_value() && geometry->entity == entity);
      occluded = isOccluded(camera.position, frustum, geometry->bounds, geometry->horizonCullingPoint);
    }

    const bool imageryReady = imageryStreamer_.isResident(*desired.imagerySource);
    // A tile with its final geometry outside the precise culling volume needs no render binding,
    // and therefore must not hold back an otherwise complete sibling transition. Before the
    // planned height source is built, the flat/older bounds are not authoritative.
    desired.readyForTransition = geometryReady && (occluded || imageryReady);
    desired.canRenderFallback = imageryReady && !occluded;
    desiredRenderTiles_.push_back(desired);
  }

  for (const auto& [source, _] : pendingRebuilds_)
  {
    static_cast<void>(elevationStreamer_.requestDecode(source));
  }

  usablePreviousRenderTiles_.clear();
  usablePreviousRenderTiles_.reserve(activeRenderTiles_.size());
  for (const TileRenderBinding& active : activeRenderTiles_)
  {
    if (
      imageryStreamer_.isResident(active.imagerySource) && imageryStreamer_.texture(active.imagerySource) != nullptr &&
      geometryStore_.view(active.geometry).has_value())
    {
      usablePreviousRenderTiles_.push_back(active);
    }
  }
  renderResolver_.resolve(desiredRenderTiles_, usablePreviousRenderTiles_, resolvedRenderTiles_);

  std::size_t oldIndex = 0;
  std::size_t newIndex = 0;
  while (oldIndex < activeRenderTiles_.size() || newIndex < resolvedRenderTiles_.size())
  {
    const bool hasOld = oldIndex < activeRenderTiles_.size();
    const bool hasNew = newIndex < resolvedRenderTiles_.size();
    const TileKey oldKey = hasOld ? tileKey(activeRenderTiles_[oldIndex].geometry) : std::numeric_limits<TileKey>::max();
    const TileKey newKey = hasNew ? tileKey(resolvedRenderTiles_[newIndex].geometry) : std::numeric_limits<TileKey>::max();

    if (hasOld && oldKey < newKey)
    {
      if (const std::optional<GeometryView> geometry = geometryStore_.view(activeRenderTiles_[oldIndex].geometry);
          geometry.has_value() && registry_->all_of<component::Visible>(geometry->entity))
      {
        registry_->remove<component::Visible>(geometry->entity);
      }
      ++oldIndex;
      continue;
    }

    const TileRenderBinding& binding = resolvedRenderTiles_[newIndex];
    const std::optional<GeometryView> geometry = geometryStore_.view(binding.geometry);
    const gpu::TextureHandle* texture = imageryStreamer_.texture(binding.imagerySource);
    if (geometry.has_value() && texture != nullptr)
    {
      const bool unchanged = hasOld && oldKey == newKey &&
                             activeRenderTiles_[oldIndex].imagerySource == binding.imagerySource &&
                             registry_->all_of<component::Visible>(geometry->entity);
      if (!unchanged)
      {
        registry_->emplace_or_replace<component::Texture>(geometry->entity, texture->texture);
        registry_->emplace_or_replace<component::UVTransform>(
          geometry->entity, calculateTileUVTransform(binding.geometry, binding.imagerySource));
        registry_->emplace_or_replace<component::Visible>(geometry->entity);
      }
      geometryStore_.touch(binding.geometry, frame_);
      imageryStreamer_.touch(binding.imagerySource, frame_);
    }

    if (hasOld && oldKey == newKey)
    {
      ++oldIndex;
    }
    ++newIndex;
  }
  activeRenderTiles_ = resolvedRenderTiles_;
}

void TileManager::logStreamerStats(TimePoint now)
{
  static const TimePoint interval = static_cast<TimePoint>(frequency * 2.0);
  if (now - lastStatsLog_ < interval)
  {
    return;
  }

  lastStatsLog_ = now;
  const TileStreamStats stats = imageryStreamer_.stats();
  SDL_Log(
    "ImageryStreamer: submitted=%llu loaded=%llu failures=%llu queue_drops=%llu stale=%llu upload_failures=%llu "
    "outstanding=%zu resident=%zu texture_mib=%.1f ready_disk=%zu reserved_mib=%.1f waits=%llu evictions=%llu",
    static_cast<unsigned long long>(stats.submitted),
    static_cast<unsigned long long>(stats.loaded),
    static_cast<unsigned long long>(stats.failures),
    static_cast<unsigned long long>(stats.queueDrops),
    static_cast<unsigned long long>(stats.staleResults),
    static_cast<unsigned long long>(stats.uploadFailures),
    stats.outstanding,
    stats.resident,
    static_cast<double>(stats.residentBytes) / MEBIBYTES_D,
    stats.readyOnDisk,
    static_cast<double>(stats.reservedBytes) / MEBIBYTES_D,
    static_cast<unsigned long long>(stats.capacityWaits),
    static_cast<unsigned long long>(stats.evictions));
  logNetworkStats("Tiles", stats);
  const TileStreamStats elevation = elevationStreamer_.stats();
  SDL_Log(
    "ElevationStreamer: submitted=%llu loaded=%llu failures=%llu queue_drops=%llu stale=%llu "
    "outstanding=%zu disk_sources=%zu transient_mib=%.1f queued_rebuilds=%zu redecodes=%llu",
    static_cast<unsigned long long>(elevation.submitted),
    static_cast<unsigned long long>(elevation.loaded),
    static_cast<unsigned long long>(elevation.failures),
    static_cast<unsigned long long>(elevation.queueDrops),
    static_cast<unsigned long long>(elevation.staleResults),
    elevation.outstanding,
    elevation.readyOnDisk,
    static_cast<double>(elevation.transientDecodeBytes) / MEBIBYTES_D,
    elevation.queuedRebuilds,
    static_cast<unsigned long long>(elevation.redecodes));
  logNetworkStats("Elevation", elevation);
}

} // namespace atl
