#include "elevation_streamer.hpp"

#include "time.hpp"
#include "utils.hpp"

#include <utility>

namespace atl
{

void ElevationStreamer::init(std::size_t workerCount, TileFetchConfig fetchConfig)
{
  if (fetchConfig.cacheRoot.empty())
  {
    fetchConfig.cacheRoot = contentRoot() / "tiles" / "terrarium_cache";
  }
  decodePool_.init(workerCount);
  fetchPool_.init(std::move(fetchConfig));
}

void ElevationStreamer::start()
{
  decodePool_.start();
  fetchPool_.start();
}

void ElevationStreamer::stop()
{
  fetchPool_.stop();
  decodePool_.stop();
  deferredResult_.reset();
  assets_.clear([](const HeightfieldTile&) {});
}

void ElevationStreamer::drainResults(std::uint64_t frame, TimePoint now)
{
  drainFetchResults(frame, now);
  drainDecodeResults(frame, now);
}

void ElevationStreamer::drainFetchResults(std::uint64_t frame, TimePoint now)
{
  // Fetch stage: pull fetch results, forward PNGs to the decode pool; 404 is data (sea level).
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
        // No data (ocean or missing) is sea level: resident immediately, never a retry cooldown.
        const std::uint64_t protectedSinceFrame = frame > 0 ? frame - 1 : 0;
        if (assets_.evictToFit(
              MAX_RESIDENT_HEIGHTFIELD_BYTES,
              HEIGHTFIELD_BYTES,
              protectedSinceFrame,
              [](const HeightfieldTile&) {}))
        {
          assets_.makeResident(fetched->coords, fetched->generation, makeZeroHeightfield(), frame);
          ++zeroFilled_;
        }
        else
        {
          assets_.markFailed(fetched->coords, fetched->generation, retryAtFor(fetched->error, now));
          ++failures_;
        }
        continue;
      }
      ++failures_;
      assets_.markFailed(fetched->coords, fetched->generation, retryAtFor(fetched->error, now));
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

void ElevationStreamer::drainDecodeResults(std::uint64_t frame, TimePoint now)
{
  if (deferredResult_.has_value())
  {
    TileLoadResult result = std::move(*deferredResult_);
    deferredResult_.reset();
    if (processResult(std::move(result), frame, now) == ProcessOutcome::Deferred)
    {
      return;
    }
  }

  for (std::size_t resultCount = 0; resultCount < MAX_RESULTS_PER_FRAME; ++resultCount)
  {
    auto result = decodePool_.tryPopResult();
    if (!result.has_value())
    {
      break;
    }
    if (processResult(std::move(*result), frame, now) == ProcessOutcome::Deferred)
    {
      break;
    }
  }
}

ElevationStreamerStats ElevationStreamer::stats() const
{
  ElevationStreamerStats stats{
    .submitted = submitted_,
    .loaded = loaded_,
    .failures = failures_,
    .queueDrops = queueDrops_,
    .staleResults = staleResults_,
    .zeroFilled = zeroFilled_,
    .outstanding = assets_.inFlightCount(),
    .resident = assets_.residentCount(),
    .residentBytes = assets_.residentBytes(),
  };
  fillFetchStats(stats);
  return stats;
}

ElevationStreamer::ProcessOutcome ElevationStreamer::processResult(
  TileLoadResult&& result, std::uint64_t frame, TimePoint now)
{
  if (!assets_.acceptsResult(result.coords, result.generation))
  {
    ++staleResults_;
    return ProcessOutcome::Consumed;
  }

  if (!result.ok())
  {
    assets_.markFailed(result.coords, result.generation, retryAtFor(TileFetchError::Network, now));
    ++failures_;
    return ProcessOutcome::Consumed;
  }

  const std::uint64_t protectedSinceFrame = frame > 0 ? frame - 1 : 0;
  if (!assets_.evictToFit(
        MAX_RESIDENT_HEIGHTFIELD_BYTES,
        HEIGHTFIELD_BYTES,
        protectedSinceFrame,
        [](const HeightfieldTile&) {}))
  {
    deferredResult_ = std::move(result);
    return ProcessOutcome::Deferred;
  }

  assets_.makeResident(result.coords, result.generation, buildHeightfield(result.rgba), frame);
  ++loaded_;
  return ProcessOutcome::Consumed;
}

} // namespace atl
