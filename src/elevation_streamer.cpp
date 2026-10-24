#include "elevation_streamer.hpp"

#include "time.hpp"

#include <charconv>
#include <system_error>
#include <utility>

namespace atl
{

namespace
{
bool parseUnsigned(std::string_view text, std::uint32_t& value)
{
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}
} // namespace

void ElevationStreamer::init(std::size_t workerCount, TileFetchConfig fetchConfig)
{
  const std::size_t resultCount = std::max<std::size_t>(1, decodeResultBudgetBytes_ / TILE_RGBA_BYTES);
  initPools(
    workerCount,
    std::move(fetchConfig),
    "terrarium_cache",
    {.maxQueuedRequests = resultCount * 4, .maxQueuedResults = resultCount});
  indexCache();
}

void ElevationStreamer::start() { startPools(); }

void ElevationStreamer::stop()
{
  for (const auto& [_, decode] : decoding_)
  {
    fetchPool_.releaseCacheFile(decode.path);
  }
  for (const auto& [_, path] : readyLeases_)
  {
    fetchPool_.releaseCacheFile(path);
  }
  stopPools([](const DiskTile&) { });
  available_.clear();
  readyLeases_.clear();
  cooldowns_.clear();
  decoding_.clear();
  decodedOnce_.clear();
  transientDecodeBytes_ = 0;
  decodedNotFound_ = 0;
}

bool ElevationStreamer::canRequest(NodeCoords coords, TimePoint current) const
{
  if (available_.contains(coords) || decoding_.contains(coords))
  {
    return false;
  }
  const auto cooldown = cooldowns_.find(coords);
  return cooldown == cooldowns_.end() || current >= cooldown->second;
}

void ElevationStreamer::submit(std::span<const TileRequest> requests, TimePoint current)
{
  for (const TileRequest& request : requests)
  {
    if (!canRequest(request.coords, current))
    {
      continue;
    }
    const std::optional<std::uint64_t> generation = assets_.beginRequest(request.coords, current);
    if (!generation.has_value())
    {
      continue;
    }
    if (!fetchPool_.trySubmit({.coords = request.coords, .generation = *generation}))
    {
      assets_.cancelRequest(request.coords, *generation);
      ++queueDrops_;
      continue;
    }
    ++submitted_;
  }
}

void ElevationStreamer::drainResults(TimePoint current)
{
  drainFetched(
    current,
    [this, current](TileFetchResult&& fetched)
    {
      if (!fetched.ok())
      {
        noteFailure(fetched.coords, fetched.generation, retryClassFor(fetched.error), current);
        return;
      }

      if (!fetched.cacheLease && !fetchPool_.leaseCacheFile(fetched.path))
      {
        noteFailure(fetched.coords, fetched.generation, TileRetryClass::Transient, current);
        return;
      }
      if (const auto previous = readyLeases_.find(fetched.coords); previous != readyLeases_.end())
      {
        fetchPool_.releaseCacheFile(previous->second);
      }
      readyLeases_.insert_or_assign(fetched.coords, fetched.path);
      available_.insert_or_assign(fetched.coords, std::move(fetched.path));
      assets_.cancelRequest(fetched.coords, fetched.generation);
    });
}

bool ElevationStreamer::requestDecode(NodeCoords source)
{
  const auto sourcePath = available_.find(source);
  if (sourcePath == available_.end() || decoding_.contains(source))
  {
    return false;
  }
  if (++decodeGeneration_ == 0)
  {
    ++decodeGeneration_;
  }
  const std::filesystem::path path = sourcePath->second;
  const auto readyLease = readyLeases_.find(source);
  const bool ownsReadyLease = readyLease != readyLeases_.end();
  if (ownsReadyLease)
  {
    readyLeases_.erase(readyLease);
  }
  else if (!fetchPool_.leaseCacheFile(path))
  {
    // The indexed cache entry disappeared outside normal cache ownership. Drop the stale path
    // now; the next planner pass will request it again rather than repeatedly decoding a missing
    // file.
    available_.erase(sourcePath);
    return false;
  }
  if (!decodePool_.trySubmit({.coords = source, .generation = decodeGeneration_, .path = sourcePath->second}))
  {
    fetchPool_.releaseCacheFile(path);
    ++queueDrops_;
    return false;
  }
  decoding_.emplace(source, DecodeState{.generation = decodeGeneration_, .path = path});
  return true;
}

TileStreamStats ElevationStreamer::stats() const
{
  TileStreamStats stats = commonStats();
  // Terrain sources live on disk. `resident` / `residentBytes` deliberately remain zero so HUD
  // consumers never mistake source availability for retained CPU heightfields.
  stats.readyOnDisk = available_.size();
  stats.transientDecodeBytes = transientDecodeBytes_;
  stats.queuedRebuilds = decoding_.size();
  stats.redecodes = redecodes_;
  stats.obsoleteWork = obsoleteWork_;
  // Valid all-zero Terrarium PNGs are coverage gaps, equivalent to a 404, but they originate
  // after decode rather than in the fetch pool.
  stats.notFound += decodedNotFound_;
  return stats;
}

void ElevationStreamer::indexCache()
{
  std::error_code ec;
  for (std::filesystem::recursive_directory_iterator it(
         cacheRoot_, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator();
       it.increment(ec))
  {
    if (!it->is_regular_file(ec) || it->path().extension() != ".png")
    {
      continue;
    }
    const std::filesystem::path relative = std::filesystem::relative(it->path(), cacheRoot_, ec);
    if (ec)
    {
      ec.clear();
      continue;
    }
    const std::filesystem::path parent = relative.parent_path();
    const std::filesystem::path levelPath = parent.parent_path();
    if (parent.empty() || levelPath.empty())
    {
      continue;
    }
    std::uint32_t level = 0;
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    const std::string yName = relative.stem().string();
    if (
      !parseUnsigned(levelPath.filename().string(), level) || !parseUnsigned(parent.filename().string(), x) ||
      !parseUnsigned(yName, y))
    {
      continue;
    }
    const NodeCoords coords{level, x, y};
    available_.insert_or_assign(coords, it->path());
  }
}

} // namespace atl
