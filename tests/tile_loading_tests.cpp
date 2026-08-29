#include "camera.hpp"
#include "components.hpp"
#include "math.hpp"
#include "tile_asset_store.hpp"
#include "tile_decode_pool.hpp"
#include "tile_lod_selector.hpp"
#include "tile_manager.hpp"
#include "tile_planner.hpp"
#include "tile_streaming_types.hpp"
#include "tile_uv.hpp"

#include <SDL3/SDL.h>
#include <turbojpeg.h>

#include <algorithm>
#include <array>
#include <chrono>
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
        return lhs.requestClass == TileRequestClass::Fallback ? lhs.coords.level < rhs.coords.level
                                                              : lhs.coords.level > rhs.coords.level;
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
    const NodeCoords leaf = node(3, 5, 6);
    assets.resident.insert(leaf);
    const TilePlan plan = planner.plan(std::span<const NodeCoords>(&leaf, 1), assets, camera, 1);
    expect(
      plan.visibleTiles.size() == 1 && plan.visibleTiles[0].geometry == leaf &&
        plan.visibleTiles[0].textureSource == leaf,
      "planner uses the exact resident texture");
    expect(plan.requests.empty(), "exact resident leaf needs no request");
  }

  {
    FakeAssets assets;
    const NodeCoords leaf = node(3, 5, 6);
    const NodeCoords ancestor = node(2, 2, 3);
    assets.resident.insert(node(1, 1, 1));
    assets.resident.insert(ancestor);
    const TilePlan plan = planner.plan(std::span<const NodeCoords>(&leaf, 1), assets, camera, 1);
    expect(
      plan.visibleTiles.size() == 1 && plan.visibleTiles[0].textureSource == ancestor,
      "planner selects the finest resident ancestor");
    expect(
      plan.requests.size() == 1 && plan.requests[0].coords == leaf &&
        plan.requests[0].requestClass == TileRequestClass::Refinement,
      "planner only refines below a resident ancestor");
  }

  {
    FakeAssets assets;
    const std::array leaves{node(3, 4, 4), node(3, 5, 4)};
    const TilePlan plan = planner.plan(leaves, assets, camera, 1);
    expect(plan.visibleTiles.empty(), "blank leaves emit no render entries");
    expect(
      std::all_of(
        plan.requests.begin(),
        plan.requests.end(),
        [](const TileRequest& request) { return request.requestClass == TileRequestClass::Fallback; }),
      "blank leaves emit fallback requests");
    expect(
      std::count_if(
        plan.requests.begin(),
        plan.requests.end(),
        [](const TileRequest& request) { return request.coords == node(1, 1, 1); }) == 1,
      "shared fallback requests deduplicate");
    expect(
      ordered(plan.requests) && plan.requests.front().coords.level == 1, "fallback requests sort coarse then near");
  }

  {
    FakeAssets assets;
    assets.resident.insert(node(1, 0, 0));
    const std::array leaves{node(3, 0, 0), node(3, 3, 3)};
    const TilePlan plan = planner.plan(leaves, assets, camera, 1);
    expect(
      ordered(plan.requests) && !plan.requests.empty() && plan.requests.front().coords.level == 3 &&
        plan.requests.front().requestClass == TileRequestClass::Refinement,
      "refinement requests sort deep then near");
  }

  {
    TileAssetStore assets;
    const NodeCoords source = node(1, 0, 0);
    const NodeCoords inFlight = node(2, 0, 0);
    const NodeCoords cooling = node(3, 0, 0);
    const auto sourceGeneration = assets.beginRequest(source, 1);
    assets.makeResident(source, *sourceGeneration, fakeTexture(1), 1);
    const auto inFlightGeneration = assets.beginRequest(inFlight, 1);
    const auto coolingGeneration = assets.beginRequest(cooling, 1);
    assets.markFailed(cooling, *coolingGeneration, 100);
    const std::array leaves{cooling};
    const TilePlan plan = planner.plan(leaves, assets, camera, 1);
    expect(
      inFlightGeneration.has_value() && plan.visibleTiles.size() == 1 && plan.requests.empty(),
      "resident, in-flight, and cooling-down coordinates are excluded");
  }
}

void testAssetStore()
{
  const TimePoint start = 1'000;
  const TimePoint cooldown = static_cast<TimePoint>(frequency * 3.0);
  const NodeCoords value = node(1, 0, 0);
  TileAssetStore assets;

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
  const gpu::TextureHandle* texture = assets.texture(stale);
  expect(
    texture != nullptr && texture->texture == fakeTexture(3).texture && assets.residentBytes() == TILE_RGBA_BYTES,
    "resident lookup and byte accounting are exact-coordinate");

  {
    TileAssetStore protectedAssets;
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
    TileAssetStore evictionAssets;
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
    TileAssetStore budget;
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
    TileAssetStore metadata;
    std::vector<NodeCoords> active;
    active.reserve(TileAssetStore::MAX_METADATA_RECORDS + 1);
    std::uint64_t lastGeneration = 0;
    for (std::uint32_t i = 0; i <= TileAssetStore::MAX_METADATA_RECORDS; ++i)
    {
      const NodeCoords current = node(20, i, 1);
      active.push_back(current);
      const auto generation = metadata.beginRequest(current, start);
      expect(generation.has_value(), "metadata test creates active records");
      if (i == TileAssetStore::MAX_METADATA_RECORDS)
        lastGeneration = *generation;
    }
    metadata.trimMetadata(start);
    expect(
      metadata.metadataCount() == TileAssetStore::MAX_METADATA_RECORDS + 1 &&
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

void testLodSse()
{
  // Pure-math contract for Cesium-style SSE refinement: leaf depth must respond to fov, viewport
  // height, and camera altitude (SSE = geometricError * viewportHeight / (distance * 2*tan(fov/2))).
  const auto maxLeafLevelAt = [](float fov, float viewportHeight, double altitude)
  {
    const GeoCoords geo{39.81, 30.53};
    Camera camera;
    camera.position = geoToECEF(geo, altitude);
    camera.up = getSurfaceNormal(geo);
    camera.yaw = 0.0f;
    camera.pitch = glm::radians(-60.0f);
    camera.aspect = 16.0f / 9.0f;
    camera.near = 1.0f;
    camera.fov = fov;
    camera.viewportHeight = viewportHeight;
    return maxLeafLevel(TileLodSelector().selectVisibleLeaves(camera));
  };

  expect(maxLeafLevelAt(75.0f, 1080.0f, 1000.0) > 0, "SSE selection returns visible leaves at baseline");

  // Smaller fov enlarges every tile's projected error → refinement goes deeper (measured: level 17 vs 15).
  expect(
    maxLeafLevelAt(3.0f, 1080.0f, 1000.0) > maxLeafLevelAt(75.0f, 1080.0f, 1000.0),
    "narrower fov refines deeper");
  // A taller drawing surface raises every tile's SSE (measured: level 17 vs 15).
  expect(
    maxLeafLevelAt(75.0f, 43200.0f, 1000.0) > maxLeafLevelAt(75.0f, 1080.0f, 1000.0),
    "taller viewport refines deeper");
  // Farther away → smaller SSE → coarser selection.
  expect(
    maxLeafLevelAt(75.0f, 1080.0f, 1000.0) > maxLeafLevelAt(75.0f, 1080.0f, 5000.0),
    "higher camera stays coarser");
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

void testDecodePool()
{
  const std::filesystem::path fixtureRoot = ATLASIUM_TEST_TILE_ROOT;

  {
    TileDecodePool pool;
    pool.init(fixtureRoot, 1);
    expect(!pool.trySubmit({node(1, 0, 0), 1}), "decode pool rejects pre-start request");
  }

  {
    TileDecodePoolLimits limits;
    limits.maxQueuedRequests = 1;
    TileDecodePool pool;
    pool.init(fixtureRoot, 1, limits);
    pool.start();
    bool rejected = false;
    for (std::uint32_t i = 0; i < 8192; ++i)
      rejected = rejected || !pool.trySubmit({node(10, i, 0), i + 1});
    expect(rejected, "bounded request queue rejects work after start");
    pool.stop();
  }

  {
    TileDecodePool pool;
    pool.init(fixtureRoot, 1);
    pool.start();
    expect(pool.trySubmit({node(1, 0, 0), 42}), "decode pool accepts source fixture");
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

    TileDecodePool pool;
    pool.init(root.path, 1);
    pool.start();
    for (std::uint64_t generation = 1; generation <= 4; ++generation)
      expect(
        pool.trySubmit({node(2, 0, static_cast<std::uint32_t>(generation - 1)), generation}),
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
    TileDecodePoolLimits limits{
      .maxQueuedRequests = 2, .maxQueuedResults = 1, .maxDecodedResultBytes = TILE_RGBA_BYTES};
    TileDecodePool pool;
    pool.init(fixtureRoot, 1, limits);
    pool.start();
    expect(
      pool.trySubmit({node(1, 0, 0), 1}) && pool.trySubmit({node(1, 0, 1), 2}),
      "backpressure pool accepts two fixture requests");
    expect(
      waitUntil([&] { return pool.queuedResultCount() == 1 && pool.queuedResultBytes() == TILE_RGBA_BYTES; }),
      "one-result limit blocks a second decoded producer");
    expect(
      pool.tryPopResult().has_value() && popEventually(pool).has_value(),
      "popping a result wakes the blocked producer");
    pool.stop();
  }

  {
    TileDecodePool pool;
    pool.init(fixtureRoot, 1);
    pool.start();
    const auto started = std::chrono::steady_clock::now();
    pool.stop();
    expect(std::chrono::steady_clock::now() - started < 1s, "stop wakes worker blocked on empty requests");
  }

  {
    TileDecodePoolLimits limits{
      .maxQueuedRequests = 2, .maxQueuedResults = 1, .maxDecodedResultBytes = TILE_RGBA_BYTES};
    TileDecodePool pool;
    pool.init(fixtureRoot, 1, limits);
    pool.start();
    expect(
      pool.trySubmit({node(1, 0, 0), 1}) && pool.trySubmit({node(1, 0, 1), 2}),
      "full-result shutdown pool accepts requests");
    expect(
      waitUntil([&] { return pool.queuedResultCount() == 1 && pool.queuedRequestCount() == 0; }),
      "worker reaches full result channel");
    const auto started = std::chrono::steady_clock::now();
    pool.stop();
    expect(std::chrono::steady_clock::now() - started < 1s, "stop wakes worker blocked on full results");
  }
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
    SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_MSL
      | SDL_GPU_SHADERFORMAT_METALLIB,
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
  tileManager.init(&registry, &allocator, tileRoot);

  Camera camera;
  camera.fov = 75.0f;
  camera.aspect = 16.0f / 9.0f;
  camera.viewportHeight = 1080.0f;
  camera.near = 1.0f;

  // Stress sweep: a serpentine across the whole downloaded fixture area
  // (bbox from tools/azure_map_downloader/download_eskisehir.sh), with the
  // camera facing the direction of travel. The LOD selector refines a tile while
  // its Cesium-style screen-space error exceeds MAX_SCREEN_SPACE_ERROR_PX (32.0):
  // SSE = geometricError * viewportHeight / (distance * 2*tan(fov/2)), distance =
  // max(0, |cam - tileSphere.center| - radius). At 90 m altitude this descends to
  // level-19 leaves (~76 m tiles) near the nadir, so the sweep touches tens of
  // thousands of distinct high-LOD tiles; the cumulative load exceeds the 256 MB
  // residency budget, cycling LRU eviction, and a 400-frame hold at the end lets
  // the pipeline drain. Measured 2026-08: ≈14.9k tiles loaded, whole binary ≈23 s.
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
    camera.up = getSurfaceNormal(geo);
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
  expect(seenVisible.size() >= 6000, "fly-by: sweep visits thousands of distinct tiles");
  expect(framesWithVisible >= 4000, "fly-by: tiles visible during most of the sweep");
  expect(stats.loaded > stats.resident, "fly-by: load exceeds residency, cycling LRU eviction");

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
  testDecodePool();
  testFlyby();
  SDL_Quit();
  if (failures != 0)
    return EXIT_FAILURE;
  std::cout << "Tile streaming public-contract tests passed\n";
  return EXIT_SUCCESS;
}
