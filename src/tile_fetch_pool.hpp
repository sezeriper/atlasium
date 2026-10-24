#pragma once

#include "bounded_queue.hpp"
#include "mapbox_tiles.hpp"
#include "quadtree.hpp"
#include "time.hpp"

#include <curl/curl.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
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
  // A successful result owns one cache-file lease until the receiving streamer either hands it to
  // decode work or releases it. The ownership transition stays explicit even though cache files
  // have no capacity-based deletion.
  bool cacheLease = false;
  bool ok() const { return error == TileFetchError::None; }
};

struct TileFetchConfig
{
  std::string tilesetId = std::string(MAPBOX_TILESET_ID);
  std::string accessToken;             // empty AND empty urlTemplate => network disabled
  std::string urlTemplate;             // empty => default Mapbox URL via mapboxTileUrl
  std::string fileExtension = ".jpeg"; // cache filename extension
  std::uint32_t maxNetworkZoom = MAPBOX_DEFAULT_MAX_ZOOM;
  std::filesystem::path cacheRoot; // local tile store; REQUIRED non-empty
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

// Shared on-disk tile path convention: root / level / x / (y + extension); local cache layout.
std::filesystem::path tileFilePath(const std::filesystem::path& root, NodeCoords coords, std::string_view extension);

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
  bool leaseCacheFile(const std::filesystem::path& path);
  void releaseCacheFile(const std::filesystem::path& path);
  void discardCacheFile(const std::filesystem::path& path);
  TileFetchPoolStats stats() const;

private:
  struct Transfer;

  static std::size_t writeCallback(char* data, std::size_t size, std::size_t count, void* userdata);

  void workerLoop(std::stop_token stopToken);
  void drainRequestQueue();
  void startTransfer(TileFetchRequest request, const std::filesystem::path& cachePath);
  void drainCompletedTransfers();
  void pushResult(TileFetchResult result);
  void indexCache();
  void addCacheFile(const std::filesystem::path& path, std::size_t bytes);
  void logAuthThrottled();

  TileFetchConfig config_;

  CURLM* multi_ = nullptr;
  std::vector<std::unique_ptr<Transfer>> transfers_;
  std::atomic<bool> curlInitialized_{false};

  std::jthread worker_;
  std::atomic<bool> started_{false};
  std::atomic<bool> closed_{false};

  BoundedQueue<TileFetchRequest> requests_;
  BoundedQueue<TileFetchResult> results_;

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

  struct CacheEntry
  {
    std::size_t bytes = 0;
    std::size_t leases = 0;
  };
  std::mutex cacheMutex_;
  std::unordered_map<std::filesystem::path, CacheEntry> cacheIndex_;
};

} // namespace atl
