#include "tile_asset_store.hpp"

#include "terrarium.hpp"

#include <cassert>
#include <utility>

namespace atl
{

template <typename Payload>
bool TileAssetStore<Payload>::isResident(NodeCoords coords) const
{
  const auto it = records_.find(coords);
  return it != records_.end() &&
         (it->second.state == TileAssetState::Resident || it->second.state == TileAssetState::ReadyOnDisk);
}

template <typename Payload>
bool TileAssetStore<Payload>::canRequest(NodeCoords coords, TimePoint now) const
{
  const auto it = records_.find(coords);
  return it == records_.end() || requestable(it->second, now);
}

template <typename Payload>
std::optional<std::uint64_t> TileAssetStore<Payload>::beginRequest(NodeCoords coords, TimePoint now)
{
  auto [it, _] = records_.try_emplace(coords);
  Record& record = it->second;
  if (!requestable(record, now))
  {
    return std::nullopt;
  }

  record.state = TileAssetState::InFlight;
  record.generation = advanceCursor(generationCursor_);
  record.retryAt = 0;
  record.metadataOrder = advanceCursor(metadataCursor_);
  ++inFlightCount_;
  trimMetadata(now);
  return record.generation;
}

template <typename Payload>
void TileAssetStore<Payload>::cancelRequest(NodeCoords coords, std::uint64_t generation)
{
  Record* record = findInFlight(coords, generation);
  if (record == nullptr)
  {
    return;
  }

  record->state = TileAssetState::Missing;
  record->retryAt = 0;
  record->metadataOrder = advanceCursor(metadataCursor_);
  --inFlightCount_;
}

template <typename Payload>
bool TileAssetStore<Payload>::acceptsResult(NodeCoords coords, std::uint64_t generation) const
{
  return findInFlight(coords, generation) != nullptr;
}

template <typename Payload>
void TileAssetStore<Payload>::markFailed(NodeCoords coords, std::uint64_t generation, TimePoint retryAt)
{
  Record* record = findInFlight(coords, generation);
  if (record == nullptr)
  {
    return;
  }

  record->state = TileAssetState::CoolingDown;
  record->retryAt = retryAt;
  record->metadataOrder = advanceCursor(metadataCursor_);
  --inFlightCount_;
}

template <typename Payload>
void TileAssetStore<Payload>::makeReadyOnDisk(NodeCoords coords, std::uint64_t generation)
{
  Record* record = findInFlight(coords, generation);
  if (record == nullptr)
  {
    return;
  }

  record->state = TileAssetState::ReadyOnDisk;
  record->retryAt = 0;
  record->metadataOrder = advanceCursor(metadataCursor_);
  --inFlightCount_;
}

template <typename Payload>
std::optional<std::uint64_t> TileAssetStore<Payload>::beginReadyDecode(NodeCoords coords)
{
  const auto it = records_.find(coords);
  if (it == records_.end() || it->second.state != TileAssetState::ReadyOnDisk)
  {
    return std::nullopt;
  }

  it->second.state = TileAssetState::InFlight;
  it->second.metadataOrder = advanceCursor(metadataCursor_);
  ++inFlightCount_;
  return it->second.generation;
}

template <typename Payload>
void TileAssetStore<Payload>::makeResident(
  NodeCoords coords, std::uint64_t generation, Payload payload, std::uint64_t frame)
{
  Record* record = findInFlight(coords, generation);
  if (record == nullptr)
  {
    return;
  }

  record->state = TileAssetState::Resident;
  record->retryAt = 0;
  record->payload = std::move(payload);
  record->lastUsedFrame = frame;
  record->metadataOrder = advanceCursor(metadataCursor_);
  --inFlightCount_;
  ++residentCount_;
  residentBytes_ += record->payload.size;
  lru_.push_front(coords);
  record->lruIt = lru_.begin();
  record->inLru = true;
}

template <typename Payload>
const Payload* TileAssetStore<Payload>::payload(NodeCoords coords) const
{
  const auto it = records_.find(coords);
  if (
    it == records_.end() ||
    (it->second.state != TileAssetState::Resident && it->second.state != TileAssetState::ReadyOnDisk))
  {
    return nullptr;
  }
  return &it->second.payload;
}

template <typename Payload>
void TileAssetStore<Payload>::touch(NodeCoords coords, std::uint64_t frame)
{
  const auto it = records_.find(coords);
  if (
    it != records_.end() &&
    (it->second.state == TileAssetState::Resident || it->second.state == TileAssetState::ReadyOnDisk))
  {
    it->second.lastUsedFrame = frame;
    it->second.metadataOrder = advanceCursor(metadataCursor_);
    assert(it->second.inLru);
    lru_.splice(lru_.begin(), lru_, it->second.lruIt);
    it->second.lruIt = lru_.begin();
  }
}

template <typename Payload>
TileAssetState TileAssetStore<Payload>::state(NodeCoords coords) const
{
  const auto it = records_.find(coords);
  return it == records_.end() ? TileAssetState::Missing : it->second.state;
}

template <typename Payload>
void TileAssetStore<Payload>::trimMetadata(TimePoint now)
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
    if (requestable(record, now))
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

template <typename Payload>
bool TileAssetStore<Payload>::requestable(const Record& record, TimePoint now)
{
  return record.state == TileAssetState::Missing ||
         (record.state == TileAssetState::CoolingDown && now >= record.retryAt);
}

template <typename Payload>
std::uint64_t TileAssetStore<Payload>::advanceCursor(std::uint64_t& cursor)
{
  if (++cursor == 0)
  {
    ++cursor;
  }
  return cursor;
}

template <typename Payload>
const typename TileAssetStore<Payload>::Record* TileAssetStore<Payload>::findInFlight(
  NodeCoords coords, std::uint64_t generation) const
{
  const auto it = records_.find(coords);
  if (it == records_.end() || it->second.state != TileAssetState::InFlight || it->second.generation != generation)
  {
    return nullptr;
  }
  return &it->second;
}

template <typename Payload>
typename TileAssetStore<Payload>::Record* TileAssetStore<Payload>::findInFlight(NodeCoords coords, std::uint64_t generation)
{
  return const_cast<Record*>(static_cast<const TileAssetStore&>(*this).findInFlight(coords, generation));
}

template class TileAssetStore<gpu::TextureHandle>;
template class TileAssetStore<HeightfieldTile>;
template class TileAssetStore<DiskTile>;

} // namespace atl
