#pragma once

#include "tile_asset_store.hpp"
#include "tile_decode_pool.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"
#include "utils.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>

namespace atl
{

constexpr TileRetryClass retryClassFor(TileFetchError error)
{
  switch (error)
  {
    case TileFetchError::NotFound:
      return TileRetryClass::NotFound;
    case TileFetchError::Auth:
      return TileRetryClass::Auth;
    case TileFetchError::RateLimited:
      return TileRetryClass::RateLimited;
    default:
      return TileRetryClass::Transient;
  }
}

// Shared streaming core for the imagery and elevation streamers: pool lifecycle, fetch/decode
// handoff, retry state, deferred-result scheduling, and source-neutral statistics. Payload
// integration, byte budgets, and GPU ownership stay in the derived classes.
template <typename Payload>
class StreamerCore
{
public:
  static constexpr std::size_t MAX_RESULTS_PER_FRAME = 64;
  static constexpr std::size_t MAX_FETCH_RESULTS_PER_FRAME = 128;

  const TileAssetStore<Payload>& assets() const { return assets_; }
  void touch(NodeCoords coords, std::uint64_t frame) { assets_.touch(coords, frame); }

  // ImageryStreamer hides this (non-virtual) to assert its allocator precondition before delegating.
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
  enum class ProcessOutcome : std::uint8_t
  {
    Consumed,
    Deferred,
  };

  TimePoint retryAtFor(TileRetryClass retryClass, TimePoint now) const
  {
    const double cooldown = [retryClass]
    {
      switch (retryClass)
      {
        case TileRetryClass::NotFound:
          return NOT_FOUND_COOLDOWN_SECONDS;
        case TileRetryClass::Auth:
          return AUTH_COOLDOWN_SECONDS;
        case TileRetryClass::RateLimited:
          return RATE_LIMIT_COOLDOWN_SECONDS;
        default:
          return FAILURE_COOLDOWN_SECONDS;
      }
    }();
    return now + static_cast<TimePoint>(frequency * cooldown);
  }

  // Shared pool lifecycle. defaultCacheSubdir: "mapbox_cache" (imagery) or "terrarium_cache" (elevation).
  void initPools(
    std::size_t workerCount,
    TileFetchConfig fetchConfig,
    const char* defaultCacheSubdir,
    TileDecodePoolLimits decodeLimits = {})
  {
    if (fetchConfig.cacheRoot.empty())
    {
      fetchConfig.cacheRoot = contentRoot() / "tiles" / defaultCacheSubdir;
    }
    cacheRoot_ = fetchConfig.cacheRoot;
    decodePool_.init(workerCount, decodeLimits);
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
    for (const auto& [_, path] : decodeLeases_)
    {
      fetchPool_.releaseCacheFile(path);
    }
    decodeLeases_.clear();
    fetchPool_.stop();
    decodePool_.stop();
    deferredResult_.reset();
    assets_.clear(std::forward<F>(onRelease));
  }

  void noteFailure(NodeCoords coords, std::uint64_t generation, TileRetryClass retryClass, TimePoint now)
  {
    // A missing tile is normal for partial datasets (notably terrain coverage). It still gets
    // its source-specific cooldown below, but belongs in the separate not-found counter rather
    // than making the stream look unhealthy.
    if (retryClass != TileRetryClass::NotFound)
    {
      ++failures_;
    }
    assets_.markFailed(coords, generation, retryAtFor(retryClass, now));
  }

  void drainFetchStage(TimePoint now)
  {
    drainFetched(
      now,
      [this, now](TileFetchResult&& fetched)
      {
        if (!fetched.ok())
        {
          noteFailure(fetched.coords, fetched.generation, retryClassFor(fetched.error), now);
          return;
        }
        if (!decodePool_.trySubmit({.coords = fetched.coords, .generation = fetched.generation, .path = fetched.path}))
        {
          if (fetched.cacheLease)
          {
            fetchPool_.releaseCacheFile(fetched.path);
          }
          assets_.cancelRequest(fetched.coords, fetched.generation);
          ++queueDrops_;
          return;
        }
        if (fetched.cacheLease)
        {
          decodeLeases_.insert_or_assign(fetched.coords, std::move(fetched.path));
        }
      });
  }

  template <typename F>
  void drainFetched(TimePoint now, F&& consume)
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
        if (fetched->cacheLease)
        {
          fetchPool_.releaseCacheFile(fetched->path);
        }
        ++staleResults_;
        continue;
      }
      consume(std::move(*fetched));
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
      noteFailure(result.coords, result.generation, TileRetryClass::Transient, now);
      return true;
    }
    return false;
  }

  template <typename Process>
  void drainDecodeStage(
    std::uint64_t frame, TimePoint now, std::optional<std::size_t> maxBytesPerFrame, Process&& process)
  {
    std::size_t processedBytes = 0;
    auto consume = [&](TileLoadResult&& result)
    {
      if (const auto lease = decodeLeases_.find(result.coords); lease != decodeLeases_.end())
      {
        fetchPool_.releaseCacheFile(lease->second);
        decodeLeases_.erase(lease);
      }
      const bool countsTowardBudget = result.ok();
      const std::size_t bytes = countsTowardBudget ? result.rgba.size() : 0;
      if (maxBytesPerFrame.has_value() && bytes > *maxBytesPerFrame - processedBytes)
      {
        deferredResult_ = std::move(result);
        return false;
      }
      if (process(result, frame, now) == ProcessOutcome::Deferred)
      {
        deferredResult_ = std::move(result);
        return false;
      }
      processedBytes += bytes;
      return true;
    };

    if (deferredResult_.has_value())
    {
      TileLoadResult result = std::move(*deferredResult_);
      deferredResult_.reset();
      if (!consume(std::move(result)))
      {
        return;
      }
    }

    for (std::size_t resultCount = 0; resultCount < MAX_RESULTS_PER_FRAME; ++resultCount)
    {
      auto result = decodePool_.tryPopResult();
      if (!result.has_value() || !consume(std::move(*result)))
      {
        break;
      }
    }
  }

  TileStreamStats commonStats() const
  {
    TileStreamStats stats;
    stats.submitted = submitted_;
    stats.loaded = loaded_;
    stats.failures = failures_;
    stats.queueDrops = queueDrops_;
    stats.staleResults = staleResults_;
    stats.outstanding = assets_.inFlightCount();
    stats.resident = assets_.residentCount();
    stats.residentBytes = assets_.residentBytes();
    const TileFetchPoolStats fetch = fetchPool_.stats();
    stats.networkRequests = fetch.networkRequests;
    stats.networkBytes = fetch.networkBytes;
    stats.cacheWrites = fetch.cacheWrites;
    stats.cacheHits = fetch.cacheHits;
    stats.notFound = fetch.notFound;
    stats.cacheBytes = fetch.cacheBytes;
    return stats;
  }

  TileDecodePool decodePool_;
  TileFetchPool fetchPool_;
  TileAssetStore<Payload> assets_;
  std::optional<TileLoadResult> deferredResult_;
  std::unordered_map<NodeCoords, std::filesystem::path, NodeCoordsHasher> decodeLeases_;
  std::filesystem::path cacheRoot_;

  std::uint64_t submitted_ = 0;
  std::uint64_t loaded_ = 0;
  std::uint64_t failures_ = 0;
  std::uint64_t queueDrops_ = 0;
  std::uint64_t staleResults_ = 0;
};

} // namespace atl
