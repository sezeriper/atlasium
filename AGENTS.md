# Repository Guidelines

## Project Overview

Atlasium is a native C++23 application that turns real Earth geospatial data—terrain imagery and digital elevation models—into game-ready terrain. The current foundation selects visible imagery tiles, streams JPEG textures asynchronously, and renders ECS entities through SDL GPU; the product direction extends it into: imagery and DEM inputs → streamed/cached geospatial tiles → terrain geometry, materials, and LODs.

New pipeline work must make coordinate reference systems, units, dataset provenance, resolution, and cache-versus-generated-asset ownership explicit. No export format is established yet.

## Architecture & Data Flow

- **Composition root:** `atl::App` (`src/app.cpp`) owns the window, renderer, GPU allocator, camera, EnTT registry, and `TileManager`. Initialize in dependency order; release in reverse order.
- **SDL lifecycle:** `src/main.cpp` uses SDL callback entry points (`SDL_AppInit`, `SDL_AppEvent`, `SDL_AppIterate`, `SDL_AppQuit`), not a conventional `main`. Preserve `SDL_AppResult` propagation.
- **Per-frame path:** SDL callback → `App::update` → `TileManager::update` (LOD/culling, request planning, decode-result integration, ECS visibility, GPU uploads) → `Renderer::draw`.
- **Tile path:** `TileLodSelector` performs one culling/SSE traversal with independent imagery and terrain policies, emits the finer desired render partition, then admission-bounds each source target set: the deepest uniform ancestor cover that fits is retained and remaining slots go to the nearest exact targets. `TilePlanner` resolves each admitted target to a resident ancestor and orders fallback/refinement requests; `StreamerCore` is the shared imagery/elevation base (pool lifecycle, fetch-decode drain, stale/failed outcomes, stats glue) with hooks overridden by `TileStreamer` (imagery) and `ElevationStreamer` (DEM); `TileDecodePool` decodes JPEGs on worker threads; `TileAssetStore` tracks texture residency and eviction.
- **LOD rule:** each policy refines while its projected screen-space error exceeds its own budget: `SSE = geometricError * viewportHeight / (distance * 2 * tan(fovY/2))` (Cesium's perspective formula), `distance = max(0, |cam − tileSphere.center| − radius)` (0 = camera inside → refine), synthesized `geometricError = radius * √2 / 256` — one data texel of the 256×256 tile. Defaults are imagery 8 px through z21 and terrain 4 px through z15; both enter z1, and geometry follows the finer desired partition. `TileLodPolicy::maxLevel` limits desired depth; `maxSourceTiles` limits admitted source residency without changing geometry or the other stream. `TileManager` clamps admission to the per-stream resident capacity minus two result batches for protected refinement transitions. `TileFetchConfig::maxNetworkZoom` remains only a cache-miss network limit. Never collapse these policies into one shared leaf set, bypass admission, or assume how many targets a camera path visits; measure it.
- **Camera controls (`EarthCamera`, `src/camera.hpp`):** a faithful port of Mapbox GL JS controls on the ECEF globe. State mirrors Mapbox Transform: `zoom = log2(focalPx · cos(lat) · 2πR / (512 · distance))` (cameraToCenterDistance relation, `geo/transform.ts`); bearing = `heading`, pitch = `tilt`. Drag pan follows Mapbox's **globe** projection path: uniform pixel-rate rotation, deliberately NO ground-anchor grab (that is the mercator path's tracking ellipsoid) — never re-add grab/latch/rate-matching machinery; it was removed after a measured 2–3 turn patch cycle. Wheel zooms pin the cursor ground point via an exact ray-sphere solve (`setLocationAtPoint`), not a fixpoint. SDL wheel notches are calibrated to one browser notch = `WHEEL_ZOOM_DELTA` (4.000244 px); `WHEEL_NOTCH_PX` is the feel knob. Documented deviations: cradle-release guard (<8 px final motion = no fling), altitude/latitude clamps instead of min/maxZoom, no box zoom / touch gestures. GLM gotcha: `quat * vec3` already applies a rotation — `quat * v * conj(quat)` rotates twice.
- **Observability:** `TileManager::stats()` / `TileStreamer::stats()` expose counters (submitted, loaded, failures, queueDrops, outstanding, resident, textureBytes). Prefer assertions on those over exact tile sets. The RmlUi overlay shows a per-source (imagery/terrain) Streaming HUD fed from those stats every frame: smoothed requests/s, totals, in-memory resident count + MiB, dropped, failures, cache hits/writes, not-found, network reqs/MiB, and on-disk cache size. Its markup and styles live in `src/ui/tile_overlay.rml` (loaded via `ATLASIUM_SOURCE_DIR`); `src/ui_overlay.cpp` only applies runtime slider attributes and text.
- **Thread boundary:** decoding is worker-thread work. ECS mutation, GPU resource creation/release, allocator uploads, and result state transitions stay on the main thread; never move GPU or EnTT work into workers.
- **Residency invariants:** preserve generation IDs, bounded request/result queues, decoded-byte limits, per-frame upload limits, cooldowns, LRU eviction protection, and source-target admission before request planning. Texture residency (`TileAssetStore`) and geometry/ECS residency (`TileManager`) are separate lifecycles. When desired detail exceeds residency, coarsen source targets while retaining full ancestor coverage; never raise memory until an arbitrary SSE fits.

## Key Directories

- `src/` — renderer/tile-streaming foundation, terrain geometry generation, ECS components, GPU renderer/allocator.
- `src/gpu/` — SDL GPU device, render passes, pipelines, staging allocation, raw GPU-resource lifetime.
- `tests/` — native public-contract tests (see Testing & QA).
- `content/` — shaders, models, local tile fixtures. Downloaded tiles are ignored; never commit generated tile payloads.
- `docs/` — geodata service constraints and tile-provider guidance.
- `external/` — vendored Git submodules; do not treat their code or docs as project conventions.

## Building & Running

Ninja multi-config workflow:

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

Native test target:

```sh
cmake --build build --config Debug --target atlasium_tile_loading_tests
ctest --test-dir build -C Debug --output-on-failure
```

- Fresh builds require initialized `external/` submodules; CMake fetches pinned libjpeg-turbo as an external project.
- Enable thread-sanitizer instrumentation with `-DATLASIUM_TSAN=ON` when investigating streaming concurrency.
- Release uses IPO and `-march=native`; build release artifacts on the intended target CPU.
- There is no root package-manager workflow, CMake preset, or lint command. Format changed C++ with the repository `.clang-format` configuration rather than inventing a style or command.

## Tooling & Dependencies

- Stack: C++23, CMake 3.16+, Ninja Multi-Config. Depends on SDL3, SDL_shadercross, glm, EnTT, and static libjpeg-turbo (SDL, SDL_shadercross, glm, EnTT are submodules).
- `.clangd` excludes `build` and `external`; do not rely on language-server indexing for those trees.

## Code Conventions

- **KISS:** implement the simplest design that satisfies the observable contract. No generic machinery, configuration knobs, or accounting without a concrete present need; prefer plain sizes, counts, and direct logic.
- **Style:** 2-space indentation, Allman braces, left-aligned pointers, sorted includes, 120-column limit (`.clang-format`). PascalCase types, camelCase functions, trailing `_` for private members where the surrounding type does. Prefer `constexpr` for constants and designated initializers for aggregates.
- **Lifecycle:** small explicit APIs — default construct, then `init(...)`; paired `start`/`stop` or `init`/`cleanup`. `init` establishes dependencies, `cleanup` follows successful initialization, and both assume the documented call order: no null checks, idempotence branches, or fallback values masking lifecycle misuse — use debug `assert`s for programmer-owned preconditions.
- **Dependencies:** inject narrow non-owning dependencies explicitly, e.g. `TileManager::init(entt::registry*, gpu::Allocator*)`; assert required pointers rather than adding globals.
- **Errors:** `assert` for programmer invariants; validate external data, SDL/API failures, optional features, and asynchronous state transitions. At SDL/API boundaries, log `SDL_GetError()` and return the existing failure result, null handle, or empty span convention. No exception-based control flow. Use `std::span` for non-owning ranges, early returns for failure paths, and keep hot paths allocation-conscious.
- **API gotchas (verify against pinned headers before writing code):**
  - SDL3 init APIs return `bool` (true = success), not SDL2-style 0-on-success — test with `!SDL_InitSubSystem(...)`.
  - EnTT `each()` tuples omit empty (tag) components: `registry.view<component::Visible, component::Texture>().each()` decomposes as `(entity, Texture&)`.
  - Designated initializers use real field names: `GeoCoords` is `{latitude, longitude}` (`src/math.hpp`), not `.lat`/`.lon`.
- **State transitions:** keep explicit. Tile loads use monotonic generations to discard stale results; failed submissions must roll back the request state.
- **Concurrency:** decode pool uses `std::jthread`, stop tokens, mutex-protected bounded deques, condition variables, acquire/release lifecycle flags, and relaxed counters. Keep that synchronization discipline when editing it.
- **GPU ownership:** wrappers own raw SDL resources and must release pending allocator references before releasing their resources; follow the owner layer's existing cleanup path.

## Tile Streaming & Cache Semantics

- `TileManager::init(registry, allocator, TileManagerConfig config = {})` takes imagery/elevation fetch configs plus typed imagery/terrain `TileLodPolicy` settings. The defaults are imagery 8 px/z21 and terrain 4 px/z15; manager initialization clamps `maxSourceTiles` to 1008 imagery targets (1024 texture slots minus two 8-tile upload batches) and 3968 terrain targets (4096 heightfield slots minus two 64-result batches). Fetch `maxNetworkZoom` remains independent so cached sources above it can load. The only local tile stores are write-through caches rooted at `config.imageryFetch.cacheRoot` and `config.elevationFetch.cacheRoot`: the fetch pools serve cache hits, download misses, write them back, and prune to `maxCacheBytes` (default 1 GiB). Empty roots at the `TileManager` boundary are defaulted by `StreamerCore` to `contentRoot() / "tiles" / "mapbox_cache"` (imagery) or `.../terrarium_cache` (elevation); `TileFetchPool::init` asserts they end up non-empty.
- Network fetches build the Mapbox URL via `mapboxTileUrl` (tileset `mapbox.satellite`, `.jpeg`) unless `urlTemplate` is set, and only when `accessToken` is non-empty. Network disablement is derived, not a flag: `accessToken.empty() && urlTemplate.empty()` (the app logs "offline mode" when `MAPBOX_ACCESS_TOKEN` is unset; tests use `file://` URLs). Elevation defaults to the terrarium template (no token; `maxNetworkZoom = TERRARIUM_MAX_ZOOM`).
- A cache miss resolves as `TileFetchError::NotFound` when: network is disabled, the tile is above `maxNetworkZoom`, or the server returns HTTP 404. Streamers treat `NotFound` as a retryable miss (retry cooldown), not a hard failure; 401/403 → `Auth` (throttled logging), 429 → `RateLimited`, curl/5xx → `Network`.
- `testFlyby` points both streams at pre-populated fixtures — `ATLASIUM_TEST_TILE_ROOT` (`content/tiles/eskisehir`) and `ATLASIUM_TEST_ELEVATION_ROOT` (`content/tiles/eskisehir_terrarium`) — with `maxCacheBytes` raised so the fixture tree is never evicted.
- Provider-data changes follow `docs/geodata-services.md`: preserve runtime attribution, cache imagery, do not bulk-scrape restricted imagery, and treat documented 404/missing-tile conditions as missing data rather than blind retries.

## Testing & QA

- `atlasium_tile_loading_tests` is a standalone native executable registered in CTest as `tile_loading_policy` with a 60-second timeout. Tests use a local `expect(bool, std::string_view)` helper (failures accumulate, nonzero exit); add contract tests the same way.
- Coverage (all in `tests/tile_loading_tests.cpp`): planner ordering; asset-store transitions/eviction; UV transforms; LOD SSE math (`testLodSse`, pure math, no GPU/fixtures); JPEG decode errors and queue backpressure (`testDecodePool`); fetch pool (cache, offline-missing, max-zoom, file URLs, eviction, shutdown); Mapbox URL construction; terrarium/heightfield sampling; tile displacement, skirts, normals; elevation source resolution; elevation streaming; and `testFlyby` — a deterministic stress sweep over the downloaded Eskişehir fixture bbox (serpentine, 40 rows × 120 frames at 90 m altitude plus a 400-frame hold). The flyby skips with a log when the fixture tree is absent and requires a GPU/Metal device; its measured figures and thresholds live in its comment block — re-measure on the dev machine before tuning them.
- **Threshold policy:** set sample thresholds from measured runs with ≥ 2x margins; never ship assumption-derived or unmeasured thresholds. Never assert `failures` or `outstanding`: missing tiles cycle retry cooldowns by design, so neither settles.
- Only one generic cache exists: `LRUCache` (`src/lru_cache.hpp`), backing `TileManager`'s geometry cache. Do not reintroduce a second generic cache without a measured need.
- No coverage instrumentation/reporting is configured. Test changed public behavior; no source-text or implementation-detail assertions.
- Agent-driven verification may launch the real `atlasium` executable and prove behavior from `SDL_Log` output and streamer state (`TileManager::stats()`, streamer logs). Temporary source instrumentation for diagnosis is allowed and must be reverted before handoff. Skip synthetic input injection (key/mouse synthesis, UI driving) and screenshot-based judgment; judge only from logs and state, and report any check that only an interactive or visual test could answer as not performed.
- **Integration runs.** The agent may run the real `atlasium` binary for observable log/state evidence, but must not build throwaway harnesses that link against `App`, replay synthetic `SDL_Event`s, or mock the event pipeline — those misrepresent the real pipeline. The agent cannot judge rendering, input feel, or correctness of a live window from screenshots; when only such judgment would do, ask the programmer to run it and report back.
- Tests that walk visible ECS tiles must call `tileManager.update(camera, now())` with a real `Camera` whose yaw/pitch/up are set explicitly. `Camera::getFront` treats yaw = 0 as surface-north with positive yaw rotating toward west (east = −90°). `Camera::viewportHeight` must be set explicitly (the LOD selector asserts it is > 0); `App` sets it from `SDL_GetWindowSizeInPixels` and pixel-size events.

## Agent Process

- **Reference behavior wins over local test expectations.** When porting documented upstream semantics (Mapbox GL JS, Cesium, …), quote the reference source; if it contradicts an existing contract test, surface the conflict to the programmer and ask, never build hedged compatibility machinery that straddles both (costs multiple patch cycles and gets deleted anyway).
- **Vague "still broken" feedback is a wrong-diagnosis signal.** Before another patch, ask targeted questions or request a screen recording (input device, exact gesture, what actually jerks — steps/shake/jump). Iterative blind guessing on feel bugs is the most expensive failure mode.
- **Make feel measurable.** Camera/UX changes carry before-after numeric probes (per-frame motion variance, anchor-drift bounds, rate continuity ratios) asserted in the contract tests; unmeasured "smoother" claims are not verifiable by the agent.
- **The native contract-test executable is the pure-math repro harness.** For camera/math investigations, add a temporary test function there instead of building standalone `/tmp` programs (which fight SDL linking); remove it before handoff.
- **Never stash, reset, or otherwise touch the programmer's uncommitted working-tree changes** for experiments. Use read-only `git diff` / `git log` only; a stash can also pollute diagnostics state with phantom file edits.

## Important Files

- `src/main.cpp` — SDL callback lifecycle and frame dispatch.
- `src/app.cpp` / `src/app.hpp` — composition, initialization/cleanup order, input, camera update.
- `src/tile_manager.cpp` — main-thread tile orchestration, ECS geometry cache, culling, uploads.
- `src/tile_streamer.cpp` — bounded decode-result draining, texture upload, retry, eviction.
- `src/streamer_core.hpp` — shared imagery/elevation pool lifecycle and stats glue.
- `src/tile_decode_pool.cpp` — threaded JPEG decoder queues and shutdown synchronization.
- `src/tile_asset_store.hpp` — texture residency state machine and LRU accounting.
- `src/tile_lod_selector.cpp` — screen-space-error refinement and visible-leaf selection.
- `src/tile_planner.hpp` — deterministic fallback/refinement request ordering.
- `src/tile_generator.hpp` / `src/terrarium.hpp` — displaced terrain grid, skirts, heightfield sampling.
- `src/gpu/renderer.cpp` and `src/gpu/allocator.hpp` — render path, staging uploads, GPU resource ownership.
- `CMakeLists.txt` — dependencies, targets, CTest registration, `ATLASIUM_TSAN`.
- `tests/tile_loading_tests.cpp` — all first-party test contracts and helpers.
- `docs/geodata-services.md` — tile-service semantics, attribution, provider, cache, retry constraints.
