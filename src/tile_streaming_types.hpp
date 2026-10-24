#pragma once

#include "quadtree.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace atl
{

inline constexpr std::uint32_t TILE_PIXEL_WIDTH = 256;
inline constexpr std::uint32_t TILE_PIXEL_HEIGHT = 256;
inline constexpr std::size_t TILE_RGBA_BYTES = static_cast<std::size_t>(TILE_PIXEL_WIDTH) * TILE_PIXEL_HEIGHT * 4;
// 256² RGBA8 plus the 128² through 1² mip levels. GPU residency must account for all levels,
// not just the level-zero bytes copied through staging.
inline constexpr std::size_t TILE_RGBA_MIP_BYTES = 349'524;
inline constexpr std::size_t MAX_COMPRESSED_TILE_BYTES = 4 * 1024 * 1024;

enum class TileRequestClass : std::uint8_t
{
  Fallback,
  Refinement,
};

struct TileRequest
{
  NodeCoords coords;
  TileRequestClass requestClass;
  double distanceSq;
};

struct ResolvedTileSource
{
  NodeCoords target;
  NodeCoords source;
};

struct TilePlan
{
  // Sorted by TileKey(target): a deterministic flat target-to-source map that stays cache
  // friendly under the large visible partitions produced by fine SSE settings.
  std::vector<ResolvedTileSource> resolvedSources;
  std::vector<TileRequest> requests;

  std::optional<NodeCoords> sourceFor(NodeCoords target) const
  {
    const TileKey key = tileKey(target);
    const auto found = std::lower_bound(
      resolvedSources.begin(), resolvedSources.end(), key,
      [](const ResolvedTileSource& entry, TileKey needle) { return tileKey(entry.target) < needle; });
    if (found == resolvedSources.end() || found->target != target)
    {
      return std::nullopt;
    }
    return found->source;
  }
};

enum class TileRetryClass : std::uint8_t
{
  Transient,
  NotFound,
  Auth,
  RateLimited,
};

struct TileStreamStats
{
  std::uint64_t submitted = 0;
  std::uint64_t loaded = 0;
  std::uint64_t failures = 0;
  std::uint64_t queueDrops = 0;
  std::uint64_t staleResults = 0;
  std::uint64_t uploadFailures = 0;
  std::size_t outstanding = 0;
  std::size_t resident = 0;
  std::size_t residentBytes = 0;
  std::uint64_t networkRequests = 0;
  std::uint64_t networkBytes = 0;
  std::uint64_t cacheWrites = 0;
  std::uint64_t cacheHits = 0;
  std::uint64_t notFound = 0;
  std::size_t cacheBytes = 0;
  bool cacheIndexComplete = false;
  std::size_t budgetBytes = 0;
  std::size_t reservedBytes = 0;
  std::size_t readyOnDisk = 0;
  std::size_t transientDecodeBytes = 0;
  std::size_t queuedRebuilds = 0;
  std::uint64_t redecodes = 0;
  std::uint64_t obsoleteWork = 0;
  std::uint64_t evictions = 0;
  std::uint64_t capacityWaits = 0;
  std::size_t stagingBytes = 0;
  std::size_t stagingHighWaterBytes = 0;
  std::size_t stagingBudgetBytes = 0;
};

enum class TileAssetState : std::uint8_t
{
  Missing,
  InFlight,
  CoolingDown,
  ReadyOnDisk,
  Resident,
};

// A disk-backed source is intentionally only identity and a path. It has no decoded bytes and
// never becomes a CPU terrain cache entry.
struct DiskTile
{
  std::filesystem::path path;
  std::uint32_t size = 0;
};

struct TileLoadRequest
{
  NodeCoords coords;
  std::uint64_t generation;
  std::filesystem::path path; // resolved local cache file; always set by the fetch stage
};

enum class TileLoadError : std::uint8_t
{
  None,
  FileOpen,
  FileRead,
  FileTooLarge,
  DecoderUnavailable,
  InvalidImageSize,
  Decode,
};

struct TileLoadResult
{
  NodeCoords coords;
  std::uint64_t generation;
  TileLoadError error;
  std::vector<std::byte> rgba;

  bool ok() const { return error == TileLoadError::None && rgba.size() == TILE_RGBA_BYTES; }
};

struct TileDecodePoolLimits
{
  std::size_t maxQueuedRequests = 4096;
  std::size_t maxQueuedResults = 512;
};

} // namespace atl
