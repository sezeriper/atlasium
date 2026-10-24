#pragma once

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <vector>

namespace atl
{
namespace gpu
{
struct BufferHandle
{
  SDL_GPUBuffer* buffer;
  Uint32 size;
};

struct TextureHandle
{
  SDL_GPUTexture* texture;
  Uint32 size;       // complete GPU allocation including the mip chain
  Uint32 uploadSize; // level-zero staging upload
  Uint32 width;
  Uint32 height;
  Uint32 numLevels;
};

class Allocator
{
public:
  void init(SDL_GPUDevice* device) { this->device = device; };

  void setStagingBudget(std::size_t bytes)
  {
    stagingBudget_ = std::max<std::size_t>(bytes, MIN_TRANSFER_BUFFER_ALLOCATION_SIZE);
    transferChunkSize_ = static_cast<Uint32>(std::min(stagingBudget_, static_cast<std::size_t>(TRANSFER_BUFFER_ALLOCATION_SIZE)));
    // Budget changes happen between frames. Drop old oversized pages so a low-memory event
    // immediately changes physical staging residency as well as admission accounting.
    if (activeChunkIndex == -1 && pendingBufferCopies.empty() && pendingTextureCopies.empty())
    {
      for (const TransferChunk& chunk : transferChunks)
      {
        if (chunk.mapped)
        {
          SDL_UnmapGPUTransferBuffer(device, chunk.transferBuffer);
        }
        SDL_ReleaseGPUTransferBuffer(device, chunk.transferBuffer);
      }
      transferChunks.clear();
    }
  }

  std::size_t stagingBytes() const
  {
    std::size_t bytes = 0;
    for (const TransferChunk& chunk : transferChunks)
    {
      bytes += chunk.capacity;
    }
    return bytes;
  }
  std::size_t stagingBudget() const { return stagingBudget_; }
  std::size_t stagingHighWaterBytes() const { return stagingHighWaterBytes_; }

  void cleanup()
  {
    for (const auto& chunk : transferChunks)
    {
      if (chunk.mapped)
      {
        SDL_UnmapGPUTransferBuffer(device, chunk.transferBuffer);
      }
      SDL_ReleaseGPUTransferBuffer(device, chunk.transferBuffer);
    }
  }

  std::span<std::byte> allocateBuffer(BufferHandle destinationBuffer, bool cycle = false)
  {
    Uint32 allocOffset = 0;
    auto span = allocateRaw(destinationBuffer.size, allocOffset);
    if (span.empty())
      return {};

    pendingBufferCopies.emplace_back(destinationBuffer, activeChunkIndex, allocOffset, cycle);

    return span;
  }

  std::span<std::byte> allocateTexture(TextureHandle destinationTexture)
  {
    Uint32 allocOffset = 0;
    auto span = allocateRaw(destinationTexture.uploadSize, allocOffset);
    if (span.empty())
      return {};

    pendingTextureCopies.emplace_back(destinationTexture, activeChunkIndex, allocOffset);

    return span;
  }

  void upload()
  {
    if (pendingBufferCopies.empty() && pendingTextureCopies.empty())
      return;

    // SDL requires transfer buffers to be unmapped before they are referenced by upload commands.
    for (auto& chunk : transferChunks)
    {
      if (chunk.mapped)
      {
        SDL_UnmapGPUTransferBuffer(device, chunk.transferBuffer);
        chunk.mapped = false;
        chunk.mappedMemory = nullptr;
      }
    }

    SDL_GPUCommandBuffer* commandBuffer = SDL_AcquireGPUCommandBuffer(device);
    if (commandBuffer == NULL)
    {
      SDL_Log("AcquireGPUCommandBuffer failed: %s", SDL_GetError());
      return;
    }

    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(commandBuffer);
    for (const auto& copy : pendingBufferCopies)
    {
      SDL_GPUTransferBufferLocation source{
        .transfer_buffer = transferChunks[copy.transferChunkIndex].transferBuffer,
        .offset = copy.offsetInTransferBuffer,
      };
      SDL_GPUBufferRegion destination{
        .buffer = copy.destinationBuffer.buffer,
        .offset = 0,
        .size = copy.destinationBuffer.size,
      };

      SDL_UploadToGPUBuffer(copyPass, &source, &destination, copy.cycle);
    }

    for (const auto& copy : pendingTextureCopies)
    {
      SDL_GPUTextureTransferInfo source{
        .transfer_buffer = transferChunks[copy.transferChunkIndex].transferBuffer,
        .offset = copy.offsetInTransferBuffer,
      };
      SDL_GPUTextureRegion destination{
        .texture = copy.destinationTexture.texture,
        .w = copy.destinationTexture.width,
        .h = copy.destinationTexture.height,
        .d = 1,
      };

      SDL_UploadToGPUTexture(copyPass, &source, &destination, false);
    }

    SDL_EndGPUCopyPass(copyPass);

    // Textures are uploaded at mip level 0; finish the chain outside the copy
    // pass, in the same submission, so the mips are generated after the upload.
    for (const auto& copy : pendingTextureCopies)
    {
      if (copy.destinationTexture.numLevels > 1)
      {
        SDL_GenerateMipmapsForGPUTexture(commandBuffer, copy.destinationTexture.texture);
      }
    }

    SDL_SubmitGPUCommandBuffer(commandBuffer);

    activeChunkIndex = -1;
    availableMemorySize = 0;
    currentOffset = 0;
    pendingBufferCopies.clear();
    pendingTextureCopies.clear();
  }

  BufferHandle createVertexBuffer(Uint32 size)
  {
    SDL_GPUBufferCreateInfo bufferCreateInfo{
      .usage = SDL_GPU_BUFFERUSAGE_VERTEX,
      .size = size,
    };
    SDL_GPUBuffer* buffer = SDL_CreateGPUBuffer(device, &bufferCreateInfo);
    if (buffer == NULL)
    {
      SDL_Log("CreateGPUBuffer failed: %s", SDL_GetError());
      return {NULL, 0};
    }

    return {buffer, size};
  }

  BufferHandle createIndexBuffer(Uint32 size)
  {
    SDL_GPUBufferCreateInfo bufferCreateInfo{
      .usage = SDL_GPU_BUFFERUSAGE_INDEX,
      .size = size,
    };
    SDL_GPUBuffer* buffer = SDL_CreateGPUBuffer(device, &bufferCreateInfo);
    if (buffer == NULL)
    {
      SDL_Log("CreateGPUBuffer failed: %s", SDL_GetError());
      return {NULL, 0};
    }

    return {buffer, size};
  }

  TextureHandle createTexture(Uint32 width, Uint32 height)
  {
    const Uint32 numLevels = mipLevelCount(width, height);
    SDL_GPUTextureCreateInfo textureCreateInfo{
      .type = SDL_GPU_TEXTURETYPE_2D,
      .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB,
      // COLOR_TARGET is required by SDL_GenerateMipmapsForGPUTexture.
      .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
      .width = width,
      .height = height,
      .layer_count_or_depth = 1,
      .num_levels = numLevels,
    };
    SDL_GPUTexture* gpuTexture = SDL_CreateGPUTexture(device, &textureCreateInfo);
    if (gpuTexture == NULL)
    {
      SDL_Log("CreateGPUTexture failed: %s", SDL_GetError());
      return {NULL, 0, 0, 0, 0};
    }

    Uint32 residentSize = 0;
    for (Uint32 level = 0; level < numLevels; ++level)
    {
      residentSize += SDL_CalculateGPUTextureFormatSize(
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB,
        std::max(1u, width >> level),
        std::max(1u, height >> level),
        1);
    }
    return {gpuTexture, residentSize, width * height * 4, width, height, numLevels};
  }

  /**
   * Releases the buffer and safely removes it from any pending copy operations.
   */
  void releaseBuffer(SDL_GPUBuffer* buffer)
  {
    // TODO: Use a handle instead of raw pointers to avoid this kind of issues. This is a temporary solution to prevent
    // crashes when a buffer is released while it's still pending for copy.
    std::erase_if(
      pendingBufferCopies, [buffer](const PendingBufferCopy& copy) { return copy.destinationBuffer.buffer == buffer; });
    SDL_ReleaseGPUBuffer(device, buffer);
  }

  /**
   * Releases the texture and safely removes it from any pending copy operations.
   */
  void releaseTexture(SDL_GPUTexture* texture)
  {
    // TODO: Use a handle instead of raw pointers to avoid this kind of issues. This is a temporary solution to prevent
    // crashes when a texture is released while it's still pending for copy.
    std::erase_if(
      pendingTextureCopies,
      [texture](const PendingTextureCopy& copy) { return copy.destinationTexture.texture == texture; });
    SDL_ReleaseGPUTexture(device, texture);
  }

private:
  SDL_GPUDevice* device = NULL;

  // Full mip chain down to 1x1: 256x256 -> 9 levels.
  static Uint32 mipLevelCount(Uint32 width, Uint32 height)
  {
    return static_cast<Uint32>(std::bit_width(std::max(width, height)));
  }

  static constexpr Uint32 TRANSFER_BUFFER_ALLOCATION_SIZE = 64 * 1024 * 1024;
  static constexpr Uint32 MIN_TRANSFER_BUFFER_ALLOCATION_SIZE = 16 * 1024 * 1024;
  std::size_t stagingBudget_ = TRANSFER_BUFFER_ALLOCATION_SIZE;
  Uint32 transferChunkSize_ = TRANSFER_BUFFER_ALLOCATION_SIZE;
  std::size_t stagingHighWaterBytes_ = 0;
  Uint32 availableMemorySize = 0;
  Uint32 currentOffset = 0;

  struct TransferChunk
  {
    SDL_GPUTransferBuffer* transferBuffer;
    std::byte* mappedMemory;
    Uint32 capacity;
    bool mapped;
  };
  std::vector<TransferChunk> transferChunks;
  std::int32_t activeChunkIndex = -1;

  struct PendingBufferCopy
  {
    BufferHandle destinationBuffer;
    std::size_t transferChunkIndex;
    Uint32 offsetInTransferBuffer;
    bool cycle;
  };
  std::vector<PendingBufferCopy> pendingBufferCopies;

  struct PendingTextureCopy
  {
    TextureHandle destinationTexture;
    std::size_t transferChunkIndex;
    Uint32 offsetInTransferBuffer;
  };
  std::vector<PendingTextureCopy> pendingTextureCopies;

  SDL_AppResult getOrCreateChunk()
  {
    ++activeChunkIndex;

    // not enough transfer buffers so add one
    if (activeChunkIndex == transferChunks.size())
    {
      if (stagingBytes() + transferChunkSize_ > stagingBudget_)
      {
        SDL_Log("GPU staging budget exhausted (%zu / %zu bytes)", stagingBytes(), stagingBudget_);
        return SDL_APP_FAILURE;
      }
      SDL_GPUTransferBufferCreateInfo transferBufCreateInfo{
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size = transferChunkSize_,
      };

      auto transferBuffer = SDL_CreateGPUTransferBuffer(device, &transferBufCreateInfo);
      if (transferBuffer == NULL)
      {
        SDL_Log("CreateGPUTransferBuffer failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
      }
      transferChunks.emplace_back(transferBuffer, nullptr, transferChunkSize_, false);
      stagingHighWaterBytes_ = std::max(stagingHighWaterBytes_, stagingBytes());
    }

    auto& chunk = transferChunks[activeChunkIndex];
    chunk.mappedMemory = static_cast<std::byte*>(SDL_MapGPUTransferBuffer(device, chunk.transferBuffer, true));
    if (chunk.mappedMemory == NULL)
    {
      SDL_Log("MapGPUTransferBuffer failed: %s", SDL_GetError());
      return SDL_APP_FAILURE;
    }
    chunk.mapped = true;

    currentOffset = 0;
    availableMemorySize = chunk.capacity;

    return SDL_APP_CONTINUE;
  }

  std::span<std::byte> allocateRaw(Uint32 size, Uint32& outAllocatedOffset)
  {
    if (size > availableMemorySize || activeChunkIndex == -1)
    {
      SDL_AppResult result = getOrCreateChunk();
      if (result == SDL_APP_FAILURE)
        return {};
    }

    outAllocatedOffset = currentOffset;
    currentOffset += size;
    availableMemorySize -= size;

    return std::span<std::byte>(transferChunks[activeChunkIndex].mappedMemory + outAllocatedOffset, size);
  }
};

} // namespace gpu
} // namespace atl
