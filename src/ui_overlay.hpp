#pragma once

#include "RmlUi_Platform_SDL.h"
#include "ui_render_interface.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace Rml
{
class Context;
class Element;
class ElementDocument;
} // namespace Rml

namespace atl
{
namespace gpu
{
class Allocator;
}

namespace ui
{
struct TileDetailSse
{
  double imagery;
  double terrain;
};

// Neutral per-source streaming snapshot for the HUD; keeps the UI layer
// independent of the streamer/asset-store internals.
struct OverlaySourceStats
{
  std::uint64_t submitted = 0;
  std::uint64_t loaded = 0;
  std::uint64_t failures = 0;
  std::uint64_t dropped = 0;
  std::uint64_t cacheHits = 0;
  std::uint64_t cacheWrites = 0;
  std::uint64_t notFound = 0;
  std::uint64_t networkRequests = 0;
  std::uint64_t networkBytes = 0;
  std::size_t resident = 0;
  std::size_t residentBytes = 0;
  std::size_t cacheBytes = 0;
  std::size_t budgetBytes = 0;
  std::size_t reservedBytes = 0;
  std::size_t readyOnDisk = 0;
  std::size_t transientDecodeBytes = 0;
  std::size_t queuedRebuilds = 0;
  std::uint64_t redecodes = 0;
  std::size_t geometryCount = 0;
  std::size_t geometryBytes = 0;
  std::size_t geometryBudgetBytes = 0;
  std::uint64_t evictions = 0;
  std::uint64_t capacityWaits = 0;
  std::size_t stagingBytes = 0;
  std::size_t stagingHighWaterBytes = 0;
  std::size_t stagingBudgetBytes = 0;
};

struct OverlayStats
{
  OverlaySourceStats imagery;
  OverlaySourceStats terrain;
};

class DetailSseListener;

class Overlay
{
public:
  Overlay();
  ~Overlay();
  SDL_AppResult init(SDL_GPUDevice* device, SDL_Window* window, gpu::Allocator* allocator);
  void cleanup();

  void load(std::string_view attribution, TileDetailSse detailSse);
  std::optional<TileDetailSse> takeDetailSse();
  bool handleEvent(SDL_Event& event);        // true = consumed by UI
  void setDimensions(int width, int height); // physical pixels
  void update(const OverlayStats& stats);
  void render(SDL_GPUCommandBuffer* commandBuffer, SDL_GPUTexture* swapchainTexture);

private:
  friend class DetailSseListener;

  void setDetailSse(bool imagery, double value);
  void updateSource(const OverlaySourceStats& stats, std::uint32_t column);

  struct RateState
  {
    std::uint64_t lastSubmitted = 0;
    std::uint64_t lastTicks = 0;
    double rate = 0.0; // exponentially smoothed submitted/s
    bool initialized = false;
  };
  static constexpr std::size_t STAT_ROW_COUNT = 12;

  SDL_Window* window_ = nullptr;
  RenderInterface renderInterface_;
  std::unique_ptr<SystemInterface_SDL> systemInterface_;
  Rml::Context* context_ = nullptr;
  Rml::ElementDocument* document_ = nullptr;
  Rml::Element* imagerySseSlider_ = nullptr;
  Rml::Element* terrainSseSlider_ = nullptr;
  Rml::Element* imagerySseLabel_ = nullptr;
  Rml::Element* terrainSseLabel_ = nullptr;
  Rml::Element* statValues_[2][STAT_ROW_COUNT] = {};
  bool statsAvailable_ = false;
  std::unique_ptr<DetailSseListener> detailSseListener_;
  TileDetailSse detailSse_{};
  std::optional<TileDetailSse> changedDetailSse_;
  RateState imageryRate_;
  RateState terrainRate_;
  std::array<std::string, STAT_ROW_COUNT> lastStatText_[2];
};
} // namespace ui
} // namespace atl
