#include "ui_overlay.hpp"

#include "utils.hpp"

#include <RmlUi/Core.h>
#include <RmlUi/Core/ElementDocument.h>

#include <filesystem>
#include <string>
#include <utility>

using namespace atl;

namespace atl
{
namespace ui
{

SDL_AppResult Overlay::init(SDL_GPUDevice* device, SDL_Window* window, gpu::Allocator* allocator)
{
  window_ = window;

  if (renderInterface_.init(device, window, allocator) != SDL_APP_CONTINUE)
  {
    return SDL_APP_FAILURE;
  }

  systemInterface_ = std::make_unique<SystemInterface_SDL>(window);
  Rml::SetSystemInterface(systemInterface_.get());
  Rml::SetRenderInterface(&renderInterface_);
  if (!Rml::Initialise())
  {
    SDL_Log("Failed to initialize RmlUi");
    return SDL_APP_FAILURE;
  }
  SDL_Log("RmlUi %s initialized", Rml::GetVersion().c_str());

  int width = 0;
  int height = 0;
  SDL_GetWindowSizeInPixels(window, &width, &height);
  context_ = Rml::CreateContext("main", Rml::Vector2i{width, height});
  if (context_ == nullptr)
  {
    SDL_Log("Failed to create RmlUi context");
    return SDL_APP_FAILURE;
  }
  context_->SetDensityIndependentPixelRatio(SDL_GetWindowDisplayScale(window));
  renderInterface_.setViewport(width, height);

  const std::filesystem::path fontPath = contentRoot() / "fonts" / "Lato-Regular.ttf";
  if (!Rml::LoadFontFace(
        fontPath.string(), "Lato", Rml::Style::FontStyle::Normal, Rml::Style::FontWeight::Auto, /*fallback_face=*/true))
  {
    // A missing bundled font is a packaging error, same severity as a missing shader.
    SDL_Log("Failed to load UI font: %s", fontPath.c_str());
    return SDL_APP_FAILURE;
  }

  return SDL_APP_CONTINUE;
}

void Overlay::cleanup()
{
  if (context_ != nullptr)
  {
    Rml::RemoveContext("main");
    context_ = nullptr;
  }
  document_ = nullptr;
  // Drains ReleaseTexture/ReleaseGeometry callbacks into renderInterface_ while
  // the allocator is still alive; must run before renderInterface_.cleanup().
  Rml::Shutdown();
  renderInterface_.cleanup();
  systemInterface_.reset();
}

void Overlay::loadAttribution(std::string_view text)
{
  std::string rml = "<rml><head><style>\n"
                    "body { margin: 0; padding: 0; width: 100vw; height: 100vh; position: relative; pointer-events: none; }\n"
                    "#attribution {\n"
                    "  position: absolute; left: 8dp; bottom: 8dp;\n"
                    "  padding: 2dp 6dp;\n"
                    "  background-color: rgba(0, 0, 0, 160);\n"
                    "  color: #ffffff;\n"
                    "  font-family: Lato; font-size: 13dp;\n"
                    "}\n"
                    "</style></head><body><div id=\"attribution\">";
  rml += text;
  rml += "</div></body></rml>";

  document_ = context_->LoadDocumentFromMemory(rml);
  if (document_ == nullptr)
  {
    SDL_Log("Failed to load attribution UI document");
    return;
  }
  document_->Show();
}

bool Overlay::handleEvent(SDL_Event& event)
{
  if (context_ == nullptr)
  {
    return false;
  }
  return !RmlSDL::InputEventHandler(context_, window_, event);
}

void Overlay::setDimensions(int width, int height)
{
  if (context_ == nullptr)
  {
    return;
  }
  context_->SetDimensions(Rml::Vector2i{width, height});
  context_->SetDensityIndependentPixelRatio(SDL_GetWindowDisplayScale(window_));
  renderInterface_.setViewport(width, height);
}

void Overlay::update()
{
  if (context_ != nullptr)
  {
    context_->Update();
  }
}

void Overlay::render(SDL_GPUCommandBuffer* commandBuffer, SDL_GPUTexture* swapchainTexture)
{
  if (context_ == nullptr)
  {
    return;
  }

  const SDL_GPUColorTargetInfo colorTargetInfo{
    .texture = swapchainTexture,
    .mip_level = 0,
    .layer_or_depth_plane = 0,
    .clear_color{0.0f, 0.0f, 0.0f, 1.0f},
    .load_op = SDL_GPU_LOADOP_LOAD,
    .store_op = SDL_GPU_STOREOP_STORE,
  };
  SDL_GPURenderPass* renderPass = SDL_BeginGPURenderPass(commandBuffer, &colorTargetInfo, 1, nullptr); // no depth target
  renderInterface_.beginPass(renderPass, commandBuffer);
  context_->Render();
  renderInterface_.endPass();
  SDL_EndGPURenderPass(renderPass);
}

} // namespace ui
} // namespace atl
