#include "tile_decode_pool.hpp"

#include <turbojpeg.h>

#include <algorithm>
#include <cassert>
#include <fstream>
#include <utility>

namespace atl
{

namespace
{

TileLoadResult decodeTile(tjhandle decompressor, TileLoadRequest request)
{
  TileLoadResult result{
    .coords = request.coords, .generation = request.generation, .error = TileLoadError::None, .rgba = {}};

  assert(!request.path.empty());
  std::ifstream file(request.path, std::ios::binary | std::ios::ate | std::ios::in);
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

void TileDecodePool::init(std::size_t workerCount, TileDecodePoolLimits limits)
{
  workerCount_ = std::max<std::size_t>(1, workerCount);
  requests_.init(limits.maxQueuedRequests);
  results_.init(limits.maxQueuedResults);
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
  requests_.close();
  results_.close();
  for (auto& worker : workers_)
  {
    worker.request_stop();
  }
  for (auto& worker : workers_)
  {
    if (worker.joinable())
    {
      worker.join();
    }
  }
  workers_.clear();
  requests_.clear();
  results_.clear();
}

bool TileDecodePool::trySubmit(TileLoadRequest request)
{
  if (!started_.load(std::memory_order_acquire) || closed_.load(std::memory_order_acquire))
  {
    return false;
  }

  if (!requests_.tryPush(std::move(request)))
  {
    droppedRequests_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  submitted_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

std::optional<TileLoadResult> TileDecodePool::tryPopResult() { return results_.tryPop(); }

std::size_t TileDecodePool::queuedRequestCount() const { return requests_.size(); }

std::size_t TileDecodePool::queuedResultCount() const { return results_.size(); }

std::size_t TileDecodePool::defaultWorkerCount()
{
  const unsigned int hardwareThreads = std::max(1u, std::thread::hardware_concurrency());
  return static_cast<std::size_t>(std::clamp(hardwareThreads - 1u, 2u, 4u));
}

void TileDecodePool::workerLoop(std::stop_token stopToken)
{
  tjhandle decompressor = tj3Init(TJINIT_DECOMPRESS);
  for (;;)
  {
    std::optional<TileLoadRequest> request = requests_.waitPop(stopToken);
    if (!request.has_value())
    {
      break;
    }
    TileLoadResult result = decodeTile(decompressor, *request);
    if (result.ok())
    {
      successes_.fetch_add(1, std::memory_order_relaxed);
    }
    else
    {
      failures_.fetch_add(1, std::memory_order_relaxed);
    }
    if (!results_.pushBlocking(std::move(result), stopToken))
    {
      break;
    }
  }
  if (decompressor != NULL)
  {
    tj3Destroy(decompressor);
  }
}

} // namespace atl
