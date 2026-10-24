#include "ui_render_interface.hpp"

#include "gpu/allocator.hpp"
#include "gpu/shader_compile.hpp"
#include "utils.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

using namespace atl;

namespace
{
struct UiUniforms
{
  Rml::Matrix4f transform;
  Rml::Vector4f translation;
};

static_assert(sizeof(Rml::Matrix4f) == 64, "RmlUi matrix layout changed; update UI uniform block");
static_assert(sizeof(UiUniforms) == 80, "UI uniform block must be 80 bytes (float4x4 + float4)");
} // namespace

namespace atl
{
namespace ui
{

SDL_AppResult RenderInterface::init(SDL_GPUDevice* device, SDL_Window* window, gpu::Allocator* allocator)
{
  device_ = device;
  allocator_ = allocator;

  SDL_GPUShader* vertexShader =
    gpu::compileShaderFromFile(device_, contentRoot() / "shaders" / "ui.vert.hlsl", SDL_SHADERCROSS_SHADERSTAGE_VERTEX);
  SDL_GPUShader* fragmentShader =
    gpu::compileShaderFromFile(device_, contentRoot() / "shaders" / "ui.frag.hlsl", SDL_SHADERCROSS_SHADERSTAGE_FRAGMENT);
  if (vertexShader == nullptr || fragmentShader == nullptr)
  {
    return SDL_APP_FAILURE;
  }

  static_assert(sizeof(Rml::Vertex) == 20, "RmlUi vertex layout changed; update UI pipeline attributes");

  SDL_GPUVertexBufferDescription vertexBufferDescriptions[1]{{
    .slot = 0,
    .pitch = sizeof(Rml::Vertex),
    .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX,
    .instance_step_rate = 0,
  }};

  SDL_GPUVertexAttribute vertexAttributes[3]{
    {
      .location = 0,
      .buffer_slot = 0,
      .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
      .offset = offsetof(Rml::Vertex, position),
    },
    {
      .location = 1,
      .buffer_slot = 0,
      .format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM,
      .offset = offsetof(Rml::Vertex, colour),
    },
    {
      .location = 2,
      .buffer_slot = 0,
      .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,
      .offset = offsetof(Rml::Vertex, tex_coord),
    }};

  SDL_GPUColorTargetDescription colorTargetDescriptions[1]{{
    .format = SDL_GetGPUSwapchainTextureFormat(device_, window),
    .blend_state{
      .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
      .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
      .color_blend_op = SDL_GPU_BLENDOP_ADD,
      .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
      .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
      .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
      .enable_blend = true,
    },
  }};

  SDL_GPUGraphicsPipelineCreateInfo pipelineCreateInfo{
    .vertex_shader = vertexShader,
    .fragment_shader = fragmentShader,
    .vertex_input_state{
      .vertex_buffer_descriptions = vertexBufferDescriptions,
      .num_vertex_buffers = 1,
      .vertex_attributes = vertexAttributes,
      .num_vertex_attributes = 3,
    },
    .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
    .rasterizer_state{
      .fill_mode = SDL_GPU_FILLMODE_FILL,
      // RmlUi geometry carries both winding orders; culling must stay off.
      .cull_mode = SDL_GPU_CULLMODE_NONE,
      .front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE,
    },
    .depth_stencil_state{
      .enable_depth_test = false,
      .enable_depth_write = false,
    },
    .target_info{
      .color_target_descriptions = colorTargetDescriptions,
      .num_color_targets = 1,
      .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
      .has_depth_stencil_target = false,
    },
  };

  pipeline_ = SDL_CreateGPUGraphicsPipeline(device_, &pipelineCreateInfo);

  SDL_ReleaseGPUShader(device_, vertexShader);
  SDL_ReleaseGPUShader(device_, fragmentShader);

  if (pipeline_ == nullptr)
  {
    SDL_Log("CreateGPUGraphicsPipeline (UI) failed: %s", SDL_GetError());
    return SDL_APP_FAILURE;
  }

  if (sampler_.init(device_) != SDL_APP_CONTINUE)
  {
    return SDL_APP_FAILURE;
  }

  // Bound when RmlUi passes texture handle 0: the fragment shader multiplies
  // the premultiplied vertex colour by the sampled texture, so white is the
  // identity for untextured geometry.
  SDL_GPUTextureCreateInfo whiteTextureInfo{
    .type = SDL_GPU_TEXTURETYPE_2D,
    .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
    .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
    .width = 1,
    .height = 1,
    .layer_count_or_depth = 1,
    .num_levels = 1,
  };
  whiteTexture_ = SDL_CreateGPUTexture(device_, &whiteTextureInfo);
  if (whiteTexture_ == nullptr)
  {
    SDL_Log("CreateGPUTexture (UI white) failed: %s", SDL_GetError());
    return SDL_APP_FAILURE;
  }

  const gpu::TextureHandle whiteHandle{whiteTexture_, 4, 4, 1, 1, 1};
  const std::span<std::byte> whitePixels = allocator_->allocateTexture(whiteHandle);
  if (whitePixels.size() != 4)
  {
    SDL_Log("Failed to stage UI white texture");
    return SDL_APP_FAILURE;
  }
  const std::byte white[4]{std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255}};
  std::memcpy(whitePixels.data(), white, 4);
  allocator_->upload();

  return SDL_APP_CONTINUE;
}

void RenderInterface::cleanup()
{
  for (const auto& [handle, geometry] : geometries_)
  {
    allocator_->releaseBuffer(geometry.vertexBuffer);
    allocator_->releaseBuffer(geometry.indexBuffer);
  }
  geometries_.clear();

  for (const auto& [handle, texture] : textures_)
  {
    allocator_->releaseTexture(texture);
  }
  textures_.clear();

  if (whiteTexture_ != nullptr)
  {
    allocator_->releaseTexture(whiteTexture_);
    whiteTexture_ = nullptr;
  }

  sampler_.cleanup(device_);

  if (pipeline_ != nullptr)
  {
    SDL_ReleaseGPUGraphicsPipeline(device_, pipeline_);
    pipeline_ = nullptr;
  }
}

void RenderInterface::setViewport(int width, int height)
{
  if (width <= 0 || height <= 0)
  {
    return;
  }

  fullScissor_ = SDL_Rect{0, 0, width, height};

  // Maps pixel (0,0) to NDC (-1,+1) at the top-left and (w,h) to (+1,-1);
  // the z row passes the shader's constant 0.5 straight through.
  // (Rml::Matrix4f::ProjectOrtho is GL-style z in [-1,1] and must not be used:
  // SDL GPU NDC z is [0,1], and SDL flips internally on Vulkan.)
  projection_ = Rml::Matrix4f::FromColumns(
    Rml::Vector4f(2.0f / static_cast<float>(width), 0.0f, 0.0f, 0.0f),
    Rml::Vector4f(0.0f, -2.0f / static_cast<float>(height), 0.0f, 0.0f),
    Rml::Vector4f(0.0f, 0.0f, 1.0f, 0.0f),
    Rml::Vector4f(-1.0f, 1.0f, 0.0f, 1.0f));
  transform_ = projection_;
}

void RenderInterface::beginPass(SDL_GPURenderPass* renderPass, SDL_GPUCommandBuffer* commandBuffer)
{
  renderPass_ = renderPass;
  commandBuffer_ = commandBuffer;
}

void RenderInterface::endPass()
{
  renderPass_ = nullptr;
  commandBuffer_ = nullptr;
}

Rml::CompiledGeometryHandle RenderInterface::CompileGeometry(
  Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices)
{
  const Uint32 vertexBytes = static_cast<Uint32>(vertices.size() * sizeof(Rml::Vertex));
  const Uint32 indexBytes = static_cast<Uint32>(indices.size() * sizeof(int));

  const gpu::BufferHandle vertexHandle = allocator_->createVertexBuffer(vertexBytes);
  const gpu::BufferHandle indexHandle = allocator_->createIndexBuffer(indexBytes);
  if (vertexHandle.buffer == nullptr || indexHandle.buffer == nullptr)
  {
    if (vertexHandle.buffer != nullptr)
    {
      allocator_->releaseBuffer(vertexHandle.buffer);
    }
    if (indexHandle.buffer != nullptr)
    {
      allocator_->releaseBuffer(indexHandle.buffer);
    }
    return 0;
  }

  const std::span<std::byte> vertexMemory = allocator_->allocateBuffer(vertexHandle);
  const std::span<std::byte> indexMemory = allocator_->allocateBuffer(indexHandle);
  if (vertexMemory.empty() || indexMemory.empty())
  {
    allocator_->releaseBuffer(vertexHandle.buffer);
    allocator_->releaseBuffer(indexHandle.buffer);
    return 0;
  }

  std::memcpy(vertexMemory.data(), vertices.data(), vertexBytes);
  std::memcpy(indexMemory.data(), indices.data(), indexBytes);
  // Submits its own command buffer; SDL GPU executes submissions in order, so
  // the data lands before this frame's draw submission during RenderGeometry.
  allocator_->upload();

  const uintptr_t handle = nextHandle_++;
  geometries_[handle] = Geometry{
    .vertexBuffer = vertexHandle.buffer,
    .indexBuffer = indexHandle.buffer,
    .indexCount = static_cast<int>(indices.size()),
  };
  return handle;
}

void RenderInterface::RenderGeometry(
  Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture)
{
  assert(renderPass_ != nullptr);

  const auto found = geometries_.find(geometry);
  if (found == geometries_.end())
  {
    return;
  }

  SDL_GPUTexture* gpuTexture = whiteTexture_;
  if (texture != 0)
  {
    const auto textureIt = textures_.find(texture);
    if (textureIt != textures_.end())
    {
      gpuTexture = textureIt->second;
    }
  }

  if (!loggedFirstDraw_)
  {
    SDL_Log("UI overlay rendered first geometry (%d indices)", found->second.indexCount);
    loggedFirstDraw_ = true;
  }

  SDL_BindGPUGraphicsPipeline(renderPass_, pipeline_);

  const SDL_GPUBufferBinding vertexBinding{.buffer = found->second.vertexBuffer, .offset = 0};
  SDL_BindGPUVertexBuffers(renderPass_, 0, &vertexBinding, 1);

  const SDL_GPUBufferBinding indexBinding{.buffer = found->second.indexBuffer, .offset = 0};
  SDL_BindGPUIndexBuffer(renderPass_, &indexBinding, SDL_GPU_INDEXELEMENTSIZE_32BIT);

  const SDL_GPUTextureSamplerBinding samplerBinding{.texture = gpuTexture, .sampler = sampler_.getSampler()};
  SDL_BindGPUFragmentSamplers(renderPass_, 0, &samplerBinding, 1);

  const UiUniforms uniforms{
    .transform = transform_,
    .translation = Rml::Vector4f(translation.x, translation.y, 0.0f, 0.0f),
  };
  SDL_PushGPUVertexUniformData(commandBuffer_, 0, &uniforms, sizeof(uniforms));

  SDL_DrawGPUIndexedPrimitives(
    renderPass_, static_cast<Uint32>(found->second.indexCount), 1, 0, 0, 0);
}

void RenderInterface::ReleaseGeometry(Rml::CompiledGeometryHandle geometry)
{
  const auto found = geometries_.find(geometry);
  if (found == geometries_.end())
  {
    return;
  }
  allocator_->releaseBuffer(found->second.vertexBuffer);
  allocator_->releaseBuffer(found->second.indexBuffer);
  geometries_.erase(found);
}

Rml::TextureHandle RenderInterface::LoadTexture(Rml::Vector2i&, const Rml::String& source)
{
  SDL_Log("RmlUi image decorator textures unsupported (%s)", source.c_str());
  return 0;
}

Rml::TextureHandle RenderInterface::GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i source_dimensions)
{
  // Raw UNORM, not the allocator's R8G8B8A8_UNORM_SRGB: RmlUi supplies
  // premultiplied UI pixels that must not be sRGB-decoded.
  SDL_GPUTextureCreateInfo textureCreateInfo{
    .type = SDL_GPU_TEXTURETYPE_2D,
    .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
    .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
    .width = static_cast<Uint32>(source_dimensions.x),
    .height = static_cast<Uint32>(source_dimensions.y),
    .layer_count_or_depth = 1,
    .num_levels = 1,
  };
  SDL_GPUTexture* texture = SDL_CreateGPUTexture(device_, &textureCreateInfo);
  if (texture == nullptr)
  {
    SDL_Log("GenerateTexture: CreateGPUTexture failed: %s", SDL_GetError());
    return 0;
  }

  const gpu::TextureHandle handle{
    texture,
    static_cast<Uint32>(source.size()),
    static_cast<Uint32>(source.size()),
    static_cast<Uint32>(source_dimensions.x),
    static_cast<Uint32>(source_dimensions.y),
    1,
  };
  const std::span<std::byte> destination = allocator_->allocateTexture(handle);
  if (destination.size() != source.size())
  {
    SDL_Log("GenerateTexture: failed to stage texture");
    allocator_->releaseTexture(texture);
    return 0;
  }

  std::memcpy(destination.data(), source.data(), source.size());
  allocator_->upload();

  const uintptr_t handleId = nextHandle_++;
  textures_[handleId] = texture;
  return handleId;
}

void RenderInterface::ReleaseTexture(Rml::TextureHandle texture)
{
  const auto found = textures_.find(texture);
  if (found == textures_.end())
  {
    return;
  }
  allocator_->releaseTexture(found->second);
  textures_.erase(found);
}

void RenderInterface::EnableScissorRegion(bool enable)
{
  if (renderPass_ == nullptr)
  {
    return;
  }
  if (!enable)
  {
    SDL_SetGPUScissor(renderPass_, &fullScissor_);
  }
  // Enabling is a no-op: RmlUi always calls SetScissorRegion right after to
  // set the actual region.
}

void RenderInterface::SetScissorRegion(Rml::Rectanglei region)
{
  if (renderPass_ == nullptr)
  {
    return;
  }

  const int scissorRight = fullScissor_.x + fullScissor_.w;
  const int scissorBottom = fullScissor_.y + fullScissor_.h;
  const int left = std::clamp(region.Left(), fullScissor_.x, scissorRight);
  const int top = std::clamp(region.Top(), fullScissor_.y, scissorBottom);
  const int right = std::clamp(region.Right(), left, scissorRight);
  const int bottom = std::clamp(region.Bottom(), top, scissorBottom);

  const SDL_Rect rect{.x = left, .y = top, .w = right - left, .h = bottom - top};
  SDL_SetGPUScissor(renderPass_, &rect);
}

void RenderInterface::SetTransform(const Rml::Matrix4f* transform)
{
  // GL3-backend semantics: transform = projection * *transform, or projection
  // when no element transform is active.
  transform_ = transform != nullptr ? projection_ * *transform : projection_;
}

} // namespace ui
} // namespace atl
