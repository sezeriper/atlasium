#pragma once

#include "components.hpp"
#include "culling.hpp"
#include "gpu/allocator.hpp"
#include "lru_cache.hpp"
#include "math.hpp"
#include "quadtree.hpp"
#include "texture_manager.hpp"
#include "tile_generator.hpp"
#include "tile_loader.hpp"
#include "time.hpp"
#include "utils.hpp"

#include <entt/entt.hpp>
#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/norm.hpp>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace atl
{
class TileManager
{
public:
  static constexpr std::size_t CAPACITY = 8192;
  // Max results drained per frame (bounds per-frame hitches).
  static constexpr std::size_t UPLOAD_BUDGET_PER_FRAME = 8;

  void init(entt::registry* registry, gpu::Allocator* allocator)
  {
    this->registry = registry;
    this->allocator = allocator;
    textureManager.init(allocator);

    tileLoader.start();

    registry->group<component::Position, component::VertexBuffer, component::Texture>();
  }

  void cleanup()
  {
    // Stop workers before ECS/GPU teardown.
    tileLoader.stop();

    cache.clear(
      [this](NodeCoords /*key*/, entt::entity entity)
      {
        if (entity != entt::null)
        {
          destroyTile(entity);
        }
      });
  }

  void update(const Camera& camera, TimePoint currentTime)
  {
    registry->clear<component::Visible>();

    const auto cameraPosition = camera.position;
    const auto frustum = createFrustum(camera);

    QuadTree quadtree;
    {
      // Timer quadTreeTimer("QuadTree build");
      constexpr std::uint32_t MAX_DEPTH = 19;
      quadtree.build(
        [cameraPosition, frustum](NodeCoords coords)
        {
          if (coords.level == MAX_DEPTH)
            return false;

          if (coords.level < 1)
            return true;

          const auto boundingSphere = generateBoundingSphereLoose(coords.level, coords.x, coords.y);
          const auto horizonCullingPoint = generateHorizonCullingPointLoose(boundingSphere);
          if (isOccluded(cameraPosition, frustum, boundingSphere, horizonCullingPoint))
            return false;

          const auto distance2 = glm::distance2(cameraPosition, boundingSphere.position);
          const double splitThreshold = boundingSphere.radius;

          if (distance2 > splitThreshold * splitThreshold)
            return false;

          return true;
        });
    }

    // Phase 1: drain results (create/upgrade entities, stamp cooldowns).
    drainResults(currentTime);

    // Phase 2: traverse leaves; fall back to the nearest ancestor entity, request own bytes.
    std::vector<PendingRequest> requests;
    requests.reserve(512);

    {
      // Timer traversalTimer("QuadTree traversal");
      quadtree.traverseLeaves(
        [this, cameraPosition, frustum, currentTime, &requests](NodeCoords coords)
        {
          auto entity = cache.get(coords, currentTime);

          const bool hasOwnBytes = entity.has_value() && registry->get<NodeCoords>(entity.value()) == coords;
          std::uint32_t fallbackLevel = 0; // nearest loaded fallback level; 0 = none
          if (!hasOwnBytes)
          {
            const auto ancestor = findNearestAncestor(coords, currentTime);
            if (ancestor != entt::null)
            {
              fallbackLevel = registry->get<NodeCoords>(ancestor).level;
              if (!entity.has_value())
              {
                entity = createEntityFromAncestor(coords, ancestor, currentTime);
              }
              else if (registry->get<NodeCoords>(entity.value()).level < fallbackLevel)
              {
                // A finer ancestor became available than the one this fallback was built
                // from: rebuild from it so the region refines instead of staying coarse.
                entity = createEntityFromAncestor(coords, ancestor, currentTime);
              }
            }
          }

          const bool hasEntity = entity.has_value() && entity.value() != entt::null;
          bool visible = false;
          if (hasEntity)
          {
            const auto boundingSphere = registry->get<component::BoundingSphere>(entity.value()).value;
            const auto horizonCullingPoint = registry->get<component::HorizonCullingPoint>(entity.value()).value;

            if (!isOccluded(cameraPosition, frustum, boundingSphere, horizonCullingPoint))
            {
              registry->emplace<component::Visible>(entity.value());
              visible = true;
            }
          }

          // Request own bytes: always for entity-less leaves, otherwise only if visible.
          if (!hasOwnBytes && (!hasEntity || visible) && tileLoader.shouldRequest(coords, currentTime))
          {
            const auto tileCenter = tileToECEF(coords.level, coords.x + 0.5, coords.y + 0.5);
            requests.push_back(PendingRequest{coords, glm::distance2(cameraPosition, tileCenter)});
            collectAncestorRequests(coords, fallbackLevel, cameraPosition, currentTime, requests);
          }
        });
    }

    // Phase 3: children-first, nearest-first — load the leaf's own (finest) data and its
    // nearest ancestors before coarser ones, so available detail shows promptly.
    std::sort(
      requests.begin(),
      requests.end(),
      [](const PendingRequest& a, const PendingRequest& b)
      {
        if (a.coords.level != b.coords.level)
          return a.coords.level > b.coords.level;
        return a.distanceSq > b.distanceSq;
      });
    for (const auto& request : requests)
    {
      tileLoader.request(request.coords);
    }

    allocator->upload();

    logLoaderStats(currentTime);
  }

private:
  static constexpr std::size_t PROBE_LIMIT = 16;
  static constexpr std::size_t TILE_RGBA_BYTES = 256 * 256 * 4;

  struct PendingRequest
  {
    NodeCoords coords;
    double distanceSq;
  };

  entt::registry* registry;
  gpu::Allocator* allocator;
  TextureManager textureManager;
  TileLoader tileLoader{contentRoot() / "tiles" / "eskisehir", TileLoader::defaultWorkerCount()};
  TimePoint lastStatsLog = 0;

  LRUCache<NodeCoords, entt::entity, CAPACITY, NodeCoordsHasher, PROBE_LIMIT> cache;

  // Create/upgrade on arrival (even if the camera moved on); failures stamp a cooldown.
  void drainResults(TimePoint currentTime)
  {
    for (std::size_t i = 0; i < UPLOAD_BUDGET_PER_FRAME; ++i)
    {
      auto result = tileLoader.tryPopResult();
      if (!result.has_value())
        break;

      const bool ok = !result->rgba.empty();
      if (ok && createEntityFromOwnBytes(result->coords, result->rgba, currentTime) == entt::null)
      {
        // Alloc failure: cooldown avoids re-reading the file in a loop.
        tileLoader.onResultConsumed(result->coords, false, currentTime);
      }
      else
      {
        tileLoader.onResultConsumed(result->coords, ok, currentTime);
      }
    }
  }

  // Creates or upgrades the entity from decoded bytes (evicting any existing one).
  entt::entity createEntityFromOwnBytes(
    const NodeCoords& coords, std::span<const std::byte> rgba, TimePoint currentTime)
  {
    if (rgba.size() != TILE_RGBA_BYTES)
      return entt::null;

    auto textureHandle = textureManager.allocate(256, 256);
    auto texture = textureManager.get(textureHandle);
    const std::span<std::byte> memory = allocator->allocateTexture(texture);
    if (memory.empty())
    {
      // Release the texture (also cancels its pending upload).
      textureManager.destroy(textureHandle);
      return entt::null;
    }
    std::copy(rgba.begin(), rgba.end(), memory.begin());

    return registerEntity(coords, textureHandle, coords, currentTime);
  }

  // Uses the ancestor's texture (addRef'd) and coords for UV mapping; no I/O, no creation.
  entt::entity createEntityFromAncestor(const NodeCoords& coords, entt::entity ancestor, TimePoint currentTime)
  {
    const NodeCoords loadedCoords = registry->get<NodeCoords>(ancestor);
    auto textureHandle = registry->get<component::TextureHandle>(ancestor).value;
    textureManager.addRef(textureHandle);

    return registerEntity(coords, textureHandle, loadedCoords, currentTime);
  }

  // Nearest cached ancestor entity, excluding the level-0 root.
  entt::entity findNearestAncestor(const NodeCoords& coords, TimePoint currentTime)
  {
    if (coords.level <= 1)
      return entt::null;

    for (std::uint32_t level = coords.level - 1; level >= 1; --level)
    {
      const NodeCoords ancestorCoords{level, coords.x >> (coords.level - level), coords.y >> (coords.level - level)};
      const auto cached = cache.get(ancestorCoords, currentTime);
      if (cached.has_value())
        return cached.value();
    }
    return entt::null;
  }

  // Requests the missing ancestors of a leaf that has no own data yet, so it can render
  // coarser detail instead of nothing. `aboveLevel` is the nearest loaded fallback level:
  // only ancestors deeper than it are requested, so the region refines toward full detail
  // once the fallback materialises. In-flight dedup and the failure cooldown bound the set.
  void collectAncestorRequests(
    const NodeCoords& coords,
    std::uint32_t aboveLevel,
    const glm::dvec3& cameraPosition,
    TimePoint currentTime,
    std::vector<PendingRequest>& requests)
  {
    for (std::uint32_t level = coords.level - 1; level > aboveLevel; --level)
    {
      const NodeCoords ancestor{level, coords.x >> (coords.level - level), coords.y >> (coords.level - level)};
      if (cache.get(ancestor, currentTime).has_value())
        continue;
      if (!tileLoader.shouldRequest(ancestor, currentTime))
        continue;
      const auto center = tileToECEF(ancestor.level, ancestor.x + 0.5, ancestor.y + 0.5);
      requests.push_back({ancestor, glm::distance2(cameraPosition, center)});
    }
  }

  // Creates the entity, registers it in the cache, destroys any evicted tile.
  entt::entity registerEntity(
    const NodeCoords& coords, const TextureHandle& textureHandle, const NodeCoords& loadedCoords, TimePoint currentTime)
  {
    const auto vertexBuffer = allocator->createVertexBuffer(VERTEX_BUFFER_SIZE_PER_TILE);
    std::span<std::byte> vertexBufferMemory = allocator->allocateBuffer(vertexBuffer);
    std::span<gpu::Vertex> vertices(reinterpret_cast<gpu::Vertex*>(vertexBufferMemory.data()), NUM_VERTICES_PER_TILE);
    auto tileCenter = tileToECEF(coords.level, coords.x + 0.5, coords.y + 0.5);
    generateTileVertices(coords, loadedCoords, tileCenter, vertices);

    auto entity = registry->create();
    registry->emplace<component::Position>(entity, tileCenter);
    registry->emplace<component::VertexBuffer>(entity, vertexBuffer.buffer);
    registry->emplace<component::Texture>(entity, textureManager.get(textureHandle).texture);
    registry->emplace<component::TextureHandle>(entity, textureHandle);
    // loadedCoords = texture source for UV mapping.
    registry->emplace<NodeCoords>(entity, loadedCoords);

    const auto boundingSphere = generateTileBoundingSphere(vertices, tileCenter);
    const auto horizonCullingPoint = generateHorizonCullingPoint(vertices, tileCenter, boundingSphere);
    registry->emplace<component::BoundingSphere>(entity, boundingSphere);
    registry->emplace<component::HorizonCullingPoint>(entity, horizonCullingPoint);

    auto evicted = cache.insert(coords, entity, currentTime);
    if (evicted.has_value() && evicted.value().second != entt::null)
    {
      const auto& [evictedCoords, evictedEntity] = evicted.value();
      if (registry->all_of<component::Visible>(evictedEntity))
      {
        SDL_LogWarn(
          SDL_LOG_CATEGORY_APPLICATION,
          "Evicting visible tile z=%u x=%u y=%u; LRU capacity (%lu) may thrash",
          evictedCoords.level,
          evictedCoords.x,
          evictedCoords.y,
          static_cast<unsigned long>(CAPACITY));
      }
      destroyTile(evictedEntity);
    }

    return entity;
  }

  void destroyTile(entt::entity entity)
  {
    auto vertexBufferComp = registry->get<component::VertexBuffer>(entity).value;
    allocator->releaseBuffer(vertexBufferComp);

    auto textureHandle = registry->get<component::TextureHandle>(entity).value;
    textureManager.destroy(textureHandle);

    registry->destroy(entity);
  }

  void logLoaderStats(TimePoint currentTime)
  {
    static const TimePoint interval = static_cast<TimePoint>(frequency * 2.0);
    if (currentTime - lastStatsLog < interval)
      return;

    lastStatsLog = currentTime;
    SDL_Log(
      "TileLoader: enqueued=%llu success=%llu failures=%llu dropped=%llu outstanding=%zu",
      static_cast<unsigned long long>(tileLoader.enqueuedCount()),
      static_cast<unsigned long long>(tileLoader.successCount()),
      static_cast<unsigned long long>(tileLoader.failureCount()),
      static_cast<unsigned long long>(tileLoader.droppedAtCapCount()),
      tileLoader.outstandingCount());
  }
};
} // namespace atl
