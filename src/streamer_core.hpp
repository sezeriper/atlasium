#pragma once

#include "tile_asset_store.hpp"
#include "tile_decode_pool.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace atl
{

// Shared streaming core for the imagery and elevation streamers: payload-agnostic state and
// glue. Divergent policy (upload, 404 handling, byte budgets, allocator) stays in the derived classes.
template <typename Payload>
class StreamerCore
{
public:
  static constexpr std::size_t MAX_RESULTS_PER_FRAME = 64;
  static constexpr std::size_t MAX_FETCH_RESULTS_PER_FRAME = 128;

  const TileAssetStore<Payload>& assets() const { return assets_; }
  void touch(NodeCoords coords, std::uint64_t frame) { assets_.touch(coords, frame); }

  // TileStreamer hides this (non-virtual) to assert its allocator precondition before delegating.
  void submit(std::span<const TileRequest> requests, TimePoint now)
  {
    for (const TileRequest& request : requests)
    {
      const std::optional<std::uint64_t> generation = assets_.beginRequest(request.coords, now);
      if (!generation.has_value())
      {
        continue;
      }

      if (!fetchPool_.trySubmit({.coords = request.coords, .generation = *generation}))
      {
        assets_.cancelRequest(request.coords, *generation);
        ++queueDrops_;
        continue;
      }
      ++submitted_;
    }
  }

private:
  // Failure-cooldown policy for fetch errors, shared by both streamers.
  static constexpr double FAILURE_COOLDOWN_SECONDS = 3.0;
  static constexpr double NOT_FOUND_COOLDOWN_SECONDS = 60.0;
  static constexpr double AUTH_COOLDOWN_SECONDS = 3600.0;
  static constexpr double RATE_LIMIT_COOLDOWN_SECONDS = 30.0;

protected:
  TimePoint retryAtFor(TileFetchError error, TimePoint now) const
  {
    const double cooldown = [error]
    {
      switch (error)
      {
        case TileFetchError::NotFound:
          return NOT_FOUND_COOLDOWN_SECONDS;
        case TileFetchError::Auth:
          return AUTH_COOLDOWN_SECONDS;
        case TileFetchError::RateLimited:
          return RATE_LIMIT_COOLDOWN_SECONDS;
        default:
          return FAILURE_COOLDOWN_SECONDS;
      }
    }();
    return now + static_cast<TimePoint>(frequency * cooldown);
  }

  template <typename Stats>
  void fillFetchStats(Stats& stats) const
  {
    const TileFetchPoolStats fetch = fetchPool_.stats();
    stats.networkRequests = fetch.networkRequests;
    stats.networkBytes = fetch.networkBytes;
    stats.cacheWrites = fetch.cacheWrites;
    stats.cacheHits = fetch.cacheHits;
    stats.notFound = fetch.notFound;
  }

  TileDecodePool decodePool_;
  TileFetchPool fetchPool_;
  TileAssetStore<Payload> assets_;
  std::optional<TileLoadResult> deferredResult_;

  std::uint64_t submitted_ = 0;
  std::uint64_t failures_ = 0;
  std::uint64_t queueDrops_ = 0;
  std::uint64_t staleResults_ = 0;
};

} // namespace atl
