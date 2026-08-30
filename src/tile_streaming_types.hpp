#pragma once

#include "quadtree.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace atl
{

inline constexpr std::uint32_t TILE_PIXEL_WIDTH = 256;
inline constexpr std::uint32_t TILE_PIXEL_HEIGHT = 256;
inline constexpr std::size_t TILE_RGBA_BYTES = static_cast<std::size_t>(TILE_PIXEL_WIDTH) * TILE_PIXEL_HEIGHT * 4;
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

struct PlannedTile
{
  NodeCoords geometry;
  NodeCoords textureSource;
};

struct TilePlan
{
  std::vector<PlannedTile> visibleTiles;
  std::vector<TileRequest> requests;
};

enum class TileAssetState : std::uint8_t
{
  Missing,
  InFlight,
  CoolingDown,
  Resident,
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
  std::size_t maxDecodedResultBytes = 64 * 1024 * 1024;
};

} // namespace atl
