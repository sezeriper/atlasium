#pragma once

#include "camera.hpp"
#include "gpu/allocator.hpp"
#include "gpu/renderer.hpp"
#include "tile_manager.hpp"
#include "ui_overlay.hpp"
#include "window.hpp"

#include <entt/entt.hpp>
#include <glm/glm.hpp>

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
  Window window;
  Renderer renderer;
  gpu::Allocator allocator;
  ui::Overlay overlay;

  FPSCamera camera;
  entt::registry registry;
  TimePoint lastFrame_ = 0;

  TileManager tileManager;
};
} // namespace atl
