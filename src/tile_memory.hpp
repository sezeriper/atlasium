#pragma once

#include "tile_generator.hpp"

#include <SDL3/SDL_cpuinfo.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace atl
{

inline constexpr std::size_t MEBIBYTE = 1024ull * 1024ull;

struct TileMemoryConfig
{
  // Zero selects the portable system-RAM based default. The app-level environment override is
  // parsed into this field before TileManager initialization.
  std::size_t totalBytes = 0;
};

struct TileMemoryBudget
{
  std::size_t totalBytes = 0;
  std::size_t managementBytes = 0;
  std::size_t transientBytes = 0;
  std::size_t stagingBytes = 0;
  std::size_t imageryBytes = 0;
  std::size_t geometryBytes = 0;
};

inline TileMemoryBudget resolveTileMemoryBudget(std::size_t configuredBytes = 0, int systemRamMiB = SDL_GetSystemRAM())
{
  constexpr std::size_t MIN_TOTAL_BYTES = 512 * MEBIBYTE;
  constexpr std::size_t MAX_TOTAL_BYTES = 4 * 1024 * MEBIBYTE;
  constexpr std::size_t MIN_TRANSIENT_BYTES = 128 * MEBIBYTE;
  constexpr std::size_t MAX_TRANSIENT_BYTES = 256 * MEBIBYTE;
  constexpr std::size_t MIN_GEOMETRY_BYTES = 64 * MEBIBYTE;
  constexpr std::size_t MAX_GEOMETRY_BYTES = 128 * MEBIBYTE;
  constexpr std::size_t MIN_STAGING_BYTES = 16 * MEBIBYTE;
  constexpr std::size_t MAX_STAGING_BYTES = 64 * MEBIBYTE;
  const std::size_t systemBytes = std::max(0, systemRamMiB) > 0
                                    ? static_cast<std::size_t>(systemRamMiB) * MEBIBYTE
                                    : 2 * 1024 * MEBIBYTE;
  const std::size_t automatic = std::clamp(systemBytes * 30 / 100, MIN_TOTAL_BYTES, MAX_TOTAL_BYTES);
  // Explicit overrides may grow past the automatic ceiling, but never below the documented
  // pressure floor: otherwise the fixed minimum transient/geometry slices would overcommit.
  const std::size_t total = configuredBytes == 0 ? automatic : std::max(configuredBytes, MIN_TOTAL_BYTES);
  const std::size_t management = total / 20; // 5%: metadata, decoder scratch, and backend overhead.
  const std::size_t managed = total - management;
  const std::size_t transient = std::clamp(managed / 8, MIN_TRANSIENT_BYTES, MAX_TRANSIENT_BYTES);
  constexpr std::size_t maxGeometryTiles = 8192;
  const std::size_t geometryCap = maxGeometryTiles * VERTEX_BUFFER_SIZE_PER_TILE;
  const std::size_t geometry = std::min(
    std::clamp(managed / 16, MIN_GEOMETRY_BYTES, MAX_GEOMETRY_BYTES), geometryCap);
  const std::size_t imagery = managed > transient + geometry ? managed - transient - geometry : 0;
  const std::size_t staging = std::clamp(transient / 4, MIN_STAGING_BYTES, MAX_STAGING_BYTES);
  return {
    .totalBytes = total,
    .managementBytes = management,
    .transientBytes = transient,
    .stagingBytes = std::min(staging, transient),
    .imageryBytes = imagery,
    .geometryBytes = geometry,
  };
}

} // namespace atl
