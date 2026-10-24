#include "imagery_streamer.hpp"

#include "time.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <utility>

namespace atl
{

void ImageryStreamer::init(gpu::Allocator* allocator, std::size_t workerCount, TileFetchConfig fetchConfig)
{
  assert(allocator != nullptr);
  assert(allocator_ == nullptr);
  allocator_ = allocator;
  const std::size_t resultCount = std::max<std::size_t>(1, decodeResultBudgetBytes_ / TILE_RGBA_BYTES);
  initPools(
    workerCount,
    std::move(fetchConfig),
    "mapbox_cache",
    {.maxQueuedRequests = resultCount * 4, .maxQueuedResults = resultCount});
}

void ImageryStreamer::start()
{
  assert(allocator_ != nullptr);
  startPools();
}

void ImageryStreamer::stop()
{
  assert(allocator_ != nullptr);
  for (const auto& [_, ready] : readyOnDisk_)
  {
    fetchPool_.releaseCacheFile(ready.path);
  }
  for (const auto& [_, path] : decodeLeases_)
  {
    fetchPool_.releaseCacheFile(path);
  }
  stopPools([this](gpu::TextureHandle texture) { releaseTexture(texture); });
  readyOnDisk_.clear();
  reservations_.clear();
  decodeLeases_.clear();
  reservedBytes_ = 0;
}

std::size_t ImageryStreamer::sourceCapacity() const
{
  const std::size_t capacity = residentBudgetBytes_ / TILE_RGBA_MIP_BYTES;
  const std::size_t transitionSlots =
    std::max<std::size_t>(2 * (MAX_UPLOAD_BYTES_PER_FRAME / TILE_RGBA_BYTES), capacity / 16);
  return capacity > transitionSlots ? capacity - transitionSlots : 1;
}

void ImageryStreamer::trimInactive(std::uint64_t protectedSinceFrame)
{
  static_cast<void>(assets_.evictToFit(
    residentBudgetBytes_,
    0,
    protectedSinceFrame,
    [this](gpu::TextureHandle texture)
    {
      releaseTexture(texture);
      ++evictions_;
    }));
}

void ImageryStreamer::drainResults(std::uint64_t frame, TimePoint now)
{
  assert(allocator_ != nullptr);
  drainFetched(
    now,
    [this, frame, current = now](TileFetchResult&& fetched)
    {
      if (!fetched.ok())
      {
        noteFailure(fetched.coords, fetched.generation, retryClassFor(fetched.error), current);
        return;
      }
      if (!fetched.cacheLease && !fetchPool_.leaseCacheFile(fetched.path))
      {
        noteFailure(fetched.coords, fetched.generation, TileRetryClass::Transient, current);
        return;
      }
      if (!startDecode(fetched.coords, fetched.generation, fetched.path, frame))
      {
        assets_.makeReadyOnDisk(fetched.coords, fetched.generation);
        readyOnDisk_.insert_or_assign(fetched.coords, ReadyDiskTile{std::move(fetched.path), fetched.generation});
      }
      else
      {
        decodeLeases_.insert_or_assign(fetched.coords, std::move(fetched.path));
      }
    });
  drainReadyOnDisk(frame);
  drainDecodeStage(
    frame,
    now,
    MAX_UPLOAD_BYTES_PER_FRAME,
    [this](TileLoadResult& result, std::uint64_t resultFrame, TimePoint resultNow)
    { return processResult(result, resultFrame, resultNow); });
}

void ImageryStreamer::submit(std::span<const TileRequest> requests, TimePoint now)
{
  assert(allocator_ != nullptr);
  StreamerCore<gpu::TextureHandle>::submit(requests, now);
}

TileStreamStats ImageryStreamer::stats() const
{
  assert(allocator_ != nullptr);
  TileStreamStats stats = commonStats();
  stats.uploadFailures = uploadFailures_;
  stats.budgetBytes = residentBudgetBytes_;
  stats.reservedBytes = reservedBytes_;
  stats.readyOnDisk = readyOnDisk_.size();
  stats.evictions = evictions_;
  stats.capacityWaits = capacityWaits_;
  stats.stagingBytes = allocator_->stagingBytes();
  stats.stagingHighWaterBytes = allocator_->stagingHighWaterBytes();
  stats.stagingBudgetBytes = allocator_->stagingBudget();
  return stats;
}

bool ImageryStreamer::startDecode(
  NodeCoords coords, std::uint64_t generation, const std::filesystem::path& path, std::uint64_t frame)
{
  if (!reserveTexture(coords, generation, frame))
  {
    return false;
  }
  if (decodePool_.trySubmit({.coords = coords, .generation = generation, .path = path}))
  {
    return true;
  }

  releaseReservation(coords, generation);
  ++queueDrops_;
  return false;
}

bool ImageryStreamer::reserveTexture(NodeCoords coords, std::uint64_t generation, std::uint64_t frame)
{
  if (
    residentBudgetBytes_ < reservedBytes_ || TILE_RGBA_MIP_BYTES > residentBudgetBytes_ - reservedBytes_ ||
    !assets_.evictToFit(
      residentBudgetBytes_ - reservedBytes_,
      TILE_RGBA_MIP_BYTES,
      frame > 0 ? frame - 1 : 0,
      [this](gpu::TextureHandle texture)
      {
        releaseTexture(texture);
        ++evictions_;
      }))
  {
    ++capacityWaits_;
    return false;
  }

  reservations_.insert_or_assign(coords, generation);
  reservedBytes_ += TILE_RGBA_MIP_BYTES;
  return true;
}

void ImageryStreamer::releaseReservation(NodeCoords coords, std::uint64_t generation)
{
  const auto it = reservations_.find(coords);
  if (it == reservations_.end() || it->second != generation)
  {
    return;
  }
  assert(reservedBytes_ >= TILE_RGBA_MIP_BYTES);
  reservedBytes_ -= TILE_RGBA_MIP_BYTES;
  reservations_.erase(it);
}

void ImageryStreamer::drainReadyOnDisk(std::uint64_t frame)
{
  for (auto it = readyOnDisk_.begin(); it != readyOnDisk_.end();)
  {
    const NodeCoords coords = it->first;
    const ReadyDiskTile ready = it->second;
    const std::optional<std::uint64_t> generation = assets_.beginReadyDecode(coords);
    if (!generation.has_value())
    {
      it = readyOnDisk_.erase(it);
      continue;
    }
    if (!startDecode(coords, *generation, ready.path, frame))
    {
      assets_.makeReadyOnDisk(coords, *generation);
      ++it;
      break;
    }
    decodeLeases_.insert_or_assign(coords, ready.path);
    it = readyOnDisk_.erase(it);
  }
}

ImageryStreamer::ProcessOutcome ImageryStreamer::processResult(
  TileLoadResult& result, std::uint64_t frame, TimePoint now)
{
  if (const auto lease = decodeLeases_.find(result.coords); lease != decodeLeases_.end())
  {
    fetchPool_.releaseCacheFile(lease->second);
    decodeLeases_.erase(lease);
  }
  releaseReservation(result.coords, result.generation);
  if (consumeStaleOrFailedResult(result, now))
  {
    return ProcessOutcome::Consumed;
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

void ImageryStreamer::noteUploadFailure(NodeCoords coords, std::uint64_t generation, TimePoint now)
{
  noteFailure(coords, generation, TileRetryClass::Transient, now);
  ++uploadFailures_;
}

void ImageryStreamer::releaseTexture(gpu::TextureHandle texture)
{
  assert(texture.texture != nullptr);
  allocator_->releaseTexture(texture.texture);
}

} // namespace atl
