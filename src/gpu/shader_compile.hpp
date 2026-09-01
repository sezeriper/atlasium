#pragma once

#include "utils.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3_shadercross/SDL_shadercross.h>
#include <filesystem>

namespace atl
{
namespace gpu
{
inline SDL_GPUShader* compileShaderFromFile(
  SDL_GPUDevice* device, const std::filesystem::path& path, SDL_ShaderCross_ShaderStage stage)
{
  const auto shaderSrc = loadFileText(path);
  if (shaderSrc.empty())
  {
    return NULL;
  }

  const SDL_ShaderCross_HLSL_Info hlslInfo{
    .source = shaderSrc.c_str(),
    .entrypoint = "main",
    .include_dir = NULL,
    .defines = NULL,
    .shader_stage = stage,
    .props = 0};

  size_t spirvSize = 0;
  void* spirv = SDL_ShaderCross_CompileSPIRVFromHLSL(&hlslInfo, &spirvSize);
  if (spirv == NULL)
  {
    SDL_Log("ShaderCross_CompileSPIRVFromHLSL failed for %s: %s", path.c_str(), SDL_GetError());
    return NULL;
  }

  const SDL_ShaderCross_SPIRV_Info spirvInfo{
    .bytecode = (const Uint8*)spirv,
    .bytecode_size = spirvSize,
    .entrypoint = "main",
    .shader_stage = stage,
    .props = 0};

  const SDL_ShaderCross_GraphicsShaderMetadata* metadata =
    SDL_ShaderCross_ReflectGraphicsSPIRV((const Uint8*)spirv, spirvSize, 0);
  if (metadata == NULL)
  {
    SDL_Log("ShaderCross_ReflectGraphicsSPIRV failed for %s", path.c_str());
    SDL_free(spirv);
    return NULL;
  }

  SDL_GPUShader* shader =
    SDL_ShaderCross_CompileGraphicsShaderFromSPIRV(device, &spirvInfo, &metadata->resource_info, 0);

  SDL_free((void*)metadata);
  SDL_free(spirv);

  return shader;
}
} // namespace gpu
} // namespace atl
