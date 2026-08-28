#include "tile_loader.hpp"

#include "tile_generator.hpp"
#include "utils.hpp"

#include <turbojpeg.h>

#include <algorithm>
#include <fstream>
#include <functional>
#include <span>
#include <utility>

namespace flb
{

namespace
{

std::vector<std::byte> loadFileBinary(const std::filesystem::path& path)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate | std::ios::in);
  if (!file.is_open())
  {
    return {};
  }

  const std::streamsize size = file.tellg();
  file.seekg(0, std::ios::beg);

  std::vector<std::byte> buffer(static_cast<std::size_t>(size));
  if (!file.read(reinterpret_cast<char*>(buffer.data()), size))
  {
    return {};
  }

  return buffer;
}

// Decompresses a 256x256 JPEG to RGBA; false on any failure.
bool loadJPG(tjhandle handle, const std::span<std::byte> jpegData, const std::span<std::byte> outTexture)
{
  if (handle == NULL)
  {
    SDL_Log("loadJPG failed: decompressor handle is NULL");
    return false;
  }

  if (tj3DecompressHeader(handle, reinterpret_cast<unsigned char*>(jpegData.data()), jpegData.size()) != 0)
  {
    SDL_Log("tj3DecompressHeader failed: %s", tj3GetErrorStr(handle));
    return false;
  }

  const int width = tj3Get(handle, TJPARAM_JPEGWIDTH);
  const int height = tj3Get(handle, TJPARAM_JPEGHEIGHT);
  if (width != 256 || height != 256)
  {
    SDL_Log("loadJPG failed: unexpected image size %dx%d (expected 256x256)", width, height);
    return false;
  }

  const std::size_t requiredBytes = static_cast<std::size_t>(width) * height * 4;
  if (outTexture.size() < requiredBytes)
  {
    SDL_Log("loadJPG failed: output buffer too small");
    return false;
  }

  if (
    tj3Decompress8(
      handle,
      reinterpret_cast<unsigned char*>(jpegData.data()),
      jpegData.size(),
      reinterpret_cast<unsigned char*>(outTexture.data()),
      0,
      TJPF_RGBX) != 0)
  {
    SDL_Log("tj3Decompress8 failed: %s", tj3GetErrorStr(handle));
    return false;
  }

  return true;
}

} // namespace

TileLoader::TileLoader(std::filesystem::path tileRoot, std::size_t workerCount)
    : tileRoot_(std::move(tileRoot)), workerCount_(std::max<std::size_t>(2, workerCount)),
      cooldownTicks_(static_cast<TimePoint>(FAILURE_COOLDOWN_SECONDS * frequency))
{
}

TileLoader::~TileLoader() { stop(); }

void TileLoader::start()
{
  bool expected = false;
  if (!started_.compare_exchange_strong(expected, true))
  {
    return;
  }

  workers_.reserve(workerCount_);
  for (std::size_t i = 0; i < workerCount_; ++i)
  {
    workers_.emplace_back(std::bind_front(&TileLoader::workerLoop, this));
  }
}

void TileLoader::stop()
{
  stopped_.store(true, std::memory_order_relaxed);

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

  // Drop undrained results; teardown will not poll again.
  TileResult discarded;
  while (results_.try_dequeue(discarded))
  {
  }
}

bool TileLoader::request(NodeCoords coords)
{
  if (stopped_.load(std::memory_order_relaxed))
  {
    return false;
  }

  if (outstanding_.load(std::memory_order_relaxed) >= MAX_OUTSTANDING)
  {
    droppedAtCap_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  // Dedup in flight; marker erased only at drain.
  if (!inFlight_.insert(coords).second)
  {
    return false;
  }

  requests_.enqueue(coords);
  workAvailable_.release(1);
  outstanding_.fetch_add(1, std::memory_order_relaxed);
  enqueued_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

std::optional<TileResult> TileLoader::tryPopResult()
{
  TileResult result;
  if (!results_.try_dequeue(result))
  {
    return std::nullopt;
  }
  return result;
}

void TileLoader::onResultConsumed(NodeCoords coords, bool ok, TimePoint now)
{
  // Decrement only when a real marker was cleared.
  if (inFlight_.erase(coords) > 0)
  {
    outstanding_.fetch_sub(1, std::memory_order_relaxed);
  }

  if (!ok)
  {
    if (failedCooldown_.size() >= COOLDOWN_SET_LIMIT)
    {
      failedCooldown_.clear();
    }
    failedCooldown_[coords] = now;
  }
}

bool TileLoader::shouldRequest(NodeCoords coords, TimePoint now) const
{
  const auto it = failedCooldown_.find(coords);
  if (it == failedCooldown_.end())
  {
    return true;
  }
  return now - it->second >= cooldownTicks_;
}

std::size_t TileLoader::defaultWorkerCount()
{
  // clamp(hw - 1, 2, 4)
  const unsigned int hw = std::max(1u, std::thread::hardware_concurrency());
  return static_cast<std::size_t>(std::clamp(hw - 1u, 2u, 4u));
}

void TileLoader::workerLoop(std::stop_token stopToken)
{
  tjhandle handle = tj3Init(TJINIT_DECOMPRESS);
  if (handle == NULL)
  {
    SDL_Log("TileLoader worker: tj3Init failed: %s", tj3GetErrorStr(NULL));
  }

  while (!stopToken.stop_requested())
  {
    NodeCoords coords;
    if (requests_.try_dequeue(coords))
    {
      // Best-effort; a missed token is recovered by the 50 ms poll below.
      workAvailable_.try_acquire();

      TileResult result{coords, {}};
      auto rawFile = loadFileBinary(getTilePath(tileRoot_, coords));
      if (!rawFile.empty() && handle != NULL)
      {
        result.rgba.resize(TILE_RGBA_SIZE);
        if (loadJPG(handle, std::span<std::byte>(rawFile), std::span<std::byte>(result.rgba)))
        {
          successes_.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
          result.rgba.clear();
          failures_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      else
      {
        failures_.fetch_add(1, std::memory_order_relaxed);
      }

      results_.enqueue(std::move(result));
    }
    else if (!workAvailable_.try_acquire_for(POLL_INTERVAL))
    {
    }
  }

  if (handle != NULL)
  {
    tj3Destroy(handle);
  }
}

} // namespace flb
