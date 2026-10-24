#include "tile_loading_test_support.hpp"

namespace atl::test
{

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
  fetchConfig.cacheRoot = tileRoot; // pre-populated fixtures serve as the local tile store
  TileFetchConfig& elevationConfig = config.elevationFetch;
  elevationConfig.cacheRoot = ATLASIUM_TEST_ELEVATION_ROOT;
  elevationConfig.fileExtension = ".png";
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
  // touches tens of thousands of desired imagery targets; per-frame admission follows the
  // resolved full-mip GPU slot budget, while cumulative movement still cycles inactive LRU
  // replacement. A 400-frame hold at the end lets the pipeline drain. The
  // elevation pipeline runs in parallel from the eskisehir_terrarium fixtures (no auth, offline
  // cache), rebuilding displaced geometry as sources arrive. Measured 2026-08 (elevation fixtures
  // present, earlier calibration): ≈16.3k imagery tiles loaded, 248 terrarium source files decoded
  // into temporary rebuild fields with 404s treated as retryable coverage gaps (upsampled from the
  // real ancestor, never baked as 0 m), whole binary ≈36 s. The asserted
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

  const TileManagerStats managerStats = tileManager.stats();
  const TileStreamStats& stats = managerStats.imagery;
  expect(firstViolationFrame == 0, "fly-by: every visible tile has a resident texture");
  expect(stats.loaded >= 6000, "fly-by: thousands of real tiles decoded and uploaded");
  expect(stats.resident >= 512, "fly-by: textures stay resident");
  expect(
    stats.residentBytes <= managerStats.memory.imageryBytes,
    "fly-by: resident imagery bytes respect the resolved runtime budget");
  // The sweep's camera flies 90 m above the ellipsoid while the Eskişehir fixture terrain rises
  // 768-1024 m, so the camera is inside the displaced ground and only the tiles around it remain
  // visible (measured 316 distinct 2026-08). Source admission reserves 16 transition slots below
  // the 1024-texture budget; cumulative movement still cycles LRU (loaded > resident).
  expect(seenVisible.size() >= 158, "fly-by: sweep visits distinct tiles");
  expect(framesWithVisible >= 4000, "fly-by: tiles visible during most of the sweep");
  expect(stats.loaded > stats.resident, "fly-by: load exceeds residency, cycling LRU eviction");

  if (elevationFixtures)
  {
    const TileStreamStats& elevation = managerStats.terrain;
    // Measured 2026-08 at the 90 m sweep: loaded=248, resident=256. Floors stay at roughly
    // half the measured values per repository threshold policy; high-detail interactive views
    // retain a larger heightfield working set.
    expect(elevation.loaded >= 124, "fly-by: real terrarium PNGs decoded");
    expect(elevation.readyOnDisk >= 128, "fly-by: elevation source files remain disk-available");
    expect(
      elevation.resident == 0 && elevation.residentBytes == 0,
      "fly-by: elevation retains no persistent CPU heightfields");
    expect(elevation.loaded > 0, "fly-by: elevation pipeline active");
  }

  tileManager.cleanup();
  registry.clear();
  allocator.cleanup();
  SDL_DestroyGPUDevice(device);
}

} // namespace atl::test
