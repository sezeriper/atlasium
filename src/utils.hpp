#pragma once

// #include "time.hpp"

#include <SDL3/SDL.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace atl
{
// SDL_GetBasePath() is SDL-owned/cached — never free it; `inline` so all TUs share one result.
inline const std::filesystem::path& contentRoot()
{
  static const std::filesystem::path root = []
  {
    const char* base = SDL_GetBasePath();
    if (base != NULL)
    {
      std::filesystem::path p = std::filesystem::path(base) / "content";
      if (std::filesystem::exists(p))
      {
        return p;
      }
    }
    return std::filesystem::path("content");
  }();
  return root;
}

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

} // namespace atl
