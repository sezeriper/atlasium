#include "app.hpp"
#include "mapbox_tiles.hpp"
#include "math.hpp"
#include "terrarium.hpp"

#include <cstdlib>

#include <cmath>

using namespace atl;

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

    GeoCoords startCoords{39.811124, 30.528396};
    camera.position = geoToECEF(startCoords);
    camera.up = geodeticNormal(glm::radians(startCoords.latitude), glm::radians(startCoords.longitude));
    int pixelWidth = 0;
    int pixelHeight = 0;
    SDL_GetWindowSizeInPixels(window.getPtr(), &pixelWidth, &pixelHeight);
    camera.viewportHeight = static_cast<float>(pixelHeight);
    camera.speed = 3000.0;

    TileFetchConfig fetchConfig;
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
      if (end != maxZoomEnv && *end == '\0' && parsed >= 1 && parsed <= 19)
      {
        fetchConfig.maxNetworkZoom = static_cast<std::uint32_t>(parsed);
      }
      else
      {
        SDL_Log("ATLASIUM_MAPBOX_MAX_ZOOM=%s ignored; keeping default %u", maxZoomEnv, MAPBOX_DEFAULT_MAX_ZOOM);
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

    tileManager.init(&registry, &allocator, std::move(fetchConfig));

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
    overlay.loadAttribution(attribution);
    SDL_Log("Imagery attribution: %s", MAPBOX_ATTRIBUTION_TEXT.data());
    SDL_Log("Elevation attribution: %s", TERRARIUM_ATTRIBUTION_TEXT.data());
  }

  lastFrame_ = now();
  return SDL_APP_CONTINUE;
}

void App::cleanup()
{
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
  if (event->type == SDL_EVENT_KEY_DOWN && event->key.scancode == SDL_SCANCODE_Q && !event->key.repeat)
  {
    const bool relative = SDL_GetWindowRelativeMouseMode(window.getPtr());
    SDL_SetWindowRelativeMouseMode(window.getPtr(), !relative);
    return SDL_APP_CONTINUE;
  }
  if (overlay.handleEvent(*event))
  {
    return SDL_APP_CONTINUE;
  }

  if (event->type == SDL_EVENT_MOUSE_MOTION)
  {
    const auto dtx = event->motion.xrel;
    const auto dty = event->motion.yrel;
    camera.updateMouse(dtx, dty);
    return SDL_APP_CONTINUE;
  }

  if (event->type == SDL_EVENT_MOUSE_WHEEL)
  {
    constexpr float scrollFactor = 1.5f;
    camera.speed *= std::pow(scrollFactor, event->wheel.y);
    camera.speed = glm::clamp(camera.speed, 10.0, 1'000'000.0);
    return SDL_APP_CONTINUE;
  }

  return SDL_APP_CONTINUE;
}

SDL_AppResult App::update()
{
  const TimePoint current = now();
  const float dt = static_cast<float>(toSeconds(current - lastFrame_));
  lastFrame_ = current;

  // Keep the camera's up vector aligned with the surface normal as it moves around the globe.
  camera.up = geodeticNormal(camera.position);

  const bool* keyStates = SDL_GetKeyboardState(NULL);
  camera.updateKeyboard(dt, keyStates);

  tileManager.update(camera, now());
  overlay.update();

  return SDL_APP_CONTINUE;
}

SDL_AppResult App::draw() { return renderer.draw(registry, camera, window, overlay); }
