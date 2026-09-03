#pragma once

#include "streamer_core.hpp"
#include "terrarium.hpp"
#include "tile_asset_store.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_streaming_types.hpp"

#include <cstddef>
#include <cstdint>

namespace atl
{

struct ElevationStreamerStats
{
  std::uint64_t submitted = 0;
  std::uint64_t loaded = 0;
  std::uint64_t failures = 0;
  std::uint64_t queueDrops = 0;
  std::uint64_t staleResults = 0;
  std::size_t outstanding = 0;
  std::size_t resident = 0;
  std::size_t residentBytes = 0;
  std::uint64_t networkRequests = 0;
  std::uint64_t networkBytes = 0;
  std::uint64_t cacheWrites = 0;
  std::uint64_t cacheHits = 0;
  std::uint64_t notFound = 0;
  std::size_t cacheBytes = 0; // on-disk cache size estimate
};

class ElevationStreamer: public StreamerCore<HeightfieldTile>
{
public:
  // The measured 0.5 px terrain working set reaches 2002 source tiles. The 1 GiB budget keeps
  // those heightfields resident, while the admission limit below also prevents pathological
  // policies from filling every protected slot and cycling requests forever.
  static constexpr std::size_t MAX_RESIDENT_HEIGHTFIELD_BYTES = 1024 * 1024 * 1024;
  static constexpr std::size_t MAX_SOURCE_TILES =
    MAX_RESIDENT_HEIGHTFIELD_BYTES / HEIGHTFIELD_BYTES - 2 * StreamerCore<HeightfieldTile>::MAX_RESULTS_PER_FRAME;

  void init(std::size_t workerCount, TileFetchConfig fetchConfig);
  void start();
  void stop();

  const HeightfieldTile* heightfield(NodeCoords coords) const { return assets_.payload(coords); }
  void drainResults(std::uint64_t frame, TimePoint now);
  ElevationStreamerStats stats() const;

private:
  enum class ProcessOutcome : std::uint8_t
  {
    Consumed, // result fully handled (resident, failed, or stale)
    Deferred, // eviction could not free the byte budget; result moved back into deferredResult_
  };

  void drainFetchResults(std::uint64_t frame, TimePoint now);
  void drainDecodeResults(std::uint64_t frame, TimePoint now);
  ProcessOutcome processResult(TileLoadResult&& result, std::uint64_t frame, TimePoint now);
};

inline TileFetchConfig terrariumFetchConfig()
{
  TileFetchConfig config;
  config.tilesetId = {};
  config.urlTemplate = std::string(TERRARIUM_URL_TEMPLATE);
  config.maxNetworkZoom = TERRARIUM_MAX_ZOOM;
  config.fileExtension = ".png";
  return config; // cacheRoot empty → ElevationStreamer default; maxCacheBytes keeps its 1 GiB default
}

} // namespace atl
