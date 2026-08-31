#pragma once

#include "bounded_queue.hpp"
#include "tile_streaming_types.hpp"

#include <atomic>
#include <cstddef>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

namespace atl
{

class TileDecodePool
{
public:
  TileDecodePool() = default;
  void init(std::size_t workerCount, TileDecodePoolLimits limits = {});
  TileDecodePool(const TileDecodePool&) = delete;
  TileDecodePool& operator=(const TileDecodePool&) = delete;
  ~TileDecodePool();

  void start();
  void stop();

  bool trySubmit(TileLoadRequest request);
  std::optional<TileLoadResult> tryPopResult();

  std::size_t queuedRequestCount() const;
  std::size_t queuedResultCount() const;
  std::uint64_t submittedCount() const { return submitted_.load(std::memory_order_relaxed); }
  std::uint64_t successCount() const { return successes_.load(std::memory_order_relaxed); }
  std::uint64_t failureCount() const { return failures_.load(std::memory_order_relaxed); }
  std::uint64_t droppedRequestCount() const { return droppedRequests_.load(std::memory_order_relaxed); }

  static std::size_t defaultWorkerCount();

private:
  void workerLoop(std::stop_token stopToken);

  std::size_t workerCount_ = 0;

  std::vector<std::jthread> workers_;
  std::atomic<bool> started_{false};
  std::atomic<bool> closed_{false};

  BoundedQueue<TileLoadRequest> requests_;
  BoundedQueue<TileLoadResult> results_;

  std::atomic<std::uint64_t> submitted_{0};
  std::atomic<std::uint64_t> successes_{0};
  std::atomic<std::uint64_t> failures_{0};
  std::atomic<std::uint64_t> droppedRequests_{0};
};

} // namespace atl
