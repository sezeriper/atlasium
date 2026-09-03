#include "camera.hpp"
#include "components.hpp"
#include "elevation_streamer.hpp"
#include "mapbox_tiles.hpp"
#include "math.hpp"
#include "terrarium.hpp"
#include "tile_asset_store.hpp"
#include "tile_decode_pool.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_generator.hpp"
#include "tile_lod_selector.hpp"
#include "tile_manager.hpp"
#include "tile_planner.hpp"
#include "tile_streaming_types.hpp"
#include "tile_uv.hpp"

#include <SDL3/SDL.h>
#include <curl/curl.h>
#include <turbojpeg.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
using namespace atl;
using namespace std::chrono_literals;

int failures = 0;

void expect(bool condition, std::string_view message)
{
  if (!condition)
  {
    ++failures;
    std::cerr << "FAILED: " << message << '\n';
  }
}

NodeCoords node(std::uint32_t level, std::uint32_t x, std::uint32_t y) { return {level, x, y}; }

gpu::TextureHandle fakeTexture(std::uintptr_t value)
{
  return {
    .texture = reinterpret_cast<SDL_GPUTexture*>(value),
    .size = static_cast<Uint32>(TILE_RGBA_BYTES),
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
      plan.resolvedTargets.size() == 1 && plan.resolvedTargets[0].target == target &&
        plan.resolvedTargets[0].source == target,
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
      plan.resolvedTargets.size() == 1 && plan.resolvedTargets[0].target == target &&
        plan.resolvedTargets[0].source == ancestor,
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
    expect(plan.resolvedTargets.empty(), "blank targets emit no resolved sources");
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
      inFlightGeneration.has_value() && plan.resolvedTargets.size() == 1 && plan.requests.empty(),
      "resident, in-flight, and cooling-down coordinates are excluded");
  }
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
    texture != nullptr && texture->texture == fakeTexture(3).texture && assets.residentBytes() == TILE_RGBA_BYTES,
    "resident lookup and byte accounting are exact-coordinate");

  {
    TileAssetStore<gpu::TextureHandle> protectedAssets;
    const auto generation = protectedAssets.beginRequest(value, start);
    protectedAssets.makeResident(value, *generation, fakeTexture(4), 10);
    std::size_t releases = 0;
    expect(
      !protectedAssets.evictToFit(
        TILE_RGBA_BYTES, TILE_RGBA_BYTES, 10, [&releases](gpu::TextureHandle) { ++releases; }) &&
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
        2 * TILE_RGBA_BYTES,
        TILE_RGBA_BYTES,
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
      budget.evictToFit(256 * 1024 * 1024, TILE_RGBA_BYTES, 1, [&releases](gpu::TextureHandle) { ++releases; }) &&
        releases == 1,
      "the 1,025th texture requires exactly one 256 MiB eviction");
    budget.makeResident(incoming, *incomingGeneration, fakeTexture(2'000), 1);
    expect(
      budget.residentCount() == 1024 && budget.residentBytes() == 256 * 1024 * 1024,
      "resident texture budget remains 256 MiB");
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

static std::uint32_t maxLeafLevel(const std::vector<NodeCoords>& leaves)
{
  std::uint32_t maxLevel = 0;
  for (const NodeCoords& coords : leaves)
  {
    maxLevel = std::max(maxLevel, coords.level);
  }
  return maxLevel;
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
    terrainFineSelection.terrainTargets.size() <= ElevationStreamer::MAX_RESIDENT_HEIGHTFIELD_BYTES / HEIGHTFIELD_BYTES,
    "0.5 px startup terrain selection fits heightfield residency");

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
    "0.5 px terrain pose sweep: max terrain targets = %u (residency slots = %zu)",
    maxFineTerrainTargets,
    ElevationStreamer::MAX_RESIDENT_HEIGHTFIELD_BYTES / HEIGHTFIELD_BYTES);
  expect(
    maxFineTerrainTargets * 2 <= ElevationStreamer::MAX_RESIDENT_HEIGHTFIELD_BYTES / HEIGHTFIELD_BYTES,
    "0.5 px terrain working set fits heightfield residency with 2x margin");

  // The desired 0.5 px imagery partition can exceed texture residency. The admission policy
  // keeps full coarse coverage, spends remaining slots on nearby exact targets, and leaves
  // terrain selection untouched.
  constexpr TileLodPolicy imageryFine{.maxScreenSpaceErrorPx = 0.5, .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM};
  constexpr TileLodPolicy imageryBudgeted{
    .maxScreenSpaceErrorPx = 0.5,
    .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM,
    .maxSourceTiles = TileStreamer::MAX_SOURCE_TILES,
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
      exercisedImageryAdmission |= desiredPose.imageryTargets.size() > TileStreamer::MAX_SOURCE_TILES;
      expect(
        admittedPose.imageryTargets.size() <= TileStreamer::MAX_SOURCE_TILES,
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
    TileStreamer::MAX_SOURCE_TILES);
  expect(exercisedImageryAdmission, "imagery sweep exercises source target admission");
  expect(
    maxAdmittedImageryTargets == TileStreamer::MAX_SOURCE_TILES,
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

void testEarthCamera()
{
  const float width = 1440.0f;
  const float height = 900.0f;
  const GeoCoords geo{39.811124, 30.528396};
  const glm::dvec3 N = geodeticNormal(glm::radians(geo.latitude), glm::radians(geo.longitude));
  const glm::dvec3 north = groundNorth(N);
  const glm::dvec3 east = glm::cross(north, N);

  auto makeCameraAt = [](double distance, double tiltDeg, GeoCoords at, float vh, float vw)
  {
    EarthCamera cam;
    cam.viewportHeight = vh;
    cam.aspect = vw / vh;
    cam.target = geoToECEF(at);
    cam.distance = distance;
    cam.tilt = glm::radians(tiltDeg);
    cam.update(1.0);
    return cam;
  };
  // ECEF ground point under a screen pixel (ray vs. scaled ellipsoid).
  auto groundAtCursor = [&](const EarthCamera& cam, float px, float py) -> glm::dvec3
  {
    const double ndcX = 2.0 * px / (cam.viewportHeight * cam.aspect) - 1.0;
    const double ndcY = 1.0 - 2.0 * py / cam.viewportHeight;
    const double halfTan = std::tan(glm::radians(cam.fov) * 0.5);
    const glm::dvec3 right = glm::dvec3(cam.getRight());
    const glm::dvec3 screenUp = glm::normalize(glm::cross(right, glm::dvec3(cam.getFront())));
    const glm::dvec3 dir =
      glm::normalize(glm::dvec3(cam.getFront()) + right * (ndcX * halfTan * cam.aspect) + screenUp * (ndcY * halfTan));
    const glm::dvec3 o = cam.position / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const glm::dvec3 d = dir / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const double a = glm::dot(d, d);
    const double b = glm::dot(o, d);
    const double c = glm::dot(o, o) - 1.0;
    const double t = (-b - glm::sqrt(b * b - a * c)) / a;
    return cam.position + dir * t;
  };
  auto makeCamera = [&]() { return makeCameraAt(30'000.0, 0.0, geo, height, width); };
  EarthCamera camera = makeCamera();

  // Nadir: directly above the target, looking straight down along -N.
  expect(glm::distance(camera.position, camera.target + N * camera.distance) < 1.0, "nadir camera sits above target");
  expect(glm::dot(glm::dvec3(camera.getFront()), -N) > 0.999, "nadir camera looks straight down");

  // Tilt clamps at the Mapbox maxPitch of 85 deg.
  camera.tilt = glm::radians(89.0f);
  camera.update(0.0);
  const double frontUp = std::abs(glm::dot(glm::dvec3(camera.getFront()), N));
  expect(std::abs(frontUp - std::cos(glm::radians(85.0))) < 0.01, "tilt clamps at the 85 deg Mapbox maxPitch");
  camera.tilt = 0.0;
  camera.update(0.0);

  // Tilt past 180 must never flip under the globe: the pose uses the clamped angle even when
  // the public tilt member is written out of range directly.
  camera.tilt = glm::radians(135.0f);
  camera.update(0.0);
  expect(
    std::abs(glm::dot(glm::dvec3(camera.getFront()), N)) - std::cos(glm::radians(85.0)) < 0.01,
    "tilt past 90 never flips the view");
  camera.tilt = 0.0;
  camera.update(0.0);

  // Nadir up-vector is heading-aware: the exact-nadir fallback matches the tilt->0+ limit, so
  // dragging through pitch 0 rolls the view by the heading, not a jump to north.
  camera.heading = glm::radians(45.0);
  camera.tilt = glm::radians(0.0);
  camera.update(0.0);
  const glm::dvec3 headingUp = glm::normalize(north * std::cos(camera.heading) + east * std::sin(camera.heading));
  expect(glm::dot(glm::dvec3(camera.up), headingUp) > 0.999, "nadir up matches the heading-aware limit");
  camera.heading = 0.0;
  camera.tilt = 0.0;
  camera.update(0.0);

  // Left-drag right: map follows the cursor, so the target pans screen-left (east = screen right at
  // north-up nadir).
  const glm::dvec3 beforePan = camera.target;
  camera.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  camera.onMouseMotion(width * 0.5f + 10.0f, height * 0.5f);
  camera.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 10.0f, height * 0.5f, false, false);
  expect(glm::dot(camera.target - beforePan, east) < 0.0, "drag right pans target screen-left");

  // Right-drag up tilts toward the horizon (Mapbox MousePitchHandler: -0.5 deg/px).
  camera.tilt = 0.0;
  camera.update(0.0);
  camera.onMouseButton(true, SDL_BUTTON_RIGHT, 1, width * 0.5f, height * 0.5f, false, false);
  camera.onMouseMotion(width * 0.5f, height * 0.5f - 100.0f);
  camera.onMouseButton(false, SDL_BUTTON_RIGHT, 1, width * 0.5f, height * 0.5f - 100.0f, false, false);
  expect(camera.tilt > 0.0, "right-drag up tilts toward the horizon");
  expect(std::abs(camera.tilt - glm::radians(50.0)) < 1.0e-6, "100 px pitch drag tilts exactly 50 deg");

  // Wheel up (positive) zooms in; easing settles within one long update.
  const double beforeZoom = camera.distance;
  camera.onMouseWheel(1.0f, width * 0.5f, height * 0.5f, 1, false);
  camera.update(10.0);
  expect(camera.distance < beforeZoom, "scroll up zooms in");

  // Zoom out clamps at the full-globe ceiling (never deep space).
  for (int i = 0; i < 400; ++i)
  {
    camera.onMouseWheel(-1.0f, width * 0.5f, height * 0.5f, -1, false);
    camera.update(1.0);
  }
  expect(std::abs(camera.distance - EarthCamera::MAX_ALTITUDE) < 1.0, "zoom out clamps at max altitude");

  // Zoom in clamps at the terrain floor (never into the crust).
  camera.tilt = 0.0;
  camera.update(0.0);
  for (int i = 0; i < 700; ++i)
  {
    camera.onMouseWheel(1.0f, width * 0.5f, height * 0.5f, 1, false);
    camera.update(1.0);
  }
  expect(std::abs(camera.distance - EarthCamera::MIN_ALTITUDE) < 1.0, "zoom in clamps at min altitude");

  // Double-click right of center flies the target toward the clicked point and halves the distance.
  EarthCamera fly = makeCamera();
  const glm::dvec3 beforeFly = fly.target;
  fly.onMouseButton(true, SDL_BUTTON_LEFT, 2, width * 0.75f, height * 0.5f, false, false);
  for (int i = 0; i < 200; ++i)
  {
    fly.update(1.0 / 60.0);
  }
  expect(glm::dot(fly.target - beforeFly, east) > 0.0, "double-click flies target toward the clicked point");
  expect(fly.distance < 25'000.0, "double-click zooms in toward the point");

  // Arrow key pans north (Mapbox KeyboardHandler: 300 ms easeOut per keydown).
  const glm::dvec3 beforeKey = fly.target;
  fly.onKeyDown(SDL_SCANCODE_UP, false, false, false, false);
  for (int i = 0; i < 60; ++i)
  {
    fly.update(1.0 / 60.0);
  }
  expect(glm::dot(fly.target - beforeKey, north) > 0.0, "arrow up pans north");

  // Click tolerance: jitter below 3 px never starts a pan (Mapbox click tolerance).
  EarthCamera jitter = makeCamera();
  const glm::dvec3 beforeJitter = jitter.target;
  jitter.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  jitter.onMouseMotion(width * 0.5f + 2.0f, height * 0.5f + 1.0f);
  jitter.onMouseMotion(width * 0.5f + 2.0f, height * 0.5f - 2.0f);
  jitter.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 2.0f, height * 0.5f - 2.0f, false, false);
  expect(glm::distance(jitter.target, beforeJitter) < 1.0e-6, "sub-tolerance jitter never pans");

  // A moved drag suppresses the trailing double-click zoom.
  EarthCamera suppress = makeCamera();
  suppress.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  suppress.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
  suppress.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
  const double beforeSuppress = suppress.distance;
  suppress.onMouseButton(true, SDL_BUTTON_LEFT, 2, width * 0.5f + 40.0f, height * 0.5f, false, false);
  suppress.update(10.0);
  expect(suppress.distance >= beforeSuppress - 1.0e-9, "double-click after a drag is suppressed");

  // Release after a fast drag flings the pan (GE feather), then decays to a stop.
  EarthCamera fling = makeCamera();
  fling.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  for (int i = 1; i <= 5; ++i)
  {
    fling.onMouseMotion(width * 0.5f + 20.0f * i, height * 0.5f);
  }
  fling.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 100.0f, height * 0.5f, false, false);
  const glm::dvec3 atRelease = fling.target;
  bool flung = false;
  for (int i = 0; i < 60; ++i)
  {
    fling.update(1.0 / 60.0);
    if (glm::distance(fling.target, atRelease) > 1.0)
    {
      flung = true;
    }
  }
  for (int i = 0; i < 600; ++i)
  {
    fling.update(1.0 / 60.0);
  }
  const glm::dvec3 settled = fling.target;
  fling.update(1.0);
  expect(flung, "release after a fast drag flings the pan");
  expect(glm::distance(fling.target, settled) < 1.0e-6, "fling decays to a stop");

  // Cradle release (final motion within the near-stop radius) must not fling: a
  // decelerating drag stops with the pointer instead of coasting away.
  EarthCamera cradle = makeCamera();
  cradle.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  const float cradleSteps[][2] = {
    {width * 0.5f + 20.0f, height * 0.5f},
    {width * 0.5f + 40.0f, height * 0.5f + 5.0f},
    {width * 0.5f + 47.0f, height * 0.5f + 8.0f}};
  for (const auto& s : cradleSteps)
  {
    cradle.onMouseMotion(s[0], s[1]);
  }
  const glm::dvec3 cradleTarget = cradle.target;
  cradle.onMouseButton(false, SDL_BUTTON_LEFT, 1, cradleSteps[2][0], cradleSteps[2][1], false, false);
  bool cradleCoasts = false;
  for (int i = 0; i < 60; ++i)
  {
    cradle.update(1.0 / 60.0);
    if (glm::distance(cradle.target, cradleTarget) > 1.0)
    {
      cradleCoasts = true;
    }
  }
  expect(!cradleCoasts, "cradle release does not fling");

  // Zoom keeps the world point under the cursor fixed (GE zoom-to-cursor): wheel in off-center,
  // settle with per-frame updates, the ground point under the same cursor pixel must not move.
  EarthCamera cursorZoom = makeCamera();
  const float anchorPx = width * 0.75f;
  const float anchorPy = height * 0.5f;
  const glm::dvec3 beforeZoomHit = groundAtCursor(cursorZoom, anchorPx, anchorPy);
  cursorZoom.onMouseWheel(1.0f, anchorPx, anchorPy, 1, false);
  for (int i = 0; i < 200; ++i)
  {
    cursorZoom.update(1.0 / 60.0);
  }
  const glm::dvec3 afterZoomHit = groundAtCursor(cursorZoom, anchorPx, anchorPy);
  expect(glm::distance(beforeZoomHit, afterZoomHit) < 100.0, "zoom keeps the point under the cursor fixed");

  // Mapbox globe-mode drag pan (handler_manager.ts _updateMapTransform): the mercatorScale
  // compensation cancels the camera's longitude compression and the K blend cancels, so the
  // center moves at the camera-to-center distance / focalPx meters per screen pixel — pitch
  // never enters the rate. At nadir the grabbed point follows the cursor exactly.
  const double panPx = std::hypot(15.0, 6.0);
  const double focal = height * 0.5 / std::tan(glm::radians(75.0) * 0.5);
  const double expectedPan = panPx * 30'000.0 / focal;
  EarthCamera mercatorPan = makeCameraAt(30'000.0, 0.0, geo, height, width);
  mercatorPan.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  for (int step = 1; step <= 4; ++step)
  {
    const glm::dvec3 beforeMercator = mercatorPan.target;
    mercatorPan.onMouseMotion(width * 0.5f + 15.0f * step, height * 0.5f + 6.0f * step);
    mercatorPan.update(1.0 / 60.0);
    const double motion = glm::distance(mercatorPan.target, beforeMercator);
    expect(motion > expectedPan * 0.95 && motion < expectedPan * 1.05, "drag pans at the Mapbox mercator rate");
  }
  mercatorPan.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 60.0f, height * 0.5f + 24.0f, false, false);

  // The rate is the camera-to-center distance (not the altitude): 60 deg tilt halves the
  // altitude but the target rate is unchanged, exactly as the production transform does.
  EarthCamera tiltedPan = makeCameraAt(30'000.0, 60.0, geo, height, width);
  tiltedPan.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.62f, height * 0.25f, false, false);
  for (int step = 1; step <= 4; ++step)
  {
    const glm::dvec3 beforeTilted = tiltedPan.target;
    tiltedPan.onMouseMotion(width * 0.62f + 15.0f * step, height * 0.25f + 6.0f * step);
    tiltedPan.update(1.0 / 60.0);
    const double motion = glm::distance(tiltedPan.target, beforeTilted);
    expect(motion > expectedPan * 0.95 && motion < expectedPan * 1.05, "tilted drag pans at the center-distance rate");
  }
  tiltedPan.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.62f + 60.0f, height * 0.25f + 24.0f, false, false);

  // The anchored ground rate turns the same horizontal drag through 1/cos(latC) more
  // longitude at 60 N than at the equator (the mercator x unit compresses by cos(latC));
  // the mercatorScale(latC) compensation cancels it exactly, leaving no residual factor.
  const auto lonTurnAt = [&](double latDeg)
  {
    EarthCamera cam = makeCameraAt(30'000.0, 0.0, GeoCoords{latDeg, 0.0}, height, width);
    const double before = glm::radians(ecefToGeo(cam.target).longitude);
    cam.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
    cam.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
    cam.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
    return std::abs(glm::radians(ecefToGeo(cam.target).longitude) - before);
  };
  const double lonTurn60 = lonTurnAt(60.0);
  const double lonTurn0 = lonTurnAt(0.0);
  expect(lonTurn60 > lonTurn0 * 1.7 && lonTurn60 < lonTurn0 * 2.3, "x pan rate follows the anchored ground rate");

  // panDelta.rotate(-tr.angle) with tr.angle = -heading: with east-up (heading 90), screen
  // right is map south, so the camera/center move north — the grabbed point follows the
  // cursor right (south on screen).
  EarthCamera headingPan = makeCameraAt(30'000.0, 0.0, geo, height, width);
  headingPan.heading = glm::radians(90.0);
  headingPan.update(0.0);
  const glm::dvec3 beforeHeading = headingPan.target;
  headingPan.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  headingPan.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
  headingPan.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
  expect(
    glm::dot(headingPan.target - beforeHeading, north) > 1.0, "east-up heading: drag right moves the center north");

  // High-altitude globe rotation: the same mercator translation reads as a rigid rotation;
  // the target stays on the ellipsoid at the rate distance / (focalPx * cos(latC)) per px.
  EarthCamera globeRotate = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  const double globeRadius = glm::length(globeRotate.target);
  const glm::dvec3 globeBefore = globeRotate.target;
  const double expectedRotate = 40.0 * 10'000'000.0 / focal;
  globeRotate.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  globeRotate.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
  globeRotate.update(1.0 / 60.0);
  const double rotated = glm::distance(globeRotate.target, globeBefore);
  globeRotate.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
  expect(
    std::abs(glm::length(globeRotate.target) - globeRadius) < 1.0, "high-altitude pan keeps the target on the globe");
  expect(
    rotated > expectedRotate * 0.95 && rotated < expectedRotate * 1.05,
    "high-altitude pan rotates at the mercator rate");

  // Pole clamp (Mapbox transform._constrain): dragging toward the pole stops at
  // ±MAX_PAN_LATITUDE; the camera stays finite and does not flip/spin at the pole.
  EarthCamera pole = makeCameraAt(30'000.0, 0.0, GeoCoords{84.0, 30.0}, height, width);
  for (int step = 0; step < 8; ++step)
  {
    pole.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
    pole.onMouseMotion(width * 0.5f, height * 0.5f + 200.0f);
    pole.update(1.0 / 60.0);
    pole.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f + 200.0f, false, false);
    pole.update(1.0 / 60.0);
  }
  const glm::dvec3 poleN = geodeticNormal(pole.target);
  const double poleLatDeg = glm::degrees(glm::asin(glm::clamp(poleN.z, -1.0, 1.0)));
  expect(poleLatDeg <= 85.06, "panning toward the pole stops at the latitude clamp");
  expect(poleLatDeg > 83.0, "panning toward the pole still moves before the clamp");
  expect(
    std::isfinite(pole.target.x) && std::isfinite(pole.target.y) && std::isfinite(pole.target.z),
    "pole clamp keeps the target finite");
  expect(std::isfinite(pole.position.x) && std::isfinite(pole.position.z), "pole clamp keeps the camera pose finite");
  // Sliding along the clamp (east-west drag) must not flip the basis: the orbit direction
  // keeps pointing away from the target.
  const glm::dvec3 beforeOrbit = pole.position - pole.target;
  pole.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  pole.onMouseMotion(width * 0.5f + 150.0f, height * 0.5f);
  pole.update(1.0 / 60.0);
  pole.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 150.0f, height * 0.5f, false, false);
  pole.update(1.0 / 60.0);
  expect(
    glm::dot(beforeOrbit, pole.position - pole.target) > 0.0,
    "sliding along the pole clamp keeps the camera orientation");

  // Far zoom (globe smaller than the screen): a drag from the globe into space must keep
  // rotating the globe about its center — never drift the target off the sphere or lose it.
  EarthCamera farGlobe = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  const double farRadius = glm::length(farGlobe.target);
  const glm::dvec3 farStart = farGlobe.target;
  farGlobe.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  for (int step = 1; step <= 7; ++step)
  {
    farGlobe.onMouseMotion(width * 0.5f + 45.0f * step, height * 0.5f); // ends past the limb
    farGlobe.update(1.0 / 60.0);
  }
  farGlobe.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 315.0f, height * 0.5f, false, false);
  farGlobe.update(1.0 / 60.0);
  expect(std::abs(glm::length(farGlobe.target) - farRadius) < 1.0, "far-zoom drag keeps the target on the globe");
  expect(
    std::isfinite(farGlobe.target.x) && std::isfinite(farGlobe.target.y) && std::isfinite(farGlobe.target.z),
    "far-zoom drag keeps the target finite");
  expect(glm::distance(farGlobe.target, farStart) > 1000.0, "far-zoom drag keeps rotating the globe");
  expect(std::abs(farGlobe.distance - 10'000'000.0) < 1.0, "far-zoom drag does not zoom");

  // Press and drag entirely in space past the limb must still rotate the globe (the drag
  // latitude clamps to the horizon tangent point, never losing contact).
  EarthCamera spaceDrag = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  const glm::dvec3 spaceStart = spaceDrag.target;
  spaceDrag.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f + 300.0f, height * 0.5f, false, false);
  for (int step = 1; step <= 5; ++step)
  {
    spaceDrag.onMouseMotion(width * 0.5f + 300.0f + 20.0f * step, height * 0.5f + 5.0f * step);
    spaceDrag.update(1.0 / 60.0);
  }
  spaceDrag.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 400.0f, height * 0.5f + 25.0f, false, false);
  spaceDrag.update(1.0 / 60.0);
  expect(glm::distance(spaceDrag.target, spaceStart) > 1000.0, "dragging in space keeps rotating the globe");
  expect(std::isfinite(spaceDrag.target.x) && std::isfinite(spaceDrag.target.z), "space drag keeps the target finite");

  // Off-sphere rotation must stay bounded: the drag rate is cursor-independent (altitude /
  // focalPx per px), so a 20 px motion past the limb moves the target the same distance as
  // on the globe — no compensation term that could blow up.
  EarthCamera spaceSpin = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  spaceSpin.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f + 300.0f, height * 0.5f, false, false);
  double maxEventMotion = 0.0;
  for (int step = 1; step <= 5; ++step)
  {
    const glm::dvec3 before = spaceSpin.target;
    spaceSpin.onMouseMotion(width * 0.5f + 300.0f + 20.0f * step, height * 0.5f);
    spaceSpin.update(1.0 / 60.0);
    maxEventMotion = std::max(maxEventMotion, glm::distance(spaceSpin.target, before));
  }
  spaceSpin.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 400.0f, height * 0.5f, false, false);
  double expectedPerEvent = 20.0 * 10'000'000.0 / focal;
  expectedPerEvent *= 1.05; // mercator round trip and reprojection only (no cursor-latitude term)
  expect(maxEventMotion < expectedPerEvent, "off-sphere drag rotates at a bounded rate");

  // The drag formula has no cursor term at all, so crossing the limb cannot change the
  // per-event rate: every 25 px motion moves the target the same ground distance.
  EarthCamera boundary = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  boundary.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f + 150.0f, height * 0.5f, false, false);
  std::vector<double> motions;
  const double centerRate = 25.0 * 10'000'000.0 / focal;
  for (int step = 1; step <= 20; ++step) // out past the limb
  {
    const glm::dvec3 before = boundary.target;
    boundary.onMouseMotion(width * 0.5f + 150.0f + 25.0f * step, height * 0.5f);
    boundary.update(1.0 / 60.0);
    motions.push_back(glm::distance(boundary.target, before));
  }
  for (int step = 19; step >= 0; --step) // back in
  {
    const glm::dvec3 before = boundary.target;
    boundary.onMouseMotion(width * 0.5f + 150.0f + 25.0f * step, height * 0.5f);
    boundary.update(1.0 / 60.0);
    motions.push_back(glm::distance(boundary.target, before));
  }
  boundary.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 150.0f, height * 0.5f, false, false);
  double maxRatio = 0.0;
  double maxMotion = 0.0;
  for (std::size_t i = 1; i < motions.size(); ++i)
  {
    maxRatio = std::max(maxRatio, motions[i] / motions[i - 1]);
    maxMotion = std::max(maxMotion, motions[i]);
  }
  // Peak ratio ~1.0 (uniform rate), peak motion ~1.0x center.
  expect(maxRatio < 1.5, "limb crossing keeps the pan rate continuous (no snap)");
  expect(maxMotion < centerRate * 1.5, "limb crossing pan rate stays bounded");

  // A single fast trackpad flick (large scrollY per event) must not slam the zoom:
  // the per-event step is clamped to at most 2x.
  EarthCamera flickZoom = makeCamera();
  flickZoom.onMouseWheel(10.0f, width * 0.5f, height * 0.5f, 0, false);
  for (int i = 0; i < 300; ++i)
  {
    flickZoom.update(1.0 / 60.0);
  }
  expect(flickZoom.distance > 14'000.0, "one wheel event zooms at most one step");

  // The default start pose must select a non-empty set of leaves at a fetchable depth.
  const glm::dvec3 startTarget = geoToECEF(geo);
  EarthCamera start = makeCameraAt(30'000.0, 60.0, geo, 1080.0f, 1920.0f);
  // Regression: post-construction target assignment must not ease toward the default zero
  // (default member initializers captured the default-constructed state).
  expect(glm::distance(start.target, startTarget) < 1.0e-3, "start target survives first update");
  const TileLodSelection startSelection = TileLodSelector().selectVisibleTiles(
    start,
    {.maxScreenSpaceErrorPx = 8.0, .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM},
    {.maxScreenSpaceErrorPx = 4.0, .maxLevel = TERRARIUM_MAX_ZOOM});
  expect(!startSelection.imageryTargets.empty(), "start pose selects imagery targets");
  if (!startSelection.imageryTargets.empty())
  {
    const std::uint32_t maxImageryTarget = maxLeafLevel(startSelection.imageryTargets);
    expect(maxImageryTarget <= MAPBOX_DEFAULT_MAX_ZOOM, "start imagery targets are at a fetchable zoom");
    expect(maxImageryTarget >= 6, "start pose is not zoomed out to an empty globe");
  }
}

template <typename Predicate>
bool waitUntil(Predicate&& predicate, std::chrono::milliseconds timeout = 2s)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (predicate())
      return true;
    std::this_thread::sleep_for(1ms);
  }
  return predicate();
}

std::optional<TileLoadResult> popEventually(TileDecodePool& pool)
{
  std::optional<TileLoadResult> result;
  return waitUntil(
           [&]
           {
             result = pool.tryPopResult();
             return result.has_value();
           })
           ? std::move(result)
           : std::nullopt;
}

struct TemporaryRoot
{
  explicit TemporaryRoot(std::string_view label)
      : path(
          std::filesystem::temp_directory_path() /
          ("atlasium_tile_tests_" + std::string(label) + "_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
  {
    std::filesystem::create_directories(path);
  }

  ~TemporaryRoot()
  {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }

  std::filesystem::path path;
};

bool writeOneByOneJpeg(const std::filesystem::path& path)
{
  std::filesystem::create_directories(path.parent_path());
  const std::array<unsigned char, 3> pixel{255, 0, 0};
  tjhandle compressor = tjInitCompress();
  if (compressor == nullptr)
    return false;
  unsigned char* jpeg = nullptr;
  unsigned long jpegBytes = 0;
  const int result = tjCompress2(compressor, pixel.data(), 1, 0, 1, TJPF_RGB, &jpeg, &jpegBytes, TJSAMP_444, 100, 0);
  tjDestroy(compressor);
  if (result != 0)
    return false;
  std::ofstream output(path, std::ios::binary);
  output.write(reinterpret_cast<const char*>(jpeg), static_cast<std::streamsize>(jpegBytes));
  tjFree(jpeg);
  return static_cast<bool>(output);
}

std::uint32_t crc32Update(std::uint32_t crc, std::uint8_t byte)
{
  crc ^= byte;
  for (int bit = 0; bit < 8; ++bit)
  {
    crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc;
}

void appendU32be(std::vector<std::byte>& out, std::uint32_t value)
{
  out.push_back(std::byte{static_cast<std::uint8_t>(value >> 24)});
  out.push_back(std::byte{static_cast<std::uint8_t>(value >> 16)});
  out.push_back(std::byte{static_cast<std::uint8_t>(value >> 8)});
  out.push_back(std::byte{static_cast<std::uint8_t>(value)});
}

void appendPngChunk(std::vector<std::byte>& out, std::string_view type, const std::vector<std::byte>& data)
{
  const std::size_t chunkStart = out.size();
  appendU32be(out, static_cast<std::uint32_t>(data.size()));
  for (const char c : type)
  {
    out.push_back(std::byte{static_cast<std::uint8_t>(c)});
  }
  out.insert(out.end(), data.begin(), data.end());
  std::uint32_t crc = 0xFFFFFFFFu; // covers type + data (CRC-32/ISO-HDLC)
  for (std::size_t i = chunkStart + 4; i < out.size(); ++i)
  {
    crc = crc32Update(crc, std::to_integer<std::uint8_t>(out[i]));
  }
  appendU32be(out, ~crc);
}

std::uint32_t adler32Of(const std::vector<std::byte>& data)
{
  std::uint32_t a = 1;
  std::uint32_t b = 0;
  for (const std::byte v : data)
  {
    a = (a + std::to_integer<std::uint8_t>(v)) % 65521;
    b = (b + a) % 65521;
  }
  return (b << 16) | a;
}

void encodeTerrariumPixel(std::byte* pixel, float height)
{
  const std::uint32_t value = static_cast<std::uint32_t>((static_cast<double>(height) + 32768.0) * 256.0 + 0.5);
  pixel[0] = std::byte{static_cast<std::uint8_t>(value / 65536)};
  pixel[1] = std::byte{static_cast<std::uint8_t>((value / 256) % 256)};
  pixel[2] = std::byte{static_cast<std::uint8_t>(value % 256)};
  pixel[3] = std::byte{255};
}

// Hand-written stored-block zlib stream; Wuffs decodes it (the flyby's real AWS fixtures exercise compressed input).
bool writeTestPngRgba(const std::filesystem::path& path, const std::vector<std::byte>& rgba)
{
  if (rgba.size() != TILE_RGBA_BYTES)
  {
    return false;
  }

  constexpr std::size_t kRowBytes = TILE_RGBA_BYTES / HEIGHTFIELD_RESOLUTION;
  std::vector<std::byte> raw; // per scanline: filter byte + RGBA row
  raw.reserve(HEIGHTFIELD_RESOLUTION * (kRowBytes + 1));
  for (std::uint32_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    raw.push_back(std::byte{0x00}); // filter: none
    const auto row = rgba.begin() + static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(kRowBytes);
    raw.insert(raw.end(), row, row + static_cast<std::ptrdiff_t>(kRowBytes));
  }

  std::vector<std::byte> idat{std::byte{0x78}, std::byte{0x01}}; // zlib: deflate, 32 KiB window
  std::size_t offset = 0;
  do
  {
    const std::size_t blockSize = std::min<std::size_t>(65535, raw.size() - offset);
    const bool final = offset + blockSize >= raw.size();
    idat.push_back(final ? std::byte{0x01} : std::byte{0x00}); // BFINAL | BTYPE=00 (stored)
    idat.push_back(std::byte{static_cast<std::uint8_t>(blockSize & 0xFF)});
    idat.push_back(std::byte{static_cast<std::uint8_t>(blockSize >> 8)});
    const std::uint16_t nlen = static_cast<std::uint16_t>(~static_cast<std::uint16_t>(blockSize));
    idat.push_back(std::byte{static_cast<std::uint8_t>(nlen & 0xFF)});
    idat.push_back(std::byte{static_cast<std::uint8_t>(nlen >> 8)});
    idat.insert(
      idat.end(),
      raw.begin() + static_cast<std::ptrdiff_t>(offset),
      raw.begin() + static_cast<std::ptrdiff_t>(offset + blockSize));
    offset += blockSize;
  } while (offset < raw.size());
  appendU32be(idat, adler32Of(raw));

  std::vector<std::byte> file{
    std::byte{0x89},
    std::byte{0x50},
    std::byte{0x4E},
    std::byte{0x47},
    std::byte{0x0D},
    std::byte{0x0A},
    std::byte{0x1A},
    std::byte{0x0A}};
  std::vector<std::byte> ihdr;
  appendU32be(ihdr, TILE_PIXEL_WIDTH);
  appendU32be(ihdr, TILE_PIXEL_HEIGHT);
  ihdr.push_back(std::byte{8}); // bit depth
  ihdr.push_back(std::byte{6}); // color type: RGBA
  ihdr.push_back(std::byte{0}); // compression
  ihdr.push_back(std::byte{0}); // filter
  ihdr.push_back(std::byte{0}); // interlace
  appendPngChunk(file, "IHDR", ihdr);
  appendPngChunk(file, "IDAT", idat);
  appendPngChunk(file, "IEND", {});

  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary);
  output.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
  return static_cast<bool>(output);
}

std::optional<TileFetchResult> popFetchEventually(TileFetchPool& pool)
{
  std::optional<TileFetchResult> result;
  return waitUntil(
           [&]
           {
             result = pool.tryPopResult();
             return result.has_value();
           })
           ? std::move(result)
           : std::nullopt;
}

std::size_t countRegularFiles(const std::filesystem::path& root)
{
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
  {
    if (entry.is_regular_file())
    {
      ++count;
    }
  }
  return count;
}

std::size_t discardCallback(char*, std::size_t size, std::size_t count, void*) { return size * count; }

void testDecodePool()
{
  const std::filesystem::path fixtureRoot = ATLASIUM_TEST_TILE_ROOT;
  const std::filesystem::path fixtureTilePath = tileFilePath(fixtureRoot, node(1, 0, 0), ".jpeg");

  {
    TileDecodePool pool;
    pool.init(1);
    expect(
      !pool.trySubmit({.coords = node(1, 0, 0), .generation = 1, .path = fixtureTilePath}),
      "decode pool rejects pre-start request");
  }

  {
    TileDecodePoolLimits limits;
    limits.maxQueuedRequests = 1;
    TileDecodePool pool;
    pool.init(1, limits);
    pool.start();
    bool rejected = false;
    for (std::uint32_t i = 0; i < 8192; ++i)
      rejected =
        rejected ||
        !pool.trySubmit(
          {.coords = node(10, i, 0), .generation = i + 1, .path = tileFilePath(fixtureRoot, node(10, i, 0), ".jpeg")});
    expect(rejected, "bounded request queue rejects work after start");
    pool.stop();
  }

  {
    TileDecodePool pool;
    pool.init(1);
    pool.start();
    expect(
      pool.trySubmit({.coords = node(1, 0, 0), .generation = 42, .path = fixtureTilePath}),
      "decode pool accepts source fixture");
    const auto result = popEventually(pool);
    expect(
      result.has_value() && result->ok() && result->generation == 42 && result->rgba.size() == TILE_RGBA_BYTES,
      "decode pool preserves generation and decodes 256x256 RGBA");
    pool.stop();
  }

  {
    TemporaryRoot root("errors");
    const std::filesystem::path corrupt = root.path / "2/0/1.jpeg";
    const std::filesystem::path oversize = root.path / "2/0/2.jpeg";
    const std::filesystem::path invalidSize = root.path / "2/0/3.jpeg";
    std::filesystem::create_directories(corrupt.parent_path());
    {
      std::ofstream output(corrupt, std::ios::binary);
      output.put('\1');
    }
    {
      std::ofstream output(oversize, std::ios::binary);
      output.seekp(static_cast<std::streamoff>(MAX_COMPRESSED_TILE_BYTES));
      output.put('\0');
    }
    expect(writeOneByOneJpeg(invalidSize), "creates a valid one-by-one JPEG fixture");

    const std::array<std::filesystem::path, 4> errorPaths{
      tileFilePath(root.path, node(2, 0, 0), ".jpeg"),
      tileFilePath(root.path, node(2, 0, 1), ".jpeg"),
      tileFilePath(root.path, node(2, 0, 2), ".jpeg"),
      tileFilePath(root.path, node(2, 0, 3), ".jpeg")};

    TileDecodePool pool;
    pool.init(1);
    pool.start();
    for (std::uint64_t generation = 1; generation <= 4; ++generation)
      expect(
        pool.trySubmit(
          {.coords = node(2, 0, static_cast<std::uint32_t>(generation - 1)),
           .generation = generation,
           .path = errorPaths[generation - 1]}),
        "decode pool accepts error fixture request");
    std::array<TileLoadError, 5> errors{};
    for (std::size_t i = 0; i < 4; ++i)
    {
      const auto result = popEventually(pool);
      expect(result.has_value(), "error fixture returns a result");
      if (result.has_value())
        errors[result->generation] = result->error;
    }
    expect(
      errors[1] == TileLoadError::FileOpen && errors[2] == TileLoadError::Decode &&
        errors[3] == TileLoadError::FileTooLarge && errors[4] == TileLoadError::InvalidImageSize,
      "decode pool maps missing, corrupt, oversize, and invalid-size errors exactly");
    pool.stop();
  }

  {
    TileDecodePoolLimits limits{.maxQueuedRequests = 2, .maxQueuedResults = 1};
    TileDecodePool pool;
    pool.init(1, limits);
    pool.start();
    expect(
      pool.trySubmit({.coords = node(1, 0, 0), .generation = 1, .path = fixtureTilePath}) &&
        pool.trySubmit(
          {.coords = node(1, 0, 1), .generation = 2, .path = tileFilePath(fixtureRoot, node(1, 0, 1), ".jpeg")}),
      "backpressure pool accepts two fixture requests");
    expect(
      waitUntil([&] { return pool.queuedResultCount() == 1; }), "one-result limit blocks a second decoded producer");
    expect(
      pool.tryPopResult().has_value() && popEventually(pool).has_value(),
      "popping a result wakes the blocked producer");
    pool.stop();
  }

  {
    TileDecodePool pool;
    pool.init(1);
    pool.start();
    const auto started = std::chrono::steady_clock::now();
    pool.stop();
    expect(std::chrono::steady_clock::now() - started < 1s, "stop wakes worker blocked on empty requests");
  }

  {
    TileDecodePoolLimits limits{.maxQueuedRequests = 2, .maxQueuedResults = 1};
    TileDecodePool pool;
    pool.init(1, limits);
    pool.start();
    expect(
      pool.trySubmit({.coords = node(1, 0, 0), .generation = 1, .path = fixtureTilePath}) &&
        pool.trySubmit(
          {.coords = node(1, 0, 1), .generation = 2, .path = tileFilePath(fixtureRoot, node(1, 0, 1), ".jpeg")}),
      "full-result shutdown pool accepts requests");
    expect(
      waitUntil([&] { return pool.queuedResultCount() == 1 && pool.queuedRequestCount() == 0; }),
      "worker reaches full result channel");
    const auto started = std::chrono::steady_clock::now();
    pool.stop();
    expect(std::chrono::steady_clock::now() - started < 1s, "stop wakes worker blocked on full results");
  }
}

void testMapboxUrl()
{
  expect(
    mapboxTileUrl("mapbox.satellite", "pk.abc", node(12, 1234, 567)) ==
      "https://api.mapbox.com/v4/mapbox.satellite/12/1234/567.jpg90?access_token=pk.abc",
    "mapbox URL matches the v4 tileset pattern");
  expect(
    substituteUrlTemplate("file://ROOT/{z}/{x}/{y}.jpeg", node(2, 0, 1), "ts", "tok") == "file://ROOT/2/0/1.jpeg",
    "URL template substitutes z/x/y placeholders");
}

void testFetchPoolCache()
{
  TemporaryRoot cache("fetch_cache");
  const std::filesystem::path cachedPath = tileFilePath(cache.path, node(1, 0, 0), ".jpeg");
  std::filesystem::create_directories(cachedPath.parent_path());
  {
    std::ofstream output(cachedPath, std::ios::binary);
    output.put('\1');
    output.put('\2');
  }

  TileFetchConfig config;
  config.cacheRoot = cache.path;
  TileFetchPool pool;
  pool.init(config);
  expect(!pool.trySubmit({node(1, 0, 0), 7}), "fetch pool rejects pre-start request");
  pool.start();
  expect(pool.trySubmit({node(1, 0, 0), 7}), "fetch pool accepts cache request");
  const auto result = popFetchEventually(pool);
  expect(
    result.has_value() && result->ok() && result->generation == 7 && result->path == cachedPath,
    "fetch pool serves the cached tile with its generation preserved");
  const TileFetchPoolStats stats = pool.stats();
  expect(stats.cacheHits == 1 && stats.networkRequests == 0, "cache hit counts once with zero network requests");
  pool.stop();
}

void testFetchPoolMissingOffline()
{
  TemporaryRoot cache("offline_cache");
  TileFetchConfig config;
  config.cacheRoot = cache.path;
  TileFetchPool pool;
  pool.init(config);
  pool.start();
  expect(pool.trySubmit({node(2, 0, 0), 1}), "offline fetch accepts request");
  const auto result = popFetchEventually(pool);
  expect(
    result.has_value() && !result->ok() && result->error == TileFetchError::NotFound && result->generation == 1,
    "offline mode reports NotFound without network");
  const TileFetchPoolStats stats = pool.stats();
  expect(stats.notFound == 1 && stats.networkRequests == 0, "offline miss counts as notFound with zero requests");
  pool.stop();
}

void testFetchPoolMaxZoom()
{
  TemporaryRoot cache("maxzoom_cache");
  TileFetchConfig config;
  config.cacheRoot = cache.path;
  config.maxNetworkZoom = 3;
  config.accessToken = "pk.test";
  TileFetchPool pool;
  pool.init(config);
  pool.start();
  expect(pool.trySubmit({node(4, 0, 0), 1}), "over-zoom fetch accepts request");
  const auto result = popFetchEventually(pool);
  expect(
    result.has_value() && !result->ok() && result->error == TileFetchError::NotFound,
    "over-zoom tile reports NotFound");
  const TileFetchPoolStats stats = pool.stats();
  expect(stats.notFound == 1 && stats.networkRequests == 0, "over-zoom tile never reaches the network");
  pool.stop();
}

void testFetchPoolCurlFileUrl()
{
  TemporaryRoot cache("curl_cache");
  const std::string origin = std::string("file://") + ATLASIUM_TEST_TILE_ROOT;

  // Guard: probe one synchronous file:// transfer; skip when libcurl lacks the protocol.
  CURL* probe = curl_easy_init();
  if (probe == nullptr)
  {
    SDL_Log("Skipping curl file:// fetch test: curl_easy_init failed");
    return;
  }
  const std::string probeUrl = origin + "/1/0/0.jpeg";
  curl_easy_setopt(probe, CURLOPT_URL, probeUrl.c_str());
  curl_easy_setopt(probe, CURLOPT_WRITEFUNCTION, &discardCallback);
  const CURLcode probeResult = curl_easy_perform(probe);
  curl_easy_cleanup(probe);
  if (probeResult != CURLE_OK)
  {
    SDL_Log("Skipping curl file:// fetch test: protocol unavailable (CURLE=%d)", static_cast<int>(probeResult));
    return;
  }

  TileFetchConfig config;
  config.cacheRoot = cache.path;
  config.accessToken = "unused";
  config.urlTemplate = origin + "/{z}/{x}/{y}.jpeg";
  TileFetchPool pool;
  pool.init(config);
  pool.start();
  expect(pool.trySubmit({node(1, 0, 0), 1}), "curl fetch accepts request");
  {
    const auto result = popFetchEventually(pool);
    const std::filesystem::path cachedPath = tileFilePath(cache.path, node(1, 0, 0), ".jpeg");
    expect(
      result.has_value() && result->ok() && result->path == cachedPath,
      "curl fetch stores the tile in the cache and reports its path");
    expect(std::filesystem::exists(cachedPath), "curl fetch leaves the cached tile on disk");
  }
  {
    const TileFetchPoolStats stats = pool.stats();
    expect(
      stats.networkRequests == 1 && stats.cacheWrites == 1,
      "curl fetch counts one network request and one cache write");
  }
  expect(pool.trySubmit({node(1, 0, 0), 2}), "cache test resubmits tile");
  {
    const auto result = popFetchEventually(pool);
    expect(result.has_value() && result->ok() && result->generation == 2, "cache hit keeps the new generation");
  }
  {
    const TileFetchPoolStats stats = pool.stats();
    expect(
      stats.cacheHits == 1 && stats.networkRequests == 1,
      "second request served from cache without a second network request");
  }
  pool.stop();
}

void testFetchPoolCacheEviction()
{
  TemporaryRoot origin("eviction_origin");
  TemporaryRoot cache("eviction_cache");
  for (std::uint32_t i = 0; i < 6; ++i)
  {
    const std::filesystem::path filePath = origin.path / "2" / std::to_string(i) / (std::to_string(i) + ".jpeg");
    std::filesystem::create_directories(filePath.parent_path());
    std::ofstream output(filePath, std::ios::binary);
    for (std::size_t j = 0; j < 10 * 1024; ++j)
    {
      output.put('\0');
    }
  }

  TileFetchConfig config;
  config.cacheRoot = cache.path;
  config.accessToken = "unused";
  config.urlTemplate = "file://" + origin.path.string() + "/{z}/{x}/{y}.jpeg";
  config.maxCacheBytes = 30 * 1024;
  TileFetchPool pool;
  pool.init(config);
  pool.start();

  for (std::uint32_t i = 0; i < 6; ++i)
  {
    expect(pool.trySubmit({node(2, i, i), i + 1}), "eviction test accepts request");
  }
  for (std::uint32_t i = 0; i < 6; ++i)
  {
    const auto result = popFetchEventually(pool);
    expect(result.has_value() && result->ok(), "eviction test returns each fetched tile");
  }
  {
    const TileFetchPoolStats stats = pool.stats();
    expect(stats.cacheBytes <= 30 * 1024, "eviction keeps the cache under its byte cap");
    expect(countRegularFiles(cache.path) < 6, "eviction removed at least one cached file");
  }
  pool.stop();
}

void testFetchPoolStop()
{
  TemporaryRoot cache("stop_cache");
  TileFetchConfig config;
  config.cacheRoot = cache.path;
  TileFetchPool pool;
  pool.init(config);
  pool.start();
  const auto started = std::chrono::steady_clock::now();
  pool.stop();
  expect(std::chrono::steady_clock::now() - started < 1s, "fetch pool stop returns promptly");
  expect(!pool.trySubmit({node(1, 0, 0), 1}), "fetch pool rejects post-stop request");
}

void testTerrarium()
{
  expect(decodeTerrarium(128, 0, 0) == 0.0f, "terrarium midpoint encodes zero height");
  expect(decodeTerrarium(0, 0, 0) == -32768.0f, "terrarium minimum decodes to -32768");

  std::vector<std::byte> rgba(TILE_RGBA_BYTES);
  for (std::uint32_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    for (std::uint32_t x = 0; x < HEIGHTFIELD_RESOLUTION; ++x)
    {
      encodeTerrariumPixel(&rgba[(y * HEIGHTFIELD_RESOLUTION + x) * 4], static_cast<float>(x));
    }
  }
  const HeightfieldTile field = buildHeightfield(rgba);
  expect(
    std::abs(field.heights[0 * HEIGHTFIELD_RESOLUTION + 0] - 0.0f) < 0.002f &&
      std::abs(field.heights[0 * HEIGHTFIELD_RESOLUTION + 200] - 200.0f) < 0.004f &&
      std::abs(field.heights[123 * HEIGHTFIELD_RESOLUTION + 17] - 17.0f) < 0.004f,
    "terrarium gradient round-trips within 1/256 m");
  expect(field.size == HEIGHTFIELD_BYTES, "heightfield exposes its payload byte size");

  encodeTerrariumPixel(&rgba[(41 * HEIGHTFIELD_RESOLUTION + 7) * 4], -500.0f);
  const HeightfieldTile clamped = buildHeightfield(rgba);
  expect(clamped.heights[41 * HEIGHTFIELD_RESOLUTION + 7] == 0.0f, "sub-zero heights clamp to sea level");

  const component::UVTransform identity = calculateTileUVTransform(node(3, 5, 6), node(3, 5, 6));
  const HeightfieldSampler sampler{&field, identity};
  expect(
    std::abs(sampler.sample(50.5f / 256.0f, 100.5f / 256.0f) - 50.0f) < 0.004f,
    "identity sampler returns the exact texel at texel centers");
  expect(
    std::abs(sampler.sample(1.0f / 256.0f, 1.0f / 256.0f) - 0.5f) < 0.004f,
    "identity sampler bilinearly interpolates between texels");

  const component::UVTransform ancestor = calculateTileUVTransform(node(3, 5, 6), node(1, 1, 1));
  const HeightfieldSampler ancestorSampler{&field, ancestor};
  expect(
    std::abs(ancestorSampler.sample(1.0f / 128.0f, 0.5f) - 64.0f) < 0.004f,
    "ancestor transform samples the expected subregion texel");
}

void testTileDisplacement()
{
  const NodeCoords tile = node(1, 0, 0);
  const ECEFCoords tileCenter = tileToECEF(tile.level, tile.x + 0.5, tile.y + 0.5);
  std::vector<gpu::Vertex> flat(NUM_VERTICES_PER_TILE);
  std::vector<gpu::Vertex> displaced(NUM_VERTICES_PER_TILE);
  generateTileVertices(tile, tileCenter, flat, nullptr, 0.0);

  HeightfieldTile field;
  field.heights.assign(HEIGHTFIELD_VALUE_COUNT, 1000.0f);
  const HeightfieldSampler sampler{&field, calculateTileUVTransform(tile, tile)};
  generateTileVertices(tile, tileCenter, displaced, &sampler, 0.0);

  float maxAlongError = 0.0f;
  float maxPerpError = 0.0f;
  for (std::size_t i = 0; i < GRID_VERTEX_COUNT; ++i)
  {
    const glm::vec3 delta = displaced[i].position - flat[i].position;
    const glm::vec3 normal = displaced[i].normal; // unit geodetic normal
    const float along = glm::dot(delta, normal);
    maxAlongError = std::max(maxAlongError, std::abs(along - 1000.0f));
    maxPerpError = std::max(maxPerpError, glm::length(delta - normal * along));
  }
  // Positions are floats at ~6.4e6 m scale (0.5 m ulp), so the ±1000 m check allows 2 m of rounding.
  expect(maxAlongError <= 2.0f, "constant 1000 m heightfield displaces vertices 1000 m");
  expect(maxPerpError <= 2.0f, "displacement has no tangential component");

  const BoundingSphere flatSphere = generateTileBoundingSphere(std::span(flat.data(), GRID_VERTEX_COUNT), tileCenter);
  const BoundingSphere displacedSphere =
    generateTileBoundingSphere(std::span(displaced.data(), GRID_VERTEX_COUNT), tileCenter);
  const glm::dvec3 centerDelta = displacedSphere.position - flatSphere.position;
  const double centerDistance = glm::length(centerDelta);
  const glm::dvec3 centerNormal = glm::normalize(
    glm::dvec3(
      tileCenter.x / SEMI_MAJOR_SQUARED, tileCenter.y / SEMI_MAJOR_SQUARED, tileCenter.z / SEMI_MINOR_SQUARED));
  // Level-1 tiles span ~half the globe, so the AABB-based sphere center shifts along the average
  // of the extreme vertex normals, not the center normal (measured 2026-08 on node(1,0,0):
  // center shifts 706 m at 0.93 alignment; the sphere radius grows 1224 m for a 1000 m displacement).
  expect(displacedSphere.radius > flatSphere.radius + 900.0, "displaced bounding sphere grows to cover raised terrain");
  expect(
    centerDistance > 500.0 && centerDistance < 950.0 && glm::dot(glm::normalize(centerDelta), centerNormal) > 0.90,
    "displaced bounding sphere moves outward with the terrain");
}

void testTileSkirt()
{
  expect(
    NUM_VERTICES_PER_TILE == GRID_VERTEX_COUNT + 4 * (GRID_RESOLUTION + 1) &&
      TILE_NUM_INDICES == TILE_NUM_GRID_INDICES + (SKIRT_VERTEX_COUNT - 4) * 6,
    "skirt constants keep 357 vertices and 1920 indices per tile");

  const NodeCoords tile = node(1, 0, 0);
  const ECEFCoords tileCenter = tileToECEF(tile.level, tile.x + 0.5, tile.y + 0.5);
  HeightfieldTile field;
  field.heights.assign(HEIGHTFIELD_VALUE_COUNT, 1000.0f);
  const HeightfieldSampler sampler{&field, calculateTileUVTransform(tile, tile)};

  // The skirtHeight 0 call supplies the parent grid reference; the 50 m call must leave the grid
  // vertices bit-identical and append the skirt ring.
  std::vector<gpu::Vertex> flat(NUM_VERTICES_PER_TILE);
  std::vector<gpu::Vertex> skirted(NUM_VERTICES_PER_TILE);
  generateTileVertices(tile, tileCenter, flat, &sampler, 0.0);
  generateTileVertices(tile, tileCenter, skirted, &sampler, 50.0);

  bool gridIdentical = true;
  for (std::size_t i = 0; i < GRID_VERTEX_COUNT; ++i)
  {
    gridIdentical = gridIdentical && flat[i].position == skirted[i].position && flat[i].normal == skirted[i].normal &&
                    flat[i].uv == skirted[i].uv;
  }
  expect(gridIdentical, "skirt emission writes the grid vertices unchanged");

  // West edge, k = 0: skirt index 289 duplicates grid vertex 272 (south-west corner). The west
  // walk runs south→north, so the parent of skirt vertex 290 is grid vertex 255.
  const gpu::Vertex& gridVertex = flat[272];
  const gpu::Vertex& skirtVertex = skirted[289];
  const glm::vec3 offset = skirtVertex.position - gridVertex.position;
  const glm::vec3 gridNormal = gridVertex.normal; // unit geodetic normal; displacement-test convention
  expect(
    std::abs(glm::dot(offset, gridNormal) + 50.0f) <= 2.0f, "skirt duplicate drops 50 m below its grid edge vertex");
  const glm::vec3 tangential = offset - glm::dot(offset, gridNormal) * gridNormal;
  const float tangentialLength = glm::length(tangential);
  // Level-1 tiles span π radians; 1e-5 of the arc at the equator ≈ 200 m (measured 2026-08: 200.4 m).
  expect(
    tangentialLength > 0.0f && tangentialLength < 250.0f, "skirt duplicate offsets outward 1e-5 of the tile extent");
  // Outward is west at this edge: the neighbor grid vertex (16,1) lies east of (16,0).
  const glm::vec3 eastward = flat[273].position - gridVertex.position;
  expect(glm::dot(tangential, eastward) < 0.0f, "west-edge skirt offsets west, out of the tile");
  expect(skirtVertex.uv == gridVertex.uv, "skirt duplicate keeps the parent grid vertex UVs");

  std::vector<gpu::Index> indexData(TILE_NUM_INDICES);
  std::span<gpu::Index> indices(indexData);
  generateTileIndices(indices);
  expect(
    std::all_of(indexData.begin(), indexData.end(), [](gpu::Index i) { return i < NUM_VERTICES_PER_TILE; }),
    "all skirt indices reference existing vertices");
  expect(
    indexData[1536] == 272 && indexData[1537] == 255 && indexData[1538] == 289 && indexData[1539] == 289 &&
      indexData[1540] == 255 && indexData[1541] == 290,
    "west skirt strip matches the Cesium addSkirtIndices walk");
  // Winding: the first west triangle (272, 255, 289) must face outward. Its normal tilts off the
  // outward drop plane by the offset/drop ratio at level 1 (200 m vs 50 m); measured
  // dot(normal, tangential) ≈ 0.24 (2026-08). Half that is still far from back-facing.
  const glm::vec3 triNormal = glm::cross(skirted[255].position - skirted[272].position, offset);
  expect(
    glm::dot(glm::normalize(triNormal), glm::normalize(tangential)) > 0.12f,
    "west skirt triangle faces outward from the tile");
}

void testTileNormals()
{
  // Displaced-surface normals: a ramp rising 10 m per texel east must tilt the surface normal
  // west of the geodetic normal, and the tilt must match the slope of the generated positions.
  const NodeCoords tile = node(15, 16384, 16384); // equatorial tile, ~1.2 km wide
  const ECEFCoords tileCenter = tileToECEF(tile.level, tile.x + 0.5, tile.y + 0.5);
  std::vector<gpu::Vertex> flat(NUM_VERTICES_PER_TILE);
  std::vector<gpu::Vertex> ramped(NUM_VERTICES_PER_TILE);
  generateTileVertices(tile, tileCenter, flat, nullptr, 0.0);

  HeightfieldTile field;
  field.heights.resize(HEIGHTFIELD_VALUE_COUNT);
  for (std::uint32_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    for (std::uint32_t x = 0; x < HEIGHTFIELD_RESOLUTION; ++x)
    {
      field.heights[y * HEIGHTFIELD_RESOLUTION + x] = static_cast<float>(x) * 10.0f;
    }
  }
  const HeightfieldSampler sampler{&field, calculateTileUVTransform(tile, tile)};
  generateTileVertices(tile, tileCenter, ramped, &sampler, 0.0);

  // Center grid vertex and its east/west grid neighbors (the normal's central-difference pair).
  const std::size_t centerRow = 8 * (GRID_RESOLUTION + 1);
  const gpu::Vertex& centerFlat = flat[centerRow + 8];
  const gpu::Vertex& centerRamped = ramped[centerRow + 8];
  const gpu::Vertex& flatEast = flat[centerRow + 9];
  const gpu::Vertex& flatWest = flat[centerRow + 7];
  const gpu::Vertex& rampedEast = ramped[centerRow + 9];
  const gpu::Vertex& rampedWest = ramped[centerRow + 7];

  const double coordx = static_cast<double>(tile.x);
  const double coordy = static_cast<double>(tile.y);
  const double n = glm::pow(2.0, tile.level);
  const double v = 0.5;
  const double u = 0.5;
  const double lat = glm::atan(glm::sinh(PI * (1.0 - 2.0 * (coordy + v) / n)));
  const double lon = ((coordx + u) / n) * 2.0 * PI - PI;
  const glm::dvec3 geodetic = geodeticNormal(lat, lon);

  const glm::dvec3 flatNormal = glm::normalize(glm::dvec3(centerFlat.normal));
  expect(glm::dot(flatNormal, geodetic) > 0.999, "flat geometry keeps ellipsoid-aligned normals");

  const glm::dvec3 rampedNormal = glm::normalize(glm::dvec3(centerRamped.normal));
  // Expected tilt derived from the generated geometry: rise over run on the central-difference pair.
  const glm::dvec3 eastStep = glm::dvec3(flatEast.position) - glm::dvec3(flatWest.position);
  const double run = glm::length(eastStep);
  const double rise = glm::dot(glm::dvec3(rampedEast.position) - glm::dvec3(rampedWest.position), geodetic);
  const double expectedDot = run / std::sqrt(run * run + rise * rise);
  expect(
    std::abs(glm::dot(rampedNormal, geodetic) - expectedDot) < 0.05,
    "ramped normal tilts to match the displaced-surface slope");
  const glm::dvec3 tangential = rampedNormal - geodetic * glm::dot(rampedNormal, geodetic);
  const glm::dvec3 eastUnit = eastStep / run;
  expect(glm::dot(tangential, eastUnit) < -0.5 * glm::length(tangential), "ramp rising east tilts the normal west");
}

void testElevationSourceResolution()
{
  TileAssetStore<HeightfieldTile> assets;

  HeightfieldTile real;
  real.heights.assign(HEIGHTFIELD_VALUE_COUNT, 1.0f);
  const auto makeReal = [&assets, &real](const NodeCoords& coords)
  {
    const auto generation = assets.beginRequest(coords, 0);
    expect(generation.has_value(), "resolution test begins a request");
    assets.makeResident(coords, *generation, real, 1);
  };

  // Real data at the leaf: used directly.
  const NodeCoords leaf = node(3, 1, 1);
  makeReal(leaf);
  expect(resolveElevationSource(assets, leaf) == leaf, "real leaf elevation is used directly");

  // A 404/missing tile is NOT resident (it is a retryable gap), so resolveElevationSource skips it
  // and walks up to the deepest resident real ancestor.
  const NodeCoords missingLeaf = node(3, 2, 2);
  makeReal(node(2, 1, 1));
  makeReal(node(1, 0, 0));
  expect(
    resolveElevationSource(assets, missingLeaf) == node(2, 1, 1),
    "missing leaf resolves up to the deepest resident real ancestor");

  // A fully absent chain (no resident records at all) carries no source: flat fallback mesh.
  const NodeCoords allAbsentLeaf = node(3, 6, 6);
  expect(
    !resolveElevationSource(assets, allAbsentLeaf).has_value(), "fully absent chain resolves to no elevation source");
}

void testElevationStreamer()
{
  TemporaryRoot root("elevation");
  std::vector<std::byte> constant(TILE_RGBA_BYTES);
  for (std::size_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    for (std::size_t x = 0; x < HEIGHTFIELD_RESOLUTION; ++x)
    {
      encodeTerrariumPixel(&constant[(y * HEIGHTFIELD_RESOLUTION + x) * 4], 500.0f);
    }
  }
  expect(
    writeTestPngRgba(tileFilePath(root.path, node(1, 0, 0), ".png"), constant),
    "writes constant terrarium PNG fixture");
  std::vector<std::byte> gradient(TILE_RGBA_BYTES);
  for (std::size_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    for (std::size_t x = 0; x < HEIGHTFIELD_RESOLUTION; ++x)
    {
      encodeTerrariumPixel(&gradient[(y * HEIGHTFIELD_RESOLUTION + x) * 4], static_cast<float>(x));
    }
  }
  expect(
    writeTestPngRgba(tileFilePath(root.path, node(1, 1, 0), ".png"), gradient),
    "writes gradient terrarium PNG fixture");

  TileFetchConfig config;
  config.urlTemplate = {};
  config.fileExtension = ".png";
  config.maxNetworkZoom = TERRARIUM_MAX_ZOOM;
  config.cacheRoot = root.path;
  ElevationStreamer streamer;
  streamer.init(1, config);
  streamer.start();

  const std::array<TileRequest, 1> constantRequest{TileRequest{node(1, 0, 0), TileRequestClass::Fallback, 0.0}};
  streamer.submit(constantRequest, now());
  std::uint64_t frame = 1;
  const bool loaded = waitUntil(
    [&]
    {
      streamer.drainResults(frame++, now());
      return streamer.assets().isResident(node(1, 0, 0));
    },
    5s);
  expect(loaded, "elevation streamer loads the fixture heightfield");
  const HeightfieldTile* field = streamer.heightfield(node(1, 0, 0));
  expect(
    field != nullptr && std::abs(field->heights[128 * HEIGHTFIELD_RESOLUTION + 128] - 500.0f) < 0.01f,
    "constant terrarium heightfield round-trips 500 m");
  expect(streamer.stats().loaded == 1, "elevation streamer counts one loaded PNG");

  const std::array<TileRequest, 1> missingRequest{TileRequest{node(2, 0, 0), TileRequestClass::Fallback, 0.0}};
  streamer.submit(missingRequest, now());
  const bool missingHandled = waitUntil(
    [&]
    {
      streamer.drainResults(frame++, now());
      return streamer.assets().state(node(2, 0, 0)) != TileAssetState::InFlight;
    },
    5s);
  expect(missingHandled, "missing elevation tile is handled");
  expect(
    !streamer.assets().isResident(node(2, 0, 0)),
    "404 elevation tile is never made resident (it is a coverage gap, not sea level)");
  expect(
    streamer.assets().state(node(2, 0, 0)) == TileAssetState::CoolingDown,
    "404 elevation tile becomes a retryable cooldown");
  const ElevationStreamerStats stats = streamer.stats();
  expect(
    stats.notFound == 1 && stats.failures == 1 && stats.loaded == 1,
    "404 counts as a retryable miss, not a loaded sea level");

  // Tilezen serves coverage gaps as HTTP 200 all-zero PNGs (RGB 0,0,0 → decode −32768 → clamp 0),
  // not as 404s. They must resolve the same way: never resident, so the mesh upsamples the real
  // ancestor instead of baking a sea-level leaf.
  const std::vector<std::byte> allZero(TILE_RGBA_BYTES);
  expect(
    writeTestPngRgba(tileFilePath(root.path, node(2, 1, 1), ".png"), allZero), "writes all-zero terrarium PNG fixture");
  const std::array<TileRequest, 1> zeroRequest{TileRequest{node(2, 1, 1), TileRequestClass::Fallback, 0.0}};
  streamer.submit(zeroRequest, now());
  const bool zeroHandled = waitUntil(
    [&]
    {
      streamer.drainResults(frame++, now());
      return streamer.assets().state(node(2, 1, 1)) != TileAssetState::InFlight;
    },
    5s);
  expect(zeroHandled, "all-zero elevation tile is handled");
  expect(
    !streamer.assets().isResident(node(2, 1, 1)), "all-no-data (zero-filled) elevation tile is never made resident");
  expect(
    streamer.assets().state(node(2, 1, 1)) == TileAssetState::CoolingDown,
    "all-zero elevation tile becomes a retryable coverage-gap cooldown");
  expect(streamer.stats().loaded == 1, "no-data tile is not counted as a loaded heightfield");
  streamer.stop();
}

void testFlyby()
{
  if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
  {
    expect(false, "fly-by: SDL video subsystem init");
    return;
  }

  const std::filesystem::path tileRoot(ATLASIUM_TEST_TILE_ROOT);
  if (!std::filesystem::exists(tileRoot))
  {
    // Fixture trees are local-only and git-ignored; skip rather than fail on
    // checkouts without them.
    SDL_Log("Skipping fly-by test: tile fixtures missing at %s", tileRoot.c_str());
    return;
  }

  SDL_GPUDevice* device = SDL_CreateGPUDevice(
    SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_METALLIB,
    false,
    NULL);
  expect(device != NULL, "fly-by: GPU device creation");
  if (device == NULL)
  {
    return;
  }

  gpu::Allocator allocator;
  allocator.init(device);

  entt::registry registry;
  TileManager tileManager;
  TileManagerConfig config;
  TileFetchConfig& fetchConfig = config.imageryFetch;
  fetchConfig.cacheRoot = tileRoot;                      // pre-populated fixtures serve as the local tile store
  fetchConfig.maxCacheBytes = 8ull * 1024 * 1024 * 1024; // offline; never evict the fixture tree
  TileFetchConfig& elevationConfig = config.elevationFetch;
  elevationConfig.cacheRoot = ATLASIUM_TEST_ELEVATION_ROOT;
  elevationConfig.fileExtension = ".png";
  elevationConfig.maxCacheBytes = 8ull * 1024 * 1024 * 1024; // offline; never evict the fixture tree
  tileManager.init(&registry, &allocator, std::move(config));
  const bool elevationFixtures = std::filesystem::exists(ATLASIUM_TEST_ELEVATION_ROOT);

  Camera camera;
  camera.fov = 75.0f;
  camera.aspect = 16.0f / 9.0f;
  camera.viewportHeight = 1080.0f;
  camera.near = 1.0f;

  // Stress sweep: a serpentine across the whole downloaded fixture area bbox, with the camera
  // facing the direction of travel. Tile selection applies independent Cesium-style SSE policies:
  // imagery targets use 8 px through z21, terrain targets use 4 px through z15, and render
  // geometry follows their finer partition. At 90 m altitude imagery refinement drives the
  // high-detail traffic beyond the terrain z15 ceiling, while terrarium sources remain capped at
  // their own target depth. SSE = geometricError * viewportHeight /
  // (distance * 2*tan(fov/2)), distance = max(0, |cam - tileSphere.center| - radius). The sweep
  // touches tens of thousands of desired imagery targets; per-frame admission keeps the active
  // source cut within 1008 slots, while cumulative movement still exceeds the 256 MiB residency
  // budget and cycles LRU eviction. A 400-frame hold at the end lets the pipeline drain. The
  // elevation pipeline runs in parallel from the eskisehir_terrarium fixtures (no auth, offline
  // cache), rebuilding displaced geometry as sources arrive. Measured 2026-08 (elevation fixtures
  // present, earlier calibration): ≈16.3k imagery tiles loaded (1,024 resident under the 256 MiB
  // texture budget), 248 terrarium heightfields loaded with 404s treated as retryable coverage
  // gaps (upsampled from the real ancestor, never baked as 0 m), whole binary ≈36 s. The asserted
  // floors below are conservative under the new calibration; re-measure before tightening.
  constexpr double kMinLat = 39.740466;
  constexpr double kMaxLat = 39.81863;
  constexpr double kMinLon = 30.467101;
  constexpr double kMaxLon = 30.614928;
  constexpr std::size_t kRows = 40;
  constexpr std::size_t kFramesPerRow = 120;
  constexpr std::size_t kHoldFrames = 400;

  const auto setCamera = [&](const GeoCoords& geo, float yaw)
  {
    camera.position = geoToECEF(geo, 90.0);
    camera.up = geodeticNormal(glm::radians(geo.latitude), glm::radians(geo.longitude));
    camera.yaw = yaw;
    camera.pitch = glm::radians(-60.0f);
  };

  std::unordered_set<entt::entity> seenVisible;
  std::size_t framesWithVisible = 0;
  std::size_t firstViolationFrame = 0; // 0 = invariant never violated

  const auto runFrame = [&](std::size_t frameIndex)
  {
    tileManager.update(camera, now());

    std::size_t visibleThisFrame = 0;
    for (auto [entity, texture] : registry.view<component::Visible, component::Texture>().each())
    {
      seenVisible.insert(entity);
      ++visibleThisFrame;
      if (texture.value == nullptr && firstViolationFrame == 0)
      {
        firstViolationFrame = frameIndex;
      }
    }
    if (visibleThisFrame > 0)
    {
      ++framesWithVisible;
    }
  };

  std::size_t frame = 0;
  for (std::size_t row = 0; row < kRows; ++row)
  {
    const double lat = kMinLat + (kMaxLat - kMinLat) * static_cast<double>(row) / static_cast<double>(kRows - 1);
    const bool eastward = (row % 2) == 0;
    const float yaw = eastward ? glm::radians(-90.0f) : glm::radians(90.0f);
    for (std::size_t i = 0; i < kFramesPerRow; ++i)
    {
      const double t = static_cast<double>(i) / static_cast<double>(kFramesPerRow - 1);
      const double lon = eastward ? kMinLon + (kMaxLon - kMinLon) * t : kMaxLon - (kMaxLon - kMinLon) * t;
      setCamera({.latitude = lat, .longitude = lon}, yaw);
      runFrame(++frame);
    }
  }
  for (std::size_t i = 0; i < kHoldFrames; ++i)
  {
    runFrame(++frame);
  }

  const TileStreamerStats stats = tileManager.stats();
  expect(firstViolationFrame == 0, "fly-by: every visible tile has a resident texture");
  expect(stats.loaded >= 6000, "fly-by: thousands of real tiles decoded and uploaded");
  expect(stats.resident >= 512, "fly-by: textures stay resident");
  expect(stats.textureBytes <= TileStreamer::MAX_RESIDENT_TEXTURE_BYTES, "fly-by: resident byte budget respected");
  // The sweep's camera flies 90 m above the ellipsoid while the Eskişehir fixture terrain rises
  // 768-1024 m, so the camera is inside the displaced ground and only the tiles around it remain
  // visible (measured 316 distinct 2026-08). Source admission reserves 16 transition slots below
  // the 1024-texture budget; cumulative movement still cycles LRU (loaded > resident).
  expect(seenVisible.size() >= 158, "fly-by: sweep visits distinct tiles");
  expect(framesWithVisible >= 4000, "fly-by: tiles visible during most of the sweep");
  expect(stats.loaded > stats.resident, "fly-by: load exceeds residency, cycling LRU eviction");

  if (elevationFixtures)
  {
    const ElevationStreamerStats elevation = tileManager.elevationStats();
    // Measured 2026-08 at the 90 m sweep: loaded=248, resident=256. Floors stay at roughly
    // half the measured values per repository threshold policy; high-detail interactive views
    // retain a larger heightfield working set.
    expect(elevation.loaded >= 124, "fly-by: real terrarium PNGs decoded");
    expect(elevation.resident >= 128, "fly-by: elevation heightfields stay resident");
    expect(
      elevation.residentBytes <= ElevationStreamer::MAX_RESIDENT_HEIGHTFIELD_BYTES,
      "fly-by: elevation resident byte budget respected");
    expect(elevation.loaded > 0, "fly-by: elevation pipeline active");
  }

  tileManager.cleanup();
  registry.clear();
  allocator.cleanup();
  SDL_DestroyGPUDevice(device);
}

} // namespace

int main()
{
  if (!SDL_Init(0))
  {
    std::cerr << "SDL initialization failed: " << SDL_GetError() << '\n';
    return EXIT_FAILURE;
  }
  testPlanner();
  testAssetStore();
  testUV();
  testLodSse();
  testEarthCamera();
  testTerrarium();
  testTileDisplacement();
  testTileSkirt();
  testTileNormals();
  testElevationSourceResolution();
  testElevationStreamer();
  testDecodePool();
  testMapboxUrl();
  testFetchPoolCache();
  testFetchPoolMissingOffline();
  testFetchPoolMaxZoom();
  testFetchPoolCurlFileUrl();
  testFetchPoolCacheEviction();
  testFetchPoolStop();
  testFlyby();
  SDL_Quit();
  if (failures != 0)
    return EXIT_FAILURE;
  std::cout << "Tile streaming public-contract tests passed\n";
  return EXIT_SUCCESS;
}
