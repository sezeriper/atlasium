#include "tile_render_resolver.hpp"

#include <algorithm>
#include <cassert>

namespace atl
{

void TileRenderResolver::resolve(
  std::span<const TileRenderDesired> desired,
  std::span<const TileRenderBinding> previous,
  std::vector<TileRenderBinding>& output)
{
  reset();
  previous_.assign(previous.begin(), previous.end());
  nodes_.reserve(1 + (desired.size() + previous.size()) * 4);

  for (std::size_t index = 0; index < previous_.size(); ++index)
  {
    const int nodeIndex = nodeFor(previous_[index].geometry, true);
    Node& node = nodes_[nodeIndex];
    node.previous = static_cast<int>(index);
  }

  // First lay down every complete desired leaf. If one sibling later needs retained coverage,
  // insertCoverage removes precisely that descendant branch and restores its old parent.
  for (const TileRenderDesired& tile : desired)
  {
    if (tile.readyForTransition && tile.canRenderFallback && tile.imagerySource.has_value())
    {
      insertCoverage({.geometry = tile.geometry, .imagerySource = *tile.imagerySource});
    }
  }

  for (const TileRenderDesired& tile : desired)
  {
    if (tile.readyForTransition)
    {
      continue;
    }

    if (const TileRenderBinding* ancestor = deepestPreviousAncestor(tile.geometry); ancestor != nullptr)
    {
      insertCoverage(*ancestor);
      continue;
    }

    descendants_.clear();
    const int node = nodeFor(tile.geometry, false);
    if (node >= 0)
    {
      appendPreviousDescendants(node, descendants_);
    }
    if (!descendants_.empty())
    {
      for (const TileRenderBinding* descendant : descendants_)
      {
        insertCoverage(*descendant);
      }
      continue;
    }

    // Cold coverage has no previous parent or children. It is safe to show an available flat
    // tile until its selected terrain source arrives; later replacements remain atomic above.
    if (tile.canRenderFallback && tile.imagerySource.has_value())
    {
      insertCoverage({.geometry = tile.geometry, .imagerySource = *tile.imagerySource});
    }
  }

  output.clear();
  output.reserve(outputEntries_.size());
  for (const OutputEntry& entry : outputEntries_)
  {
    if (entry.enabled)
    {
      output.push_back(entry.binding);
    }
  }
  std::sort(
    output.begin(), output.end(),
    [](const TileRenderBinding& lhs, const TileRenderBinding& rhs) { return tileKey(lhs.geometry) < tileKey(rhs.geometry); });
}

int TileRenderResolver::nodeFor(NodeCoords coords, bool create)
{
  assert(coords.level >= 1 && coords.level <= 31);
  int node = 0;
  for (std::uint32_t level = 1; level <= coords.level; ++level)
  {
    const int child = childIndex(coords, level);
    int next = nodes_[node].children[child];
    if (next < 0)
    {
      if (!create)
      {
        return -1;
      }
      next = static_cast<int>(nodes_.size());
      nodes_[node].children[child] = next;
      nodes_.push_back({});
    }
    node = next;
  }
  return node;
}

int TileRenderResolver::childIndex(NodeCoords coords, std::uint32_t level) const
{
  const std::uint32_t shift = coords.level - level;
  const std::uint32_t x = (coords.x >> shift) & 1u;
  const std::uint32_t y = (coords.y >> shift) & 1u;
  return static_cast<int>((y << 1u) | x);
}

const TileRenderBinding* TileRenderResolver::deepestPreviousAncestor(NodeCoords coords) const
{
  int node = 0;
  const TileRenderBinding* found = nullptr;
  for (std::uint32_t level = 1; level <= coords.level; ++level)
  {
    if (nodes_[node].previous >= 0)
    {
      found = &previous_[static_cast<std::size_t>(nodes_[node].previous)];
    }
    const int next = nodes_[node].children[childIndex(coords, level)];
    if (next < 0)
    {
      return found;
    }
    node = next;
  }
  if (nodes_[node].previous >= 0)
  {
    found = &previous_[static_cast<std::size_t>(nodes_[node].previous)];
  }
  return found;
}

void TileRenderResolver::appendPreviousDescendants(int node, std::vector<const TileRenderBinding*>& descendants) const
{
  const Node& current = nodes_[node];
  if (current.previous >= 0)
  {
    descendants.push_back(&previous_[static_cast<std::size_t>(current.previous)]);
    return;
  }
  for (const int child : current.children)
  {
    if (child >= 0)
    {
      appendPreviousDescendants(child, descendants);
    }
  }
}

bool TileRenderResolver::insertCoverage(const TileRenderBinding& binding)
{
  int node = 0;
  for (std::uint32_t level = 1; level <= binding.geometry.level; ++level)
  {
    if (nodes_[node].output >= 0 && outputEntries_[static_cast<std::size_t>(nodes_[node].output)].enabled)
    {
      return false;
    }
    const int child = childIndex(binding.geometry, level);
    int next = nodes_[node].children[child];
    if (next < 0)
    {
      next = static_cast<int>(nodes_.size());
      nodes_[node].children[child] = next;
      nodes_.push_back({});
    }
    node = next;
  }

  clearCoverageDescendants(node);
  if (nodes_[node].output >= 0 && outputEntries_[static_cast<std::size_t>(nodes_[node].output)].enabled)
  {
    outputEntries_[static_cast<std::size_t>(nodes_[node].output)].enabled = false;
  }
  nodes_[node].output = static_cast<int>(outputEntries_.size());
  outputEntries_.push_back({.binding = binding});
  return true;
}

void TileRenderResolver::clearCoverageDescendants(int node)
{
  for (const int child : nodes_[node].children)
  {
    if (child < 0)
    {
      continue;
    }
    Node& descendant = nodes_[child];
    if (descendant.output >= 0)
    {
      outputEntries_[static_cast<std::size_t>(descendant.output)].enabled = false;
    }
    clearCoverageDescendants(child);
  }
}

void TileRenderResolver::reset()
{
  nodes_.clear();
  nodes_.push_back({});
  previous_.clear();
  outputEntries_.clear();
  descendants_.clear();
}

} // namespace atl
