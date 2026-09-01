#pragma once

#include "quadtree.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <numbers>

namespace atl
{
constexpr double SQRT_2 = 1.4142135623730951;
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

/**
 * Returns the surface normal vector for the given geographic coordinates (latitude and longitude) on the WGS84
 * ellipsoid.
 */
inline glm::vec3 getSurfaceNormal(const GeoCoords& geo)
{
  const double latRad = glm::radians(geo.latitude);
  const double lonRad = glm::radians(geo.longitude);

  const double sinLat = glm::sin(latRad);
  const double cosLat = glm::cos(latRad);
  const double sinLon = glm::sin(lonRad);
  const double cosLon = glm::cos(lonRad);

  const double n = SEMI_MAJOR_SQUARED * cosLat * cosLat + SEMI_MINOR_SQUARED * sinLat * sinLat;
  const double x = (SEMI_MAJOR_SQUARED * cosLat * cosLon) / n;
  const double y = (SEMI_MAJOR_SQUARED * cosLat * sinLon) / n;
  const double z = (SEMI_MINOR_SQUARED * sinLat) / n;

  return glm::normalize(glm::dvec3(x, y, z));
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
 * Converts ECEF (Earth-Centered, Earth-Fixed) coordinates to geographic coordinates.
 * Uses fixed-point iteration (Bowring's method) and returns latitude/longitude in degrees.
 */
inline GeoCoords ecefToGeo(const ECEFCoords& position)
{
  constexpr double a = SEMI_MAJOR;
  constexpr double b = SEMI_MINOR;
  constexpr double e2 = 1.0 - (b * b) / (a * a);

  const double longitude = glm::degrees(std::atan2(position.y, position.x));

  const double p = std::sqrt(position.x * position.x + position.y * position.y);
  double latitude = std::atan2(position.z, p * (1.0 - e2));

  for (int i = 0; i < 8; ++i)
  {
    const double sinLat = std::sin(latitude);
    const double N = a / std::sqrt(1.0 - e2 * sinLat * sinLat);
    const double height = p / std::cos(latitude) - N;
    latitude = std::atan2(position.z, p * (1.0 - e2 * N / (N + height)));
  }

  return {glm::degrees(latitude), longitude};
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
