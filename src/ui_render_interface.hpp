#pragma once

#include "gpu/sampler.hpp"

#include <RmlUi/Core/RenderInterface.h>
#include <RmlUi/Core/Types.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>

#include <cstdint>
#include <unordered_map>

namespace atl
{
namespace gpu
{
class Allocator;
}

namespace ui
{
class RenderInterface final : public Rml::RenderInterface
{
public:
  SDL_AppResult init(SDL_GPUDevice* device, SDL_Window* window, gpu::Allocator* allocator);
  void cleanup();

  void setViewport(int width, int height);
  void beginPass(SDL_GPURenderPass* renderPass, SDL_GPUCommandBuffer* commandBuffer);
  void endPass();

  // Rml::RenderInterface
  Rml::CompiledGeometryHandle CompileGeometry(
    Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override;
  void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture) override;
  void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override;
  Rml::TextureHandle LoadTexture(Rml::Vector2i& texture_dimensions, const Rml::String& source) override;
  Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i source_dimensions) override;
  void ReleaseTexture(Rml::TextureHandle texture) override;
  void EnableScissorRegion(bool enable) override;
  void SetScissorRegion(Rml::Rectanglei region) override;
  void SetTransform(const Rml::Matrix4f* transform) override;

private:
  struct Geometry
  {
    SDL_GPUBuffer* vertexBuffer;
    SDL_GPUBuffer* indexBuffer;
    int indexCount;
  };

  SDL_GPUDevice* device_ = nullptr;
  gpu::Allocator* allocator_ = nullptr; // non-owning, staging uploads only
  SDL_GPUGraphicsPipeline* pipeline_ = nullptr;
  gpu::Sampler sampler_;
  SDL_GPUTexture* whiteTexture_ = nullptr;
  Rml::Matrix4f projection_{};
  Rml::Matrix4f transform_{};
  SDL_Rect fullScissor_{0, 0, 0, 0};
  SDL_GPURenderPass* renderPass_ = nullptr; // set only between beginPass/endPass
  SDL_GPUCommandBuffer* commandBuffer_ = nullptr;
  std::unordered_map<uintptr_t, Geometry> geometries_;
  std::unordered_map<uintptr_t, SDL_GPUTexture*> textures_;
  uintptr_t nextHandle_ = 1;
  bool loggedFirstDraw_ = false;
};
} // namespace ui
} // namespace atl
