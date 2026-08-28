#pragma once

#include "camera.hpp"
#include "gpu/allocator.hpp"
#include "gpu/renderer.hpp"
#include "tile_manager.hpp"
#include "time.hpp"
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
  SDL_AppResult update(float dt);
  SDL_AppResult draw();

  TimePoint lastFrame{};

private:
  Window window;
  Renderer renderer;
  gpu::Allocator allocator;

  FPSCamera camera;
  entt::registry registry;

  TileManager tileManager;
};
} // namespace atl
