# Atlasium — Terrain Tile Stitching: How CesiumJS and Mapbox GL JS Eliminate Seams

Local documentation of the seam-elimination techniques used by the two major web-globe terrain engines, written as background for Atlasium's own terrain-mesh pipeline (Tilezen `terrarium` DEMs → streamed tiles → geometry/LODs).

Verified against `CesiumGS/cesium` and `mapbox/mapbox-gl-js` on `main` (2026-08-31). Where a claim comes from the research synthesis or forum threads rather than source, it is marked `[secondary]`.

---

## 1. Why seams happen at all

Terrain tiles are meshed independently, so a shared tile boundary is approximated twice. Cracks appear where the two approximations disagree in screen space:

1. **Independent tessellation** — each tile triangulates its own grid; the shared edge gets different vertex positions/triangulation on each side.
2. **Per-tile height quantization** — quantized-mesh heights are 16-bit values re-scaled to *each tile's own* `minimumHeight`/`maximumHeight`; the same physical edge sample can quantize to a different value in the two neighboring tiles. Heightmap (unquantized) tiles suffer only float rounding.
3. **LOD boundaries / missing children** — a coarse (parent) tile adjacent to refined (child) tiles has a different edge sampling density; if a child tile is missing entirely, the area has no finer geometry at all.
4. **DEM interpolation across borders** — when a tile's surface height is reconstructed by bilinear filtering of a heightmap texture, the edge texels' own interpolation only matches the neighbor's if the texture extends past the edge (otherwise the edge interpolates toward clamp/extend artifacts).

Neither engine *welds* tiles into a single mesh. Both use a combination of:

- **continuous edge sampling** (make both sides evaluate to the same height), and
- **skirts** (vertical curtain geometry hanging below edge vertices, hiding the residual crack by occluding it).

---

## 2. CesiumJS

CesiumJS sits on top of terrain providers that produce either **heightmap** (`HeightmapTerrainData`) or **quantized-mesh** (`QuantizedMeshTerrainData`) per-tile data. Both paths generate skirts; LOD gaps are addressed by *upsampling* rather than stitching.

### 2.1 Skirts — the primary mechanism

A skirt is a ring of triangles along each tile edge, sharing each edge vertex's position except for an outward offset, with the duplicate vertex dropped by `skirtHeight` (source: `HeightmapTessellator.js`, `createVerticesFromQuantizedTerrainMesh.js`).

**Skirt height is derived from the same geometric error that drives LOD selection**, so the curtain is always tall enough to cover the maximum displacement between a tile and its neighbors:

- **Heightmap** (`HeightmapTerrainData.createMesh`):
  ```js
  const levelZeroMaxError = TerrainProvider.getEstimatedLevelZeroGeometricErrorForAHeightmap(...);
  const thisLevelMaxError = levelZeroMaxError / (1 << level);
  this._skirtHeight = Math.min(thisLevelMaxError * 4.0, 1000.0);
  ```
  i.e. `min(4 × level max geometric error, 1000 m)` — scaled by the error, capped at 1000 m.
- **Quantized mesh** (`CesiumTerrainProvider`):
  ```js
  const skirtHeight = provider.getLevelMaximumGeometricError(level) * 5.0;
  ```
  Applied to all four edges (`westSkirtHeight` … `northSkirtHeight`).

**Skirt geometry details** (both paths):

- Edge vertices are displaced **outward** by a small fraction of the tile size (`skirtOffsetPercentage = 0.00001` of tile width/height in the heightmap tessellator; `percentage = 0.0001` in the quantized-mesh worker) **and** dropped by `skirtHeight` (`heightSample -= skirtHeight` / `h - skirtLength`). The outward offset makes neighboring tiles' skirt walls overlap instead of meeting end-to-end.
- **Corners get no skirt vertices** — a corner is shared by four tiles; dropping it would double-drop the shared corner and stick through the surface.
- Skirt vertices are appended after the mesh body; the original mesh index count is preserved (`indexCountWithoutSkirts`, `vertexCountWithoutSkirts`) so callers can still treat the body as skirt-free.
- **Skirts are excluded from the oriented bounding box** (source comment in `CesiumTerrainProvider.js`): *"The skirt is not included in the OBB computation. If this ever causes any rendering artifacts (cracks), they are expected to be minor and in the corners of the screen."* — i.e. a known, accepted tradeoff of the design.

**Exposure / control:** `Globe.showSkirts` (default `true`) — *"Whether to show terrain skirts. Terrain skirts are geometry extending downwards from a tile's edges used to hide seams between neighboring tiles. Skirts are always hidden when the camera is underground or translucency is enabled."* (`Globe.html` docs; `Scene/Globe.js`).

**Known artifact:** at low camera angles a skirt reads as a visible "tablecloth" overhang hanging below the terrain edge — the community discussion that describes it (`Skirts (tablecloth overhangs)`, Cesium forum) [secondary].

### 2.2 LOD boundaries — upsample instead of stitch

Cesium does **not** generate cross-LOD stitch geometry. It makes mixed-LOD surfaces *agree* by controlling when children exist:

- `childTileMask` (per tile, 4 bits: SW/SE/NW/NE) says which children exist. The provider requests only those; `childTileMask` is computed from availability (`provider.availability.computeChildMaskForTile(...)`).
- When a child is missing, the parent's data is **upsampled** (subdivided) rather than treated as an error (`createdByUpsampling`; `upsampleQuantizedTerrainMesh.js`). Refined tiles of a region therefore inherit the parent's heights, so a coarse/fine boundary is surrounded by the same sampled values — cracks shrink to the quantization difference, which the skirts cover.

### 2.3 Quantized-mesh format support for skirts

`QuantizedMeshTerrainData` exposes, per tile:

- `quantizedVertices` — 16-bit `[0, 32767]`-quantized longitude/latitude/height triples (height quantized over the tile's own min/max),
- `westIndices` / `southIndices` / `eastIndices` / `northIndices` — indices of the vertices lying on each tile edge (sorted: west S→N, south E→W, east N→S, north W→E),
- `westSkirtHeight` … `northSkirtHeight` — per-edge skirt heights.

The edge index arrays exist precisely so the client can find boundary vertices and attach skirts (and edge-anchored meshes) without guessing; the skirt-height fields are *part of the tile format*, not a client-only convention.

---

## 3. Mapbox GL JS

Mapbox GL JS takes a different route: one fixed regular grid per tile (no per-tile meshing choices), heights reconstructed **at draw time** from a padded DEM texture. Seam elimination is therefore a *sampling-continuity* problem, not a tessellation problem.

### 3.1 DEM texture: 1-px border, backfilled from neighbors

`DEMData` (`src/data/dem_data.ts`) stores each DEM tile as a `stride × stride` grid with **1 px of border on all four sides** (`dim = stride − 2`). The border is initialized with clamped copies of the edge values — *"in order to avoid flashing seams between tiles, here we are initially populating a 1px border of pixels around the image with the data of the nearest pixel from the image"* — and then **replaced with the true neighboring tile's edge data as neighbors load**:

```ts
backfillBorder(borderTile: DEMData, dx: number, dy: number): void
```

The comment block states the purpose explicitly: *"DEMData also handles the backfilling of data from a tile's neighboring tiles. This is necessary because we use a pixel's 8 surrounding pixel values to compute the slope at that pixel, and we cannot accurately calculate the slope at pixels on a tile's edge without backfilling from neighboring tiles."* (Requires equal `dim` on both sides.)

### 3.2 Mesh: one fixed grid, heights sampled in the vertex shader

`Terrain` (`src/terrain/terrain.ts`) builds a single shared grid per tile:

```ts
const GRID_DIM = 128;
const [triangleGridArray, triangleGridIndices, skirtIndicesOffset] = createGrid(GRID_DIM + 1);
```

- **129 × 129 body grid** (per `GRID_DIM = 128 + 1`); internally `createGrid` allocates `size = count + 2` positions per side — the inner 129×129 are the surface, one extra ring on each side is the skirt (`// Around the grid, add one more row/column padding for "skirt".`).
- The only vertex attribute is the tile-local `a_pos` (16-bit; x packs a skirt flag: `skirtOffset = 0x5FFF = 24575`, beyond the max extent `EXTENT = 4096`, encoded so the shader can decode `(position, skirtOnOff)`).
- Heights are **not** baked into vertices; the vertex shader samples the padded DEM texture at draw time (`_prelude_terrain.vertex.glsl`: `elevation(apos)` → `currentElevation(apos)`, bilinear 4-tap interpolation of the DEM texels, `u_dem_size` = *"Texture size without 1px border padding"*, sampling offset `+1.0` accounts for the border).

### 3.3 The seam fix, in the engine's own words

The rationale for the padded texture is the key comment in `terrain.ts`:

```
// DEM texture is padded (1, 1, 1, 1) and padding pixels are backfilled
// by neighboring tile edges. This way we achieve tile stitching as
// edge vertices from neighboring tiles evaluate to the same 3D point.
```

Because every tile uses the *same* grid layout and *each* tile's texture contains its neighbors' edge values in the border, a vertex lying exactly on the shared edge evaluates to the identical height no matter which tile's texture is sampling it. The two tiles' edges are continuous by construction — no crack, no welding.

### 3.4 Skirt: downward drop at terrain extent edges only

The skirt ring is drawn only where the terrain surface *ends* (tile at the edge of the loaded extent), using `gridSegments` (includes skirt ring) vs `gridNoSkirtSegments` (inner grid only). The vertex shader drops skirt vertices straight down:

```glsl
float elevation = elevation(decodedPos) - skirt * u_skirt_height;
```

Skirt height is a zoom/exaggeration heuristic (`draw_terrain_raster.ts`), *"provided value hides seams between tiles and it is not too large: 9 at zoom 22, ~20000m at zoom 0"*:

```ts
6 * Math.pow(1.5, 22 - zoom) * Math.max(exaggeration, 1.0) * exaggerationFactor
// exaggerationFactor = (exaggeration < 1.0 && tileSize === 514) ? 0.25 / exaggeration : 1.0
```

World-boundary edge tiles (first/last x or y row) get a smaller skirt (`skirt / 10`). Also note the zero-exaggeration path returns `0` — no terrain, no skirt.

### 3.5 LOD / DEM-swap transitions: morph, don't stitch

Mapbox's grid is fixed; LOD changes are purely *which DEM texture* is sampled (`u_dem_scale`/`u_dem_tl` map a tile to a sub-rectangle of an upscaled DEM tile; `overscaledZ`). When the DEM set changes, `TERRAIN_VERTEX_MORPHING` lerps between the previous and new DEM height (`u_dem_prev`, `u_dem_lerp`) instead of popping — a smooth blend across the LOD switch. [These mechanisms coexist with a larger draping pipeline — `ProxySourceCache` renders all visible source tiles orthographically into proxy textures that are draped over the grid (`draw_terrain_raster.ts`) — unrelated to seams but the reason the grid needs no material binding per tile.]

---

## 4. Comparison

| Aspect | CesiumJS | Mapbox GL JS |
|---|---|---|
| Mesh per tile | Provider-dependent: heightmap grid or quantized mesh (triangle soup, 16-bit heights) | Fixed 129×129 regular grid |
| Heights in vertices | Yes (baked at mesh creation) | No — sampled from DEM texture in vertex shader |
| Boundary continuity | None by construction — each tile independent | Continuous by construction — padded DEM border = neighbor edge values → shared-edge vertices evaluate identically |
| Same-level seam fix | Skirt geometry (4–5× level max geometric error, capped 1000 m; outward 1e-5/1e-4 offset; corners excluded) | Interpolation continuity via 1-px border + backfill; skirt only at extent edge |
| LOD boundary fix | `childTileMask` + parent upsampling (missing children inherit parent heights) | Fixed grid + DEM zoom switch, with vertex morphing between old/new DEM textures |
| Skirt height | Derived from per-level max geometric error | `6 × 1.5^(22−zoom) × exaggeration` heuristic |
| Skirt placement | Every tile, all four edges | Only at terrain extent edge (world boundary / below horizon) |
| Known tradeoff | "Tablecloth" overhang at grazing angles [secondary]; skirts excluded from OBB | DEM border cons: 1 extra texel per side; requires neighbor tiles for accurate slopes |
| Exposed API | `Globe.showSkirts` (default true) | None (skirt height internal) |

**Neither engine stitches tiles into a shared mesh.** Cesium hides cracks with geometry (skirts) anchored to its error model; Mapbox *prevents* the crack by making edges agree (backfilled border + identical grid), and uses skirts only where the terrain surface is discontinuous (extent edge).

---

## 5. Relevance to Atlasium

Atlasium's pipeline (Tilezen `terrarium` elevation PNGs, tile-per-mesh LODs, independent imagery/terrain SSE policies) is closer to Cesium's shape (tile meshes baked on CPU) but can borrow from both:

1. **Mapbox-style DEM padding is cheap and direct.** We already decode 256×256 terrarium tiles in `TileDecodePool`; storing/decoding an extra 1-px ring (`stride = 258`) with neighbor-edge backfill gives surface interpolation that is continuous across borders *when the mesh's edge samples come from the same texture*. This matters for shader-sampled reconstruction (slopes, normals) and would make seams vanish at the source instead of being hidden.
2. **Cesium's skirt sizing rule transfers directly.** Our tiles already carry a `geometricError` (SSE = `geometricError * viewportHeight / (distance * 2 tan(fovY/2))`); the analogous skirt height is `min(k × levelMaxError, cap)` with ~4–5 × and a cap (1000 m in Cesium). For baked CPU meshes with per-tile quantization this is the pragmatic crack-cover; outward offset (~1e-5 of tile size) and no corner skirt are the two geometry details worth copying verbatim.
3. **Cesium's upsampling rule matches our fallback policy.** `TilePlanner` already prefers resident ancestor fallbacks; ensuring refined tiles *use parent heights* when children are unavailable keeps mixed-LOD edges agreeing (Cesium's `childTileMask` + upsampling). This makes the seam at LOD boundaries no larger than one quantization step.
4. **If heights get per-tile quantized (16-bit over tile min/max), expect seams** — that is a *cause* Cesium's design explicitly accepts and skirts over; either dedicate more precision budget at edges or keep a global (non per-tile) height scale.

---

## Sources

Primary (source-verified, `main` branch as of 2026-08-31):

- Cesium — `HeightmapTerrainData.js` (skirt formula: `min(levelMaxError * 4.0, 1000.0)`): <https://github.com/CesiumGS/cesium/blob/main/packages/engine/Source/Core/HeightmapTerrainData.js>
- Cesium — `HeightmapTessellator.js` (`skirtOffsetPercentage`, corner skip, edge index ordering): <https://github.com/CesiumGS/cesium/blob/main/packages/engine/Source/Core/HeightmapTessellator.js>
- Cesium — `CesiumTerrainProvider.js` (quantized-mesh skirt: `getLevelMaximumGeometricError(level) * 5.0`, OBB comment): <https://github.com/CesiumGS/cesium/blob/main/packages/engine/Source/Core/CesiumTerrainProvider.js>
- Cesium — `createVerticesFromQuantizedTerrainMesh.js` (`percentage = 0.0001`, `addSkirt`, `indexCountWithoutSkirts`): <https://github.com/CesiumGS/cesium/blob/main/packages/engine/Source/Workers/createVerticesFromQuantizedTerrainMesh.js>
- Cesium — `QuantizedMeshTerrainData.js` (per-edge indices and skirt heights): <https://github.com/CesiumGS/cesium/blob/main/packages/engine/Source/Core/QuantizedMeshTerrainData.js>
- Cesium — `Globe` API docs (`showSkirts`): <https://cesium.com/learn/cesiumjs/ref-doc/Globe.html>
- Mapbox GL JS — `src/terrain/terrain.ts` (stitching comment, `createGrid(GRID_DIM + 1)`, skirt offset encoding): <https://github.com/mapbox/mapbox-gl-js/blob/main/src/terrain/terrain.ts>
- Mapbox GL JS — `src/data/dem_data.ts` (1-px border, `backfillBorder`): <https://github.com/mapbox/mapbox-gl-js/blob/main/src/data/dem_data.ts>
- Mapbox GL JS — `src/terrain/draw_terrain_raster.ts` (`skirtHeight` heuristic, `isEdgeTile`): <https://github.com/mapbox/mapbox-gl-js/blob/main/src/terrain/draw_terrain_raster.ts>
- Mapbox GL JS — `src/shaders/terrain_raster.vertex.glsl` (skirt drop) and `src/shaders/_prelude_terrain.vertex.glsl` (DEM sampling, morphing): <https://github.com/mapbox/mapbox-gl-js/tree/main/src/shaders>

Secondary (research synthesis / community evidence):

- Cesium forum — skirts as "tablecloth" overhangs: <https://community.cesium.com/t/skirts-tablecloth-overhangs/1864>
- Cesium forum — shimmering cracks between tiles (platform-specific seam reports): <https://community.cesium.com/t/we-are-seeing-shimmering-cracks-between-tiles-only-on-android/34861>
- Cesium — 3d-tiles issue on upsampling requirements (missing children → client upsampling): <https://github.com/CesiumGS/3d-tiles/issues/489>
- Mapbox GL JS — terrain docs/example (`map.setTerrain` + `raster-dem`): <https://docs.mapbox.com/mapbox-gl-js/example/add-terrain>
- GIS Stack Exchange — 1-px buffer around Mapbox terrain-RGB tile edges: <https://gis.stackexchange.com/questions/461811/why-doesnt-a-1-pixel-buffer-around-the-edges-of-mapboxs-terrain-rgb-tiles-show>
