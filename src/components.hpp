#pragma once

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
struct UVTransform
{
  glm::vec2 scale{1.0f, 1.0f};
  glm::vec2 offset{0.0f, 0.0f};
};

struct Position
{
  glm::dvec3 value;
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
