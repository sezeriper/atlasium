#pragma once

#include "quadtree.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace atl
{

// A desired tile is ready to replace previous coverage only after its selected imagery and
// terrain binding are both usable (or the final terrain bounds are authoritatively culled).
// `canRenderFallback` is deliberately separate: an occluded ready tile may complete a transition
// without appearing in the active render partition.
struct TileRenderDesired
{
  NodeCoords geometry;
  std::optional<NodeCoords> imagerySource;
  bool readyForTransition = false;
  bool canRenderFallback = false;
};

struct TileRenderBinding
{
  NodeCoords geometry;
  NodeCoords imagerySource;
};

// Resolves the residency-gated render partition. Its compact quadtree is reused every frame and
// makes parent/child coverage operations proportional to the affected branches rather than every
// active tile. The returned bindings are sorted by TileKey and never overlap.
class TileRenderResolver
{
public:
  void resolve(
    std::span<const TileRenderDesired> desired,
    std::span<const TileRenderBinding> previous,
    std::vector<TileRenderBinding>& output);

private:
  struct Node
  {
    int children[4] = {-1, -1, -1, -1};
    int previous = -1;
    int output = -1;
  };

  struct OutputEntry
  {
    TileRenderBinding binding;
    bool enabled = true;
  };

  int nodeFor(NodeCoords coords, bool create);
  int childIndex(NodeCoords coords, std::uint32_t level) const;
  const TileRenderBinding* deepestPreviousAncestor(NodeCoords coords) const;
  void appendPreviousDescendants(int node, std::vector<const TileRenderBinding*>& descendants) const;
  bool insertCoverage(const TileRenderBinding& binding);
  void clearCoverageDescendants(int node);
  void reset();

  std::vector<Node> nodes_;
  std::vector<TileRenderBinding> previous_;
  std::vector<OutputEntry> outputEntries_;
  std::vector<const TileRenderBinding*> descendants_;
};

} // namespace atl
