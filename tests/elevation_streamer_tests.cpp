#include "tile_io_test_support.hpp"

namespace atl::test
{

class DecodeBudgetProbe final: public StreamerCore<HeightfieldTile>
{
public:
  void init(TileFetchConfig config) { initPools(1, std::move(config), "probe_cache"); }
  void start() { startPools(); }
  void stop()
  {
    stopPools([](const HeightfieldTile&) { });
  }

  void drain(std::uint64_t frame, TimePoint current, std::optional<std::size_t> byteBudget)
  {
    drainFetchStage(current);
    drainDecodeStage(
      frame,
      current,
      byteBudget,
      [this](TileLoadResult& result, std::uint64_t resultFrame, TimePoint resultNow)
      {
        if (consumeStaleOrFailedResult(result, resultNow))
        {
          return ProcessOutcome::Consumed;
        }
        HeightfieldTile field;
        field.heights.assign(HEIGHTFIELD_VALUE_COUNT, 1.0f);
        assets_.makeResident(result.coords, result.generation, std::move(field), resultFrame);
        ++loaded_;
        ++integrated_;
        return ProcessOutcome::Consumed;
      });
  }

  bool hasDeferredResult() const { return deferredResult_.has_value(); }
  std::size_t integrated() const { return integrated_; }

private:
  std::size_t integrated_ = 0;
};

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

  DecodeBudgetProbe budgetProbe;
  budgetProbe.init(config);
  budgetProbe.start();
  const NodeCoords budgetedCoords = node(1, 1, 0);
  const std::array<TileRequest, 1> budgetedRequest{TileRequest{budgetedCoords, TileRequestClass::Fallback, 0.0}};
  budgetProbe.submit(budgetedRequest, now());
  std::uint64_t probeFrame = 1;
  const bool deferred = waitUntil(
    [&]
    {
      budgetProbe.drain(probeFrame++, now(), 0);
      return budgetProbe.hasDeferredResult();
    },
    5s);
  expect(
    deferred && !budgetProbe.assets().isResident(budgetedCoords),
    "decoded result remains deferred when the per-frame byte budget is exhausted");
  budgetProbe.drain(probeFrame++, now(), std::nullopt);
  expect(
    budgetProbe.assets().isResident(budgetedCoords) && budgetProbe.integrated() == 1,
    "deferred result integrates once a later frame admits its bytes");
  budgetProbe.stop();

  ElevationStreamer streamer;
  streamer.init(1, config);
  streamer.start();

  const std::array<TileRequest, 1> constantRequest{TileRequest{node(1, 0, 0), TileRequestClass::Fallback, 0.0}};
  streamer.submit(constantRequest, now());
  std::uint64_t frame = 1;
  const bool available = waitUntil(
    [&]
    {
      streamer.drainResults(now());
      return streamer.isResident(node(1, 0, 0));
    },
    5s);
  expect(available, "elevation streamer discovers the fixture as a disk-backed source");
  expect(streamer.requestDecode(node(1, 0, 0)), "elevation streamer queues a temporary geometry decode");
  bool decoded = false;
  const bool built = waitUntil(
    [&]
    {
      streamer.drainDecoded(now(), [&](NodeCoords source, const HeightfieldTile& field)
      {
        decoded = source == node(1, 0, 0) &&
                  std::abs(field.heights[128 * HEIGHTFIELD_RESOLUTION + 128] - 500.0f) < 0.01f;
      });
      return decoded;
    },
    5s);
  expect(built, "temporary terrarium decode round-trips 500 m for a geometry build");
  expect(
    streamer.stats().resident == 0 && streamer.stats().residentBytes == 0,
    "elevation source availability retains no CPU heightfield bytes");

  const NodeCoords missingCoords = node(2, 0, 0);
  const TilePlan elevationPlan =
    TilePlanner().plan(std::span<const NodeCoords>(&missingCoords, 1), streamer, glm::dvec3(0.0), now());
  expect(
    resolvedSourceFor(elevationPlan, missingCoords) == node(1, 0, 0),
    "elevation planning exposes the deepest resident ancestor for direct geometry binding");

  const std::array<TileRequest, 1> missingRequest{TileRequest{missingCoords, TileRequestClass::Fallback, 0.0}};
  streamer.submit(missingRequest, now());
  const bool missingHandled = waitUntil(
    [&]
    {
      streamer.drainResults(now());
      return streamer.assets().state(missingCoords) != TileAssetState::InFlight;
    },
    5s);
  expect(missingHandled, "missing elevation tile is handled");
  expect(
    !streamer.isResident(missingCoords), "404 elevation tile is never made disk-available (it is a coverage gap)");
  expect(
    streamer.assets().state(missingCoords) == TileAssetState::CoolingDown,
    "404 elevation tile becomes a retryable cooldown");
  const TileStreamStats stats = streamer.stats();
  expect(
    stats.notFound == 1 && stats.failures == 0 && stats.loaded == 1,
    "404 counts as a retryable miss rather than a stream failure or loaded sea level");
  expect(
    stats.residentBytes == 0 && stats.uploadFailures == 0,
    "shared terrain stats distinguish disk sources from transient CPU decode memory");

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
      streamer.drainResults(now());
      if (!streamer.isResident(node(2, 1, 1)))
      {
        return false;
      }
      static_cast<void>(streamer.requestDecode(node(2, 1, 1)));
      streamer.drainDecoded(now(), [](NodeCoords, const HeightfieldTile&) { });
      return !streamer.isResident(node(2, 1, 1));
    },
    5s);
  expect(zeroHandled, "all-zero elevation tile is handled");
  expect(
    !streamer.isResident(node(2, 1, 1)), "all-no-data (zero-filled) elevation tile is never made disk-available");
  expect(!streamer.canRequest(node(2, 1, 1), now()), "all-zero elevation tile becomes a retryable coverage-gap cooldown");
  expect(
    streamer.stats().notFound == 2 && streamer.stats().failures == 0 && streamer.stats().loaded == 1,
    "no-data tile is a not-found coverage gap, not a loaded heightfield or stream failure");
  streamer.stop();
}

} // namespace atl::test
