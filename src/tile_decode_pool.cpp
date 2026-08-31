#include "tile_decode_pool.hpp"

#include "wuffs-snapshot.c"

#include <turbojpeg.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <utility>

namespace atl
{

namespace
{

constexpr std::array<std::byte, 8> PNG_SIGNATURE{
  std::byte{0x89}, std::byte{0x50}, std::byte{0x4E}, std::byte{0x47},
  std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};

TileLoadError decodePng(const std::vector<std::byte>& png, std::vector<std::byte>& outRgba)
{
  // The C library is built in the atlasium_wuffs TU; here the snapshot exposes an
  // opaque struct (deleted default ctor), so the decoder must be heap allocated.
  wuffs_png__decoder* decoder = wuffs_png__decoder__alloc(); // allocated + initialized
  if (decoder == nullptr)
  {
    return TileLoadError::DecoderUnavailable;
  }
  wuffs_base__status status;

  // ptr_u8__reader takes a non-const pointer by API; a reader never writes.
  wuffs_base__io_buffer src = wuffs_base__ptr_u8__reader(
    const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(png.data())), png.size(), true);
  wuffs_base__image_config config;
  status = wuffs_png__decoder__decode_image_config(decoder, &config, &src);
  if (!wuffs_base__status__is_ok(&status))
  {
    std::free(decoder);
    return TileLoadError::Decode; // covers corrupt and truncated input (io buffer is closed)
  }
  if (
    wuffs_base__pixel_config__width(&config.pixcfg) != TILE_PIXEL_WIDTH ||
    wuffs_base__pixel_config__height(&config.pixcfg) != TILE_PIXEL_HEIGHT)
  {
    std::free(decoder);
    return TileLoadError::InvalidImageSize;
  }
  wuffs_base__pixel_config__set(
    &config.pixcfg, WUFFS_BASE__PIXEL_FORMAT__RGBA_NONPREMUL, WUFFS_BASE__PIXEL_SUBSAMPLING__NONE,
    TILE_PIXEL_WIDTH, TILE_PIXEL_HEIGHT);

  const uint64_t workbufLen = wuffs_png__decoder__workbuf_len(decoder).max_incl;
  if (workbufLen > MAX_COMPRESSED_TILE_BYTES)
  {
    std::free(decoder);
    return TileLoadError::DecoderUnavailable; // defensive cap; 0 expected for a closed in-memory source
  }
  std::vector<uint8_t> workbuf(workbufLen);
  const wuffs_base__slice_u8 workSlice =
    workbuf.empty() ? wuffs_base__empty_slice_u8() : wuffs_base__make_slice_u8(workbuf.data(), workbuf.size());

  outRgba.resize(TILE_RGBA_BYTES);
  wuffs_base__pixel_buffer pixels;
  status = wuffs_base__pixel_buffer__set_from_slice(
    &pixels, &config.pixcfg,
    wuffs_base__make_slice_u8(reinterpret_cast<uint8_t*>(outRgba.data()), outRgba.size()));
  if (wuffs_base__status__is_ok(&status))
  {
    status = wuffs_png__decoder__decode_frame(
      decoder, &pixels, &src, WUFFS_BASE__PIXEL_BLEND__SRC, workSlice, nullptr);
  }
  if (!wuffs_base__status__is_ok(&status))
  {
    std::free(decoder);
    outRgba.clear();
    return TileLoadError::Decode;
  }
  std::free(decoder);
  return TileLoadError::None;
}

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

  std::vector<std::byte> compressed(compressedBytes);
  if (
    compressedBytes > 0 &&
    !file.read(reinterpret_cast<char*>(compressed.data()), static_cast<std::streamsize>(compressedBytes)))
  {
    result.error = TileLoadError::FileRead;
    return result;
  }

  if (
    compressedBytes >= PNG_SIGNATURE.size() &&
    std::equal(PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), compressed.begin()))
  {
    result.error = decodePng(compressed, result.rgba);
    return result;
  }

  if (decompressor == NULL)
  {
    result.error = TileLoadError::DecoderUnavailable;
    return result;
  }

  if (
    tj3DecompressHeader(
      decompressor, reinterpret_cast<const unsigned char*>(compressed.data()), compressed.size()) != 0)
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
      reinterpret_cast<const unsigned char*>(compressed.data()),
      compressed.size(),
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
