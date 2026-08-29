#include "tile_streamer.hpp"

#include "time.hpp"

#include <cassert>
#include <cstring>
#include <utility>

namespace atl
{

namespace
{

constexpr double FAILURE_COOLDOWN_SECONDS = 3.0;

} // namespace

void TileStreamer::init(gpu::Allocator* allocator, std::filesystem::path tileRoot, std::size_t workerCount)
{
  assert(allocator != nullptr);
  assert(!decodePool_.has_value());
  allocator_ = allocator;
  decodePool_.emplace(std::move(tileRoot), workerCount);
}

void TileStreamer::start()
{
  if (decodePool_.has_value())
  {
    decodePool_->start();
  }
}

void TileStreamer::stop()
{
  if (decodePool_.has_value())
  {
    decodePool_->stop();
  }
  deferredResult_.reset();
  assets_.clear([this](gpu::TextureHandle texture) { releaseTexture(texture); });
}

void TileStreamer::drainResults(std::uint64_t frame, TimePoint now)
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
    if (!processResult(std::move(result), frame, now))
    {
      return;
    }
    uploadBytes += bytes;
  }

  if (!decodePool_.has_value())
  {
    return;
  }

  for (std::size_t resultCount = 0; resultCount < MAX_RESULTS_PER_FRAME; ++resultCount)
  {
    auto result = decodePool_->tryPopResult();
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

    if (!processResult(std::move(*result), frame, now))
    {
      break;
    }
    uploadBytes += bytes;
  }
}

void TileStreamer::submit(std::span<const TileRequest> requests, std::uint64_t frame, TimePoint now)
{
  static_cast<void>(frame);
  if (!decodePool_.has_value())
  {
    return;
  }

  for (const TileRequest& request : requests)
  {
    const std::optional<std::uint64_t> generation = assets_.beginRequest(request.coords, now);
    if (!generation.has_value())
    {
      continue;
    }

    if (!decodePool_->trySubmit({.coords = request.coords, .generation = *generation}))
    {
      assets_.cancelRequest(request.coords, *generation);
      ++queueDrops_;
      continue;
    }
    ++submitted_;
  }
}

TileStreamerStats TileStreamer::stats() const
{
  return {
    .submitted = submitted_,
    .loaded = loaded_,
    .failures = failures_,
    .queueDrops = queueDrops_,
    .staleResults = staleResults_,
    .uploadFailures = uploadFailures_,
    .outstanding = assets_.inFlightCount(),
    .resident = assets_.residentCount(),
    .textureBytes = assets_.residentBytes(),
    .decodedQueueBytes = decodePool_.has_value() ? decodePool_->queuedResultBytes() : 0,
  };
}

bool TileStreamer::processResult(TileLoadResult&& result, std::uint64_t frame, TimePoint now)
{
  if (!assets_.acceptsResult(result.coords, result.generation))
  {
    ++staleResults_;
    return true;
  }

  if (!result.ok())
  {
    assets_.markFailed(result.coords, result.generation, retryAt(now));
    ++failures_;
    return true;
  }

  const std::uint64_t protectedSinceFrame = frame > 0 ? frame - 1 : 0;
  if (!assets_.evictToFit(
        MAX_RESIDENT_TEXTURE_BYTES,
        TILE_RGBA_BYTES,
        protectedSinceFrame,
        [this](gpu::TextureHandle texture) { releaseTexture(texture); }))
  {
    deferredResult_ = std::move(result);
    return false;
  }

  gpu::TextureHandle texture = allocator_->createTexture(TILE_PIXEL_WIDTH, TILE_PIXEL_HEIGHT);
  if (texture.texture == nullptr)
  {
    assets_.markFailed(result.coords, result.generation, retryAt(now));
    ++failures_;
    ++uploadFailures_;
    return true;
  }

  std::span<std::byte> destination = allocator_->allocateTexture(texture);
  if (destination.size() != TILE_RGBA_BYTES)
  {
    releaseTexture(texture);
    assets_.markFailed(result.coords, result.generation, retryAt(now));
    ++failures_;
    ++uploadFailures_;
    return true;
  }

  std::memcpy(destination.data(), result.rgba.data(), TILE_RGBA_BYTES);
  assets_.makeResident(result.coords, result.generation, texture, frame);
  ++loaded_;
  return true;
}

void TileStreamer::releaseTexture(gpu::TextureHandle texture)
{
  if (allocator_ != nullptr && texture.texture != nullptr)
  {
    allocator_->releaseTexture(texture.texture);
  }
}

TimePoint TileStreamer::retryAt(TimePoint now) const
{
  return now + static_cast<TimePoint>(frequency * FAILURE_COOLDOWN_SECONDS);
}

} // namespace atl
