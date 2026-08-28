#pragma once

// #include "time.hpp"

#include <turbojpeg.h>

#include <png.h>
#include <zlib.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>

#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace flb
{
static inline std::vector<std::byte> loadFileBinary(const std::filesystem::path& path)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate | std::ios::in);
  if (!file.is_open())
  {
    // SDL_Log("Can't open file %s", path.c_str());
    return {};
  }

  std::streamsize size = file.tellg();
  file.seekg(0, std::ios::beg);

  std::vector<std::byte> buffer(size);
  if (!file.read(reinterpret_cast<char*>(buffer.data()), size))
  {
    // SDL_Log("Failed to read file %s", path.c_str());
    return {};
  }

  return buffer;
}

/**
 * Returns the content directory: <directory-of-the-executable>/content if it exists, otherwise the
 * CWD-relative "content" directory (the developer workflow of running the binary from the repo root).
 */
static inline const std::filesystem::path& contentRoot()
{
  static const std::filesystem::path root = []
  {
    const char* base = SDL_GetBasePath();
    if (base != NULL)
    {
      std::filesystem::path p = std::filesystem::path(base) / "content";
      SDL_free((void*)base);
      if (std::filesystem::exists(p))
      {
        return p;
      }
    }
    return std::filesystem::path("content");
  }();
  return root;
}

/**
 * Decompresses a 256x256 JPEG into outTexture (RGBA, 4 bytes per pixel) using a caller-provided
 * turbojpeg decompress handle. Returns false on any failure.
 */
static inline bool loadJPG(tjhandle handle, const std::span<std::byte> jpegData, const std::span<std::byte> outTexture)
{
  if (handle == NULL)
  {
    SDL_Log("loadJPG failed: decompressor handle is NULL");
    return false;
  }

  if (tj3DecompressHeader(handle, reinterpret_cast<unsigned char*>(jpegData.data()), jpegData.size()) != 0)
  {
    SDL_Log("tj3DecompressHeader failed: %s", tj3GetErrorStr(handle));
    return false;
  }

  const int width = tj3Get(handle, TJPARAM_JPEGWIDTH);
  const int height = tj3Get(handle, TJPARAM_JPEGHEIGHT);
  if (width != 256 || height != 256)
  {
    SDL_Log("loadJPG failed: unexpected image size %dx%d (expected 256x256)", width, height);
    return false;
  }

  const std::size_t requiredBytes = static_cast<std::size_t>(width) * height * 4;
  if (outTexture.size() < requiredBytes)
  {
    SDL_Log("loadJPG failed: output buffer too small");
    return false;
  }

  if (tj3Decompress8(
        handle,
        reinterpret_cast<unsigned char*>(jpegData.data()),
        jpegData.size(),
        reinterpret_cast<unsigned char*>(outTexture.data()),
        0,
        TJPF_RGBX) != 0)
  {
    SDL_Log("tj3Decompress8 failed: %s", tj3GetErrorStr(handle));
    return false;
  }

  return true;
}

/**
 * Reads png files into Texture struct using libpng.
 */
// static Texture loadPNG(const std::filesystem::path& path)
// {
//   png_image image{};
//   image.version = PNG_IMAGE_VERSION;
//   if (png_image_begin_read_from_file(&image, path.string().c_str()) == 0) {
//     SDL_Log("png_image_begin_read_from_file failed on file %s: %s", path.string().c_str(), image.message);
//     return { 0, 0, nullptr };
//   }

//   image.format = PNG_FORMAT_RGBA;
//   std::unique_ptr<std::byte[]> buffer = std::make_unique_for_overwrite<std::byte[]>(PNG_IMAGE_SIZE(image));

//   if (png_image_finish_read(&image, NULL, buffer.get(), 0, NULL) == 0) {
//     SDL_Log("png_image_finish_read failed: %s", image.message);
//     png_image_free(&image);
//     return { 0, 0, nullptr };
//   }

//   return { image.width, image.height, std::move(buffer) };
// }

static inline std::string loadFileText(const std::filesystem::path& path)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate | std::ios::in);
  if (!file.is_open())
  {
    SDL_Log("Can't open file %s", path.c_str());
    return {};
  }

  std::streamsize size = file.tellg();
  file.seekg(0, std::ios::beg);

  std::string result;
  result.resize(size);
  if (!file.read(result.data(), size))
  {
    SDL_Log("Failed to read file %s", path.c_str());
    return {};
  }

  return result;
}

} // namespace flb
