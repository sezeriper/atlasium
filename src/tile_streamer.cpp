#include "tile_streamer.hpp"

#include "time.hpp"
#include "utils.hpp"

#include <cassert>
#include <cstring>
#include <utility>

namespace atl
{

void TileStreamer::init(gpu::Allocator* allocator, std::size_t workerCount, TileFetchConfig fetchConfig)
{
  assert(allocator != nullptr);
  assert(allocator_ == nullptr);
  allocator_ = allocator;
  if (fetchConfig.cacheRoot.empty())
  {
    fetchConfig.cacheRoot = contentRoot() / "tiles" / "mapbox_cache";
  }
  decodePool_.init(workerCount);
  fetchPool_.init(std::move(fetchConfig));
}

void TileStreamer::start()
{
  assert(allocator_ != nullptr);
  decodePool_.start();
  fetchPool_.start();
}

void TileStreamer::stop()
{
  assert(allocator_ != nullptr);
  fetchPool_.stop();
  decodePool_.stop();
  deferredResult_.reset();
  assets_.clear([this](gpu::TextureHandle texture) { releaseTexture(texture); });
}

void TileStreamer::drainResults(std::uint64_t frame, TimePoint now)
{
  assert(allocator_ != nullptr);
  drainFetchResults(now);
  drainDecodeResults(frame, now);
}

void TileStreamer::drainFetchResults(TimePoint now)
{
  // Fetch stage: pull fetch results, forward them to the decode pool.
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

void TileStreamer::drainDecodeResults(std::uint64_t frame, TimePoint now)
{
  std::size_t uploadBytes = 0;
  if (deferredResult_.has_value())
  {
    const std::size_t bytes = deferredResult_->rgba.size();
    if (bytes > MAX_UPLOAD_BYTES_PER_FRAME)
    {
      return;
    }

    TileLoadResult result = std::move(*deferredResult_);
    deferredResult_.reset();
    if (processResult(std::move(result), frame, now) == ProcessOutcome::Deferred)
    {
      return;
    }
    uploadBytes += bytes;
  }

  for (std::size_t resultCount = 0; resultCount < MAX_RESULTS_PER_FRAME; ++resultCount)
  {
    auto result = decodePool_.tryPopResult();
    if (!result.has_value())
    {
      break;
    }

    const std::size_t bytes = result->rgba.size();
    if (result->ok() && bytes > MAX_UPLOAD_BYTES_PER_FRAME - uploadBytes)
    {
      deferredResult_ = std::move(*result);
      break;
    }

    if (processResult(std::move(*result), frame, now) == ProcessOutcome::Deferred)
    {
      break;
    }
    uploadBytes += bytes;
  }
}

void TileStreamer::submit(std::span<const TileRequest> requests, TimePoint now)
{
  assert(allocator_ != nullptr);
  StreamerCore<gpu::TextureHandle>::submit(requests, now);
}

TileStreamerStats TileStreamer::stats() const
{
  assert(allocator_ != nullptr);
  TileStreamerStats stats{
    .submitted = submitted_,
    .loaded = loaded_,
    .failures = failures_,
    .queueDrops = queueDrops_,
    .staleResults = staleResults_,
    .uploadFailures = uploadFailures_,
    .outstanding = assets_.inFlightCount(),
    .resident = assets_.residentCount(),
    .textureBytes = assets_.residentBytes(),
  };
  fillFetchStats(stats);
  return stats;
}

TileStreamer::ProcessOutcome TileStreamer::processResult(TileLoadResult&& result, std::uint64_t frame, TimePoint now)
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
        MAX_RESIDENT_TEXTURE_BYTES,
        TILE_RGBA_BYTES,
        protectedSinceFrame,
        [this](gpu::TextureHandle texture) { releaseTexture(texture); }))
  {
    deferredResult_ = std::move(result);
    return ProcessOutcome::Deferred;
  }

  gpu::TextureHandle texture = allocator_->createTexture(TILE_PIXEL_WIDTH, TILE_PIXEL_HEIGHT);
  if (texture.texture == nullptr)
  {
    noteUploadFailure(result.coords, result.generation, now);
    return ProcessOutcome::Consumed;
  }

  std::span<std::byte> destination = allocator_->allocateTexture(texture);
  if (destination.size() != TILE_RGBA_BYTES)
  {
    releaseTexture(texture);
    noteUploadFailure(result.coords, result.generation, now);
    return ProcessOutcome::Consumed;
  }

  std::memcpy(destination.data(), result.rgba.data(), TILE_RGBA_BYTES);
  assets_.makeResident(result.coords, result.generation, texture, frame);
  ++loaded_;
  return ProcessOutcome::Consumed;
}

void TileStreamer::noteUploadFailure(NodeCoords coords, std::uint64_t generation, TimePoint now)
{
  assets_.markFailed(coords, generation, retryAtFor(TileFetchError::Network, now));
  ++failures_;
  ++uploadFailures_;
}

void TileStreamer::releaseTexture(gpu::TextureHandle texture)
{
  assert(texture.texture != nullptr);
  allocator_->releaseTexture(texture.texture);
}

} // namespace atl
