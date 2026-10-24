#include "app.hpp"
#include "mapbox_tiles.hpp"
#include "math.hpp"
#include "terrarium.hpp"

#include <cstdlib>
#include <limits>

using namespace atl;

namespace
{
ui::OverlaySourceStats toOverlayStats(const TileStreamStats& stats)
{
  ui::OverlaySourceStats out;
  out.submitted = stats.submitted;
  out.loaded = stats.loaded;
  out.failures = stats.failures;
  out.dropped = stats.queueDrops;
  out.cacheHits = stats.cacheHits;
  out.cacheWrites = stats.cacheWrites;
  out.notFound = stats.notFound;
  out.networkRequests = stats.networkRequests;
  out.networkBytes = stats.networkBytes;
  out.resident = stats.resident;
  out.residentBytes = stats.residentBytes;
  out.cacheBytes = stats.cacheBytes;
  out.budgetBytes = stats.budgetBytes;
  out.reservedBytes = stats.reservedBytes;
  out.readyOnDisk = stats.readyOnDisk;
  out.transientDecodeBytes = stats.transientDecodeBytes;
  out.queuedRebuilds = stats.queuedRebuilds;
  out.redecodes = stats.redecodes;
  out.evictions = stats.evictions;
  out.capacityWaits = stats.capacityWaits;
  out.stagingBytes = stats.stagingBytes;
  out.stagingHighWaterBytes = stats.stagingHighWaterBytes;
  out.stagingBudgetBytes = stats.stagingBudgetBytes;
  return out;
}

ui::OverlayStats toOverlayStats(const TileManagerStats& stats)
{
  ui::OverlaySourceStats terrain = toOverlayStats(stats.terrain);
  terrain.geometryCount = stats.geometry.count;
  terrain.geometryBytes = stats.geometry.residentBytes;
  terrain.geometryBudgetBytes = stats.geometry.budgetBytes;
  terrain.evictions = stats.geometry.evictions;
  terrain.capacityWaits = stats.geometry.capacityWaits;
  return {.imagery = toOverlayStats(stats.imagery), .terrain = terrain};
}
} // namespace

bool SDLCALL App::lowMemoryWatch(void* userdata, SDL_Event* event)
{
  if (event->type == SDL_EVENT_LOW_MEMORY)
  {
    static_cast<App*>(userdata)->lowMemory_.store(true, std::memory_order_release);
  }
  return true;
}

SDL_FPoint App::toPixelCoordinates(float x, float y) const
{
  int logicalW = 0;
  int logicalH = 0;
  int pixelW = 0;
  int pixelH = 0;
  SDL_GetWindowSize(window.getPtr(), &logicalW, &logicalH);
  SDL_GetWindowSizeInPixels(window.getPtr(), &pixelW, &pixelH);
  const float sx = logicalW > 0 ? static_cast<float>(pixelW) / static_cast<float>(logicalW) : 1.0f;
  const float sy = logicalH > 0 ? static_cast<float>(pixelH) / static_cast<float>(logicalH) : 1.0f;
  return {x * sx, y * sy};
}

SDL_AppResult App::init()
{
  {
    Timer timer("Initialization");

    if (window.init() != SDL_APP_CONTINUE)
    {
      return SDL_APP_FAILURE;
    }

    if (renderer.init(window.getPtr()) != SDL_APP_CONTINUE)
    {
      return SDL_APP_FAILURE;
    }

    allocator.init(renderer.getDevice().getPtr());

    // Start over the Eskişehir fixture region: GE-style oblique 60° view (camera south of the
    // target, looking north-up) at ~15 km altitude — terrain relief visible, streams quickly.
    const GeoCoords startCoords{39.811124, 30.528396};
    camera.target = geoToECEF(startCoords);
    camera.distance = 30'000.0;
    camera.tilt = glm::radians(60.0f);
    int pixelWidth = 0;
    int pixelHeight = 0;
    SDL_GetWindowSizeInPixels(window.getPtr(), &pixelWidth, &pixelHeight);
    camera.viewportHeight = static_cast<float>(pixelHeight);
    camera.update(0.0); // Establish the pose before the first frame.

    TileManagerConfig config;
    TileFetchConfig& fetchConfig = config.imageryFetch;
    const char* token = SDL_getenv("MAPBOX_ACCESS_TOKEN");
    if (token != NULL)
    {
      fetchConfig.accessToken = token;
    }
    const char* maxZoomEnv = SDL_getenv("ATLASIUM_MAPBOX_MAX_ZOOM");
    if (maxZoomEnv != NULL)
    {
      char* end = nullptr;
      const unsigned long parsed = std::strtoul(maxZoomEnv, &end, 10);
      if (end != maxZoomEnv && *end == '\0' && parsed >= 1 && parsed <= MAPBOX_DEFAULT_MAX_ZOOM)
      {
        fetchConfig.maxNetworkZoom = static_cast<std::uint32_t>(parsed);
      }
      else
      {
        SDL_Log("ATLASIUM_MAPBOX_MAX_ZOOM=%s ignored; keeping default %u", maxZoomEnv, MAPBOX_DEFAULT_MAX_ZOOM);
      }
    }
    const char* tileMemoryEnv = SDL_getenv("ATLASIUM_TILE_MEMORY_MIB");
    if (tileMemoryEnv != NULL)
    {
      char* end = nullptr;
      const unsigned long long parsed = std::strtoull(tileMemoryEnv, &end, 10);
      if (
        end != tileMemoryEnv && *end == '\0' && parsed > 0 &&
        parsed <= std::numeric_limits<std::size_t>::max() / MEBIBYTE)
      {
        config.memory.totalBytes = static_cast<std::size_t>(parsed) * MEBIBYTE;
      }
      else
      {
        SDL_Log("ATLASIUM_TILE_MEMORY_MIB=%s ignored; keeping automatic memory budget", tileMemoryEnv);
      }
    }
    const bool networkEnabled = !fetchConfig.accessToken.empty() || !fetchConfig.urlTemplate.empty();
    if (!networkEnabled)
    {
      SDL_Log("MAPBOX_ACCESS_TOKEN not set; network tile fetching disabled (offline mode)");
    }
    else
    {
      SDL_Log(
        "Streaming Mapbox imagery: tileset=%s maxZoom=%u", fetchConfig.tilesetId.c_str(), fetchConfig.maxNetworkZoom);
    }
    const ui::TileDetailSse initialDetailSse{
      .imagery = config.imageryDetail.maxScreenSpaceErrorPx,
      .terrain = config.terrainDetail.maxScreenSpaceErrorPx,
    };

    tileManager.init(&registry, &allocator, std::move(config));
    if (SDL_AddEventWatch(&App::lowMemoryWatch, this))
    {
      lowMemoryWatchInstalled_ = true;
    }

    if (renderer.initDebugSphere(allocator) != SDL_APP_CONTINUE)
    {
      SDL_Log("Failed to initialize debug sphere; debug rendering disabled");
    }
    renderer.initTileIndexBuffer(allocator);
    if (overlay.init(renderer.getDevice().getPtr(), window.getPtr(), &allocator) != SDL_APP_CONTINUE)
    {
      return SDL_APP_FAILURE;
    }
    const std::string attribution =
      networkEnabled ? std::string(MAPBOX_ATTRIBUTION_TEXT) + " \u00B7 " + std::string(TERRARIUM_ATTRIBUTION_TEXT)
                     : std::string(TERRARIUM_ATTRIBUTION_TEXT);
    overlay.load(attribution, initialDetailSse);
    SDL_Log("Imagery attribution: %s", MAPBOX_ATTRIBUTION_TEXT.data());
    SDL_Log("Elevation attribution: %s", TERRARIUM_ATTRIBUTION_TEXT.data());
  }

  lastFrame_ = now();
  return SDL_APP_CONTINUE;
}

void App::cleanup()
{
  if (lowMemoryWatchInstalled_)
  {
    SDL_RemoveEventWatch(&App::lowMemoryWatch, this);
    lowMemoryWatchInstalled_ = false;
  }
  tileManager.cleanup();
  // Must precede allocator.cleanup() and renderer.cleanup(): RmlUi's Release
  // callbacks touch the allocator, and geometry/texture teardown needs the device.
  overlay.cleanup();
  registry.clear();
  // allocator.cleanup() must precede renderer.cleanup(): the latter destroys the
  // GPU device, and unmapping its transfer buffers needs a live device.
  allocator.cleanup();
  renderer.cleanup(window.getPtr(), allocator);
  window.cleanup();
}

SDL_AppResult App::handleEvent(SDL_Event* event)
{
  if (event->type == SDL_EVENT_QUIT || event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
  {
    return SDL_APP_SUCCESS;
  }

  if (event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
  {
    auto width = event->window.data1;
    auto height = event->window.data2;
    camera.aspect = static_cast<float>(width) / static_cast<float>(height);
    camera.viewportHeight = static_cast<float>(height);

    SDL_AppResult result = renderer.getDevice().createDepthTexture(width, height);
    if (result != SDL_APP_CONTINUE)
    {
      return SDL_APP_FAILURE;
    }
    overlay.setDimensions(width, height);
    return SDL_APP_CONTINUE;
  }

  // Let the UI consume events over its documents; the camera must not see them.
  if (event->type == SDL_EVENT_KEY_DOWN && event->key.scancode == SDL_SCANCODE_F1 && !event->key.repeat)
  {
    renderer.toggleDebugSpheres();
    return SDL_APP_CONTINUE;
  }
  if (overlay.handleEvent(*event))
  {
    return SDL_APP_CONTINUE;
  }

  if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN || event->type == SDL_EVENT_MOUSE_BUTTON_UP)
  {
    const SDL_Keymod mods = SDL_GetModState();
    const SDL_FPoint pixel = toPixelCoordinates(event->button.x, event->button.y);
    camera.onMouseButton(
      event->button.down,
      event->button.button,
      event->button.clicks,
      pixel.x,
      pixel.y,
      (mods & SDL_KMOD_CTRL) != 0,
      (mods & SDL_KMOD_SHIFT) != 0);
    return SDL_APP_CONTINUE;
  }

  if (event->type == SDL_EVENT_MOUSE_MOTION)
  {
    const SDL_FPoint pixel = toPixelCoordinates(event->motion.x, event->motion.y);
    camera.onMouseMotion(pixel.x, pixel.y);
    return SDL_APP_CONTINUE;
  }

  if (event->type == SDL_EVENT_KEY_DOWN)
  {
    const SDL_Keymod mods = SDL_GetModState();
    camera.onKeyDown(
      event->key.scancode,
      (mods & SDL_KMOD_SHIFT) != 0,
      (mods & SDL_KMOD_CTRL) != 0,
      (mods & SDL_KMOD_ALT) != 0,
      (mods & SDL_KMOD_GUI) != 0);
    return SDL_APP_CONTINUE;
  }

  if (event->type == SDL_EVENT_MOUSE_WHEEL)
  {
    const SDL_FPoint pixel = toPixelCoordinates(event->wheel.mouse_x, event->wheel.mouse_y);
    const SDL_Keymod mods = SDL_GetModState();
    const bool shift = (mods & SDL_KMOD_SHIFT) != 0;
    camera.onMouseWheel(event->wheel.y, pixel.x, pixel.y, event->wheel.integer_y, shift);
    return SDL_APP_CONTINUE;
  }

  return SDL_APP_CONTINUE;
}

SDL_AppResult App::update()
{
  const TimePoint current = now();
  const float dt = static_cast<float>(toSeconds(current - lastFrame_));
  lastFrame_ = current;

  camera.update(dt);
  if (lowMemory_.exchange(false, std::memory_order_acq_rel))
  {
    tileManager.handleMemoryPressure();
  }
  if (const std::optional<ui::TileDetailSse> detailSse = overlay.takeDetailSse())
  {
    tileManager.setDetailSse(detailSse->imagery, detailSse->terrain);
  }

  tileManager.update(camera, now());
  overlay.update(toOverlayStats(tileManager.stats()));

  return SDL_APP_CONTINUE;
}

SDL_AppResult App::draw() { return renderer.draw(registry, camera, window, overlay); }
