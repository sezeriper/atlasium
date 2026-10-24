#pragma once

#include "gpu/allocator.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace atl
{

template <typename Payload>
class TileAssetStore
{
public:
  static constexpr std::size_t MAX_METADATA_RECORDS = 65'536;

  bool isResident(NodeCoords coords) const;
  bool canRequest(NodeCoords coords, TimePoint now) const;
  std::optional<std::uint64_t> beginRequest(NodeCoords coords, TimePoint now);
  void cancelRequest(NodeCoords coords, std::uint64_t generation);
  bool acceptsResult(NodeCoords coords, std::uint64_t generation) const;
  void markFailed(NodeCoords coords, std::uint64_t generation, TimePoint retryAt);
  void makeReadyOnDisk(NodeCoords coords, std::uint64_t generation);
  std::optional<std::uint64_t> beginReadyDecode(NodeCoords coords);
  void makeResident(NodeCoords coords, std::uint64_t generation, Payload payload, std::uint64_t frame);
  const Payload* payload(NodeCoords coords) const;
  void touch(NodeCoords coords, std::uint64_t frame);

  template <typename F>
  bool evictToFit(
    std::size_t maxResidentBytes, std::size_t incomingBytes, std::uint64_t protectedSinceFrame, F&& onEvict)
  {
    if (incomingBytes > maxResidentBytes)
    {
      return false;
    }
    if (residentBytes_ <= maxResidentBytes - incomingBytes)
    {
      return true;
    }

    std::size_t selectedBytes = 0;
    const std::size_t bytesToFree = residentBytes_ - (maxResidentBytes - incomingBytes);
    while (selectedBytes < bytesToFree)
    {
      if (lru_.empty())
      {
        return false;
      }
      // Every source used by the current frame is touched before integration, which moves it to
      // the protected front of the list. The tail is therefore the oldest inactive source. Do
      // not scan or sort the residency map here: a full pool is the normal streaming case.
      const auto candidate = std::prev(lru_.end());
      const auto found = records_.find(*candidate);
      if (found == records_.end() || found->second.lastUsedFrame >= protectedSinceFrame)
      {
        return false;
      }

      auto& record = found->second;
      onEvict(record.payload);
      selectedBytes += record.payload.size;
      residentBytes_ -= record.payload.size;
      --residentCount_;
      record.state = TileAssetState::Missing;
      record.payload = {};
      record.lastUsedFrame = 0;
      record.retryAt = 0;
      record.metadataOrder = advanceCursor(metadataCursor_);
      lru_.erase(candidate);
      record.inLru = false;
    }
    return true;
  }

  template <typename F>
  void clear(F&& onRelease)
  {
    for (auto& [_, record] : records_)
    {
      if (record.state == TileAssetState::Resident)
      {
        onRelease(record.payload);
      }
    }
    records_.clear();
    lru_.clear();
    residentCount_ = 0;
    inFlightCount_ = 0;
    residentBytes_ = 0;
  }

  std::size_t residentCount() const { return residentCount_; }
  std::size_t inFlightCount() const { return inFlightCount_; }
  std::size_t residentBytes() const { return residentBytes_; }
  std::size_t metadataCount() const { return records_.size(); }
  TileAssetState state(NodeCoords coords) const;
  void trimMetadata(TimePoint now);

private:
  struct Record
  {
    TileAssetState state = TileAssetState::Missing;
    std::uint64_t generation = 0;
    TimePoint retryAt = 0;
    Payload payload{}; // must expose a Uint32 `size` member for byte accounting
    std::uint64_t lastUsedFrame = 0;
    std::uint64_t metadataOrder = 0;
    typename std::list<NodeCoords>::iterator lruIt{};
    bool inLru = false;
  };

  static bool requestable(const Record& record, TimePoint now);
  static std::uint64_t advanceCursor(std::uint64_t& cursor);
  const Record* findInFlight(NodeCoords coords, std::uint64_t generation) const;
  Record* findInFlight(NodeCoords coords, std::uint64_t generation);

  std::unordered_map<NodeCoords, Record, NodeCoordsHasher> records_;
  std::list<NodeCoords> lru_;
  std::uint64_t generationCursor_ = 0;
  std::uint64_t metadataCursor_ = 0;
  std::size_t residentCount_ = 0;
  std::size_t inFlightCount_ = 0;
  std::size_t residentBytes_ = 0;
};

} // namespace atl
