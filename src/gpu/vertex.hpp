#pragma once

#include <cstdint>

#include <glm/glm.hpp>

namespace atl
{
namespace gpu
{

struct Vertex
{
  glm::vec3 position;
  glm::vec3 normal;
  glm::vec3 color;
  glm::vec2 uv;
};

using Index = std::uint16_t;

} // namespace gpu
} // namespace atl
