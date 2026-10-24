#pragma once

#include "streamer_core.hpp"
#include "tile_asset_store.hpp"
#include "tile_fetch_pool.hpp"
#include "tile_streaming_types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <unordered_map>

namespace atl
{

class ImageryStreamer: public StreamerCore<gpu::TextureHandle>
{
public:
  static constexpr std::size_t MAX_RESIDENT_TEXTURE_BYTES = 1024 * 1024 * 1024;
  static constexpr std::size_t MAX_UPLOAD_BYTES_PER_FRAME = 8 * TILE_RGBA_BYTES;
  // Eviction protects sources used in the current and previous frame. Reserve both upload
  // batches so a refinement result can replace its coarser source without filling every slot
  // with protected textures. The LOD selector coarsens only source targets beyond this count.
  static constexpr std::size_t MAX_SOURCE_TILES =
    MAX_RESIDENT_TEXTURE_BYTES / TILE_RGBA_MIP_BYTES - 2 * (MAX_UPLOAD_BYTES_PER_FRAME / TILE_RGBA_BYTES);

  void init(gpu::Allocator* allocator, std::size_t workerCount, TileFetchConfig fetchConfig);
  void start();
  void stop();

  void setMemoryBudget(std::size_t bytes) { residentBudgetBytes_ = bytes; }
  void setDecodeResultBudget(std::size_t bytes) { decodeResultBudgetBytes_ = bytes; }
  void trimInactive(std::uint64_t protectedSinceFrame);
  std::size_t sourceCapacity() const;

  const gpu::TextureHandle* texture(NodeCoords coords) const { return assets_.payload(coords); }
  bool isResident(NodeCoords coords) const { return assets_.state(coords) == TileAssetState::Resident; }
  bool canRequest(NodeCoords coords, TimePoint now) const
  {
    return !readyOnDisk_.contains(coords) && assets_.canRequest(coords, now);
  }
  void drainResults(std::uint64_t frame, TimePoint now);
  void submit(std::span<const TileRequest> requests, TimePoint now);
  TileStreamStats stats() const;

private:
  struct ReadyDiskTile
  {
    std::filesystem::path path;
    std::uint64_t generation = 0;
  };

  bool startDecode(NodeCoords coords, std::uint64_t generation, const std::filesystem::path& path, std::uint64_t frame);
  bool reserveTexture(NodeCoords coords, std::uint64_t generation, std::uint64_t frame);
  void releaseReservation(NodeCoords coords, std::uint64_t generation);
  void drainReadyOnDisk(std::uint64_t frame);
  ProcessOutcome processResult(TileLoadResult& result, std::uint64_t frame, TimePoint now);
  void noteUploadFailure(NodeCoords coords, std::uint64_t generation, TimePoint now);
  void releaseTexture(gpu::TextureHandle texture);

  gpu::Allocator* allocator_ = nullptr;
  std::size_t residentBudgetBytes_ = MAX_RESIDENT_TEXTURE_BYTES;
  std::size_t decodeResultBudgetBytes_ = 64 * 1024 * 1024;
  std::size_t reservedBytes_ = 0;
  std::unordered_map<NodeCoords, ReadyDiskTile, NodeCoordsHasher> readyOnDisk_;
  std::unordered_map<NodeCoords, std::uint64_t, NodeCoordsHasher> reservations_;
  std::unordered_map<NodeCoords, std::filesystem::path, NodeCoordsHasher> decodeLeases_;
  std::uint64_t uploadFailures_ = 0;
  std::uint64_t evictions_ = 0;
  std::uint64_t capacityWaits_ = 0;
};

} // namespace atl
