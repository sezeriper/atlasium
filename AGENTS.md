# Repository Guidelines

## Project Overview

Atlasium is a native C++23 terrain-generation application for games and 3D applications. Its product goal is to turn real Earth geospatial data—terrain imagery and digital elevation models (DEMs)—into game-ready environments. The current implementation provides the rendering foundation: it selects visible imagery tiles, streams JPEG textures asynchronously, and renders ECS entities through SDL GPU.

## Architecture & Data Flow

- **Composition root:** `atl::App` (`src/app.hpp`, `src/app.cpp`) owns the window, renderer, GPU allocator, camera, EnTT registry, and `TileManager`. Initialize in dependency order and release in reverse order.
- **SDL lifecycle:** `src/main.cpp` uses SDL callback entry points (`SDL_AppInit`, `SDL_AppEvent`, `SDL_AppIterate`, `SDL_AppQuit`), not a conventional `main`. Preserve `SDL_AppResult` propagation.
- **Per-frame path:** SDL callback → `App::update` → `TileManager::update` (LOD/culling, request planning, decode-result integration, ECS visibility, GPU uploads) → `Renderer::draw` (visible ECS tiles).
- **Tile path:** `TileLodSelector` selects visible leaves; `TilePlanner` chooses resident ancestor fallbacks and prioritizes requests; `TileStreamer` submits and integrates work; `TileDecodePool` decodes JPEGs on worker threads; `TileAssetStore` tracks texture residency and eviction.
- **Thread boundary:** decoding is worker-thread work. ECS mutation, GPU resource creation/release, allocator uploads, and result state transitions stay on the main thread.
- **Residency invariants:** preserve generation IDs, bounded request/result queues, decoded-byte limits, per-frame upload limits, cooldowns, and LRU eviction protection when editing tile streaming. Texture residency (`TileAssetStore`) and geometry/ECS residency (`TileManager`) are separate lifecycles.
- **Product direction:** extend the tiled-data foundation into a terrain-generation pipeline: imagery and DEM inputs → streamed/cached geospatial tiles → terrain geometry, materials, and LODs → game-ready environments. New pipeline work must make coordinate reference systems, units, dataset provenance, resolution, and cache-versus-generated-asset ownership explicit; no export format is established yet.

## Key Directories

- `src/` — current renderer/tile-streaming foundation for terrain generation, plus ECS components and GPU renderer/allocator.
- `src/gpu/` — SDL GPU device, render passes, pipelines, staging allocation, and raw GPU-resource lifetime management.
- `tests/` — native public-contract tests for tile planning, asset state, UVs, and asynchronous decoding.
- `content/` — shaders, models, and local tile fixtures/data. Downloaded tiles are ignored; do not commit generated tile payloads.
- `tools/azure_map_downloader/` — Python Cesium-ion imagery downloader and regional/global wrapper scripts.
- `docs/` — geodata service constraints and tile-provider guidance.
- `external/` — vendored Git submodules; do not treat their code or docs as project conventions.

## Development Commands

Use the project’s Ninja multi-config workflow from `.zed/tasks.json`:

```sh
cmake -B build -G "Ninja Multi-Config"
cmake --build build --config Debug
build/Debug/atlasium
```

Release build/run:

```sh
cmake --build build --config Release
build/Release/atlasium
```

Build and run the native test target:

```sh
cmake --build build --config Debug --target atlasium_tile_loading_tests
ctest --test-dir build -C Debug --output-on-failure
```

Fresh builds require initialized `external/` submodules. CMake fetches pinned libjpeg-turbo as an external project. Enable thread-sanitizer instrumentation with `-DATLASIUM_TSAN=ON` when investigating streaming concurrency.

No project lint command, formatter wrapper, package-manager manifest, or CMake preset is defined. Format changed C++ with the repository `.clang-format` configuration rather than inventing a separate style or command.

## Code Conventions & Common Patterns

- C++23; `namespace atl` with nested namespaces such as `atl::gpu` and `atl::component`.
- Use PascalCase types, camelCase functions, and trailing `_` for private members where the surrounding type does. Prefer `constexpr` for constants and designated initializers for aggregates.
- `.clang-format` requires 2-space indentation, Allman braces, left-aligned pointers, sorted include blocks, and a 120-column limit.
- Favor small explicit lifecycle APIs: default construct, then `init(...)`; use paired `start`/`stop` or `init`/`cleanup` methods. Preserve existing initialization and teardown ordering.
- Inject narrow non-owning dependencies explicitly, e.g. `TileManager::init(entt::registry*, gpu::Allocator*)`; assert required pointers rather than adding globals.
- Use `std::span` for non-owning ranges, early returns for failure paths, and keep hot paths allocation-conscious.
- Use `assert` for programmer invariants. At SDL/API boundaries, log `SDL_GetError()` with `SDL_Log` and return the existing failure result, null handle, or empty span convention. Do not introduce exception-based control flow.
- Keep state transitions explicit. Tile loads use monotonic generations to discard stale results; failed submissions must roll back the request state.
- Decode-pool concurrency uses `std::jthread`, stop tokens, mutex-protected bounded deques, condition variables, acquire/release lifecycle flags, and relaxed counters. Do not move GPU or EnTT work into workers.
- GPU wrappers own raw SDL resources and must release pending allocator references before releasing their resources. Follow the owner layer’s existing cleanup path.

## Important Files

- `src/main.cpp` — SDL callback lifecycle and frame dispatch.
- `src/app.cpp` / `src/app.hpp` — application composition, initialization/cleanup order, input, camera update.
- `src/tile_manager.cpp` — main-thread tile orchestration, ECS geometry cache, culling, and uploads.
- `src/tile_streamer.cpp` — bounded decode-result draining, texture upload, retry, and eviction behavior.
- `src/tile_decode_pool.cpp` — threaded JPEG decoder queues and shutdown synchronization.
- `src/tile_asset_store.hpp` — texture residency state machine and LRU accounting.
- `src/tile_planner.hpp` — deterministic fallback/refinement request ordering.
- `src/gpu/renderer.cpp` and `src/gpu/allocator.hpp` — render path, staging uploads, and GPU resource ownership.
- `CMakeLists.txt` — dependencies, targets, CTest registration, and `ATLASIUM_TSAN`.
- `tests/tile_loading_tests.cpp` — all first-party test contracts and test helpers.
- `docs/geodata-services.md` — tile-service semantics, attribution, provider, cache, and retry constraints.

## Runtime/Tooling Preferences

- Required language/build stack: C++23, CMake 3.16+, and Ninja Multi-Config.
- The application depends on SDL3, SDL_shadercross, glm, EnTT, and static libjpeg-turbo. SDL, SDL_shadercross, glm, and EnTT are Git submodules.
- The `.clangd` configuration excludes `build` and `external`; do not rely on project language-server indexing for those trees. Zed uses `clangd --header-insertion=never` and format-on-save for C++.
- Release uses IPO and `-march=native`; build release artifacts on the intended target CPU.
- There is no Node/Bun, Python, Conan, vcpkg, Meson, Make, or other root package-manager workflow. Python is only required for `tools/azure_map_downloader`; its pinned dependencies are in `tools/azure_map_downloader/requirements.txt`.
- The downloader requires `CESIUM_TOKEN` and can generate large ignored output trees. Its wrappers run from `tools/azure_map_downloader/`, for example `./download_eskisehir.sh`. Never commit downloaded imagery, secrets, or provider tokens.

## Testing & QA

- `atlasium_tile_loading_tests` is a standalone native executable registered in CTest as `tile_loading_policy` with a 15-second timeout.
- Tests use a local `expect(bool, std::string_view)` helper rather than a third-party framework. Failures accumulate and cause a nonzero exit; add observable contract tests in `tests/tile_loading_tests.cpp` using the same style.
- Existing coverage includes planner ordering, asset transitions/eviction, UV transforms, JPEG decode errors, queue backpressure, and shutdown. Use bounded polling helpers and RAII temporary fixtures for asynchronous/filesystem cases.
- No coverage instrumentation or reporting requirement is configured. Test changed public behavior; do not add source-text or implementation-detail assertions.
- For changes involving provider data, follow `docs/geodata-services.md`: preserve runtime attribution, cache imagery, do not bulk-scrape restricted imagery, and treat documented 404/missing-tile conditions as missing data rather than blind retries.
