#pragma once

#include "quadtree.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <numbers>

namespace atl
{
constexpr double PI = std::numbers::pi_v<double>;
constexpr double MIN_LATITUDE = -85.05112878;
constexpr double MAX_LATITUDE = 85.05112878;
constexpr double MIN_LONGITUDE = -180.0;
constexpr double MAX_LONGITUDE = 180.0;
constexpr double SEMI_MAJOR = 6378137.0;
constexpr double SEMI_MINOR = 6356752.3142451793;
constexpr double SEMI_MAJOR_SQUARED = SEMI_MAJOR * SEMI_MAJOR;
constexpr double SEMI_MINOR_SQUARED = SEMI_MINOR * SEMI_MINOR;

struct GeoCoords
{
  double latitude;
  double longitude;
};

using ECEFCoords = glm::dvec3;

// Unit geodetic surface normal at geodetic (latRad, lonRad): (x/a², y/a², z/b²) of the surface
// point reduces to this unit vector. Shared by displaced-vertex generation.
inline glm::dvec3 geodeticNormal(double latRad, double lonRad)
{
  const double sinLat = glm::sin(latRad);
  const double cosLat = glm::cos(latRad);
  return {cosLat * glm::cos(lonRad), cosLat * glm::sin(lonRad), sinLat};
}

// Unit geodetic surface normal at an ECEF point: the ellipsoid gradient (x/a², y/a², z/b²),
// identical to the lat/lon form above — the single normal definition.
inline glm::dvec3 geodeticNormal(const ECEFCoords& position)
{
  return glm::normalize(
    glm::dvec3{position.x / SEMI_MAJOR_SQUARED, position.y / SEMI_MAJOR_SQUARED, position.z / SEMI_MINOR_SQUARED});
}

// Ellipsoid surface point at geodetic (latRad, lonRad) lifted by heightMeters along the geodetic
// normal. Single definition behind geoToECEF/tileToECEF and tile-vertex displacement.
inline ECEFCoords ellipsoidToECEF(double latRad, double lonRad, double heightMeters)
{
  constexpr double e2 = 1.0 - (SEMI_MINOR * SEMI_MINOR) / (SEMI_MAJOR * SEMI_MAJOR);
  const double sinLat = glm::sin(latRad);
  const double cosLat = glm::cos(latRad);
  const double primeVerticalN = SEMI_MAJOR / glm::sqrt(1.0 - e2 * sinLat * sinLat);
  return {
    (primeVerticalN + heightMeters) * cosLat * glm::cos(lonRad),
    (primeVerticalN + heightMeters) * cosLat * glm::sin(lonRad),
    (primeVerticalN * (1.0 - e2) + heightMeters) * sinLat};
}

// Geodetic (latitude, longitude) in degrees of an ECEF point: Bowring iteration, converges to
// ~1e-12 rad in 4 steps. Inverse of geoToECEF on the ellipsoid surface.
inline GeoCoords ecefToGeo(const ECEFCoords& p)
{
  constexpr double e2 = 1.0 - (SEMI_MINOR * SEMI_MINOR) / (SEMI_MAJOR * SEMI_MAJOR);
  const double lon = std::atan2(p.y, p.x);
  const double pxy = std::hypot(p.x, p.y);
  double lat = std::atan2(p.z, pxy * (1.0 - e2));
  for (int i = 0; i < 4; ++i)
  {
    const double sinLat = std::sin(lat);
    const double primeVerticalN = SEMI_MAJOR / std::sqrt(1.0 - e2 * sinLat * sinLat);
    lat = std::atan2(p.z + e2 * primeVerticalN * sinLat, pxy);
  }
  return {glm::degrees(lat), glm::degrees(lon)};
}

/**
 * Converts geographic coordinates (latitude and longitude) to ECEF (Earth-Centered, Earth-Fixed) coordinates.
 */
inline ECEFCoords geoToECEF(const GeoCoords& geo)
{
  return ellipsoidToECEF(glm::radians(geo.latitude), glm::radians(geo.longitude), 0.0);
}

/**
 * Converts geographic coordinates (latitude and longitude) and height above ellipsoid to
 * ECEF (Earth-Centered, Earth-Fixed) coordinates.
 */
inline ECEFCoords geoToECEF(const GeoCoords& geo, double height)
{
  return ellipsoidToECEF(glm::radians(geo.latitude), glm::radians(geo.longitude), height);
}

/**
 * Converts fractional tile coordinates to geographic coordinates (latitude and longitude) in radians.
 */
inline ECEFCoords tileToECEF(std::uint32_t tile_zoom, double tile_x, double tile_y)
{
  const double n = glm::pow(2.0, tile_zoom);
  const double lon = (tile_x / n) * 2.0 * PI - PI;
  const double lat = glm::atan(glm::sinh(PI * (1.0 - 2.0 * tile_y / n)));

  return ellipsoidToECEF(lat, lon, 0.0);
}
} // namespace atl
