#pragma once

#include "mapbox_tiles.hpp"
#include "quadtree.hpp"
#include "time.hpp"

#include <curl/curl.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace atl
{

enum class TileFetchError : std::uint8_t
{
  None,        // ok; path populated
  NotFound,    // no cache file AND (offline, above maxNetworkZoom, or HTTP 404)
  Auth,        // HTTP 401/403
  RateLimited, // HTTP 429
  Network,     // curl error or HTTP 5xx
  TooLarge,    // response exceeded MAX_COMPRESSED_TILE_BYTES (transfer aborted)
  CacheWrite,  // cache dir/file could not be written or renamed
};

struct TileFetchRequest
{
  NodeCoords coords;
  std::uint64_t generation;
};

struct TileFetchResult
{
  NodeCoords coords;
  std::uint64_t generation;
  TileFetchError error = TileFetchError::None;
  std::filesystem::path path; // valid iff error == None
  bool ok() const { return error == TileFetchError::None; }
};

struct TileFetchConfig
{
  std::string tilesetId = std::string(MAPBOX_TILESET_ID);
  std::string accessToken;         // empty AND empty urlTemplate => network disabled
  std::string urlTemplate;         // empty => default Mapbox URL via mapboxTileUrl
  std::uint32_t maxNetworkZoom = MAPBOX_DEFAULT_MAX_ZOOM;
  std::filesystem::path cacheRoot; // local tile store; REQUIRED non-empty
  std::size_t maxCacheBytes = 1024ull * 1024 * 1024;
};

struct TileFetchPoolLimits
{
  std::size_t maxQueuedRequests = 2048;
  std::size_t maxQueuedResults = 512;
};

struct TileFetchPoolStats
{
  std::uint64_t submitted = 0;
  std::uint64_t cacheHits = 0;       // served from cacheRoot
  std::uint64_t networkRequests = 0; // curl transfers completed (any outcome)
  std::uint64_t networkBytes = 0;    // bytes received from network (successful transfers)
  std::uint64_t cacheWrites = 0;     // tiles written to cacheRoot
  std::uint64_t notFound = 0;
  std::uint64_t failures = 0;
  std::uint64_t dropped = 0;
  std::size_t outstanding = 0; // requests_ queued + active curl transfers
  std::size_t cacheBytes = 0;  // current cache size estimate
};

// Shared on-disk tile path convention: root / level / x / (y + ".jpeg"); local cache layout.
std::filesystem::path tileFilePath(const std::filesystem::path& root, NodeCoords coords);

class TileFetchPool
{
public:
  TileFetchPool();
  TileFetchPool(const TileFetchPool&) = delete;
  TileFetchPool& operator=(const TileFetchPool&) = delete;
  ~TileFetchPool();

  void init(TileFetchConfig config, TileFetchPoolLimits limits = {});
  void start();
  void stop();

  bool trySubmit(TileFetchRequest request);
  std::optional<TileFetchResult> tryPopResult();
  TileFetchPoolStats stats() const;

private:
  struct Transfer;

  static std::size_t writeCallback(char* data, std::size_t size, std::size_t count, void* userdata);

  void workerLoop(std::stop_token stopToken);
  void drainRequestQueue();
  void startTransfer(TileFetchRequest request, const std::filesystem::path& cachePath);
  void drainCompletedTransfers();
  void pushResult(TileFetchResult result);
  void pruneCacheIfNeeded();
  void logAuthThrottled();

  TileFetchConfig config_;
  TileFetchPoolLimits limits_;

  CURLM* multi_ = nullptr;
  std::vector<std::unique_ptr<Transfer>> transfers_;
  std::atomic<bool> curlInitialized_{false};

  std::jthread worker_;
  std::atomic<bool> started_{false};
  std::atomic<bool> closed_{false};

  mutable std::mutex requestMutex_;
  std::condition_variable_any requestCv_;
  std::deque<TileFetchRequest> requests_;

  mutable std::mutex resultMutex_;
  std::condition_variable_any resultCv_;
  std::deque<TileFetchResult> results_;

  std::atomic<std::uint64_t> submitted_{0};
  std::atomic<std::uint64_t> cacheHits_{0};
  std::atomic<std::uint64_t> networkRequests_{0};
  std::atomic<std::uint64_t> networkBytes_{0};
  std::atomic<std::uint64_t> cacheWrites_{0};
  std::atomic<std::uint64_t> notFound_{0};
  std::atomic<std::uint64_t> failures_{0};
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<std::uint64_t> activeTransfers_{0};
  std::atomic<std::size_t> currentCacheBytes_{0};
  std::atomic<TimePoint> lastAuthLogTime_{0};
};

} // namespace atl
