#pragma once

#include "streamer_core.hpp"
#include "tile_asset_store.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_streaming_types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace atl
{

struct TileStreamerStats
{
  std::uint64_t submitted = 0;
  std::uint64_t loaded = 0;
  std::uint64_t failures = 0;
  std::uint64_t queueDrops = 0;
  std::uint64_t staleResults = 0;
  std::uint64_t uploadFailures = 0;
  std::size_t outstanding = 0;
  std::size_t resident = 0;
  std::size_t textureBytes = 0;
  std::uint64_t networkRequests = 0;
  std::uint64_t networkBytes = 0;
  std::uint64_t cacheWrites = 0;
  std::uint64_t cacheHits = 0;
  std::uint64_t notFound = 0;
  std::size_t cacheBytes = 0; // on-disk cache size estimate
};

class TileStreamer: public StreamerCore<gpu::TextureHandle>
{
public:
  static constexpr std::size_t MAX_RESIDENT_TEXTURE_BYTES = 1024 * 1024 * 1024;
  static constexpr std::size_t MAX_UPLOAD_BYTES_PER_FRAME = 8 * TILE_RGBA_BYTES;
  // Eviction protects sources used in the current and previous frame. Reserve both upload
  // batches so a refinement result can replace its coarser source without filling every slot
  // with protected textures. The LOD selector coarsens only source targets beyond this count.
  static constexpr std::size_t MAX_SOURCE_TILES =
    MAX_RESIDENT_TEXTURE_BYTES / TILE_RGBA_BYTES - 2 * (MAX_UPLOAD_BYTES_PER_FRAME / TILE_RGBA_BYTES);

  void init(gpu::Allocator* allocator, std::size_t workerCount, TileFetchConfig fetchConfig);
  void start();
  void stop();

  const gpu::TextureHandle* texture(NodeCoords coords) const { return assets_.payload(coords); }
  void drainResults(std::uint64_t frame, TimePoint now);
  void submit(std::span<const TileRequest> requests, TimePoint now);
  TileStreamerStats stats() const;

private:
  enum class ProcessOutcome : std::uint8_t
  {
    Consumed, // result fully handled (uploaded, failed, or stale)
    Deferred, // eviction could not free the byte budget; result moved back into deferredResult_
  };

  void drainDecodeResults(std::uint64_t frame, TimePoint now);
  ProcessOutcome processResult(TileLoadResult&& result, std::uint64_t frame, TimePoint now);
  void noteUploadFailure(NodeCoords coords, std::uint64_t generation, TimePoint now);
  void releaseTexture(gpu::TextureHandle texture);

  gpu::Allocator* allocator_ = nullptr;
  std::uint64_t uploadFailures_ = 0;
};

} // namespace atl
