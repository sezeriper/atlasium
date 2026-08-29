#pragma once

#include "tile_streaming_types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <mutex>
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
  void init(std::filesystem::path tileRoot, std::size_t workerCount, TileDecodePoolLimits limits = {});
  TileDecodePool(const TileDecodePool&) = delete;
  TileDecodePool& operator=(const TileDecodePool&) = delete;
  ~TileDecodePool();

  void start();
  void stop();

  bool trySubmit(TileLoadRequest request);
  std::optional<TileLoadResult> tryPopResult();

  std::size_t queuedRequestCount() const;
  std::size_t queuedResultCount() const;
  std::size_t queuedResultBytes() const;
  std::uint64_t submittedCount() const { return submitted_.load(std::memory_order_relaxed); }
  std::uint64_t successCount() const { return successes_.load(std::memory_order_relaxed); }
  std::uint64_t failureCount() const { return failures_.load(std::memory_order_relaxed); }
  std::uint64_t droppedRequestCount() const { return droppedRequests_.load(std::memory_order_relaxed); }

  static std::size_t defaultWorkerCount();

private:
  void workerLoop(std::stop_token stopToken);

  std::filesystem::path tileRoot_;
  std::size_t workerCount_ = 0;
  TileDecodePoolLimits limits_;

  std::vector<std::jthread> workers_;
  std::atomic<bool> started_{false};
  std::atomic<bool> closed_{false};

  mutable std::mutex requestMutex_;
  std::condition_variable_any requestCv_;
  std::deque<TileLoadRequest> requests_;

  mutable std::mutex resultMutex_;
  std::condition_variable_any resultCv_;
  std::deque<TileLoadResult> results_;
  std::size_t queuedResultBytes_ = 0;

  std::atomic<std::uint64_t> submitted_{0};
  std::atomic<std::uint64_t> successes_{0};
  std::atomic<std::uint64_t> failures_{0};
  std::atomic<std::uint64_t> droppedRequests_{0};
};

} // namespace atl
