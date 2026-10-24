#pragma once

#include "camera.hpp"
#include "gpu/allocator.hpp"
#include "gpu/renderer.hpp"
#include "tile_manager.hpp"
#include "ui_overlay.hpp"
#include "window.hpp"

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include <atomic>

namespace atl
{
class App
{
public:
  SDL_AppResult init();
  void cleanup();
  SDL_AppResult handleEvent(SDL_Event* event);
  SDL_AppResult update();
  SDL_AppResult draw();

private:
  static bool SDLCALL lowMemoryWatch(void* userdata, SDL_Event* event);
  // SDL reports mouse coordinates in window (logical) coordinates; the camera works in
  // pixel coordinates (viewportHeight comes from SDL_GetWindowSizeInPixels). Scale spans
  // input before handing it to the camera so cursor pivots line up on high-DPI displays.
  SDL_FPoint toPixelCoordinates(float x, float y) const;

  Window window;
  Renderer renderer;
  gpu::Allocator allocator;
  ui::Overlay overlay;

  EarthCamera camera;
  entt::registry registry;
  TimePoint lastFrame_ = 0;
  std::atomic<bool> lowMemory_{false};
  bool lowMemoryWatchInstalled_ = false;

  TileManager tileManager;
};
} // namespace atl
