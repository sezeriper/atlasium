// Tile coordinates and hashing shared by terrain geometry, caches, and loaders.
#pragma once

#include <cstdint>

namespace atl
{
struct NodeCoords
{
  std::uint32_t level;
  std::uint32_t x;
  std::uint32_t y;

  constexpr bool operator==(const NodeCoords& other) const = default;
};

// NodeCoords hash (Morton quadkey + splitmix); shared by cache and loader.
struct NodeCoordsHasher
{
  // Generates a 64-bit Morton Code (Quadkey)
  static constexpr std::uint64_t splitBy1(std::uint32_t a)
  {
    std::uint64_t x = a & 0x00000000FFFFFFFF;
    x = (x | (x << 16)) & 0x0000FFFF0000FFFF;
    x = (x | (x << 8)) & 0x00FF00FF00FF00FF;
    x = (x | (x << 4)) & 0x0F0F0F0F0F0F0F0F;
    x = (x | (x << 2)) & 0x3333333333333333;
    x = (x | (x << 1)) & 0x5555555555555555;
    return x;
  }

  static constexpr std::uint64_t hash(std::uint64_t value)
  {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
  }

  static constexpr std::uint64_t getKey(std::uint32_t zoom, std::uint32_t x, std::uint32_t y)
  {
    const std::uint64_t morton = splitBy1(x) | (splitBy1(y) << 1);
    return (static_cast<std::uint64_t>(zoom) << 56) | morton;
  }

  constexpr std::uint64_t operator()(NodeCoords key) const { return hash(getKey(key.level, key.x, key.y)); }
};
} // namespace atl
