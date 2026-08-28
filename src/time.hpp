#pragma once

#include <SDL3/SDL.h>

#include <string_view>

namespace flb
{
using TimePoint = Uint64;
using Duration = Uint64;

static const double frequency = static_cast<double>(SDL_GetPerformanceFrequency());

static inline TimePoint now() { return SDL_GetPerformanceCounter(); }

static inline double toSeconds(Duration duration) { return static_cast<double>(duration) / frequency; }

static inline double toMilliseconds(Duration duration) { return (static_cast<double>(duration) * 1000.0) / frequency; }

class Timer
{
public:
  Timer(std::string_view msg) : msg(msg), start(now()) { }

  ~Timer()
  {
    const TimePoint end = now();
    const Duration duration = end - start;
    SDL_Log("%s: %.6f milliseconds", msg.data(), toMilliseconds(duration));
  }

private:
  std::string_view msg;
  TimePoint start;
};
} // namespace flb
