#include "gpu/renderer.hpp"
#include "SDL3/SDL_gpu.h"
#include "components.hpp"
#include "gpu/allocator.hpp"
#include "obj_loader.hpp"
#include "tile_generator.hpp"
#include "ui_overlay.hpp"
#include "utils.hpp"
#include <SDL3_shadercross/SDL_shadercross.h>
#include <glm/gtc/matrix_transform.hpp>

using namespace atl;

namespace
{
void renderMain(const gpu::RenderContext& context, entt::registry& registry, const FPSCamera& camera)
{
  gpu::bindPipeline(context);

  SDL_GPUBuffer* boundVertexBuffer = NULL;
  SDL_GPUBuffer* boundIndexBuffer = NULL;
  SDL_GPUTexture* boundTexture = NULL;

  const glm::mat4 viewProjMat = camera.getViewProjMat();
  const auto group =
    registry.group<component::Position, component::VertexBuffer, component::IndexBuffer, component::Texture>();
  for (const auto [entity, position, vertexBuffer, indexBuffer, texture] : group.each())
  {
    if (!registry.all_of<component::Visible>(entity))
      continue;

    if (boundIndexBuffer != indexBuffer.value)
      gpu::bindIndexBuffer(context, indexBuffer.value);
    if (boundVertexBuffer != vertexBuffer.value)
      gpu::bindVertexBuffer(context, vertexBuffer.value);
    if (boundTexture != texture.value)
      gpu::bindSampler(context, texture.value);

    boundVertexBuffer = vertexBuffer.value;
    boundIndexBuffer = indexBuffer.value;
    boundTexture = texture.value;

    const gpu::Uniforms uniforms{
      .viewProjection = viewProjMat,
      .modelPosition = glm::vec4{position.value - camera.position, 1.0f},
      .modelTransform = glm::mat4{1.0f},
      .uvTransform = glm::vec4{1.0f, 1.0f, 0.0f, 0.0f},
    };
    SDL_PushGPUVertexUniformData(context.commandBuffer, 0, &uniforms, sizeof(uniforms));
    SDL_DrawGPUIndexedPrimitives(context.renderPass, TILE_NUM_INDICES, 1, 0, 0, 0);
  }
}

void renderTiles(
  const gpu::RenderContext& context, entt::registry& registry, const FPSCamera& camera, SDL_GPUBuffer* tileIndexBuffer)
{
  gpu::bindPipeline(context);
  gpu::bindIndexBuffer(context, tileIndexBuffer);

  const glm::mat4 viewProjMat = camera.getViewProjMat();
  const auto group =
    registry.group<component::Position, component::VertexBuffer, component::Texture, component::UVTransform>();
  for (const auto [entity, position, vertexBuffer, texture, uvTransform] : group.each())
  {
    if (!registry.all_of<component::Visible>(entity))
      continue;

    gpu::bindVertexBuffer(context, vertexBuffer.value);
    gpu::bindSampler(context, texture.value);

    const gpu::Uniforms uniforms{
      .viewProjection = viewProjMat,
      .modelPosition = glm::vec4{position.value - camera.position, 1.0f},
      .modelTransform = glm::mat4{1.0f},
      .uvTransform = glm::vec4{uvTransform.scale, uvTransform.offset},
    };
    SDL_PushGPUVertexUniformData(context.commandBuffer, 0, &uniforms, sizeof(uniforms));
    SDL_DrawGPUIndexedPrimitives(context.renderPass, TILE_NUM_INDICES, 1, 0, 0, 0);
  }
}

// Deterministic pseudo-random color per sphere, derived from the entity id:
// stable across frames for inspection, distinct between neighbors.
glm::vec4 debugSphereColor(Uint32 seed)
{
  const auto sample = [seed](Uint32 salt) -> float
  {
    Uint32 h = seed ^ (salt * 0x9E3779B9u);
    h ^= h >> 16;
    h *= 0x7feb352d;
    h ^= h >> 15;
    h *= 0x846ca68b;
    h ^= h >> 16;
    return static_cast<float>(h) / 4294967295.0f;
  };
  return glm::vec4{0.25f + 0.75f * sample(1), 0.25f + 0.75f * sample(2), 0.25f + 0.75f * sample(3), 0.75f};
}

void renderDebug(
  const gpu::RenderContext& context,
  entt::registry& registry,
  const FPSCamera& camera,
  SDL_GPUBuffer* debugSphereVertexBuffer,
  SDL_GPUBuffer* debugSphereIndexBuffer,
  Uint32 debugSphereIndexCount)
{
  if (!debugSphereVertexBuffer || !debugSphereIndexBuffer)
    return;

  gpu::bindPipeline(context);
  gpu::bindVertexBuffer(context, debugSphereVertexBuffer);
  gpu::bindIndexBuffer(context, debugSphereIndexBuffer);

  const glm::mat4 viewProjMat = camera.getViewProjMat();
  const auto view = registry.view<component::Position, component::BoundingSphere>();
  for (const auto [entity, position, boundingSphere] : view.each())
  {
    if (!registry.all_of<component::Visible>(entity))
      continue;

    glm::mat4 modelTransform = glm::scale(glm::mat4(1.0f), glm::vec3(boundingSphere.value.radius));

    const gpu::Uniforms uniforms{
      .viewProjection = viewProjMat,
      .modelPosition = glm::vec4{boundingSphere.value.position - camera.position, 1.0f},
      .modelTransform = modelTransform,
      .uvTransform = glm::vec4{1.0f, 1.0f, 0.0f, 0.0f},
      .color = debugSphereColor(static_cast<Uint32>(entity)),
    };
    SDL_PushGPUVertexUniformData(context.commandBuffer, 0, &uniforms, sizeof(uniforms));
    SDL_DrawGPUIndexedPrimitives(context.renderPass, debugSphereIndexCount, 1, 0, 0, 0);
  }
}
} // namespace

namespace atl
{

SDL_AppResult Renderer::init(SDL_Window* window)
{
  if (device.init() != SDL_APP_CONTINUE)
  {
    return SDL_APP_FAILURE;
  }

  SDL_ShaderCross_Init();

  if (!SDL_ClaimWindowForGPUDevice(device.getPtr(), window))
  {
    SDL_Log("ClaimWindowForGPUDevice failed: %s", SDL_GetError());
    return SDL_APP_FAILURE;
  }

  // Render in linear and let the hardware encode linear->sRGB on swapchain write.
  // The pipelines below read SDL_GetGPUSwapchainTextureFormat, so this must run
  // before they are created.
  if (!SDL_SetGPUSwapchainParameters(
        device.getPtr(), window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR, SDL_GPU_PRESENTMODE_VSYNC))
  {
    SDL_Log("SetGPUSwapchainParameters(SDR_LINEAR) failed: %s", SDL_GetError());
  }

  gpu::PipelineConfig mainConfig{
    .vertexShaderPath = contentRoot() / "shaders" / "lighting_basic.vert.hlsl",
    .fragmentShaderPath = contentRoot() / "shaders" / "lighting_basic.frag.hlsl",
  };

  if (mainPipeline.init(device.getPtr(), window, mainConfig) != SDL_APP_CONTINUE)
  {
    return SDL_APP_FAILURE;
  }

  gpu::PipelineConfig debugConfig{
    .vertexShaderPath = contentRoot() / "shaders" / "lighting_basic.vert.hlsl",
    .fragmentShaderPath = contentRoot() / "shaders" / "debug_color.frag.hlsl",
  };

  if (debugPipeline.init(device.getPtr(), window, debugConfig) != SDL_APP_CONTINUE)
  {
    return SDL_APP_FAILURE;
  }

  if (sampler.init(device.getPtr()) != SDL_APP_CONTINUE)
  {
    return SDL_APP_FAILURE;
  }

  SDL_PropertiesID props = SDL_GetGPUDeviceProperties(device.getPtr());
  auto deviceName = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_NAME_STRING, "Unknown GPU");
  SDL_Log("Using GPU: %s", deviceName);
  auto driverName = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, "Unknown Driver");
  SDL_Log("GPU Driver: %s", driverName);
  auto driverVersion = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, "Unknown Version");
  SDL_Log("GPU Driver Version: %s", driverVersion);
  auto driverInfo = SDL_GetStringProperty(props, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, "No additional info");
  SDL_Log("GPU Driver Info: %s", driverInfo);
  auto backend = SDL_GetGPUDeviceDriver(device.getPtr());
  SDL_Log("GPU Backend: %s", backend);

  return SDL_APP_CONTINUE;
}

SDL_AppResult Renderer::initDebugSphere(gpu::Allocator& allocator)
{
  auto [vertices, indices] = loadOBJ(contentRoot() / "models" / "debug" / "sphere.obj");
  if (vertices.empty() || indices.empty())
  {
    SDL_Log("Failed to load debug sphere OBJ");
    return SDL_APP_FAILURE;
  }

  debugSphereIndexCount = indices.size();

  auto vboHandle = allocator.createVertexBuffer(vertices.size() * sizeof(gpu::Vertex));
  auto iboHandle = allocator.createIndexBuffer(indices.size() * sizeof(gpu::Index));

  auto vboMem = allocator.allocateBuffer(vboHandle);
  auto iboMem = allocator.allocateBuffer(iboHandle);

  memcpy(vboMem.data(), vertices.data(), vboHandle.size);
  memcpy(iboMem.data(), indices.data(), iboHandle.size);

  debugSphereVertexBuffer = vboHandle.buffer;
  debugSphereIndexBuffer = iboHandle.buffer;

  return SDL_APP_CONTINUE;
}

void Renderer::initTileIndexBuffer(gpu::Allocator& allocator)
{
  const auto bufHandle = allocator.createIndexBuffer(TILE_INDEX_BUFFER_SIZE);
  tileIndexBuffer = bufHandle.buffer;
  const auto bufMemory = allocator.allocateBuffer(bufHandle);
  std::span<gpu::Index> indices(reinterpret_cast<gpu::Index*>(bufMemory.data()), TILE_NUM_INDICES);
  generateTileIndices(indices);
}

void Renderer::toggleDebugSpheres()
{
  debugSpheresEnabled = !debugSpheresEnabled;
  SDL_Log("Debug sphere rendering %s", debugSpheresEnabled ? "enabled" : "disabled");
}

void Renderer::cleanup(SDL_Window* window, gpu::Allocator& allocator)
{
  if (debugSphereVertexBuffer != NULL)
    allocator.releaseBuffer(debugSphereVertexBuffer);
  if (debugSphereIndexBuffer != NULL)
    allocator.releaseBuffer(debugSphereIndexBuffer);
  if (tileIndexBuffer != NULL)
    allocator.releaseBuffer(tileIndexBuffer);

  sampler.cleanup(device.getPtr());
  mainPipeline.cleanup(device.getPtr());
  debugPipeline.cleanup(device.getPtr());
  SDL_ReleaseWindowFromGPUDevice(device.getPtr(), window);
  device.cleanup();

  SDL_ShaderCross_Quit();
}

SDL_AppResult Renderer::draw(entt::registry& registry, const FPSCamera& camera, const Window& window, ui::Overlay& overlay) const
{
  gpu::RenderContext context;
  context.pipeline = mainPipeline.get();
  context.sampler = sampler.getSampler();
  context.commandBuffer = device.getDrawCommandBuffer();
  context.swapchainTexture = window.getSwapChainTexture(context);
  context.depthTexture = device.getDepthTexture();

  // window is minimized or 0 size, exit early
  if (context.swapchainTexture == NULL)
  {
    SDL_SubmitGPUCommandBuffer(context.commandBuffer);
    return SDL_APP_CONTINUE;
  }

  context.renderPass = gpu::beginRenderPass(context);

  renderTiles(context, registry, camera, tileIndexBuffer);

  if (debugSpheresEnabled)
  {
    context.pipeline = debugPipeline.get();
    renderDebug(
      context, registry, camera, debugSphereVertexBuffer, debugSphereIndexBuffer, debugSphereIndexCount);
  }

  SDL_EndGPURenderPass(context.renderPass);
  overlay.render(context.commandBuffer, context.swapchainTexture);
  SDL_SubmitGPUCommandBuffer(context.commandBuffer);

  return SDL_APP_CONTINUE;
}

} // namespace atl
