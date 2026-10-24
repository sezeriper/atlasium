#pragma once

#include "streamer_core.hpp"
#include "terrarium.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_streaming_types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace atl
{

// Elevation sources are disk-resident files, not resident HeightfieldTile payloads. A heightfield
// exists only while a main-thread geometry rebuild samples it.
class ElevationStreamer: public StreamerCore<DiskTile>
{
public:
  static constexpr std::size_t MAX_SOURCE_TILES = 8192;

  void init(std::size_t workerCount, TileFetchConfig fetchConfig);
  void start();
  void stop();

  void setDecodeResultBudget(std::size_t bytes) { decodeResultBudgetBytes_ = bytes; }

  bool isResident(NodeCoords coords) const { return available_.contains(coords); }
  bool canRequest(NodeCoords coords, TimePoint now) const;
  void submit(std::span<const TileRequest> requests, TimePoint now);
  void drainResults(TimePoint now);
  bool requestDecode(NodeCoords source);

  template <typename F>
  void drainDecoded(TimePoint now, F&& onHeightfield)
  {
    transientDecodeBytes_ = 0;
    for (std::size_t count = 0; count < MAX_RESULTS_PER_FRAME; ++count)
    {
      auto result = decodePool_.tryPopResult();
      if (!result.has_value())
      {
        break;
      }

      const auto pending = decoding_.find(result->coords);
      if (pending == decoding_.end() || pending->second.generation != result->generation)
      {
        ++obsoleteWork_;
        continue;
      }
      const std::filesystem::path path = pending->second.path;
      decoding_.erase(pending);
      fetchPool_.releaseCacheFile(path);

      if (!result->ok())
      {
        // A broken cache file must not remain an apparently usable terrain source. Otherwise a
        // visible geometry tile requeues the same failing decode every frame. Removing it lets a
        // later planner pass refetch it after the transient cooldown.
        available_.erase(result->coords);
        fetchPool_.discardCacheFile(path);
        ++failures_;
        cooldowns_.insert_or_assign(result->coords, retryAtFor(TileRetryClass::Transient, now));
        continue;
      }

      transientDecodeBytes_ = result->rgba.size();
      HeightfieldTile field = buildHeightfield(result->rgba);
      if (*std::max_element(field.heights.begin(), field.heights.end()) <= 0.0f)
      {
        // Tilezen encodes coverage gaps as a valid all-zero PNG. Do not retain that source;
        // a later planner pass will use the deepest real ancestor instead.
        available_.erase(result->coords);
        if (const auto lease = readyLeases_.find(result->coords); lease != readyLeases_.end())
        {
          fetchPool_.releaseCacheFile(lease->second);
          readyLeases_.erase(lease);
        }
        cooldowns_.insert_or_assign(result->coords, retryAtFor(TileRetryClass::NotFound, now));
        ++decodedNotFound_;
        continue;
      }

      if (!decodedOnce_.insert(result->coords).second)
      {
        ++redecodes_;
      }
      ++loaded_;
      onHeightfield(result->coords, field);
      // `field` and the decoded RGBA vector are both released before the next source is handled.
      transientDecodeBytes_ = 0;
    }
  }

  TileStreamStats stats() const;

private:
  void indexCache();

  std::unordered_map<NodeCoords, std::filesystem::path, NodeCoordsHasher> available_;
  std::unordered_map<NodeCoords, std::filesystem::path, NodeCoordsHasher> readyLeases_;
  std::unordered_map<NodeCoords, TimePoint, NodeCoordsHasher> cooldowns_;
  struct DecodeState
  {
    std::uint64_t generation = 0;
    std::filesystem::path path;
  };
  std::unordered_map<NodeCoords, DecodeState, NodeCoordsHasher> decoding_;
  std::unordered_set<NodeCoords, NodeCoordsHasher> decodedOnce_;
  std::uint64_t decodeGeneration_ = 0;
  std::size_t decodeResultBudgetBytes_ = 64 * 1024 * 1024;
  std::size_t transientDecodeBytes_ = 0;
  std::uint64_t redecodes_ = 0;
  std::uint64_t obsoleteWork_ = 0;
  std::uint64_t decodedNotFound_ = 0;
};

inline TileFetchConfig terrariumFetchConfig()
{
  TileFetchConfig config;
  config.tilesetId = {};
  config.urlTemplate = std::string(TERRARIUM_URL_TEMPLATE);
  config.maxNetworkZoom = TERRARIUM_MAX_ZOOM;
  config.fileExtension = ".png";
  return config; // cacheRoot empty → ElevationStreamer default; disk sources are retained without a size cap
}

} // namespace atl
