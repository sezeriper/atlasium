#pragma once

#include "tile_asset_store.hpp"
#include "tile_decode_pool.hpp"
#include "tile_streaming_types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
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
  std::size_t decodedQueueBytes = 0;
};

class TileStreamer
{
public:
  static constexpr std::size_t MAX_RESIDENT_TEXTURE_BYTES = 256 * 1024 * 1024;
  static constexpr std::size_t MAX_UPLOAD_BYTES_PER_FRAME = 8 * TILE_RGBA_BYTES;
  static constexpr std::size_t MAX_RESULTS_PER_FRAME = 64;

  void init(gpu::Allocator* allocator, std::filesystem::path tileRoot, std::size_t workerCount);
  void start();
  void stop();

  const TileAssetStore& assets() const { return assets_; }
  const gpu::TextureHandle* texture(NodeCoords coords) const { return assets_.texture(coords); }
  void touch(NodeCoords coords, std::uint64_t frame) { assets_.touch(coords, frame); }
  void drainResults(std::uint64_t frame, TimePoint now);
  void submit(std::span<const TileRequest> requests, std::uint64_t frame, TimePoint now);
  TileStreamerStats stats() const;

private:
  bool processResult(TileLoadResult&& result, std::uint64_t frame, TimePoint now);
  void releaseTexture(gpu::TextureHandle texture);
  TimePoint retryAt(TimePoint now) const;

  gpu::Allocator* allocator_ = nullptr;
  std::optional<TileDecodePool> decodePool_;
  TileAssetStore assets_;
  std::optional<TileLoadResult> deferredResult_;

  std::uint64_t submitted_ = 0;
  std::uint64_t loaded_ = 0;
  std::uint64_t failures_ = 0;
  std::uint64_t queueDrops_ = 0;
  std::uint64_t staleResults_ = 0;
  std::uint64_t uploadFailures_ = 0;
};

} // namespace atl
