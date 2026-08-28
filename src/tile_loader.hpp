#pragma once

#include "quadtree.hpp"
#include "time.hpp"

#include <concurrentqueue.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <semaphore>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace atl
{

// rgba empty = failure (missing file or decode error).
struct TileResult
{
  NodeCoords coords;
  std::vector<std::byte> rgba;
};

// Main thread submits requests; worker threads read + decode JPEGs and push RGBA back.
// Only the main thread touches the bookkeeping below; workers touch the two queues.
class TileLoader
{
public:
  static constexpr std::size_t MAX_OUTSTANDING = 4096;
  static constexpr double FAILURE_COOLDOWN_SECONDS = 3.0;

  TileLoader(std::filesystem::path tileRoot, std::size_t workerCount);

  TileLoader(const TileLoader&) = delete;
  TileLoader& operator=(const TileLoader&) = delete;

  ~TileLoader();

  void start();
  void stop(); // joins workers first; afterwards request() returns false

  // Refuses when already in flight or MAX_OUTSTANDING is reached; retry next frame.
  bool request(NodeCoords coords);

  std::optional<TileResult> tryPopResult();
  void onResultConsumed(NodeCoords coords, bool ok, TimePoint now);
  bool shouldRequest(NodeCoords coords, TimePoint now) const;

  std::uint64_t enqueuedCount() const { return enqueued_.load(std::memory_order_relaxed); }
  std::uint64_t successCount() const { return successes_.load(std::memory_order_relaxed); }
  std::uint64_t failureCount() const { return failures_.load(std::memory_order_relaxed); }
  std::uint64_t droppedAtCapCount() const { return droppedAtCap_.load(std::memory_order_relaxed); }
  std::size_t outstandingCount() const { return outstanding_.load(std::memory_order_relaxed); }

  static std::size_t defaultWorkerCount();

private:
  static constexpr std::size_t TILE_RGBA_SIZE = 256 * 256 * 4;
  static constexpr std::chrono::milliseconds POLL_INTERVAL{50};
  static constexpr std::size_t COOLDOWN_SET_LIMIT = 1 << 16;

  void workerLoop(std::stop_token stopToken);

  std::filesystem::path tileRoot_;
  std::size_t workerCount_;
  TimePoint cooldownTicks_;

  std::vector<std::jthread> workers_;
  std::atomic<bool> started_{false};
  std::atomic<bool> stopped_{false};

  moodycamel::ConcurrentQueue<NodeCoords> requests_;
  std::counting_semaphore<MAX_OUTSTANDING> workAvailable_{0};
  moodycamel::ConcurrentQueue<TileResult> results_;

  // Main-thread-only state.
  std::unordered_set<NodeCoords, NodeCoordsHasher> inFlight_;
  std::unordered_map<NodeCoords, TimePoint, NodeCoordsHasher> failedCooldown_;
  std::atomic<std::size_t> outstanding_{0};

  std::atomic<std::uint64_t> enqueued_{0};
  std::atomic<std::uint64_t> successes_{0};
  std::atomic<std::uint64_t> failures_{0};
  std::atomic<std::uint64_t> droppedAtCap_{0};
};

} // namespace atl
