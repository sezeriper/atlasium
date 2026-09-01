# Repository Guidelines

## Project Overview

Atlasium is a native C++23 terrain-generation application for games and 3D applications. Its product goal is to turn real Earth geospatial data—terrain imagery and digital elevation models (DEMs)—into game-ready environments. The current implementation provides the rendering foundation: it selects visible imagery tiles, streams JPEG textures asynchronously, and renders ECS entities through SDL GPU.

## Architecture & Data Flow

- **Composition root:** `atl::App` (`src/app.hpp`, `src/app.cpp`) owns the window, renderer, GPU allocator, camera, EnTT registry, and `TileManager`. Initialize in dependency order and release in reverse order.
- **SDL lifecycle:** `src/main.cpp` uses SDL callback entry points (`SDL_AppInit`, `SDL_AppEvent`, `SDL_AppIterate`, `SDL_AppQuit`), not a conventional `main`. Preserve `SDL_AppResult` propagation.
- **Per-frame path:** SDL callback → `App::update` → `TileManager::update` (LOD/culling, request planning, decode-result integration, ECS visibility, GPU uploads) → `Renderer::draw` (visible ECS tiles).
- **Tile path:** `TileLodSelector` selects visible leaves; `TilePlanner` chooses resident ancestor fallbacks and prioritizes requests; `StreamerCore` is the shared imagery/elevation base (pool lifecycle, fetch-decode drain, stale/failed outcomes, stats glue) with policy hooks that `TileStreamer` and `ElevationStreamer` override; `TileStreamer` submits and integrates work; `TileDecodePool` decodes JPEGs on worker threads; `TileAssetStore` tracks texture residency and eviction.
- **LOD selection rule:** `TileLodSelector::selectVisibleLeaves` refines a tile while its projected screen-space error exceeds `MAX_SCREEN_SPACE_ERROR_PX` (32.0 px, calibrated): `SSE = geometricError * viewportHeight / (distance * 2 * tan(fovY/2))` (Cesium's perspective formula), `distance = max(0, |cam − tileSphere.center| − radius)` (Cesium `TileBoundingSphere.distanceToCamera`; 0 = inside → refine), and a synthesized `geometricError = radius * √2 / 256` — one data texel of the 256×256 tile. Leaf depth scales with camera altitude, fov, and viewport height; level-19 leaves (`MAX_DEPTH == 19`, ≈76 m tiles) appear near the nadir at ≈90 m altitude and tiles away from the nadir resolve shallower. Do not assume how many distinct leaves a camera path will visit; measure it.
- **Pipeline observability:** `TileManager::stats()` / `TileStreamer::stats()` expose counters (submitted, loaded, failures, queueDrops, outstanding, resident, textureBytes) for tests; prefer assertions on those over exact tile sets.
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

- Follow the KISS principle: implement the simplest design that satisfies the observable contract. Do not add generic machinery, configuration knobs, or accounting without a concrete present need; prefer plain sizes, counts, and direct logic.
- C++23; `namespace atl` with nested namespaces such as `atl::gpu` and `atl::component`.
- Use PascalCase types, camelCase functions, and trailing `_` for private members where the surrounding type does. Prefer `constexpr` for constants and designated initializers for aggregates.
- `.clang-format` requires 2-space indentation, Allman braces, left-aligned pointers, sorted include blocks, and a 120-column limit.
- Favor small explicit lifecycle APIs: default construct, then `init(...)`; use paired `start`/`stop` or `init`/`cleanup` methods. Preserve existing initialization and teardown ordering.
- Lifecycle methods assume their documented call order: `init` establishes required dependencies and `cleanup` follows successful initialization. Do not add null checks, idempotence branches, or fallback values to mask lifecycle misuse; use debug `assert`s for programmer-owned preconditions instead.
- Inject narrow non-owning dependencies explicitly, e.g. `TileManager::init(entt::registry*, gpu::Allocator*)`; assert required pointers rather than adding globals.
- Use `std::span` for non-owning ranges, early returns for failure paths, and keep hot paths allocation-conscious.
- Use `assert` for programmer invariants. Retain validation for external data, SDL/API failures, optional features, and asynchronous state transitions; at SDL/API boundaries, log `SDL_GetError()` and return the existing failure result, null handle, or empty span convention. Do not introduce exception-based control flow.
- Verify API signatures and struct field names against the pinned headers before writing code. SDL3 init APIs return `bool` (true = success), not SDL2-style 0-on-success — test with `!SDL_InitSubSystem(...)`. EnTT `each()` tuples omit empty (tag) components, e.g. `registry.view<component::Visible, component::Texture>().each()` decomposes as `(entity, Texture&)`. Designated initializers must use real field names: `GeoCoords` is `{latitude, longitude}` (`math.hpp`), not `.lat`/`.lon`.
- `TileManager::init(registry, allocator, fetchConfig = {})` takes an optional `TileFetchConfig`; the only local tile store is the write-through cache rooted at `fetchConfig.cacheRoot` (default `contentRoot() / "tiles" / "mapbox_cache"`, required non-empty), so tiles missing from the cache are fetched over the network (Mapbox) or reported `NotFound` in offline mode. `testFlyby` points `cacheRoot` at `ATLASIUM_TEST_TILE_ROOT` from `CMakeLists.txt`, using pre-populated fixtures as the local store until they are removed.
- Tests that walk visible ECS tiles must call `tileManager.update(camera, now())` with a real `Camera` whose yaw/pitch/up are set explicitly; `Camera::getFront` uses yaw = 0 as surface-north with positive yaw rotating toward west (so east = -90°). `Camera::viewportHeight` (vertical drawing-surface pixels) must be set explicitly in tests — the LOD selector asserts it is > 0; `App` sets it from `SDL_GetWindowSizeInPixels` and pixel-size events.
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

- `atlasium_tile_loading_tests` is a standalone native executable registered in CTest as `tile_loading_policy` with a 60-second timeout.
- Tests use a local `expect(bool, std::string_view)` helper rather than a third-party framework. Failures accumulate and cause a nonzero exit; add observable contract tests in `tests/tile_loading_tests.cpp` using the same style.
- Existing coverage includes planner ordering, asset transitions/eviction, UV transforms, JPEG decode errors, queue backpressure, shutdown, and `testLodSse()` — a pure-math contract that leaf depth responds to fov, viewport height, and altitude (no GPU/fixtures needed) — and `testFlyby()` — a deterministic integration stress sweep over the downloaded Eskişehir fixture bbox (from `tools/azure_map_downloader/download_eskisehir.sh`: lat 39.740466–39.81863, lon 30.467101–30.614928). `testFlyby()` serpentines 40 rows × 120 frames at 90 m altitude plus a 400-frame hold, then asserts through `TileManager::stats()`: `loaded >= 6000`, `resident >= 512`, `seenVisible >= 6000`, `framesWithVisible >= 4000`, the 256 MB texture budget, and `loaded > resident` (LRU eviction cycling). It skips with a log when the fixture tree is absent and requires a GPU/Metal device; runtime ≈ 23 s on the dev machine (measured 2026-08 with `MAX_SCREEN_SPACE_ERROR_PX = 32.0`; ≈15k tiles loaded). Use bounded polling helpers and RAII temporary fixtures for asynchronous/filesystem cases.
- Set sample thresholds from measured runs with ≥ 2x margins; never ship assumption-derived or unmeasured thresholds, and re-measure before tuning them. Do not assert `failures` or `outstanding`: missing tiles cycle retry cooldowns by design, so neither settles to a stable value.
- Only one generic cache remains: `LRUCache` (probe, `src/lru_cache.hpp`), which backs `TileManager`'s geometry cache. `LinkedLRUCache` and its comparison benchmark were removed; do not reintroduce a second generic cache without a measured need.
- No coverage instrumentation or reporting requirement is configured. Test changed public behavior; do not add source-text or implementation-detail assertions.
- For changes involving provider data, follow `docs/geodata-services.md`: preserve runtime attribution, cache imagery, do not bulk-scrape restricted imagery, and treat documented 404/missing-tile conditions as missing data rather than blind retries.
- Agent-driven verification must skip input-driven runs (key injection, UI driving) and visual checks (screenshots). Prove behavior from logs and state instead (e.g. `SDL_Log` output, `TileManager::stats()`); when only an interactive or visual check would do, omit it and report it explicitly as not performed.
