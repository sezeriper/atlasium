// Tile coordinates and hashing shared by terrain geometry, caches, and loaders.
#pragma once

#include <cstddef>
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

// A sentinel-prefixed Morton quadkey. Unlike the historical hash preimage, this is unique for
// every valid z/x/y tile through z31 and directly preserves the quadtree relationship:
// parent(tileKey) == tileKey >> 2. It is used for compact hot-path maps and ordering; NodeCoords
// remains the explicit public coordinate type.
using TileKey = std::uint64_t;

constexpr TileKey tileKey(NodeCoords coords)
{
  const auto splitBy1 = [](std::uint32_t a)
  {
    std::uint64_t x = a & 0x00000000FFFFFFFF;
    x = (x | (x << 16)) & 0x0000FFFF0000FFFF;
    x = (x | (x << 8)) & 0x00FF00FF00FF00FF;
    x = (x | (x << 4)) & 0x0F0F0F0F0F0F0F0F;
    x = (x | (x << 2)) & 0x3333333333333333;
    x = (x | (x << 1)) & 0x5555555555555555;
    return x;
  };
  const std::uint64_t morton = splitBy1(coords.x) | (splitBy1(coords.y) << 1);
  return (TileKey{1} << (coords.level * 2)) | morton;
}

constexpr TileKey tileParent(TileKey key) { return key >> 2; }

constexpr bool isDescendantOrSelf(TileKey descendant, TileKey ancestor)
{
  while (descendant > ancestor)
  {
    descendant = tileParent(descendant);
  }
  return descendant == ancestor;
}

struct TileKeyHasher
{
  constexpr std::size_t operator()(TileKey key) const { return static_cast<std::size_t>(key); }
};

// NodeCoords hash (sentinel Morton quadkey + splitmix); retained for APIs that still key by
// coordinates rather than the compact TileKey.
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
    return tileKey({zoom, x, y});
  }

  constexpr std::uint64_t operator()(NodeCoords key) const { return hash(getKey(key.level, key.x, key.y)); }
};
} // namespace atl
