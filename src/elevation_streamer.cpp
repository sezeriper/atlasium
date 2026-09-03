#include "elevation_streamer.hpp"

#include "time.hpp"

#include <algorithm>
#include <utility>

namespace atl
{

void ElevationStreamer::init(std::size_t workerCount, TileFetchConfig fetchConfig)
{
  initPools(workerCount, std::move(fetchConfig), "terrarium_cache");
}

void ElevationStreamer::start() { startPools(); }

void ElevationStreamer::stop()
{
  stopPools([](const HeightfieldTile&) { });
}

void ElevationStreamer::drainResults(std::uint64_t frame, TimePoint now)
{
  drainFetchResults(frame, now);
  drainDecodeResults(frame, now);
}

void ElevationStreamer::drainFetchResults(std::uint64_t frame, TimePoint now)
{
  StreamerCore<HeightfieldTile>::drainFetchStage(
    frame,
    now,
    [this, now](TileFetchResult&& fetched, std::uint64_t)
    {
      // A terrarium 404 is a coverage gap ("no tile at this zoom"), not necessarily ocean. Treat it
      // as a retryable miss rather than a permanent sea-level source: the mesh resolves the deepest
      // real ancestor instead of baking 0 m, and the tile stays requestable after a cooldown.
      noteFetchFailure(fetched.coords, fetched.generation, fetched.error, now);
    });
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
  ElevationStreamerStats stats{.residentBytes = assets_.residentBytes()};
  fillCommonStats(stats);
  return stats;
}

ElevationStreamer::ProcessOutcome ElevationStreamer::processResult(
  TileLoadResult&& result, std::uint64_t frame, TimePoint now)
{
  if (consumeStaleOrFailedResult(result, now))
  {
    return ProcessOutcome::Consumed;
  }

  const HeightfieldTile field = buildHeightfield(result.rgba);
  // Tilezen serves coverage gaps as an HTTP 200 all-zero PNG (RGB 0,0,0 → decode −32768 → clamped
  // 0), not as a 404. Such a tile carries no real terrain: treat it exactly like a NotFound fetch
  // so the mesh resolves the deepest real ancestor instead of baking a sea-level leaf that sinks
  // below real-height neighbors. Stays retryable after the NotFound cooldown.
  if (*std::max_element(field.heights.begin(), field.heights.end()) <= 0.0f)
  {
    noteFetchFailure(result.coords, result.generation, TileFetchError::NotFound, now);
    return ProcessOutcome::Consumed;
  }

  const std::uint64_t protectedSinceFrame = frame > 0 ? frame - 1 : 0;
  if (!assets_.evictToFit(
        MAX_RESIDENT_HEIGHTFIELD_BYTES, HEIGHTFIELD_BYTES, protectedSinceFrame, [](const HeightfieldTile&) { }))
  {
    deferredResult_ = std::move(result);
    return ProcessOutcome::Deferred;
  }

  assets_.makeResident(result.coords, result.generation, std::move(field), frame);
  ++loaded_;
  return ProcessOutcome::Consumed;
}

} // namespace atl
