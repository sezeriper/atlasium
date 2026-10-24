#include "tile_io_test_support.hpp"

namespace atl::test
{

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
    result.has_value() && result->ok() && result->generation == 7 && result->path == cachedPath && result->cacheLease,
    "fetch pool serves the cached tile with its generation-preserved cache lease");
  if (result.has_value() && result->cacheLease)
  {
    pool.releaseCacheFile(result->path);
  }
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
      result.has_value() && result->ok() && result->path == cachedPath && result->cacheLease,
      "curl fetch stores the tile and transfers a pruning-safe cache lease with its path");
    expect(std::filesystem::exists(cachedPath), "curl fetch leaves the cached tile on disk");
    if (result.has_value() && result->cacheLease)
    {
      pool.releaseCacheFile(result->path);
    }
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
    if (result.has_value() && result->cacheLease)
    {
      pool.releaseCacheFile(result->path);
    }
  }
  {
    const TileFetchPoolStats stats = pool.stats();
    expect(
      stats.cacheHits == 1 && stats.networkRequests == 1,
      "second request served from cache without a second network request");
  }
  pool.stop();
}

void testFetchPoolCacheRetention()
{
  TemporaryRoot origin("retention_origin");
  TemporaryRoot cache("retention_cache");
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
  TileFetchPool pool;
  pool.init(config);
  pool.start();

  for (std::uint32_t i = 0; i < 6; ++i)
  {
    expect(pool.trySubmit({node(2, i, i), i + 1}), "retention test accepts request");
  }
  for (std::uint32_t i = 0; i < 6; ++i)
  {
    const auto result = popFetchEventually(pool);
    expect(result.has_value() && result->ok(), "retention test returns each fetched tile");
    if (result.has_value() && result->cacheLease)
    {
      pool.releaseCacheFile(result->path);
    }
  }
  {
    const TileFetchPoolStats stats = pool.stats();
    expect(
      stats.cacheBytes == 6 * 10 * 1024 && countRegularFiles(cache.path) == 6,
      "unbounded disk caching retains every downloaded tile after its decode lease is released");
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

} // namespace atl::test
