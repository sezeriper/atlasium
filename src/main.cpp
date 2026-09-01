#include "app.hpp"
#include "time.hpp"

#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <SDL3_shadercross/SDL_shadercross.h>

SDL_AppResult SDL_AppInit(void** appstate, int argc, char** argv)
{
  // must be deleted in SDL_AppQuit
  auto app = new atl::App();
  SDL_AppResult result = app->init();
  if (result != SDL_APP_CONTINUE)
  {
    delete app;
    return result;
  }
  *appstate = app;

  return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void* appstate, SDL_Event* event)
{
  auto* app = static_cast<atl::App*>(appstate);
  SDL_AppResult result = app->handleEvent(event);
  if (result != SDL_APP_CONTINUE)
  {
    return result; // Forward SUCCESS (quit) or FAILURE directly
  }
  return SDL_APP_CONTINUE;
}

static SDL_AppResult propagateStage(SDL_AppResult result, const char* stage)
{
  if (result == SDL_APP_CONTINUE)
  {
    return SDL_APP_CONTINUE;
  }
  SDL_Log(result == SDL_APP_SUCCESS ? "AppIterate %s requested quit" : "AppIterate %s failed", stage);
  return result;
}

static atl::TimePoint lastFpsLog = 0;
static Uint64 frameCount = 0;
SDL_AppResult SDL_AppIterate(void* appstate)
{
  auto* app = static_cast<atl::App*>(appstate);

  const atl::TimePoint now = atl::now();

  if (atl::toSeconds(now - lastFpsLog) >= 1.0 && frameCount != 0)
  {
    SDL_Log("FPS: %.2f", static_cast<double>(frameCount) / atl::toSeconds(now - lastFpsLog));
    lastFpsLog = now;
    frameCount = 0;
  }

  SDL_AppResult result = propagateStage(app->update(), "update");
  if (result == SDL_APP_CONTINUE)
  {
    result = propagateStage(app->draw(), "draw");
  }
  if (result != SDL_APP_CONTINUE)
  {
    return result;
  }

  ++frameCount;
  return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void* appstate, SDL_AppResult result)
{
  auto app = (atl::App*)appstate;
  if (app)
  {
    app->cleanup();
    delete app;
  }
}
