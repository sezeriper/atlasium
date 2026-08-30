#include "tile_fetch_pool.hpp"

#include "tile_streaming_types.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <fstream>
#include <utility>

namespace atl
{

namespace
{
constexpr std::uint64_t AUTH_LOG_THROTTLE_SECONDS = 10;
}

std::filesystem::path tileFilePath(const std::filesystem::path& root, NodeCoords coords)
{
  return root / std::to_string(coords.level) / std::to_string(coords.x) / (std::to_string(coords.y) + ".jpeg");
}

struct TileFetchPool::Transfer
{
  TileFetchRequest request;
  std::filesystem::path tmpPath;
  std::filesystem::path finalPath;
  std::ofstream file;
  std::size_t bytes = 0;
  CURL* easy = nullptr;
};

void TileFetchPool::init(TileFetchConfig config, TileFetchPoolLimits limits)
{
  assert(!config.cacheRoot.empty());
  config_ = std::move(config);
  limits_ = limits;
  limits_.maxQueuedRequests = std::max<std::size_t>(1, limits_.maxQueuedRequests);
  limits_.maxQueuedResults = std::max<std::size_t>(1, limits_.maxQueuedResults);

  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
  {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "curl_global_init failed; network tile fetches disabled");
    return;
  }
  curlInitialized_.store(true, std::memory_order_release);

  multi_ = curl_multi_init();
  if (multi_ == nullptr)
  {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "curl_multi_init failed; network tile fetches disabled");
    curl_global_cleanup();
    curlInitialized_.store(false, std::memory_order_release);
    return;
  }
  curl_multi_setopt(multi_, CURLMOPT_MAX_TOTAL_CONNECTIONS, 16L);
  curl_multi_setopt(multi_, CURLMOPT_MAX_HOST_CONNECTIONS, 16L);

  // Cache hygiene: delete leftover temp files, then sum and prune to the byte cap.
  std::size_t total = 0;
  std::error_code ec;
  for (std::filesystem::recursive_directory_iterator it(
         config_.cacheRoot, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator();
       it.increment(ec))
  {
    if (!it->is_regular_file(ec))
    {
      continue;
    }
    if (it->path().extension() == ".tmp")
    {
      std::filesystem::remove(it->path(), ec);
      continue;
    }
    total += static_cast<std::size_t>(it->file_size(ec));
  }
  currentCacheBytes_.store(total, std::memory_order_release);
  pruneCacheIfNeeded();
}

TileFetchPool::TileFetchPool() = default;

TileFetchPool::~TileFetchPool() { stop(); }

void TileFetchPool::start()
{
  if (closed_.load(std::memory_order_acquire))
  {
    return;
  }

  bool expected = false;
  if (!started_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
  {
    return;
  }

  worker_ = std::jthread([this](std::stop_token stopToken) { workerLoop(stopToken); });
}

void TileFetchPool::stop()
{
  closed_.store(true, std::memory_order_release);
  requestCv_.notify_all();
  resultCv_.notify_all();

  if (worker_.joinable())
  {
    worker_.request_stop();
    worker_.join();
  }

  // Worker is done; every transfer still registered is freed here (its tmp file removed).
  for (auto& transfer : transfers_)
  {
    std::error_code ec;
    std::filesystem::remove(transfer->tmpPath, ec);
    if (transfer->easy != nullptr && multi_ != nullptr)
    {
      curl_multi_remove_handle(multi_, transfer->easy);
      curl_easy_cleanup(transfer->easy);
    }
  }
  transfers_.clear();
  if (multi_ != nullptr)
  {
    curl_multi_cleanup(multi_);
    multi_ = nullptr;
  }
  if (curlInitialized_.exchange(false, std::memory_order_acq_rel))
  {
    curl_global_cleanup();
  }

  {
    std::lock_guard lock(requestMutex_);
    requests_.clear();
  }
  {
    std::lock_guard lock(resultMutex_);
    results_.clear();
  }
}

bool TileFetchPool::trySubmit(TileFetchRequest request)
{
  if (!started_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire))
  {
    return false;
  }

  {
    std::lock_guard lock(requestMutex_);
    if (closed_.load(std::memory_order_acquire) || requests_.size() >= limits_.maxQueuedRequests)
    {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    requests_.push_back(request);
  }

  submitted_.fetch_add(1, std::memory_order_relaxed);
  requestCv_.notify_one();
  return true;
}

std::optional<TileFetchResult> TileFetchPool::tryPopResult()
{
  std::optional<TileFetchResult> result;
  {
    std::lock_guard lock(resultMutex_);
    if (results_.empty())
    {
      return std::nullopt;
    }

    result.emplace(std::move(results_.front()));
    results_.pop_front();
  }
  resultCv_.notify_one();
  return result;
}

TileFetchPoolStats TileFetchPool::stats() const
{
  std::size_t queuedRequests = 0;
  {
    std::lock_guard lock(requestMutex_);
    queuedRequests = requests_.size();
  }

  return {
    .submitted = submitted_.load(std::memory_order_relaxed),
    .cacheHits = cacheHits_.load(std::memory_order_relaxed),
    .networkRequests = networkRequests_.load(std::memory_order_relaxed),
    .networkBytes = networkBytes_.load(std::memory_order_relaxed),
    .cacheWrites = cacheWrites_.load(std::memory_order_relaxed),
    .notFound = notFound_.load(std::memory_order_relaxed),
    .failures = failures_.load(std::memory_order_relaxed),
    .dropped = dropped_.load(std::memory_order_relaxed),
    .outstanding = queuedRequests + activeTransfers_.load(std::memory_order_relaxed),
    .cacheBytes = currentCacheBytes_.load(std::memory_order_relaxed),
  };
}

std::size_t TileFetchPool::writeCallback(char* data, std::size_t size, std::size_t count, void* userdata)
{
  Transfer* transfer = static_cast<Transfer*>(userdata);
  const std::size_t bytes = size * count;
  if (transfer->bytes + bytes > MAX_COMPRESSED_TILE_BYTES)
  {
    return 0; // abort the transfer
  }
  transfer->file.write(data, static_cast<std::streamsize>(bytes));
  if (!transfer->file)
  {
    return 0;
  }
  transfer->bytes += bytes;
  return bytes;
}

void TileFetchPool::workerLoop(std::stop_token stopToken)
{
  while (!stopToken.stop_requested())
  {
    if (multi_ != nullptr)
    {
      curl_multi_poll(multi_, nullptr, 0, 50, nullptr);
      drainRequestQueue();
      int runningTransfers = 0;
      curl_multi_perform(multi_, &runningTransfers);
      drainCompletedTransfers();
    }
    else
    {
      drainRequestQueue();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (stopToken.stop_requested() || closed_.load(std::memory_order_acquire))
    {
      break;
    }
  }
}

void TileFetchPool::drainRequestQueue()
{
  for (;;)
  {
    TileFetchRequest request;
    {
      std::lock_guard lock(requestMutex_);
      if (requests_.empty())
      {
        break;
      }
      request = std::move(requests_.front());
      requests_.pop_front();
    }

    if (multi_ == nullptr)
    {
      failures_.fetch_add(1, std::memory_order_relaxed);
      pushResult(
        {.coords = request.coords, .generation = request.generation, .error = TileFetchError::Network});
      continue;
    }

    const std::filesystem::path cachePath = tileFilePath(config_.cacheRoot, request.coords);
    std::error_code ec;
    if (std::filesystem::is_regular_file(cachePath, ec))
    {
      cacheHits_.fetch_add(1, std::memory_order_relaxed);
      pushResult({.coords = request.coords, .generation = request.generation, .path = cachePath});
      continue;
    }

    if (request.coords.level > config_.maxNetworkZoom)
    {
      notFound_.fetch_add(1, std::memory_order_relaxed);
      pushResult(
        {.coords = request.coords, .generation = request.generation, .error = TileFetchError::NotFound});
      continue;
    }

    if (config_.accessToken.empty() && config_.urlTemplate.empty())
    {
      notFound_.fetch_add(1, std::memory_order_relaxed);
      pushResult(
        {.coords = request.coords, .generation = request.generation, .error = TileFetchError::NotFound});
      continue;
    }

    startTransfer(request, cachePath);
  }
}

void TileFetchPool::startTransfer(TileFetchRequest request, const std::filesystem::path& cachePath)
{
  std::error_code ec;
  std::filesystem::create_directories(cachePath.parent_path(), ec);
  if (ec)
  {
    failures_.fetch_add(1, std::memory_order_relaxed);
    pushResult(
      {.coords = request.coords, .generation = request.generation, .error = TileFetchError::CacheWrite});
    return;
  }

  const std::string url = config_.urlTemplate.empty()
                            ? mapboxTileUrl(config_.tilesetId, config_.accessToken, request.coords)
                            : substituteUrlTemplate(
                                config_.urlTemplate, request.coords, config_.tilesetId, config_.accessToken);

  auto transfer = std::make_unique<Transfer>();
  transfer->request = request;
  transfer->finalPath = cachePath;
  transfer->tmpPath = cachePath;
  transfer->tmpPath += ".tmp";
  transfer->file.open(transfer->tmpPath, std::ios::binary | std::ios::trunc);
  if (!transfer->file.is_open())
  {
    failures_.fetch_add(1, std::memory_order_relaxed);
    pushResult(
      {.coords = request.coords, .generation = request.generation, .error = TileFetchError::CacheWrite});
    return;
  }

  CURL* easy = curl_easy_init();
  if (easy == nullptr)
  {
    transfer->file.close();
    std::filesystem::remove(transfer->tmpPath, ec);
    failures_.fetch_add(1, std::memory_order_relaxed);
    pushResult({.coords = request.coords, .generation = request.generation, .error = TileFetchError::Network});
    return;
  }
  transfer->easy = easy;

  curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
  curl_easy_setopt(easy, CURLOPT_PRIVATE, transfer.get());
  curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &TileFetchPool::writeCallback);
  curl_easy_setopt(easy, CURLOPT_WRITEDATA, transfer.get());
  curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
  curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 30000L);
  curl_easy_setopt(easy, CURLOPT_USERAGENT, "atlasium/0.1");
  curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);

  curl_multi_add_handle(multi_, easy);
  transfers_.push_back(std::move(transfer));
  activeTransfers_.fetch_add(1, std::memory_order_relaxed);
}

void TileFetchPool::drainCompletedTransfers()
{
  if (multi_ == nullptr)
  {
    return;
  }

  int messagesLeft = 0;
  for (;;)
  {
    CURLMsg* message = curl_multi_info_read(multi_, &messagesLeft);
    if (message == nullptr)
    {
      break;
    }
    if (message->msg != CURLMSG_DONE)
    {
      continue;
    }

    CURL* easy = message->easy_handle;
    long status = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);

    const auto it = std::find_if(
      transfers_.begin(),
      transfers_.end(),
      [easy](const std::unique_ptr<Transfer>& transfer) { return transfer->easy == easy; });
    assert(it != transfers_.end());
    std::unique_ptr<Transfer> transfer = std::move(*it);
    transfers_.erase(it);

    curl_multi_remove_handle(multi_, easy);
    curl_easy_cleanup(easy);
    activeTransfers_.fetch_sub(1, std::memory_order_relaxed);

    const CURLcode result = message->data.result;
    // HTTP success reports 200; other protocols (e.g. file:// used by tests) report 0.
    if (result == CURLE_OK && (status == 200 || status == 0))
    {
      transfer->file.close();
      std::error_code ec;
      std::filesystem::rename(transfer->tmpPath, transfer->finalPath, ec);
      if (ec)
      {
        std::filesystem::remove(transfer->tmpPath, ec);
        failures_.fetch_add(1, std::memory_order_relaxed);
        pushResult(
          {.coords = transfer->request.coords,
           .generation = transfer->request.generation,
           .error = TileFetchError::CacheWrite});
        continue;
      }

      networkRequests_.fetch_add(1, std::memory_order_relaxed);
      networkBytes_.fetch_add(transfer->bytes, std::memory_order_relaxed);
      cacheWrites_.fetch_add(1, std::memory_order_relaxed);
      currentCacheBytes_.fetch_add(transfer->bytes, std::memory_order_relaxed);
      pruneCacheIfNeeded();
      pushResult({
        .coords = transfer->request.coords,
        .generation = transfer->request.generation,
        .path = transfer->finalPath,
      });
      continue;
    }

    transfer->file.close();
    std::error_code ec;
    std::filesystem::remove(transfer->tmpPath, ec);
    networkRequests_.fetch_add(1, std::memory_order_relaxed);

    TileFetchError error;
    if (result == CURLE_WRITE_ERROR)
    {
      error = TileFetchError::TooLarge;
      failures_.fetch_add(1, std::memory_order_relaxed);
    }
    else if (status == 404)
    {
      error = TileFetchError::NotFound;
      notFound_.fetch_add(1, std::memory_order_relaxed);
    }
    else if (status == 401 || status == 403)
    {
      error = TileFetchError::Auth;
      failures_.fetch_add(1, std::memory_order_relaxed);
      logAuthThrottled();
    }
    else if (status == 429)
    {
      error = TileFetchError::RateLimited;
      failures_.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
      error = TileFetchError::Network;
      failures_.fetch_add(1, std::memory_order_relaxed);
    }
    pushResult({.coords = transfer->request.coords, .generation = transfer->request.generation, .error = error});
  }
}

void TileFetchPool::pushResult(TileFetchResult result)
{
  std::unique_lock lock(resultMutex_);
  resultCv_.wait(
    lock,
    [this] { return closed_.load(std::memory_order_acquire) || results_.size() < limits_.maxQueuedResults; });
  if (closed_.load(std::memory_order_acquire))
  {
    return; // stopping; discard rather than grow unbounded
  }
  results_.push_back(std::move(result));
}

void TileFetchPool::pruneCacheIfNeeded()
{
  std::error_code ec;
  while (currentCacheBytes_.load(std::memory_order_acquire) > config_.maxCacheBytes)
  {
    std::filesystem::path oldest;
    std::filesystem::file_time_type oldestTime{};
    bool found = false;
    for (std::filesystem::recursive_directory_iterator it(
           config_.cacheRoot, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator();
         it.increment(ec))
    {
      if (!it->is_regular_file(ec))
      {
        continue;
      }
      if (it->path().extension() == ".tmp")
      {
        continue; // in-flight transfer intermediates are never evicted
      }
      const std::filesystem::file_time_type time = it->last_write_time(ec);
      if (ec)
      {
        continue;
      }
      if (!found || time < oldestTime)
      {
        oldest = it->path();
        oldestTime = time;
        found = true;
      }
    }
    if (!found)
    {
      break;
    }

    const std::uintmax_t size = std::filesystem::file_size(oldest, ec);
    std::filesystem::remove(oldest, ec);
    if (ec)
    {
      break; // removal failed; do not loop forever
    }
    const std::size_t removed = static_cast<std::size_t>(size);
    currentCacheBytes_.fetch_sub(removed, std::memory_order_relaxed);
  }
}

void TileFetchPool::logAuthThrottled()
{
  const TimePoint current = now();
  TimePoint last = lastAuthLogTime_.load(std::memory_order_acquire);
  if (current - last < static_cast<TimePoint>(frequency * AUTH_LOG_THROTTLE_SECONDS))
  {
    return;
  }
  if (!lastAuthLogTime_.compare_exchange_strong(last, current, std::memory_order_acq_rel))
  {
    return;
  }
  SDL_LogError(
    SDL_LOG_CATEGORY_APPLICATION,
    "Mapbox tile authentication failed (HTTP 401/403); check MAPBOX_ACCESS_TOKEN");
}

} // namespace atl
