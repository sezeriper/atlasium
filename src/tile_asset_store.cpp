#include "tile_asset_store.hpp"

namespace atl
{

bool TileAssetStore::isResident(NodeCoords coords) const
{
  const auto it = records_.find(coords);
  return it != records_.end() && it->second.state == TileAssetState::Resident;
}

bool TileAssetStore::canRequest(NodeCoords coords, TimePoint now) const
{
  const auto it = records_.find(coords);
  if (it == records_.end())
  {
    return true;
  }

  const Record& record = it->second;
  return record.state == TileAssetState::Missing ||
         (record.state == TileAssetState::CoolingDown && now >= record.retryAt);
}

std::optional<std::uint64_t> TileAssetStore::beginRequest(NodeCoords coords, TimePoint now)
{
  auto [it, _] = records_.try_emplace(coords);
  Record& record = it->second;
  if (
    record.state == TileAssetState::InFlight || record.state == TileAssetState::Resident ||
    (record.state == TileAssetState::CoolingDown && now < record.retryAt))
  {
    return std::nullopt;
  }

  record.state = TileAssetState::InFlight;
  record.generation = nextGeneration();
  record.retryAt = 0;
  record.metadataOrder = nextMetadataOrder();
  ++inFlightCount_;
  trimMetadata(now);
  return record.generation;
}

void TileAssetStore::cancelRequest(NodeCoords coords, std::uint64_t generation)
{
  const auto it = records_.find(coords);
  if (it == records_.end() || it->second.state != TileAssetState::InFlight || it->second.generation != generation)
  {
    return;
  }

  Record& record = it->second;
  record.state = TileAssetState::Missing;
  record.retryAt = 0;
  record.metadataOrder = nextMetadataOrder();
  --inFlightCount_;
}

bool TileAssetStore::acceptsResult(NodeCoords coords, std::uint64_t generation) const
{
  const auto it = records_.find(coords);
  return it != records_.end() && it->second.state == TileAssetState::InFlight && it->second.generation == generation;
}

void TileAssetStore::markFailed(NodeCoords coords, std::uint64_t generation, TimePoint retryAt)
{
  const auto it = records_.find(coords);
  if (it == records_.end() || it->second.state != TileAssetState::InFlight || it->second.generation != generation)
  {
    return;
  }

  Record& record = it->second;
  record.state = TileAssetState::CoolingDown;
  record.retryAt = retryAt;
  record.metadataOrder = nextMetadataOrder();
  --inFlightCount_;
}

void TileAssetStore::makeResident(
  NodeCoords coords, std::uint64_t generation, gpu::TextureHandle texture, std::uint64_t frame)
{
  const auto it = records_.find(coords);
  if (it == records_.end() || it->second.state != TileAssetState::InFlight || it->second.generation != generation)
  {
    return;
  }

  Record& record = it->second;
  record.state = TileAssetState::Resident;
  record.retryAt = 0;
  record.texture = texture;
  record.lastUsedFrame = frame;
  record.metadataOrder = nextMetadataOrder();
  --inFlightCount_;
  ++residentCount_;
  residentBytes_ += texture.size;
}

const gpu::TextureHandle* TileAssetStore::texture(NodeCoords coords) const
{
  const auto it = records_.find(coords);
  if (it == records_.end() || it->second.state != TileAssetState::Resident)
  {
    return nullptr;
  }
  return &it->second.texture;
}

void TileAssetStore::touch(NodeCoords coords, std::uint64_t frame)
{
  const auto it = records_.find(coords);
  if (it != records_.end() && it->second.state == TileAssetState::Resident)
  {
    it->second.lastUsedFrame = frame;
    it->second.metadataOrder = nextMetadataOrder();
  }
}

TileAssetState TileAssetStore::state(NodeCoords coords) const
{
  const auto it = records_.find(coords);
  return it == records_.end() ? TileAssetState::Missing : it->second.state;
}

void TileAssetStore::trimMetadata(TimePoint now)
{
  if (records_.size() <= MAX_METADATA_RECORDS)
  {
    return;
  }

  struct Candidate
  {
    NodeCoords coords;
    std::uint64_t metadataOrder;
  };
  std::vector<Candidate> candidates;
  candidates.reserve(records_.size() - MAX_METADATA_RECORDS);
  for (const auto& [coords, record] : records_)
  {
    if (
      record.state == TileAssetState::Missing || (record.state == TileAssetState::CoolingDown && now >= record.retryAt))
    {
      candidates.push_back({coords, record.metadataOrder});
    }
  }
  std::sort(
    candidates.begin(),
    candidates.end(),
    [](const Candidate& lhs, const Candidate& rhs) { return lhs.metadataOrder < rhs.metadataOrder; });

  const std::size_t eraseCount = std::min(records_.size() - MAX_METADATA_RECORDS, candidates.size());
  for (std::size_t i = 0; i < eraseCount; ++i)
  {
    records_.erase(candidates[i].coords);
  }
}

std::uint64_t TileAssetStore::nextGeneration()
{
  if (++generationCursor_ == 0)
  {
    ++generationCursor_;
  }
  return generationCursor_;
}

std::uint64_t TileAssetStore::nextMetadataOrder()
{
  if (++metadataCursor_ == 0)
  {
    ++metadataCursor_;
  }
  return metadataCursor_;
}

} // namespace atl
