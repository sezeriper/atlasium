#pragma once

#include "tile_asset_store.hpp"
#include "tile_decode_pool.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"
#include "utils.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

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
    stats.cacheBytes = fetch.cacheBytes;
  }

  // Shared pool lifecycle. defaultCacheSubdir: "mapbox_cache" (imagery) or "terrarium_cache" (elevation).
  void initPools(std::size_t workerCount, TileFetchConfig fetchConfig, const char* defaultCacheSubdir)
  {
    if (fetchConfig.cacheRoot.empty())
    {
      fetchConfig.cacheRoot = contentRoot() / "tiles" / defaultCacheSubdir;
    }
    decodePool_.init(workerCount);
    fetchPool_.init(std::move(fetchConfig));
  }

  void startPools()
  {
    decodePool_.start();
    fetchPool_.start();
  }

  template <typename F>
  void stopPools(F&& onRelease)
  {
    fetchPool_.stop();
    decodePool_.stop();
    deferredResult_.reset();
    assets_.clear(std::forward<F>(onRelease));
  }

  // markFailed + failures_++ with the shared cooldown policy; used by the fetch drain and by
  // NotFound hooks that fall through to failure handling.
  void noteFetchFailure(NodeCoords coords, std::uint64_t generation, TileFetchError error, TimePoint now)
  {
    ++failures_;
    assets_.markFailed(coords, generation, retryAtFor(error, now));
  }

  // Fetch stage: pull fetch results, forward successes to the decode pool. NotFound is routed to
  // the derived streamer's hook (imagery: plain failure; elevation: retryable coverage gap).
  template <typename NotFound>
  void drainFetchStage(std::uint64_t frame, TimePoint now, NotFound&& onNotFound)
  {
    for (std::size_t i = 0; i < MAX_FETCH_RESULTS_PER_FRAME; ++i)
    {
      auto fetched = fetchPool_.tryPopResult();
      if (!fetched.has_value())
      {
        break;
      }
      if (!assets_.acceptsResult(fetched->coords, fetched->generation))
      {
        ++staleResults_;
        continue;
      }
      if (!fetched->ok())
      {
        if (fetched->error == TileFetchError::NotFound)
        {
          onNotFound(std::move(*fetched), frame);
        }
        else
        {
          noteFetchFailure(fetched->coords, fetched->generation, fetched->error, now);
        }
        continue;
      }
      if (!decodePool_.trySubmit(
            {.coords = fetched->coords, .generation = fetched->generation, .path = std::move(fetched->path)}))
      {
        assets_.cancelRequest(fetched->coords, fetched->generation);
        ++queueDrops_;
      }
    }
  }

  // True when the result is stale or a decode failure: outcome recorded, caller returns Consumed.
  bool consumeStaleOrFailedResult(const TileLoadResult& result, TimePoint now)
  {
    if (!assets_.acceptsResult(result.coords, result.generation))
    {
      ++staleResults_;
      return true;
    }
    if (!result.ok())
    {
      noteFetchFailure(result.coords, result.generation, TileFetchError::Network, now);
      return true;
    }
    return false;
  }

  template <typename Stats>
  void fillCommonStats(Stats& stats) const
  {
    stats.submitted = submitted_;
    stats.loaded = loaded_;
    stats.failures = failures_;
    stats.queueDrops = queueDrops_;
    stats.staleResults = staleResults_;
    stats.outstanding = assets_.inFlightCount();
    stats.resident = assets_.residentCount();
    fillFetchStats(stats);
  }

  TileDecodePool decodePool_;
  TileFetchPool fetchPool_;
  TileAssetStore<Payload> assets_;
  std::optional<TileLoadResult> deferredResult_;

  std::uint64_t submitted_ = 0;
  std::uint64_t loaded_ = 0;
  std::uint64_t failures_ = 0;
  std::uint64_t queueDrops_ = 0;
  std::uint64_t staleResults_ = 0;
};

} // namespace atl
