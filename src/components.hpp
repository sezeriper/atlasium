#pragma once

#include "texture_manager.hpp"

#include <SDL3/SDL_gpu.h>
#include <glm/glm.hpp>

#include "culling.hpp"

namespace atl
{
namespace component
{

struct VertexBuffer
{
  SDL_GPUBuffer* value;
};
struct IndexBuffer
{
  SDL_GPUBuffer* value;
};
struct Texture
{
  SDL_GPUTexture* value;
};

struct Position
{
  glm::dvec3 value;
};

struct TextureHandle
{
  atl::TextureHandle value;
};

struct Visible
{
};

struct BoundingSphere
{
  atl::BoundingSphere value;
};

struct HorizonCullingPoint
{
  glm::dvec3 value;
};

} // namespace component
} // namespace atl
