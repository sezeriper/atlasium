# Atlasium — Geodata Services Reference

Local documentation for the imagery and elevation data sources used by this project.
Decision record: **imagery = Mapbox Raster Tiles API**, **elevation = AWS Terrain Tiles (Tilezen)**.
Last verified: 2026-08-28. Re-verify quotas/pricing before production release — vendor terms change.

Related background research in this repo: `satellite-tile-api-research.md`, `mapbox-vs-esri.md`.

---

## 1. Overview

| Concern | Provider | Service / dataset | Format |
| --- | --- | --- | --- |
| Satellite imagery | Mapbox | Raster Tiles API, tileset `mapbox.satellite` | JPEG/PNG/WebP raster tiles |
| Elevation (terrain mesh) | AWS Open Data (Tilezen/Mapzen `joerd`) | `elevation-tiles-prod` S3 bucket, `terrarium` format | PNG with RGB-encoded meters |

Both are standard **Web Mercator (EPSG:3857) XYZ "slippy map" tiles, 256×256 px**, addressed as `{z}/{x}/{y}` with `y` counting rows **from the top**. No SDK or GL JS involved — plain HTTP GET requests from our own tile fetcher.

---

## 2. Tile coordinate math (shared by both services)

From a geographic coordinate `(lon, lat)` in WGS84 degrees and integer zoom `z`:

```
n = 2^z
x = floor((lon + 180) / 360 * n)
y = floor((1 - ln(tan(latRad) + 1/cos(latRad)) / π) / 2 * n)
```

Inverse (tile `(x, y)` at zoom `z` → coordinate of the tile's top-left corner, useful for mesh/UV layout):

```
lon = x / 2^z * 360 - 180
lat = atan(sinh(π * (1 - 2 * y / 2^z)))        // radians
```

Ground scale at the equator: `156543.03 / 2^z` meters per pixel (≈`40075016.7 / (256 * 2^z)`).

Reference implementation (C++):

```cpp
// Lat/lon (degrees) -> tile indices at integer zoom z.
inline void latLonToTile(double latDeg, double lonDeg, uint32_t z,
                         uint32_t& x, uint32_t& y) {
    const double n = std::ldexp(1.0, static_cast<int>(z)); // 2^z
    const double latRad = latDeg * M_PI / 180.0;
    x = static_cast<uint32_t>(std::floor((lonDeg + 180.0) / 360.0 * n));
    y = static_cast<uint32_t>(std::floor(
        (1.0 - std::log(std::tan(latRad) + 1.0 / std::cos(latRad)) / M_PI) / 2.0 * n));
}
```

Clamp `z` to each service's valid range (see below) and `x,y` into `[0, 2^z-1]`.

---

## 3. Imagery — Mapbox

### 3.1 Endpoints

Tile (primary):

```
https://api.mapbox.com/v4/mapbox.satellite/{z}/{x}/{y}.jpg?access_token={TOKEN}
```

TileJSON (fetch once; use its `attribution`, `minzoom`, `maxzoom`, and `tiles` fields rather than hardcoding):

```
https://api.mapbox.com/v4/mapbox.satellite.json?access_token={TOKEN}
```

### 3.2 Request notes

- **Format**: `mapbox.satellite` tiles are **always delivered as JPEG**, even if the URL requests `.png` (photographic content; Mapbox enforces this). Acceptable format suffixes anyway: `.png`, `.png32/64/128/256`, `.jpg`, `.jpg70/80/90`, `.webp`. Prefer `.jpg90` (quality) or `.jpg70` (bandwidth).
- **Retina**: append `@2x` before the format (e.g. `/{z}/{x}/{y}@2x.jpg`) for 512×512 tiles. Costs the same as a normal tile (billing is per request, not per pixel).
- **Zoom order is `{z}/{x}/{y}`** — column first, then row (top-down). Don't confuse with services that use `{z}/{y}/{x}` letter order.
- **Response codes**: 200 = tile; 401/403 = bad or restricted token; 404 = no tile (out of tileset range); 429 = rate limited; 5xx = transient.

### 3.3 Coverage & resolution

| Zoom | Source | Resolution |
| --- | --- | --- |
| 0–8 | NASA MODIS (de-clouded) | 500 m |
| 9–12 | Landsat 5/7 (+ Maxar in places) | 15–30 m |
| 13–16 | Maxar Vivid | majority global, 1–2 m |
| 16+ | Vexcel aerial (US/Canada + some EU cities) + open national aerial | 0.3 m down to 7.5 cm |

Tileset facts (from the official tileset reference):

- Global coverage to **z16 (1–2 m)**, regional to **z18 (0.6–0.3 m ≈ 30 cm)**, select cities to **z21+ (7.5 cm+)**.
- 50 cm base imagery for the world, excluding Antarctica and Greenland; higher resolution in parts of US, Canada, Europe, Australia/NZ.
- Updates are **not on a fixed schedule**; new imagery appears automatically (no client change needed).
- **No overzoom beyond the tileset's maxzoom.** For missing high zooms, scale up client-side (GPU texture filtering). Atlasium caps imagery at the tileset native maximum — **z21** (`MAPBOX_DEFAULT_MAX_ZOOM`, select-city coverage). Source-detail selection is independent: imagery defaults to an 8 px SSE budget through z21, terrain to a 4 px budget through z15. One traversal emits geometry at the finer desired partition. Each source then applies its own `maxSourceTiles` admission limit: complete coarse ancestor coverage is retained first, and remaining slots go to the nearest exact SSE targets. Memory pressure therefore reduces distant source resolution instead of cycling eviction and requests forever. `maxNetworkZoom` limits only cache-miss network fetches, so a compatible cache can still provide a source above that network ceiling. Uncovered deep areas 404 → retryable coverage gaps (`TileFetchError::NotFound`), never a hard failure.

### 3.4 Auth

- One **public access token** (`pk.…`) per environment, passed as `access_token` on every request.
- Restrict it in the Mapbox dashboard: enable only the needed scopes (raster tiles), and for a desktop app set an **IP restriction** if feasible; for web builds set a **URL restriction**. Never ship secret tokens (`sk.…`) in the client.
- Token abuse = your bill. Restriction is the first line of defense.

### 3.5 Free tier, pricing & rate limits

- **750,000 raster-tile requests per month free** (Raster Tiles API), then:
  - $0.25 / 1k requests (750k–2M)
  - $0.20 / 1k (2M–4M)
  - $0.15 / 1k (4M+)
- **Every HTTP tile request counts once** (format and `@2x` don't change cost). Client-side caching directly reduces the bill — cache aggressively.
- Default rate limit: **100,000 requests/minute** for the Raster Tiles API endpoint. On 429, back off exponentially (retry-after/2s base is fine).
- Billing is per Mapbox account; monitor in the account dashboard and set a spend alert.

### 3.6 Caching & usage rules

- Tile responses carry `Cache-Control` (`max-age` device TTL, `s-maxage` CDN TTL). Honor them; store tiles in the existing LRU/disk cache (see `src/lru_cache.hpp`).
- Imagery updates can take at least ~5 minutes to propagate at the CDN; a device cache may hold stale tiles up to its TTL. That is acceptable for our use.
- **Forbidden**: bulk downloading / scraping / redistributing the imagery. Tiles may be cached temporarily for the app's own rendering only (Mapbox ToS). No offline redistribution of satellite tiles.

### 3.7 Attribution (required)

Mapbox requires visible attribution wherever the imagery appears. The canonical string is in the tileset's TileJSON `attribution` field — read it at runtime instead of hardcoding. It typically resolves to:

```
© Mapbox © Maxar
```

Render it in the UI (about view / map footer). Not optional, including on the free tier.

---

## 4. Elevation — AWS Terrain Tiles (Tilezen)

### 4.1 Endpoints (no key, no account, no quota)

```
https://s3.amazonaws.com/elevation-tiles-prod/terrarium/{z}/{x}/{y}.png     # elevation (use this)
https://s3.amazonaws.com/elevation-tiles-prod/normal/{z}/{x}/{y}.png        # surface normals
https://s3.amazonaws.com/elevation-tiles-prod/geotiff/{z}/{x}/{y}.tif       # raw GeoTIFF, z0–12
```

- Hosted by the **AWS Open Data Sponsorship Program**: public-read S3, egress costs sponsored — free to consumers with no credentials and no request limits. No SLA; be a good citizen (see 4.5).
- Bucket region is `us-east-1`; an EU replica exists (see registry page). The global `s3.amazonaws.com` host is the right default.
- S3 returns **404 for missing tiles** (e.g. beyond z15, or some ocean areas) — treat as a coverage
  gap, not as an error to retry hot. The mesh resolves the deepest **real** ancestor heightfield
  (upsampling) instead of treating the 404 as sea level; the tile stays requestable after a cooldown.
  **Coverage gaps can also arrive as HTTP 200 with an all-zero PNG** (RGB 0,0,0 → decode −32768 m,
  i.e. the Tilezen no-data fill) — detected at decode and treated identically to a 404: never
  resident, resolve to the deepest real ancestor.

### 4.2 Format — `terrarium`

PNG, Web Mercator, 256×256 (512/260/516 variants exist for other zooms). Elevation is encoded in the RGB channels: 16-bit integer part + 8-bit fractional part, offset by 32,768:

```
elevation_meters = (R * 256 + G + B / 256) - 32768
```

- Valid range of the encoded data: **−11,000 m to +8,900 m**.
- Precision: 1/256 ≈ 0.004 m per blue step (source data is coarser — see 4.4).
- Ocean / no-data pixels: treat decoded values ≤ 0 as sea level (0 m).
- A 404 tile is a coverage gap, never a sea-level answer: the mesh resolves the deepest **real**
  ancestor heightfield instead of baking 0 m from the missing tile (a plain sea-level tile sinks
  below real-height neighbors). Only when no real data exists anywhere up the chain does the mesh
  fall back to 0 m for that tile. The 404 stays retryable (cooldown) rather than cached as permanent 0 m.

C++ decode:

```cpp
// Terrarium PNG pixel -> meters (height above EGM96-ish geoid / mean sea level).
inline float decodeTerrarium(uint8_t r, uint8_t g, uint8_t b) {
    return (static_cast<float>(r) * 256.0f + static_cast<float>(g)
            + static_cast<float>(b) / 256.0f) - 32768.0f;
}
```

(For contrast — **not used here**: Mapbox Terrain-RGB decodes as `-10000 + (R*256² + G*256 + B) * 0.1` with 0.1 m integer steps.)

### 4.3 Zoom range

- `terrarium` / `normal`: **z0–z15** (max resolution ≈ 9.5 m/px at z15; source data limits effective detail).
- `geotiff`: z0–z12.
- Mesh strategy for the globe: request z8–z12 for near-view terrain; z15 only very close to the surface. Cap requests at z15 — never above.

### 4.4 Data sources & license

- Global base: **SRTM 30 m** (public domain), merged with other open datasets where higher resolution is available (e.g. NED in the US — check the attribution doc for per-region specifics).
- Bare-earth terrain; no buildings/vegetation. Bathymetry is **not** provided (oceans are flat/0).
- Update frequency: irregular (community feedback driven). Treat the dataset as static for caching purposes — cache indefinitely (see attribution doc for any per-source constraints: <https://github.com/tilezen/joerd/blob/master/docs/attribution.md>).

### 4.5 Politeness & robustness

- No enforced quota, but this is a shared public bucket: **cache aggressively** on disk without capacity-based eviction, limit concurrency (8–16 parallel fetches), retry 5xx/403 with exponential backoff, and never hot-loop on 404s.
- For production at scale, mirror the needed tiles to your own storage/CDN; the license permits redistribution of the underlying data (verify per-region sources in the attribution doc).

---

## 5. Integration notes for this codebase

Relevant modules: `src/tile_manager.hpp`, `src/tile_generator.hpp`, `src/texture_manager.hpp`, `src/lru_cache.hpp`, `src/quadtree.hpp`.

- **One tile fetcher, two URL templates.** Both sources are `{z}/{x}/{y}`; only scheme/host/path/format/auth differ. Route through the existing tile manager and retain successful tile files by `(source, z, x, y)`.
- **Request budgets**: a full-viewport globe session at z13–z15 can pull thousands of imagery tiles. Multiply an estimated worst-case tile count by $0.00025 (paid tier) to sanity-check cost; enforce a per-session tile budget so a runaway viewport can't burn the free 750k/month.
- **Independent imagery / elevation targets**: `TileLodSelector` selects desired imagery at 8 px SSE through z21 and terrain at 4 px SSE through z15 by default. Render geometry follows the finer desired partition. Per-source admission retains full ancestor coverage and fills the remaining resident target budget with the nearest exact targets before either plan requests data; this bounds the active working set without inflating texture memory. The fetcher's `maxNetworkZoom` remains a cache-miss network limit, not an LOD or admission ceiling.
- **Format choice**: `.jpg90` for imagery (JPEG-only regardless), `.png` for terrarium (lossless required — never re-encode terrain tiles lossily).
- **Handle 404 as a coverage gap, retry with cooldown**: beyond-coverage imagery zooms 404 → show
  nothing; terrain tiles 404 → upsample from the deepest real ancestor heightfield (never bake 0 m
  as if it were ocean), keeping the tile requestable — see 4.2.
- **Threading**: do HTTP off the render thread (see `src/utils.hpp` / app loop); decode PNGs (stb_image or similar) in the same worker pool.

### Cost guardrail example

| Zoom | Tiles covering all land (~29% of 4^z) | If fetched once / month |
| --- | --- | --- |
| 10 | ~300k | fine |
| 12 | ~4.8M | exceeds free tier |
| 14 | ~77M | far exceeds free tier |

Real usage is viewport-culled and cached, so a typical app stays well under 750k/month — but the guardrail math shows why caching and viewport culling are load-bearing, not optional.

---

## 6. Decision log (why these two)

- **Imagery — Mapbox over Esri/others** (details: `mapbox-vs-esri.md`): raw REST/XYZ usage, no GL JS; 750k free tile requests/month with commercial use allowed; 30 cm regional / 7.5 cm select-city imagery; simple single-token auth; documented 100k req/min limit. Esri's 2M free tiles and 3 cm metro imagery were attractive, but its terrain-tile story (LERC, murky free-tier billing) and mandatory per-request tokens were worse fits.
- **Elevation — AWS Terrain Tiles over Mapbox Terrain-RGB**: truly free and unlimited (AWS Open Data), global 30 m terrarium tiles, trivially decodable, z0–15. Mapbox Terrain-RGB would consume the 750k free raster-tile pool shared with imagery; we keep that pool for imagery.
- Rejected alternatives: Esri World Imagery + LERC Terrain3D (format/billing friction), MapTiler (free tier non-commercial only), Stadia/Jawg/HERE/TomTom (satellite gated behind paid tiers), Bing/Google (quota or deprecation issues) — see `satellite-tile-api-research.md`.

## 7. Sources

- Mapbox Raster Tiles API: <https://docs.mapbox.com/api/maps/raster-tiles/>
- Mapbox Satellite tileset reference: <https://docs.mapbox.com/data/tilesets/reference/mapbox-satellite>
- Mapbox pricing: <https://www.mapbox.com/pricing>
- Mapbox attribution: <https://docs.mapbox.com/help/dive-deeper/attribution>
- Mapbox caching: <https://docs.mapbox.com/help/dive-deeper/api-caching>
- AWS Terrain Tiles (registry): <https://registry.opendata.aws/terrain-tiles>
- Tilezen formats (terrarium/normal/geotiff/skadi): <https://github.com/tilezen/joerd/blob/master/docs/formats.md>
- Tilezen attribution: <https://github.com/tilezen/joerd/blob/master/docs/attribution.md>
- Slippy map tilenames (coordinate math): <https://wiki.openstreetmap.org/wiki/Slippy_map_tilenames>
