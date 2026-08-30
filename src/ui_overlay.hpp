#pragma once

#include "RmlUi_Platform_SDL.h"
#include "ui_render_interface.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>

#include <memory>
#include <string_view>

namespace Rml
{
class Context;
class ElementDocument;
}

namespace atl
{
namespace gpu
{
class Allocator;
}

namespace ui
{
class Overlay
{
public:
  SDL_AppResult init(SDL_GPUDevice* device, SDL_Window* window, gpu::Allocator* allocator);
  void cleanup();

  void loadAttribution(std::string_view text);
  bool handleEvent(SDL_Event& event); // true = consumed by UI
  void setDimensions(int width, int height); // physical pixels
  void update();
  void render(SDL_GPUCommandBuffer* commandBuffer, SDL_GPUTexture* swapchainTexture);

private:
  SDL_Window* window_ = nullptr;
  RenderInterface renderInterface_;
  std::unique_ptr<SystemInterface_SDL> systemInterface_;
  Rml::Context* context_ = nullptr;
  Rml::ElementDocument* document_ = nullptr;
};
} // namespace ui
} // namespace atl
