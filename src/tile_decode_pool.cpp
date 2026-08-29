#include "tile_decode_pool.hpp"

#include <turbojpeg.h>

#include <algorithm>
#include <fstream>
#include <utility>

namespace atl
{

namespace
{

std::filesystem::path tilePath(const std::filesystem::path& root, const NodeCoords& coords)
{
  return root / std::to_string(coords.level) / std::to_string(coords.x) / (std::to_string(coords.y) + ".jpeg");
}

TileLoadResult decodeTile(tjhandle decompressor, const std::filesystem::path& root, TileLoadRequest request)
{
  TileLoadResult result{
    .coords = request.coords, .generation = request.generation, .error = TileLoadError::None, .rgba = {}};

  std::ifstream file(tilePath(root, request.coords), std::ios::binary | std::ios::ate | std::ios::in);
  if (!file.is_open())
  {
    result.error = TileLoadError::FileOpen;
    return result;
  }

  const std::streampos end = file.tellg();
  if (end < 0)
  {
    result.error = TileLoadError::FileRead;
    return result;
  }

  const std::size_t compressedBytes = static_cast<std::size_t>(end);
  if (compressedBytes > MAX_COMPRESSED_TILE_BYTES)
  {
    result.error = TileLoadError::FileTooLarge;
    return result;
  }

  file.seekg(0, std::ios::beg);
  if (!file)
  {
    result.error = TileLoadError::FileRead;
    return result;
  }

  std::vector<std::byte> jpeg(compressedBytes);
  if (
    compressedBytes > 0 &&
    !file.read(reinterpret_cast<char*>(jpeg.data()), static_cast<std::streamsize>(compressedBytes)))
  {
    result.error = TileLoadError::FileRead;
    return result;
  }

  if (decompressor == NULL)
  {
    result.error = TileLoadError::DecoderUnavailable;
    return result;
  }

  if (tj3DecompressHeader(decompressor, reinterpret_cast<const unsigned char*>(jpeg.data()), jpeg.size()) != 0)
  {
    result.error = TileLoadError::Decode;
    return result;
  }

  const int width = tj3Get(decompressor, TJPARAM_JPEGWIDTH);
  const int height = tj3Get(decompressor, TJPARAM_JPEGHEIGHT);
  if (width != static_cast<int>(TILE_PIXEL_WIDTH) || height != static_cast<int>(TILE_PIXEL_HEIGHT))
  {
    result.error = TileLoadError::InvalidImageSize;
    return result;
  }

  result.rgba.resize(TILE_RGBA_BYTES);
  if (
    tj3Decompress8(
      decompressor,
      reinterpret_cast<const unsigned char*>(jpeg.data()),
      jpeg.size(),
      reinterpret_cast<unsigned char*>(result.rgba.data()),
      0,
      TJPF_RGBA) != 0)
  {
    result.rgba.clear();
    result.error = TileLoadError::Decode;
  }

  return result;
}

} // namespace

TileDecodePool::TileDecodePool(std::filesystem::path tileRoot, std::size_t workerCount, TileDecodePoolLimits limits)
    : tileRoot_(std::move(tileRoot)), workerCount_(std::max<std::size_t>(1, workerCount)), limits_(limits)
{
  limits_.maxQueuedRequests = std::max<std::size_t>(1, limits_.maxQueuedRequests);
  limits_.maxQueuedResults = std::max<std::size_t>(1, limits_.maxQueuedResults);
  limits_.maxDecodedResultBytes = std::max<std::size_t>(TILE_RGBA_BYTES, limits_.maxDecodedResultBytes);
}

TileDecodePool::~TileDecodePool() { stop(); }

void TileDecodePool::start()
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

  workers_.reserve(workerCount_);
  for (std::size_t i = 0; i < workerCount_; ++i)
  {
    workers_.emplace_back([this](std::stop_token stopToken) { workerLoop(stopToken); });
  }
}

void TileDecodePool::stop()
{
  closed_.store(true, std::memory_order_release);
  for (auto& worker : workers_)
  {
    worker.request_stop();
  }
  requestCv_.notify_all();
  resultCv_.notify_all();

  for (auto& worker : workers_)
  {
    if (worker.joinable())
    {
      worker.join();
    }
  }
  workers_.clear();

  {
    std::lock_guard lock(requestMutex_);
    requests_.clear();
  }
  {
    std::lock_guard lock(resultMutex_);
    results_.clear();
    queuedResultBytes_ = 0;
  }
}

bool TileDecodePool::trySubmit(TileLoadRequest request)
{
  if (!started_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire))
  {
    return false;
  }

  {
    std::lock_guard lock(requestMutex_);
    if (closed_.load(std::memory_order_acquire) || requests_.size() >= limits_.maxQueuedRequests)
    {
      droppedRequests_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    requests_.push_back(request);
  }

  submitted_.fetch_add(1, std::memory_order_relaxed);
  requestCv_.notify_one();
  return true;
}

std::optional<TileLoadResult> TileDecodePool::tryPopResult()
{
  std::optional<TileLoadResult> result;
  {
    std::lock_guard lock(resultMutex_);
    if (results_.empty())
    {
      return std::nullopt;
    }

    const std::size_t bytes = results_.front().rgba.size();
    result.emplace(std::move(results_.front()));
    results_.pop_front();
    queuedResultBytes_ -= bytes;
  }
  resultCv_.notify_one();
  return result;
}

std::size_t TileDecodePool::queuedRequestCount() const
{
  std::lock_guard lock(requestMutex_);
  return requests_.size();
}

std::size_t TileDecodePool::queuedResultCount() const
{
  std::lock_guard lock(resultMutex_);
  return results_.size();
}

std::size_t TileDecodePool::queuedResultBytes() const
{
  std::lock_guard lock(resultMutex_);
  return queuedResultBytes_;
}

std::size_t TileDecodePool::defaultWorkerCount()
{
  const unsigned int hardwareThreads = std::max(1u, std::thread::hardware_concurrency());
  return static_cast<std::size_t>(std::clamp(hardwareThreads - 1u, 2u, 4u));
}

void TileDecodePool::workerLoop(std::stop_token stopToken)
{
  tjhandle decompressor = tj3Init(TJINIT_DECOMPRESS);

  while (!stopToken.stop_requested())
  {
    TileLoadRequest request;
    {
      std::unique_lock lock(requestMutex_);
      requestCv_.wait(
        lock, stopToken, [this] { return closed_.load(std::memory_order_acquire) || !requests_.empty(); });
      if (stopToken.stop_requested() || closed_.load(std::memory_order_acquire))
      {
        break;
      }

      request = std::move(requests_.front());
      requests_.pop_front();
    }

    TileLoadResult result = decodeTile(decompressor, tileRoot_, request);
    const bool successful = result.ok();
    if (successful)
    {
      successes_.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
      failures_.fetch_add(1, std::memory_order_relaxed);
    }

    const std::size_t resultBytes = result.rgba.size();
    {
      std::unique_lock lock(resultMutex_);
      resultCv_.wait(
        lock,
        stopToken,
        [this, successful, resultBytes]
        {
          return closed_.load(std::memory_order_acquire) ||
                 (results_.size() < limits_.maxQueuedResults &&
                  (!successful || queuedResultBytes_ + resultBytes <= limits_.maxDecodedResultBytes));
        });
      if (stopToken.stop_requested() || closed_.load(std::memory_order_acquire))
      {
        break;
      }

      results_.push_back(std::move(result));
      queuedResultBytes_ += resultBytes;
    }
  }

  if (decompressor != NULL)
  {
    tj3Destroy(decompressor);
  }
}

} // namespace atl
