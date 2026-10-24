#include "tile_loading_test_support.hpp"

namespace atl::test
{
using namespace atl;
using namespace std::chrono_literals;

gpu::TextureHandle fakeTexture(std::uintptr_t value)
{
  return {
    .texture = reinterpret_cast<SDL_GPUTexture*>(value),
    .size = static_cast<Uint32>(TILE_RGBA_MIP_BYTES),
    .uploadSize = static_cast<Uint32>(TILE_RGBA_BYTES),
    .width = TILE_PIXEL_WIDTH,
    .height = TILE_PIXEL_HEIGHT,
  };
}

struct FakeAssets
{
  std::unordered_set<NodeCoords, NodeCoordsHasher> resident;
  std::unordered_set<NodeCoords, NodeCoordsHasher> unavailable;

  bool isResident(NodeCoords value) const { return resident.contains(value); }
  bool canRequest(NodeCoords value, TimePoint) const { return !unavailable.contains(value); }
};

const TileRequest* requestFor(const TilePlan& plan, NodeCoords value)
{
  const auto it = std::find_if(
    plan.requests.begin(),
    plan.requests.end(),
    [value](const TileRequest& request) { return request.coords == value; });
  return it == plan.requests.end() ? nullptr : &*it;
}

bool ordered(const std::vector<TileRequest>& requests)
{
  return std::is_sorted(
    requests.begin(),
    requests.end(),
    [](const TileRequest& lhs, const TileRequest& rhs)
    {
      if (lhs.requestClass != rhs.requestClass)
        return lhs.requestClass == TileRequestClass::Fallback;
      if (lhs.coords.level != rhs.coords.level)
        return lhs.coords.level > rhs.coords.level;
      if (lhs.distanceSq != rhs.distanceSq)
        return lhs.distanceSq < rhs.distanceSq;
      if (lhs.coords.x != rhs.coords.x)
        return lhs.coords.x < rhs.coords.x;
      return lhs.coords.y < rhs.coords.y;
    });
}

void testPlanner()
{
  TilePlanner planner;
  const glm::dvec3 camera{0.0};

  {
    FakeAssets assets;
    const NodeCoords target = node(3, 5, 6);
    assets.resident.insert(target);
    const TilePlan plan = planner.plan(std::span<const NodeCoords>(&target, 1), assets, camera, 1);
    expect(
      plan.resolvedSources.size() == 1 && resolvedSourceFor(plan, target) == target,
      "planner resolves an exact resident target");
    expect(plan.requests.empty(), "exact resident target needs no request");
  }

  {
    FakeAssets assets;
    const NodeCoords target = node(3, 5, 6);
    const NodeCoords ancestor = node(2, 2, 3);
    assets.resident.insert(node(1, 1, 1));
    assets.resident.insert(ancestor);
    const TilePlan plan = planner.plan(std::span<const NodeCoords>(&target, 1), assets, camera, 1);
    expect(
      plan.resolvedSources.size() == 1 && resolvedSourceFor(plan, target) == ancestor,
      "planner resolves a target to its finest resident ancestor");
    expect(
      plan.requests.size() == 1 && plan.requests[0].coords == target &&
        plan.requests[0].requestClass == TileRequestClass::Refinement,
      "planner requests only missing descendants through its exact target");
  }

  {
    FakeAssets assets;
    const std::array targets{node(3, 4, 4), node(3, 5, 4)};
    const TilePlan plan = planner.plan(targets, assets, camera, 1);
    expect(plan.resolvedSources.empty(), "blank targets emit no resolved sources");
    expect(
      std::all_of(
        plan.requests.begin(),
        plan.requests.end(),
        [](const TileRequest& request) { return request.requestClass == TileRequestClass::Fallback; }),
      "blank targets emit fallback requests");
    expect(
      std::count_if(
        plan.requests.begin(),
        plan.requests.end(),
        [](const TileRequest& request) { return request.coords == node(1, 1, 1); }) == 1,
      "shared fallback requests deduplicate");
    expect(
      ordered(plan.requests) && plan.requests.front().coords.level == 3, "fallback requests sort deepest (near) first");
  }

  {
    FakeAssets assets;
    assets.resident.insert(node(1, 0, 0));
    const std::array targets{node(3, 0, 0), node(3, 3, 3)};
    const TilePlan plan = planner.plan(targets, assets, camera, 1);
    expect(
      ordered(plan.requests) && !plan.requests.empty() && plan.requests.front().coords.level == 3 &&
        plan.requests.front().requestClass == TileRequestClass::Refinement,
      "refinement requests sort deep then near");
  }

  {
    TileAssetStore<gpu::TextureHandle> assets;
    const NodeCoords source = node(1, 0, 0);
    const NodeCoords inFlight = node(2, 0, 0);
    const NodeCoords cooling = node(3, 0, 0);
    const auto sourceGeneration = assets.beginRequest(source, 1);
    assets.makeResident(source, *sourceGeneration, fakeTexture(1), 1);
    const auto inFlightGeneration = assets.beginRequest(inFlight, 1);
    const auto coolingGeneration = assets.beginRequest(cooling, 1);
    assets.markFailed(cooling, *coolingGeneration, 100);
    const std::array targets{cooling};
    const TilePlan plan = planner.plan(targets, assets, camera, 1);
    expect(
      inFlightGeneration.has_value() && plan.resolvedSources.size() == 1 &&
        resolvedSourceFor(plan, cooling) == source && plan.requests.empty(),
      "resident, in-flight, and cooling-down coordinates are excluded");
  }
}

void testTileKey()
{
  std::unordered_set<TileKey, TileKeyHasher> keys;
  for (std::uint32_t level = 1; level <= 31; ++level)
  {
    const std::uint32_t edge = std::uint32_t{1} << (level - 1);
    const std::array samples{
      node(level, 0, 0),
      node(level, edge, 0),
      node(level, 0, edge),
      node(level, edge, edge),
    };
    for (const NodeCoords coords : samples)
    {
      expect(keys.insert(tileKey(coords)).second, "tile keys are unique across sampled z1-z31 coordinates");
    }
  }

  const NodeCoords rootChild = node(1, 1, 0);
  NodeCoords descendant = rootChild;
  for (std::uint32_t level = 2; level <= 31; ++level)
  {
    descendant = node(level, descendant.x * 2 + 1, descendant.y * 2 + 1);
    expect(
      tileParent(tileKey(descendant)) == tileKey(node(level - 1, descendant.x >> 1, descendant.y >> 1)),
      "tile key parent is a right shift through z31");
  }
  expect(
    isDescendantOrSelf(tileKey(descendant), tileKey(rootChild)) &&
      !isDescendantOrSelf(tileKey(rootChild), tileKey(descendant)),
    "tile key ancestry follows the quadtree direction");
}

void testTileRenderResolver()
{
  TileRenderResolver resolver;
  std::vector<TileRenderBinding> output;
  const TileRenderBinding parent{.geometry = node(1, 0, 0), .imagerySource = node(1, 0, 0)};
  const std::array children{
    TileRenderDesired{.geometry = node(2, 0, 0), .imagerySource = node(2, 0, 0), .readyForTransition = true,
                      .canRenderFallback = true},
    TileRenderDesired{.geometry = node(2, 1, 0), .imagerySource = node(2, 1, 0), .readyForTransition = true,
                      .canRenderFallback = true},
    TileRenderDesired{.geometry = node(2, 0, 1), .imagerySource = node(2, 0, 1), .readyForTransition = true,
                      .canRenderFallback = true},
    TileRenderDesired{.geometry = node(2, 1, 1), .imagerySource = node(2, 1, 1), .readyForTransition = true,
                      .canRenderFallback = true},
  };
  const std::array previousParent{parent};
  resolver.resolve(children, previousParent, output);
  expect(output.size() == children.size(), "complete desired children replace their active parent atomically");

  auto pendingChildren = children;
  pendingChildren.back().readyForTransition = false;
  resolver.resolve(pendingChildren, previousParent, output);
  expect(
    output.size() == 1 && output.front().geometry == parent.geometry,
    "one pending child retains complete active parent coverage without partial refinement");

  const std::array previousChildren{
    TileRenderBinding{.geometry = node(2, 0, 0), .imagerySource = node(2, 0, 0)},
    TileRenderBinding{.geometry = node(2, 1, 0), .imagerySource = node(2, 1, 0)},
    TileRenderBinding{.geometry = node(2, 0, 1), .imagerySource = node(2, 0, 1)},
    TileRenderBinding{.geometry = node(2, 1, 1), .imagerySource = node(2, 1, 1)},
  };
  const std::array pendingParent{
    TileRenderDesired{.geometry = parent.geometry, .imagerySource = parent.imagerySource, .readyForTransition = false,
                      .canRenderFallback = true},
  };
  resolver.resolve(pendingParent, previousChildren, output);
  expect(output.size() == previousChildren.size(), "pending coarsening retains every active child");

  const std::array coldFallback{
    TileRenderDesired{.geometry = node(3, 3, 3), .imagerySource = node(2, 1, 1), .readyForTransition = false,
                      .canRenderFallback = true},
  };
  resolver.resolve(coldFallback, {}, output);
  expect(output.size() == 1 && output.front().geometry == coldFallback.front().geometry, "cold tiles use flat fallback");

  const std::array culledChild{
    TileRenderDesired{.geometry = node(2, 0, 0), .imagerySource = node(2, 0, 0), .readyForTransition = true,
                      .canRenderFallback = false},
  };
  resolver.resolve(culledChild, previousParent, output);
  expect(output.empty(), "authoritatively culled ready tiles do not retain old coverage");

  const bool nonOverlapping = std::none_of(output.begin(), output.end(), [&output](const TileRenderBinding& lhs)
  {
    return std::any_of(output.begin(), output.end(), [&lhs](const TileRenderBinding& rhs)
    {
      return lhs.geometry != rhs.geometry &&
             (isDescendantOrSelf(tileKey(lhs.geometry), tileKey(rhs.geometry)) ||
              isDescendantOrSelf(tileKey(rhs.geometry), tileKey(lhs.geometry)));
    });
  });
  expect(nonOverlapping, "resolved render partitions never overlap");
}

void testRetryClassification()
{
  expect(
    retryClassFor(TileFetchError::NotFound) == TileRetryClass::NotFound,
    "not-found fetches use the long missing-data cooldown");
  expect(retryClassFor(TileFetchError::Auth) == TileRetryClass::Auth, "auth fetches use the auth cooldown");
  expect(
    retryClassFor(TileFetchError::RateLimited) == TileRetryClass::RateLimited,
    "rate-limited fetches use the rate-limit cooldown");
  expect(
    retryClassFor(TileFetchError::Network) == TileRetryClass::Transient, "network fetches use the transient cooldown");
}

void testTileMemoryBudget()
{
  const TileMemoryBudget minimum = resolveTileMemoryBudget(0, 1024);
  expect(minimum.totalBytes == 512 * MEBIBYTE, "automatic tile budget clamps a small machine to 512 MiB");

  const TileMemoryBudget maximum = resolveTileMemoryBudget(0, 32 * 1024);
  expect(maximum.totalBytes == 4 * 1024 * MEBIBYTE, "automatic tile budget clamps a large machine to 4 GiB");

  const TileMemoryBudget configured = resolveTileMemoryBudget(768 * MEBIBYTE, 0);
  const std::size_t managed = configured.totalBytes - configured.managementBytes;
  expect(
    configured.totalBytes == 768 * MEBIBYTE && configured.managementBytes == configured.totalBytes / 20 &&
      configured.transientBytes == 128 * MEBIBYTE && configured.geometryBytes == 64 * MEBIBYTE &&
      configured.imageryBytes + configured.transientBytes + configured.geometryBytes == managed,
    "configured memory budget reserves overhead then partitions transient, geometry, and imagery pools");
  expect(
    configured.stagingBytes == 32 * MEBIBYTE && configured.stagingBytes <= configured.transientBytes,
    "staging is bounded within the transient decode budget");

  std::size_t mipBytes = 0;
  for (std::size_t edge = TILE_PIXEL_WIDTH; edge > 0; edge /= 2)
  {
    mipBytes += edge * edge * 4;
  }
  expect(mipBytes == TILE_RGBA_MIP_BYTES, "full nine-level imagery mip accounting is exact");
}

void testAssetStore()
{
  const TimePoint start = 1'000;
  const TimePoint cooldown = static_cast<TimePoint>(frequency * 3.0);
  const NodeCoords value = node(1, 0, 0);
  TileAssetStore<gpu::TextureHandle> assets;

  const auto first = assets.beginRequest(value, start);
  expect(first.has_value() && assets.state(value) == TileAssetState::InFlight, "missing transitions to in-flight");
  expect(!assets.beginRequest(value, start).has_value(), "duplicate begin is rejected");
  assets.markFailed(value, *first, start + cooldown);
  expect(
    assets.state(value) == TileAssetState::CoolingDown && !assets.canRequest(value, start + cooldown - 1) &&
      assets.canRequest(value, start + cooldown),
    "failure cooldown honors the three-second boundary");

  const auto second = assets.beginRequest(value, start + cooldown);
  expect(second.has_value() && *second > *first, "retry generation advances monotonically");
  assets.cancelRequest(value, *second);
  expect(assets.state(value) == TileAssetState::Missing, "matching cancellation returns to missing");

  const NodeCoords ready = node(1, 1, 1);
  const auto readyGeneration = assets.beginRequest(ready, start);
  assets.makeReadyOnDisk(ready, *readyGeneration);
  const auto decodeGeneration = assets.beginReadyDecode(ready);
  expect(
    assets.state(ready) == TileAssetState::InFlight && decodeGeneration == readyGeneration &&
      assets.acceptsResult(ready, *decodeGeneration),
    "ready-on-disk work retains its generation until GPU capacity starts decoding it");
  assets.cancelRequest(ready, *decodeGeneration);

  const NodeCoords stale = node(2, 1, 1);
  const auto staleGeneration = assets.beginRequest(stale, start);
  assets.cancelRequest(stale, *staleGeneration);
  const auto currentGeneration = assets.beginRequest(stale, start);
  assets.makeResident(stale, *staleGeneration, fakeTexture(2), 1);
  assets.markFailed(stale, *staleGeneration, start + cooldown);
  expect(assets.state(stale) == TileAssetState::InFlight, "stale completion and failure are rejected");
  assets.makeResident(stale, *currentGeneration, fakeTexture(3), 2);
  const gpu::TextureHandle* texture = assets.payload(stale);
  expect(
    texture != nullptr && texture->texture == fakeTexture(3).texture && assets.residentBytes() == TILE_RGBA_MIP_BYTES,
    "resident lookup and byte accounting are exact-coordinate");

  {
    TileAssetStore<gpu::TextureHandle> protectedAssets;
    const auto generation = protectedAssets.beginRequest(value, start);
    protectedAssets.makeResident(value, *generation, fakeTexture(4), 10);
    std::size_t releases = 0;
    expect(
      !protectedAssets.evictToFit(
        TILE_RGBA_MIP_BYTES, TILE_RGBA_MIP_BYTES, 10, [&releases](gpu::TextureHandle) { ++releases; }) &&
        releases == 0 && protectedAssets.isResident(value),
      "protected frame eviction is non-mutating");
  }

  {
    TileAssetStore<gpu::TextureHandle> evictionAssets;
    const NodeCoords old = node(2, 0, 0);
    const NodeCoords newer = node(2, 1, 0);
    const auto oldGeneration = evictionAssets.beginRequest(old, start);
    const auto newerGeneration = evictionAssets.beginRequest(newer, start);
    evictionAssets.makeResident(old, *oldGeneration, fakeTexture(5), 3);
    evictionAssets.makeResident(newer, *newerGeneration, fakeTexture(6), 5);
    std::vector<SDL_GPUTexture*> releases;
    expect(
      evictionAssets.evictToFit(
        2 * TILE_RGBA_MIP_BYTES,
        TILE_RGBA_MIP_BYTES,
        10,
        [&releases](gpu::TextureHandle handle) { releases.push_back(handle.texture); }) &&
        releases.size() == 1 && releases.front() == fakeTexture(5).texture && !evictionAssets.isResident(old) &&
        evictionAssets.isResident(newer),
      "oldest unprotected resident is evicted first");
  }

  {
    TileAssetStore<gpu::TextureHandle> budget;
    for (std::uint32_t i = 0; i < 1024; ++i)
    {
      const NodeCoords resident = node(20, i, 0);
      const auto generation = budget.beginRequest(resident, start);
      budget.makeResident(resident, *generation, fakeTexture(100 + i), 0);
    }
    const NodeCoords incoming = node(20, 1024, 0);
    const auto incomingGeneration = budget.beginRequest(incoming, start);
    std::size_t releases = 0;
    expect(
      budget.evictToFit(
        1024 * TILE_RGBA_MIP_BYTES, TILE_RGBA_MIP_BYTES, 1, [&releases](gpu::TextureHandle) { ++releases; }) &&
        releases == 1,
      "the 1,025th full-mip texture requires exactly one LRU eviction");
    budget.makeResident(incoming, *incomingGeneration, fakeTexture(2'000), 1);
    expect(
      budget.residentCount() == 1024 && budget.residentBytes() == 1024 * TILE_RGBA_MIP_BYTES,
      "resident texture budget retains full mip-chain accounting");
  }

  {
    TileAssetStore<gpu::TextureHandle> metadata;
    std::vector<NodeCoords> active;
    active.reserve(TileAssetStore<gpu::TextureHandle>::MAX_METADATA_RECORDS + 1);
    std::uint64_t lastGeneration = 0;
    for (std::uint32_t i = 0; i <= TileAssetStore<gpu::TextureHandle>::MAX_METADATA_RECORDS; ++i)
    {
      const NodeCoords current = node(20, i, 1);
      active.push_back(current);
      const auto generation = metadata.beginRequest(current, start);
      expect(generation.has_value(), "metadata test creates active records");
      if (i == TileAssetStore<gpu::TextureHandle>::MAX_METADATA_RECORDS)
        lastGeneration = *generation;
    }
    metadata.trimMetadata(start);
    expect(
      metadata.metadataCount() == TileAssetStore<gpu::TextureHandle>::MAX_METADATA_RECORDS + 1 &&
        metadata.state(active.front()) == TileAssetState::InFlight,
      "metadata trimming preserves active records");
    metadata.cancelRequest(active.back(), lastGeneration);
    metadata.trimMetadata(start);
    expect(
      metadata.state(active.front()) == TileAssetState::InFlight, "metadata trimming never removes an active record");
  }
}

void testUV()
{
  const component::UVTransform identity = calculateTileUVTransform(node(3, 5, 6), node(3, 5, 6));
  const component::UVTransform ancestor = calculateTileUVTransform(node(3, 5, 6), node(1, 1, 1));
  expect(identity.scale == glm::vec2{1.0f} && identity.offset == glm::vec2{0.0f}, "UV identity is exact");
  expect(
    ancestor.scale == glm::vec2{0.25f} && ancestor.offset == glm::vec2{0.25f, 0.5f},
    "UV ancestor mapping selects the expected subregion");
}

static bool sameNodeSet(const std::vector<NodeCoords>& lhs, const std::vector<NodeCoords>& rhs)
{
  return std::unordered_set<NodeCoords, NodeCoordsHasher>(lhs.begin(), lhs.end()) ==
         std::unordered_set<NodeCoords, NodeCoordsHasher>(rhs.begin(), rhs.end());
}

static bool isDescendantOrSelf(NodeCoords descendant, NodeCoords ancestor)
{
  return descendant.level >= ancestor.level && descendant.x >> (descendant.level - ancestor.level) == ancestor.x &&
         descendant.y >> (descendant.level - ancestor.level) == ancestor.y;
}

static bool renderTargetsValid(const TileLodSelection& selection)
{
  const std::unordered_set<NodeCoords, NodeCoordsHasher> imageryTargets(
    selection.imageryTargets.begin(), selection.imageryTargets.end());
  const std::unordered_set<NodeCoords, NodeCoordsHasher> terrainTargets(
    selection.terrainTargets.begin(), selection.terrainTargets.end());
  return std::all_of(
    selection.renderTiles.begin(),
    selection.renderTiles.end(),
    [&](const TileRenderSelection& renderTile)
    {
      return imageryTargets.contains(renderTile.imageryTarget) && terrainTargets.contains(renderTile.terrainTarget) &&
             isDescendantOrSelf(renderTile.geometry, renderTile.imageryTarget) &&
             isDescendantOrSelf(renderTile.geometry, renderTile.terrainTarget);
    });
}

void testLodSse()
{
  // Pure-math contract for Cesium-style SSE refinement: source targets respond independently to
  // fov, viewport height, camera altitude, and their own policy.
  const auto select = [](float fov, float viewportHeight, double altitude, TileLodPolicy imagery, TileLodPolicy terrain)
  {
    const GeoCoords geo{39.81, 30.53};
    Camera camera;
    camera.position = geoToECEF(geo, altitude);
    camera.up = geodeticNormal(glm::radians(geo.latitude), glm::radians(geo.longitude));
    camera.yaw = 0.0f;
    camera.pitch = glm::radians(-60.0f);
    camera.aspect = 16.0f / 9.0f;
    camera.near = 1.0f;
    camera.fov = fov;
    camera.viewportHeight = viewportHeight;
    return TileLodSelector().selectVisibleTiles(camera, imagery, terrain);
  };
  constexpr TileLodPolicy imageryDefault{.maxScreenSpaceErrorPx = 8.0, .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM};
  constexpr TileLodPolicy terrainDefault{.maxScreenSpaceErrorPx = 8.0, .maxLevel = TERRARIUM_MAX_ZOOM};
  constexpr TileLodPolicy terrainFavored{.maxScreenSpaceErrorPx = 4.0, .maxLevel = TERRARIUM_MAX_ZOOM};
  constexpr TileLodPolicy imageryFavored{.maxScreenSpaceErrorPx = 4.0, .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM};

  const TileLodSelection baseline = select(75.0f, 1080.0f, 30'000.0, imageryDefault, terrainDefault);
  const TileLodSelection terrainDetailed = select(75.0f, 1080.0f, 30'000.0, imageryDefault, terrainFavored);
  expect(!baseline.imageryTargets.empty(), "SSE selection returns visible imagery targets at baseline");
  expect(
    sameNodeSet(baseline.imageryTargets, terrainDetailed.imageryTargets),
    "terrain detail does not change imagery source targets");
  expect(maxLeafLevel(baseline.imageryTargets) == 10, "30 km reference imagery reaches measured z10");
  expect(maxLeafLevel(terrainDetailed.terrainTargets) == 11, "30 km reference terrain reaches measured z11");
  constexpr TileLodPolicy terrainFine{.maxScreenSpaceErrorPx = 0.5, .maxLevel = TERRARIUM_MAX_ZOOM};
  const TileLodSelection terrainFineSelection = select(75.0f, 1080.0f, 30'000.0, imageryDefault, terrainFine);
  expect(
    sameNodeSet(baseline.imageryTargets, terrainFineSelection.imageryTargets),
    "0.5 px terrain detail preserves imagery source coverage");
  expect(
    terrainFineSelection.terrainTargets.size() <= ElevationStreamer::MAX_SOURCE_TILES,
    "0.5 px startup terrain selection fits disk-backed geometry source admission");

  // The live toolbar drags terrain detail to 0.5 px on the real window (Retina pixel heights).
  // Sweep the interactive pose range, pair each pose's own coarse-terrain selection as the imagery
  // baseline, and record the largest working set so the residency budget is set from a measured
  // maximum rather than one pose.
  std::uint32_t maxFineTerrainTargets = 0;
  for (const float viewportHeight : {1080.0f, 1512.0f, 2160.0f})
  {
    for (const double altitude :
         {50'000.0, 30'000.0, 20'000.0, 15'000.0, 12'000.0, 10'000.0, 8'000.0, 5'000.0, 3'000.0, 2'000.0, 1'000.0})
    {
      const TileLodSelection coarsePose = select(75.0f, viewportHeight, altitude, imageryDefault, terrainDefault);
      const TileLodSelection finePose = select(75.0f, viewportHeight, altitude, imageryDefault, terrainFine);
      maxFineTerrainTargets =
        std::max(maxFineTerrainTargets, static_cast<std::uint32_t>(finePose.terrainTargets.size()));
      expect(
        sameNodeSet(coarsePose.imageryTargets, finePose.imageryTargets),
        "0.5 px terrain preserves imagery coverage in the pose sweep");
    }
  }
  SDL_Log(
    "0.5 px terrain pose sweep: max terrain targets = %u (geometry source cap = %zu)",
    maxFineTerrainTargets,
    ElevationStreamer::MAX_SOURCE_TILES);
  expect(
    maxFineTerrainTargets * 2 <= ElevationStreamer::MAX_SOURCE_TILES,
    "0.5 px terrain working set fits disk-backed source admission with 2x margin");

  // The desired 0.5 px imagery partition can exceed texture residency. The admission policy
  // keeps full coarse coverage, spends remaining slots on nearby exact targets, and leaves
  // terrain selection untouched.
  constexpr TileLodPolicy imageryFine{.maxScreenSpaceErrorPx = 0.5, .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM};
  constexpr TileLodPolicy imageryBudgeted{
    .maxScreenSpaceErrorPx = 0.5,
    .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM,
    .maxSourceTiles = ImageryStreamer::MAX_SOURCE_TILES,
  };
  std::size_t maxDesiredImageryTargets = 0;
  std::size_t maxAdmittedImageryTargets = 0;
  bool exercisedImageryAdmission = false;
  for (const float viewportHeight : {1080.0f, 1512.0f, 2160.0f})
  {
    for (const double altitude :
         {50'000.0, 30'000.0, 20'000.0, 15'000.0, 12'000.0, 10'000.0, 8'000.0, 5'000.0, 3'000.0, 2'000.0})
    {
      const TileLodSelection desiredPose = select(75.0f, viewportHeight, altitude, imageryFine, terrainDefault);
      const TileLodSelection admittedPose = select(75.0f, viewportHeight, altitude, imageryBudgeted, terrainDefault);
      const TileLodSelection coarsePose = select(75.0f, viewportHeight, altitude, imageryDefault, terrainDefault);
      maxDesiredImageryTargets = std::max(maxDesiredImageryTargets, desiredPose.imageryTargets.size());
      maxAdmittedImageryTargets = std::max(maxAdmittedImageryTargets, admittedPose.imageryTargets.size());
      exercisedImageryAdmission |= desiredPose.imageryTargets.size() > ImageryStreamer::MAX_SOURCE_TILES;
      expect(
        admittedPose.imageryTargets.size() <= ImageryStreamer::MAX_SOURCE_TILES,
        "imagery admission stays within the texture source budget");
      expect(
        sameNodeSet(coarsePose.terrainTargets, admittedPose.terrainTargets),
        "imagery admission preserves terrain coverage");
      expect(renderTargetsValid(admittedPose), "imagery admission maps every render tile to recorded ancestors");
    }
  }
  SDL_Log(
    "0.5 px imagery pose sweep: desired=%zu admitted=%zu cap=%zu",
    maxDesiredImageryTargets,
    maxAdmittedImageryTargets,
    ImageryStreamer::MAX_SOURCE_TILES);
  expect(exercisedImageryAdmission, "imagery sweep exercises source target admission");
  expect(
    maxAdmittedImageryTargets == ImageryStreamer::MAX_SOURCE_TILES,
    "imagery admission uses the available source target budget");

  // Regression: when either source target is coarser than render geometry, every render tile must
  // still reference a recorded ancestor or the source lookup misses and the tile is skipped.
  expect(renderTargetsValid(terrainDetailed), "combined render targets are recorded ancestors");
  expect(renderTargetsValid(terrainFineSelection), "0.5 px render targets are recorded ancestors");

  const TileLodSelection imageryDetailed = select(75.0f, 1080.0f, 30'000.0, imageryFavored, terrainDefault);
  expect(
    sameNodeSet(baseline.terrainTargets, imageryDetailed.terrainTargets),
    "imagery detail does not change terrain source targets");
  expect(renderTargetsValid(imageryDetailed), "imagery-favored render targets are recorded ancestors");

  constexpr TileLodPolicy imageryCeiling{.maxScreenSpaceErrorPx = 8.0, .maxLevel = 9};
  constexpr TileLodPolicy terrainCeiling{.maxScreenSpaceErrorPx = 4.0, .maxLevel = 10};
  const TileLodSelection imageryLimited = select(75.0f, 1080.0f, 30'000.0, imageryCeiling, terrainFavored);
  const TileLodSelection terrainLimited = select(75.0f, 1080.0f, 30'000.0, imageryDefault, terrainCeiling);
  expect(
    maxLeafLevel(imageryLimited.imageryTargets) <= imageryCeiling.maxLevel &&
      maxLeafLevel(imageryLimited.terrainTargets) == 11,
    "imagery ceiling limits only imagery targets");
  expect(
    maxLeafLevel(terrainLimited.terrainTargets) <= terrainCeiling.maxLevel &&
      maxLeafLevel(terrainLimited.imageryTargets) == 10,
    "terrain ceiling limits only terrain targets");

  const TileLodSelection baselineNear = select(75.0f, 1080.0f, 1000.0, imageryDefault, terrainDefault);
  const TileLodSelection narrowFov = select(3.0f, 1080.0f, 1000.0, imageryDefault, terrainDefault);
  const TileLodSelection tallViewport = select(75.0f, 43'200.0f, 1000.0, imageryDefault, terrainDefault);
  const TileLodSelection highCamera = select(75.0f, 1080.0f, 5000.0, imageryDefault, terrainDefault);
  expect(
    maxLeafLevel(narrowFov.imageryTargets) > maxLeafLevel(baselineNear.imageryTargets),
    "narrower fov refines imagery deeper");
  expect(
    maxLeafLevel(tallViewport.imageryTargets) > maxLeafLevel(baselineNear.imageryTargets),
    "taller viewport refines imagery deeper");
  expect(
    maxLeafLevel(baselineNear.imageryTargets) > maxLeafLevel(highCamera.imageryTargets), "higher camera stays coarser");
}

} // namespace atl::test
