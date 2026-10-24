#include "ui_overlay.hpp"

#include "utils.hpp"

#include <RmlUi/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <string>
#include <utility>

using namespace atl;

namespace atl
{
namespace ui
{

namespace
{
constexpr double MIN_DETAIL_SSE = 0.5;
constexpr double DEFAULT_MAX_DETAIL_SSE = 16.0;
constexpr double MEBIBYTE = 1024.0 * 1024.0;
constexpr std::size_t STAT_ROW_COUNT = 12;

enum StatRow
{
  StatRate,
  StatRequests,
  StatLoaded,
  StatMemory,
  StatDropped,
  StatFailures,
  StatCache,
  StatNotFound,
  StatNetwork,
  StatCacheSize,
  StatPipeline,
  StatStaging,
};

constexpr const char* STAT_VALUE_IDS[2][STAT_ROW_COUNT] = {
  {"rate-img",
   "requests-img",
   "loaded-img",
   "memory-img",
   "dropped-img",
   "failures-img",
   "cache-img",
   "notfound-img",
   "network-img",
   "cachesize-img",
   "pipeline-img",
   "staging-img"},
  {"rate-terr",
   "requests-terr",
   "loaded-terr",
   "memory-terr",
   "dropped-terr",
   "failures-terr",
   "cache-terr",
   "notfound-terr",
   "network-terr",
   "cachesize-terr",
   "pipeline-terr",
   "staging-terr"},
};

std::string formatSse(double value)
{
  char text[32];
  SDL_snprintf(text, sizeof(text), "%.1f", value);
  return text;
}

} // namespace

class DetailSseListener final: public Rml::EventListener
{
public:
  DetailSseListener(Overlay* overlay, Rml::Element* imagerySlider, Rml::Element* terrainSlider)
      : overlay_(overlay), imagerySlider_(imagerySlider), terrainSlider_(terrainSlider)
  {
  }

  void ProcessEvent(Rml::Event& event) override
  {
    const float value = event.GetParameter<float>("value", 0.0f);
    if (event.GetTargetElement() == imagerySlider_)
    {
      overlay_->setDetailSse(true, value);
    }
    else if (event.GetTargetElement() == terrainSlider_)
    {
      overlay_->setDetailSse(false, value);
    }
  }

private:
  Overlay* overlay_ = nullptr;
  Rml::Element* imagerySlider_ = nullptr;
  Rml::Element* terrainSlider_ = nullptr;
};

Overlay::Overlay() = default;

Overlay::~Overlay() = default;

SDL_AppResult Overlay::init(SDL_GPUDevice* device, SDL_Window* window, gpu::Allocator* allocator)
{
  window_ = window;

  if (renderInterface_.init(device, window, allocator) != SDL_APP_CONTINUE)
  {
    return SDL_APP_FAILURE;
  }

  systemInterface_ = std::make_unique<SystemInterface_SDL>(window);
  Rml::SetSystemInterface(systemInterface_.get());
  Rml::SetRenderInterface(&renderInterface_);
  if (!Rml::Initialise())
  {
    SDL_Log("Failed to initialize RmlUi");
    return SDL_APP_FAILURE;
  }
  SDL_Log("RmlUi %s initialized", Rml::GetVersion().c_str());

  int width = 0;
  int height = 0;
  SDL_GetWindowSizeInPixels(window, &width, &height);
  context_ = Rml::CreateContext("main", Rml::Vector2i{width, height});
  if (context_ == nullptr)
  {
    SDL_Log("Failed to create RmlUi context");
    return SDL_APP_FAILURE;
  }
  context_->SetDensityIndependentPixelRatio(SDL_GetWindowDisplayScale(window));
  renderInterface_.setViewport(width, height);

  const std::filesystem::path fontPath = contentRoot() / "fonts" / "Lato-Regular.ttf";
  if (!Rml::LoadFontFace(
        fontPath.string(), "Lato", Rml::Style::FontStyle::Normal, Rml::Style::FontWeight::Auto, /*fallback_face=*/true))
  {
    // A missing bundled font is a packaging error, same severity as a missing shader.
    SDL_Log("Failed to load UI font: %s", fontPath.c_str());
    return SDL_APP_FAILURE;
  }

  return SDL_APP_CONTINUE;
}

void Overlay::cleanup()
{
  if (detailSseListener_ != nullptr)
  {
    imagerySseSlider_->RemoveEventListener(Rml::EventId::Change, detailSseListener_.get());
    terrainSseSlider_->RemoveEventListener(Rml::EventId::Change, detailSseListener_.get());
    detailSseListener_.reset();
  }
  imagerySseSlider_ = nullptr;
  terrainSseSlider_ = nullptr;
  imagerySseLabel_ = nullptr;
  terrainSseLabel_ = nullptr;
  changedDetailSse_.reset();

  if (context_ != nullptr)
  {
    Rml::RemoveContext("main");
    context_ = nullptr;
  }
  document_ = nullptr;
  // Drains ReleaseTexture/ReleaseGeometry callbacks into renderInterface_ while
  // the allocator is still alive; must run before renderInterface_.cleanup().
  Rml::Shutdown();
  renderInterface_.cleanup();
  systemInterface_.reset();
}

void Overlay::load(std::string_view attribution, TileDetailSse detailSse)
{
  assert(detailSse.imagery > 0.0 && std::isfinite(detailSse.imagery));
  assert(detailSse.terrain > 0.0 && std::isfinite(detailSse.terrain));
  detailSse_ = detailSse;
  const double maxDetailSse =
    std::max(DEFAULT_MAX_DETAIL_SSE, std::max(detailSse.imagery * 2.0, detailSse.terrain * 2.0));
  const std::string imagerySse = formatSse(detailSse.imagery);
  const std::string terrainSse = formatSse(detailSse.terrain);
  const std::string maxSse = formatSse(maxDetailSse);

#ifdef ATLASIUM_SOURCE_DIR
  const std::filesystem::path rmlPath = std::filesystem::path(ATLASIUM_SOURCE_DIR) / "src" / "ui" / "tile_overlay.rml";
#else
  const std::filesystem::path rmlPath("src/ui/tile_overlay.rml");
#endif
  const std::string rml = loadFileText(rmlPath);
  if (rml.empty())
  {
    SDL_Log("Failed to load overlay UI document: %s", rmlPath.c_str());
    return;
  }

  document_ = context_->LoadDocumentFromMemory(rml);
  if (document_ == nullptr)
  {
    SDL_Log("Failed to load overlay UI document: %s", rmlPath.c_str());
    return;
  }

  imagerySseSlider_ = document_->GetElementById("imagery-sse");
  terrainSseSlider_ = document_->GetElementById("terrain-sse");
  imagerySseLabel_ = document_->GetElementById("imagery-sse-value");
  terrainSseLabel_ = document_->GetElementById("terrain-sse-value");
  if (
    imagerySseSlider_ == nullptr || terrainSseSlider_ == nullptr || imagerySseLabel_ == nullptr ||
    terrainSseLabel_ == nullptr)
  {
    SDL_Log("Failed to locate tile detail controls");
    document_->Close();
    document_ = nullptr;
    return;
  }

  // Apply runtime-derived attributes over the static document defaults.
  const std::string minSse = formatSse(MIN_DETAIL_SSE);
  imagerySseSlider_->SetAttribute("min", minSse);
  imagerySseSlider_->SetAttribute("max", maxSse);
  imagerySseSlider_->SetAttribute("value", imagerySse);
  terrainSseSlider_->SetAttribute("min", minSse);
  terrainSseSlider_->SetAttribute("max", maxSse);
  terrainSseSlider_->SetAttribute("value", terrainSse);
  imagerySseLabel_->SetInnerRML(imagerySse + " px");
  terrainSseLabel_->SetInnerRML(terrainSse + " px");
  if (Rml::Element* attributionText = document_->GetElementById("attribution-text"); attributionText != nullptr)
  {
    attributionText->SetInnerRML(std::string(attribution));
  }

  statsAvailable_ = true;
  for (std::size_t column = 0; column < 2; ++column)
  {
    for (std::size_t row = 0; row < STAT_ROW_COUNT; ++row)
    {
      statValues_[column][row] = document_->GetElementById(STAT_VALUE_IDS[column][row]);
      if (statValues_[column][row] == nullptr)
      {
        statsAvailable_ = false;
      }
    }
  }
  if (!statsAvailable_)
  {
    SDL_Log("Failed to locate streaming stats elements");
  }

  detailSseListener_ = std::make_unique<DetailSseListener>(this, imagerySseSlider_, terrainSseSlider_);
  imagerySseSlider_->AddEventListener(Rml::EventId::Change, detailSseListener_.get());
  terrainSseSlider_->AddEventListener(Rml::EventId::Change, detailSseListener_.get());
  document_->Show(Rml::ModalFlag::None, Rml::FocusFlag::None, Rml::ScrollFlag::None);
}

std::optional<TileDetailSse> Overlay::takeDetailSse() { return std::exchange(changedDetailSse_, std::nullopt); }

void Overlay::setDetailSse(bool imagery, double value)
{
  if (!std::isfinite(value) || value < MIN_DETAIL_SSE)
  {
    return;
  }

  double& current = imagery ? detailSse_.imagery : detailSse_.terrain;
  if (current == value)
  {
    return;
  }
  current = value;
  changedDetailSse_ = detailSse_;

  Rml::Element* label = imagery ? imagerySseLabel_ : terrainSseLabel_;
  label->SetInnerRML(formatSse(value) + " px");
}

bool Overlay::handleEvent(SDL_Event& event)
{
  if (context_ == nullptr)
  {
    return false;
  }
  return !RmlSDL::InputEventHandler(context_, window_, event);
}

void Overlay::setDimensions(int width, int height)
{
  if (context_ == nullptr)
  {
    return;
  }
  context_->SetDimensions(Rml::Vector2i{width, height});
  context_->SetDensityIndependentPixelRatio(SDL_GetWindowDisplayScale(window_));
  renderInterface_.setViewport(width, height);
}

void Overlay::update(const OverlayStats& stats)
{
  if (statsAvailable_)
  {
    updateSource(stats.imagery, 0);
    updateSource(stats.terrain, 1);
  }
  if (context_ != nullptr)
  {
    context_->Update();
  }
}

void Overlay::updateSource(const OverlaySourceStats& stats, std::uint32_t column)
{
  RateState& rateState = column == 0 ? imageryRate_ : terrainRate_;
  const std::uint64_t ticks = SDL_GetTicks();
  if (rateState.initialized)
  {
    const double dtSeconds = static_cast<double>(ticks - rateState.lastTicks) / 1000.0;
    if (dtSeconds > 0.0)
    {
      const double instant = static_cast<double>(stats.submitted - rateState.lastSubmitted) / dtSeconds;
      rateState.rate = rateState.rate == 0.0 ? instant : rateState.rate * 0.7 + instant * 0.3;
    }
  }
  else
  {
    rateState.initialized = true;
  }
  rateState.lastSubmitted = stats.submitted;
  rateState.lastTicks = ticks;

  char text[64];
  auto updateRow = [&](std::size_t row, const char* value)
  {
    Rml::Element* element = statValues_[column][row];
    if (element == nullptr)
    {
      return;
    }
    std::string& previous = lastStatText_[column][row];
    if (previous != value)
    {
      previous = value;
      element->SetInnerRML(value);
    }
  };

  SDL_snprintf(text, sizeof(text), "%.1f/s", rateState.rate);
  updateRow(StatRate, text);
  SDL_snprintf(text, sizeof(text), "%llu", static_cast<unsigned long long>(stats.submitted));
  updateRow(StatRequests, text);
  SDL_snprintf(text, sizeof(text), "%llu", static_cast<unsigned long long>(stats.loaded));
  updateRow(StatLoaded, text);
  if (column == 0)
  {
    SDL_snprintf(
      text,
      sizeof(text),
      "GPU %.1f/%.1f R%.1f S%.1f/%.1fM",
      static_cast<double>(stats.residentBytes) / MEBIBYTE,
      static_cast<double>(stats.budgetBytes) / MEBIBYTE,
      static_cast<double>(stats.reservedBytes) / MEBIBYTE,
      static_cast<double>(stats.stagingHighWaterBytes) / MEBIBYTE,
      static_cast<double>(stats.stagingBudgetBytes) / MEBIBYTE);
  }
  else
  {
    SDL_snprintf(
      text,
      sizeof(text),
      "Disk %zu CPU %.1fM Geo %.1f/%.1fM",
      stats.readyOnDisk,
      static_cast<double>(stats.transientDecodeBytes) / MEBIBYTE,
      static_cast<double>(stats.geometryBytes) / MEBIBYTE,
      static_cast<double>(stats.geometryBudgetBytes) / MEBIBYTE);
  }
  updateRow(StatMemory, text);
  SDL_snprintf(
    text,
    sizeof(text),
    "%llu / %llu / %llu",
    static_cast<unsigned long long>(stats.dropped),
    static_cast<unsigned long long>(stats.evictions),
    static_cast<unsigned long long>(stats.capacityWaits));
  updateRow(StatDropped, text);
  SDL_snprintf(text, sizeof(text), "%llu", static_cast<unsigned long long>(stats.failures));
  updateRow(StatFailures, text);
  SDL_snprintf(
    text,
    sizeof(text),
    "%llu / %llu",
    static_cast<unsigned long long>(stats.cacheHits),
    static_cast<unsigned long long>(stats.cacheWrites));
  updateRow(StatCache, text);
  SDL_snprintf(text, sizeof(text), "%llu", static_cast<unsigned long long>(stats.notFound));
  updateRow(StatNotFound, text);
  SDL_snprintf(
    text,
    sizeof(text),
    "%llu / %.1fM",
    static_cast<unsigned long long>(stats.networkRequests),
    static_cast<double>(stats.networkBytes) / MEBIBYTE);
  updateRow(StatNetwork, text);
  SDL_snprintf(text, sizeof(text), "%.1fM", static_cast<double>(stats.cacheBytes) / MEBIBYTE);
  updateRow(StatCacheSize, text);
  if (column == 0)
  {
    SDL_snprintf(text, sizeof(text), "Ready %zu", stats.readyOnDisk);
  }
  else
  {
    SDL_snprintf(
      text,
      sizeof(text),
      "Q%zu R%llu",
      stats.queuedRebuilds,
      static_cast<unsigned long long>(stats.redecodes));
  }
  updateRow(StatPipeline, text);
  if (column == 0)
  {
    SDL_snprintf(
      text,
      sizeof(text),
      "%.1f/%.1fM",
      static_cast<double>(stats.stagingHighWaterBytes) / MEBIBYTE,
      static_cast<double>(stats.stagingBudgetBytes) / MEBIBYTE);
  }
  else
  {
    SDL_snprintf(text, sizeof(text), "%.1fM", static_cast<double>(stats.transientDecodeBytes) / MEBIBYTE);
  }
  updateRow(StatStaging, text);
}

void Overlay::render(SDL_GPUCommandBuffer* commandBuffer, SDL_GPUTexture* swapchainTexture)
{
  if (context_ == nullptr)
  {
    return;
  }

  const SDL_GPUColorTargetInfo colorTargetInfo{
    .texture = swapchainTexture,
    .mip_level = 0,
    .layer_or_depth_plane = 0,
    .clear_color{0.0f, 0.0f, 0.0f, 1.0f},
    .load_op = SDL_GPU_LOADOP_LOAD,
    .store_op = SDL_GPU_STOREOP_STORE,
  };
  SDL_GPURenderPass* renderPass =
    SDL_BeginGPURenderPass(commandBuffer, &colorTargetInfo, 1, nullptr); // no depth target
  renderInterface_.beginPass(renderPass, commandBuffer);
  context_->Render();
  renderInterface_.endPass();
  SDL_EndGPURenderPass(renderPass);
}

} // namespace ui
} // namespace atl
