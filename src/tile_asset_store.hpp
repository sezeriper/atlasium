#pragma once

#include "gpu/allocator.hpp"
#include "tile_streaming_types.hpp"
#include "time.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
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

    struct Candidate
    {
      NodeCoords coords;
      std::uint64_t lastUsedFrame;
      std::size_t bytes;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(residentCount_);
    for (const auto& [coords, record] : records_)
    {
      if (record.state == TileAssetState::Resident && record.lastUsedFrame < protectedSinceFrame)
      {
        candidates.push_back({coords, record.lastUsedFrame, record.payload.size});
      }
    }

    std::sort(
      candidates.begin(),
      candidates.end(),
      [](const Candidate& lhs, const Candidate& rhs)
      {
        if (lhs.lastUsedFrame != rhs.lastUsedFrame)
        {
          return lhs.lastUsedFrame < rhs.lastUsedFrame;
        }
        if (lhs.coords.level != rhs.coords.level)
        {
          return lhs.coords.level < rhs.coords.level;
        }
        if (lhs.coords.x != rhs.coords.x)
        {
          return lhs.coords.x < rhs.coords.x;
        }
        return lhs.coords.y < rhs.coords.y;
      });

    const std::size_t bytesToFree = residentBytes_ - (maxResidentBytes - incomingBytes);
    std::size_t selectedBytes = 0;
    std::size_t selectedCount = 0;
    while (selectedCount < candidates.size() && selectedBytes < bytesToFree)
    {
      selectedBytes += candidates[selectedCount++].bytes;
    }
    if (selectedBytes < bytesToFree)
    {
      return false;
    }

    for (std::size_t i = 0; i < selectedCount; ++i)
    {
      auto& record = records_.at(candidates[i].coords);
      onEvict(record.payload);
      residentBytes_ -= record.payload.size;
      --residentCount_;
      record.state = TileAssetState::Missing;
      record.payload = {};
      record.lastUsedFrame = 0;
      record.retryAt = 0;
      record.metadataOrder = advanceCursor(metadataCursor_);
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
  };

  static bool requestable(const Record& record, TimePoint now);
  static std::uint64_t advanceCursor(std::uint64_t& cursor);
  const Record* findInFlight(NodeCoords coords, std::uint64_t generation) const;
  Record* findInFlight(NodeCoords coords, std::uint64_t generation);

  std::unordered_map<NodeCoords, Record, NodeCoordsHasher> records_;
  std::uint64_t generationCursor_ = 0;
  std::uint64_t metadataCursor_ = 0;
  std::size_t residentCount_ = 0;
  std::size_t inFlightCount_ = 0;
  std::size_t residentBytes_ = 0;
};

} // namespace atl
