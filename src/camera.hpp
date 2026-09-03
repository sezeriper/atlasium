#pragma once

#include "math.hpp"

#include <SDL3/SDL.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cmath>
#include <optional>
#include <utility>
#include <vector>

namespace atl
{
namespace detail
{
inline glm::mat4 createInfiniteReversedZ(float fovRadians, float aspectRatio, float zNear)
{
  float f = 1.0f / glm::tan(fovRadians / 2.0f);

  glm::mat4 proj{0.0f};

  proj[0][0] = f / aspectRatio;
  proj[1][1] = f;
  proj[2][2] = 0.0f;  // The magic 0.0 that pushes the far plane to infinity
  proj[2][3] = -1.0f; // Right-handed W-divide (w = -z)
  proj[3][2] = zNear; // Maps the near plane to exactly 1.0

  return proj;
}

// @mapbox/unit-bezier port: cubic-bezier easing evaluation behind every Mapbox camera ease.
class UnitBezier
{
public:
  constexpr UnitBezier(double p1x, double p1y, double p2x, double p2y)
  {
    cx_ = 3.0 * p1x;
    bx_ = 3.0 * (p2x - p1x) - cx_;
    ax_ = 1.0 - cx_ - bx_;
    cy_ = 3.0 * p1y;
    by_ = 3.0 * (p2y - p1y) - cy_;
    ay_ = 1.0 - cy_ - by_;
  }

  double sampleCurveX(double t) const { return ((ax_ * t + bx_) * t + cx_) * t; }
  double sampleCurveY(double t) const { return ((ay_ * t + by_) * t + cy_) * t; }
  double sampleCurveDerivativeX(double t) const { return (3.0 * ax_ * t + 2.0 * bx_) * t + cx_; }

  double solveCurveX(double x) const
  {
    // Newton-Raphson, bisection fallback (unitbezier.js).
    double t2 = x;
    for (int i = 0; i < 8; ++i)
    {
      const double x2 = sampleCurveX(t2) - x;
      if (std::abs(x2) < 1.0e-6)
      {
        return t2;
      }
      const double d2 = sampleCurveDerivativeX(t2);
      if (std::abs(d2) < 1.0e-6)
      {
        break;
      }
      t2 -= x2 / d2;
    }
    double t0 = 0.0;
    double t1 = 1.0;
    t2 = x;
    while (t0 < t1)
    {
      const double x2 = sampleCurveX(t2);
      if (std::abs(x2 - x) < 1.0e-6)
      {
        return t2;
      }
      if (x > x2)
      {
        t0 = t2;
      }
      else
      {
        t1 = t2;
      }
      t2 = (t1 - t0) * 0.5 + t0;
    }
    return t2;
  }

  double solve(double x) const { return sampleCurveY(solveCurveX(x)); }

private:
  double ax_, bx_, cx_, ay_, by_, cy_;
};

// Mapbox util/util.ts ease: the default camera easing.
inline constexpr UnitBezier defaultEase(0.25, 0.1, 0.25, 1.0);

// Mapbox KeyboardHandler easeOut: y = 2x − x², which is exactly UnitBezier(1/3, 2/3, 2/3, 1)
// (x(t) = t, y(t) = 2t − t²), so every easing curve is a UnitBezier value.
inline constexpr UnitBezier easeOutQuad(1.0 / 3.0, 2.0 / 3.0, 2.0 / 3.0, 1.0);
} // namespace detail

// Ground-projected north at surface normal N, with the same pole fallback as the old fly
// camera: anywhere within Web-Mercator latitudes N is never near-parallel to (0,0,1).
inline glm::dvec3 groundNorth(const glm::dvec3& normal)
{
  glm::dvec3 worldNorth(0.0, 0.0, 1.0);
  if (std::abs(glm::dot(normal, worldNorth)) > 0.999)
  {
    worldNorth = glm::dvec3(1.0, 0.0, 0.0);
  }
  return glm::normalize(worldNorth - normal * glm::dot(worldNorth, normal));
}

class Camera
{
public:
  glm::dvec3 position{0.0};

  float fov{75.0f};
  float aspect{1.0f};
  float near{1.0f};
  float viewportHeight{0.0f}; // vertical pixel size of the drawing surface; drives screen-space-error LOD

  float yaw{0.0f};
  float pitch{0.0f};
  glm::vec3 up{0.0f, 0.0f, 1.0f}; // Scene up; EarthCamera stores the no-roll view up.

  glm::mat4 calcProjMat() const { return detail::createInfiniteReversedZ(glm::radians(fov), aspect, near); }

  virtual glm::vec3 getFront() const
  {
    // 1. Determine a stable 'reference forward' tangent to the surface
    // Using ECEF convention where (0,0,1) is the North Pole.
    const glm::dvec3 N = glm::dvec3(up);
    glm::dvec3 worldNorth(0.0, 0.0, 1.0);

    // If we're exactly at the poles, pick an arbitrary alternative
    if (glm::abs(glm::dot(N, worldNorth)) > 0.999)
    {
      worldNorth = glm::dvec3(1.0, 0.0, 0.0);
    }

    // Reference forward points 'North' along the surface
    glm::vec3 refForward = glm::normalize(glm::vec3(worldNorth - N * glm::dot(worldNorth, N)));

    // 2. Rotate by 'yaw' around the surface normal ('up' vector)
    glm::quat yawRot = glm::angleAxis(yaw, glm::vec3(N));
    glm::vec3 yawedForward = yawRot * refForward;

    // 3. Find the right vector to pitch around
    glm::vec3 right = glm::normalize(glm::cross(yawedForward, glm::vec3(N)));

    // 4. Apply pitch (up/down)
    glm::quat pitchRot = glm::angleAxis(pitch, right);
    return pitchRot * yawedForward;
  }

  glm::vec3 getRight() const { return glm::normalize(glm::cross(getFront(), up)); }

  // Floating-origin view: models are drawn relative to the camera position, so the view
  // places the camera at the origin.
  virtual glm::mat4 getViewProjMat() const { return calcProjMat() * glm::lookAt(glm::vec3{0.0f}, getFront(), up); }
};

/**
 * Mapbox GL JS camera controls ported to the ECEF globe. The state mirrors Mapbox's
 * Transform — center (target, ECEF), zoom (derived from distance via the Mapbox
 * camera-to-center relation), bearing (heading), pitch (tilt) — and every interaction is
 * one of the Mapbox handlers:
 *
 *   left drag                    MousePanHandler, globe mode: mercator-plane grab pan
 *   right drag / Ctrl+left drag  MouseRotateHandler + MousePitchHandler (one drag does both)
 *   wheel / trackpad scroll      ScrollZoomHandler: sigmoid-scaled zoom around the cursor,
 *                                smoothed by a critically damped spring filter
 *   double-click                 ClickZoomHandler: zoom +-1 (Shift) around the clicked point
 *   arrows / Shift+arrows / +-   KeyboardHandler: 300 ms easeOut pans/rotates/zooms
 *
 * Mapbox mapping (geo/transform.ts): cameraToCenterDistance = (viewportHeight/2) /
 * tan(fov/2) * metersPerPixel(center), metersPerPixel = cos(lat) * 2*pi*R / (512 * 2^zoom).
 * distance here is that camera-to-center distance, so zoom = log2(focalPx * cos(lat) *
 * 2*pi*R / (512 * distance)).
 *
 * Drag pan follows Mapbox's GLOBE projection path (handler_manager.ts _updateMapTransform,
 * behavior verified against the production transform): the screen delta is rotated by
 * -tr.angle (tr.angle = -bearing) into the north-up frame and applied as a web-mercator
 * camera translation; the center follows the camera ray. In target space the mercatorScale
 * compensation cancels the camera's longitude compression and the K blend cancels, so the
 * center moves at the camera-to-center distance / focalPx ground meters per screen pixel —
 * pitch never enters the rate. The x-axis is compensated at the latitude of the point under
 * the cursor (MousePanHandler's around), the y-axis at the center latitude. At nadir the
 * grabbed point follows the cursor exactly at every latitude and zoom (to within altitude /
 * R); at pitch the north-south component foreshortens on screen like Mapbox's (~cos(pitch))
 * while east-west stays exact. Inertia flings and keyboard pans use camera.ts _ease's globe
 * offset path instead: the rotated offset divided by the globe worldSize, frozen at ease
 * start (worldSize = focalPx * 2*pi*R / (K * distance), K the GLOBE_SCALE_MATCH_LATITUDE-to-
 * center-latitude scale blend over the globe projection's [3, 5] zoom range), with no
 * latitude compensation — matching Mapbox's fling/drag rate difference (K * cos(latC); 1.0
 * when zoomed in). Scroll/double-click zooms still pin the cursor ground point
 * (setLocationAtPoint), matching Mapbox's zoom-around-cursor.
 *
 * All camera animation (double-click, keyboard, inertia fling) runs through one easeTo
 * engine (camera.ts _ease): linear interpolation in zoom/bearing/pitch space, offset pans
 * applied uniformly. Drag/pitch/rotate release goes through HandlerInertia: a 160 ms
 * sample window, speed = amount * linearity / duration, clamped to maxSpeed, eased out
 * with bezier(0, 0, 0.3, 1). Within ±7° of north the bearing snaps to 0 (bearingSnap).
 *
 * Deliberate deviations from Mapbox, kept from the previous implementation:
 *  - Cradle release: a drag whose final motion is below 8 px does not fling (Mapbox relies
 *    on wall-clock gesture intervals; the contract tests drive events without them).
 *  - The camera center is clamped to ±85.05112878 latitude and the distance to
 *    [MIN_ALTITUDE, MAX_ALTITUDE] above the ellipsoid, instead of Mapbox's min/max zoom.
 *  - Mapbox's globe pan translates the camera on the radius-(altitude + R) sphere, so a
 *    grabbed point's screen motion runs ahead of the cursor by (1 + altitude / R) at
 *    altitude (measured: 1.005x at 30 km, 1.157x at 1000 km, 2.57x at 10,000 km). Atlasium
 *    moves the camera rigidly with the target instead, so the point tracks the cursor
 *    exactly at every altitude; the target motion and globe rotation angle are identical.
 *  - When the cursor ray misses the globe, Mapbox's globe pointCoordinate falls back to
 *    MercatorCoordinate(0, 0) — latitude 85.05°, an ~11.6x zoom-pin rate. Atlasium clamps
 *    to the horizon tangent point (clampToHorizon) so zoom-pinning stays continuous at the
 *    limb.
 *  - Shift+left box zoom and touch gestures are not implemented.
 */
class EarthCamera: public Camera
{
public:
  static constexpr double MIN_ALTITUDE = 150.0; // meters above the ellipsoid; close zoom stops here
  static constexpr double MAX_ALTITUDE = 1.0e7; // meters above the ellipsoid; full-globe view, not deep space
  static constexpr double MAX_PITCH_DEG = 85.0; // Mapbox default maxPitch
  static constexpr double MAX_TILT = glm::radians(MAX_PITCH_DEG);
  // Mapbox MAX_MERCATOR_LATITUDE: the center is constrained to ±MAX_PAN_LATITUDE
  // (transform._constrain), so the ground-north basis never degenerates at the pole.
  static constexpr double MAX_PAN_LATITUDE = 85.05112878;
  static constexpr double CLICK_TOLERANCE_PX = 3.0; // Mapbox clickTolerance: no gesture below this motion
  static constexpr double BEARING_SNAP_DEG = 7.0;   // Mapbox bearingSnap
  static constexpr double ROTATE_DEG_PER_PX = 0.8;  // Mapbox MouseRotateHandler
  static constexpr double PITCH_DEG_PER_PX = -0.5;  // Mapbox MousePitchHandler (drag up = toward horizon)
  static constexpr double TRACKPAD_ZOOM_RATE =
    1.0 / 10.0; // 0.1 per SDL scroll unit (matching Mapbox 1/100 of browser pixels)
  static constexpr double WHEEL_ZOOM_RATE = 1.0 / 450.0;     // Mapbox wheelZoomRate
  static constexpr double WHEEL_ZOOM_DELTA = 4.000244140625; // Mapbox wheel-vs-trackpad delta threshold
  static constexpr double MAX_SCALE_PER_FRAME = 2.0;         // Mapbox maxScalePerFrame
  static constexpr double SCROLL_EASE_S = 0.2;               // Mapbox wheel smoothing duration (200 ms)
  // SDL reports whole notches (±1 per tick); a browser notch is 4.000244 px (the
  // wheelZoomDelta unit). The Mapbox zoom rates are calibrated for browser pixels, so
  // discrete wheel deltas scale to exactly one browser notch each.
  static constexpr double WHEEL_NOTCH_PX = 40.000244140625;
  static constexpr double INERTIA_WINDOW_S = 0.16;       // Mapbox HandlerInertia buffer cutoff
  static constexpr double INERTIA_LINEARITY = 0.3;       // Mapbox defaultInertiaOptions
  static constexpr double PAN_DECELERATION = 2500.0;     // Mapbox defaultPanInertiaOptions (px/s^2)
  static constexpr double PAN_MAX_SPEED = 1400.0;        // px/s
  static constexpr double BEARING_DECELERATION = 1000.0; // Mapbox defaultBearingInertiaOptions (deg/s^2)
  static constexpr double BEARING_MAX_SPEED = 360.0;     // deg/s
  static constexpr double PITCH_DECELERATION = 1000.0;   // Mapbox defaultPitchInertiaOptions (deg/s^2)
  static constexpr double PITCH_MAX_SPEED = 90.0;        // deg/s
  static constexpr double NEAR_STOP_PX = 8.0;            // cradle release: final motion below this never flings
  // Mapbox globe projection scale blend (projection/globe.ts + adjustments.ts): the globe
  // renders at mercator-matching scale at GLOBE_SCALE_MATCH_LATITUDE when zoomed out and
  // blends to the center latitude across the projection range [3, 5] zoom, adjusted by
  // log2(max(vw, vh) / 1024). K = lerp(1/cos(GLOBE_SCALE_MATCH_LATITUDE), 1/cos(latC), t)
  // with t = smoothstep; it scales the globe camera worldSize used by easeTo offset pans.
  static constexpr double GLOBE_SCALE_MATCH_LATITUDE = 45.0;
  static constexpr double GLOBE_SCALE_BLEND_ZOOM_MIN = 3.0;
  static constexpr double GLOBE_SCALE_BLEND_ZOOM_MAX = 5.0;
  static constexpr double GLOBE_SCALE_BLEND_REF_SIZE = 1024.0;

  static constexpr double KEYBOARD_PAN_STEP = 100.0;    // Mapbox KeyboardHandler (px)
  static constexpr double KEYBOARD_BEARING_STEP = 15.0; // deg
  static constexpr double KEYBOARD_PITCH_STEP = 10.0;   // deg

  using UnitBezier = detail::UnitBezier;

  glm::dvec3 target{0.0};
  double distance{30'000.0}; // camera-to-center distance along the view ray (Mapbox cameraToCenterDistance)
  double tilt{0.0};          // Mapbox pitch in radians: 0 = nadir, MAX_TILT = 85 deg
  double heading{0.0};       // Mapbox bearing in radians: 0 = north-up, positive = clockwise (toward east)

  void onMouseButton(bool down, Uint8 button, Uint8 clicks, float x, float y, bool ctrl, bool shift);
  void onMouseMotion(float x, float y);
  void onMouseWheel(float scrollY, float px, float py, Sint32 integerY, bool shift);
  void onKeyDown(SDL_Scancode scancode, bool shift, bool ctrl, bool alt, bool meta);
  void update(double dt);

  glm::vec3 getFront() const override { return glm::vec3(-orbitDir()); }
  double currentZoom() const { return zoomFromDistance(distance, targetLatRad()); }
  enum class ScrollType : std::uint8_t
  {
    None,
    Wheel,
    Trackpad,
  };

private:
  // MousePanHandler / MouseRotateHandler+MousePitchHandler gestures.
  enum class Gesture : std::uint8_t
  {
    None,
    Pan,
    Rotate,
  };

  // camera.ts EasingOptions, reduced to what the handlers produce.
  struct EaseOptions
  {
    std::optional<double> zoom;       // Mapbox zoom units
    std::optional<double> bearing;    // degrees
    std::optional<double> pitch;      // degrees
    std::optional<glm::dvec2> offset; // px; pans the globe uniformly by this screen offset
    std::optional<GeoCoords> around;  // fixed ground point (e.g. under the cursor)
    glm::dvec2 aroundPoint{0.0};      // screen px where around stays pinned
    double duration{0.5};             // seconds; easeTo default
    std::optional<UnitBezier> easing; // empty = Mapbox defaultEase
  };

  struct EaseState
  {
    bool active{false};
    double startTime{0.0};
    double duration{0.5};
    double latRad{0.0}; // conversion latitude frozen at ease start (Mapbox: zoom is lat-dependent)
    bool zoomChanged{false};
    bool bearingChanged{false};
    bool pitchChanged{false};
    bool hasAround{false};
    bool hasFling{false};
    double startZoom{0.0};
    double endZoom{0.0};
    double startBearing{0.0}; // degrees
    double endBearing{0.0};
    double startPitch{0.0};
    double endPitch{0.0};
    UnitBezier easing{detail::defaultEase};
    glm::dvec2 flingPx{0.0}; // total offset pan, applied fractionally per frame
    glm::dvec2 flingApplied{0.0};
    double panWorldSize{0.0}; // globe worldSize frozen at ease start (camera.ts offset pans)
    GeoCoords around{};
    glm::dvec2 aroundPoint{0.0};
  };

  struct InertiaSample
  {
    double time;
    float panDx;
    float panDy;
    double bearingDelta;
    double pitchDelta;
  };

  Gesture gesture_{Gesture::None};
  Uint8 gestureButton_{0};
  bool armed_{false};
  bool moved_{false};
  bool suppressClick_{false};
  float pressX_{0.0f};
  float pressY_{0.0f};
  float lastX_{0.0f};
  float lastY_{0.0f};

  // Camera-internal clock advanced by update(dt): drives every ease so animation progress is
  // deterministic per simulated frame (tests settle eases with one long update).
  double time_{0.0};

  // ScrollZoomHandler state matching Mapbox GL JS scroll_zoom.ts:
  // Trackpad: direct 1:1 linear zoom with locked gesture anchor.
  // Wheel: 200 ms smoothOutEasing cubic bezier with velocity continuity.
  ScrollType scrollType_{ScrollType::None};
  bool scrollActive_{false};
  double scrollTargetZoom_{0.0};
  glm::dvec2 scrollAroundPoint_{0.0};
  GeoCoords scrollAroundCoord_{};
  double gestureTimer_{0.0};
  double wheelStartTime_{0.0};
  double wheelStartZoom_{0.0};
  UnitBezier wheelEasing_{detail::defaultEase};
  struct PrevEase
  {
    double start;
    double duration;
    UnitBezier easing{detail::defaultEase};
  };
  std::optional<PrevEase> prevEase_;
  bool wheelEasingActive_{false};

  // HandlerInertia buffer (wall-clock timestamps, like browser.now()).
  std::vector<InertiaSample> inertiaSamples_;

  EaseState ease_;

  static double nowSeconds() { return static_cast<double>(SDL_GetTicksNS()) * 1.0e-9; }

  static double wrapDeg180(double deg)
  {
    double wrapped = std::fmod(deg + 180.0, 360.0);
    if (wrapped < 0.0)
    {
      wrapped += 360.0;
    }
    return wrapped - 180.0;
  }

  // --- Mapbox Transform: zoom <-> distance -------------------------------------------

  double focalPx() const { return static_cast<double>(viewportHeight) * 0.5 / std::tan(glm::radians(fov) * 0.5); }

  double targetLatRad() const { return glm::radians(ecefToGeo(target).latitude); }

  double zoomFromDistance(double d, double latRad) const
  {
    return std::log2(focalPx() * std::cos(latRad) * 2.0 * PI * SEMI_MAJOR / (512.0 * d));
  }

  double distanceFromZoom(double zoom, double latRad) const
  {
    return focalPx() * std::cos(latRad) * 2.0 * PI * SEMI_MAJOR / (512.0 * std::exp2(zoom));
  }

  void setZoom(double zoom) { distance = distanceFromZoom(zoom, targetLatRad()); }

  // Minimum distance for the current tilt: keeps the camera at least MIN_ALTITUDE
  // above the ellipsoid even when the view runs near-horizontal. The 0.05 cosine
  // floor keeps the limit finite at the pitch cap.
  double minDistanceForTilt() const { return MIN_ALTITUDE / std::max(std::cos(tilt), 0.05); }

  double clampZoom(double zoom) const
  {
    return glm::clamp(
      zoom, zoomFromDistance(MAX_ALTITUDE, targetLatRad()), zoomFromDistance(minDistanceForTilt(), targetLatRad()));
  }

  // --- Pose & projections --------------------------------------------------------------

  // Unit direction from target toward the camera (ECEF).
  glm::dvec3 orbitDir() const
  {
    const glm::dvec3 N = geodeticNormal(target);
    const glm::dvec3 north = groundNorth(N);
    const glm::dvec3 east = glm::cross(north, N);
    const glm::dvec3 horizontal = -(north * glm::cos(heading) + east * glm::sin(heading));
    // Guard: tilt is public and writable outside the handlers; any value past 90 would flip
    // the camera under the globe. Clamp at the single choke point where it reaches the pose.
    const double t = glm::clamp(tilt, 0.0, MAX_TILT);
    return N * glm::cos(t) + horizontal * glm::sin(t);
  }

  void updatePose()
  {
    const glm::dvec3 dir = orbitDir();
    position = target + dir * distance;

    // No-roll view up: surface normal with the (possibly parallel) view direction removed.
    // Falls back to ground north at exact nadir, where the normal is antiparallel to the view.
    const glm::dvec3 N = geodeticNormal(target);
    const glm::dvec3 front = -dir;
    glm::dvec3 upView = N - front * glm::dot(front, N);
    if (glm::dot(upView, upView) < 1.0e-12)
    {
      // Exact nadir. The limit as tilt -> 0+ is -horizontal (heading-aware ground direction);
      // a heading-blind north here rolls the view when crossing pitch 0.
      const glm::dvec3 north = groundNorth(N);
      const glm::dvec3 east = glm::cross(north, N);
      upView = north * glm::cos(heading) + east * glm::sin(heading);
    }
    up = glm::vec3(glm::normalize(upView));
  }

  // Unit world direction through the pixel (px, py).
  glm::dvec3 rayDir(float px, float py) const
  {
    const double ndcX = 2.0 * px / (viewportHeight * aspect) - 1.0;
    const double ndcY = 1.0 - 2.0 * py / viewportHeight;
    const double halfTan = std::tan(glm::radians(fov) * 0.5);
    const glm::dvec3 right = glm::dvec3(getRight());
    const glm::dvec3 screenUp = glm::normalize(glm::cross(right, glm::dvec3(getFront())));
    const glm::dvec3 dir = glm::dvec3(getFront()) + right * (ndcX * halfTan * aspect) + screenUp * (ndcY * halfTan);
    return glm::normalize(dir);
  }

  // Ray vs. ellipsoid (a, a, c): unit-sphere solve in scaled space. The scaled-space ray
  // parameter maps back to the world ray 1:1 (component-wise scaling cancels), so t is the
  // world distance along 'dir'.
  bool rayEllipsoid(float px, float py, double& outDistance) const
  {
    return rayEllipsoidFrom(position, rayDir(px, py), outDistance);
  }
  // The same solve for an arbitrary origin/direction.
  bool rayEllipsoidFrom(const glm::dvec3& origin, const glm::dvec3& dir, double& outDistance) const
  {
    const glm::dvec3 o = origin / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const glm::dvec3 d = dir / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const double a = glm::dot(d, d);
    const double b = glm::dot(o, d);
    const double c = glm::dot(o, o) - 1.0;
    const double disc = b * b - a * c;
    if (disc < 0.0)
    {
      return false;
    }
    const double t = (-b - glm::sqrt(disc)) / a; // near intersection
    if (t <= 0.0)
    {
      return false;
    }
    outDistance = t;
    return true;
  }

  // Ground point under the cursor; past the limb the ray clamps to the horizon tangent
  // point (Mapbox clampToHorizon), so zoom anchors never lose contact.
  glm::dvec3 groundPointClamped(double px, double py) const
  {
    const float x = static_cast<float>(px);
    const float y = static_cast<float>(py);
    double hitDistance = 0.0;
    if (rayEllipsoid(x, y, hitDistance))
    {
      return position + rayDir(x, y) * hitDistance;
    }
    const glm::dvec3 dir = rayDir(x, y);
    const glm::dvec3 o = position / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const glm::dvec3 d = dir / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const double t = -glm::dot(o, d) / glm::dot(d, d);
    return position + dir * std::max(t, 0.0);
  }

  // Rotate the globe about its center so the target (view center) moves by deltaWorld.
  // Panning as a rigid rotation stays exactly on the globe at any zoom: far-zoom drags can
  // never drift the view off the sphere or lose the globe.
  void rotateTarget(const glm::dvec3& deltaWorld)
  {
    const double deltaLength = glm::length(deltaWorld);
    const double radius = glm::length(target);
    if (deltaLength > 1.0e-9 && radius > 1.0e-9)
    {
      const glm::dvec3 axis = glm::normalize(glm::cross(glm::normalize(target), deltaWorld / deltaLength));
      const double angle = deltaLength / radius;
      const glm::dquat quat(glm::cos(angle * 0.5), glm::sin(angle * 0.5) * axis);
      target = quat * target; // GLM quat*vec3 already applies the full rotation
    }
  }

  // transform.setLocationAtPoint: move the center so the ground location 'loc' renders at
  // screen point 'pt'. Exact pin: the center is placed so 'loc' lies exactly on the cursor
  // ray with the camera at the current distance along the orbit direction — a ray-sphere
  // solve for the center, choosing the intersection root closest to the current target.
  // The target radius is preserved exactly and the pin never oscillates. Used by scroll zoom
  // and double-click zoom.
  void setLocationAtPoint(const GeoCoords& loc, const glm::dvec2& pt)
  {
    const glm::dvec3 anchor = geoToECEF(loc);
    const double radius = glm::length(target);
    bool solved = false;
    for (int i = 0; i < 2; ++i)
    {
      const glm::dvec3 ray = rayDir(static_cast<float>(pt.x), static_cast<float>(pt.y));
      const glm::dvec3 base = anchor - orbitDir() * distance; // center = anchor - camera offset
      const double baseDotRay = glm::dot(base, ray);
      const double discriminant = baseDotRay * baseDotRay - (glm::dot(base, base) - radius * radius);
      if (discriminant < 0.0)
      {
        break;
      }
      const double sqrtDisc = std::sqrt(discriminant);
      const double sCandidates[2] = {baseDotRay - sqrtDisc, baseDotRay + sqrtDisc};
      double bestDistSq = 1.0e30;
      glm::dvec3 bestTarget = target;
      bool found = false;
      for (const double s : sCandidates)
      {
        if (s > 0.0)
        {
          const glm::dvec3 candidate = base - ray * s;
          const glm::dvec3 diff = candidate - target;
          const double d2 = glm::dot(diff, diff);
          if (d2 < bestDistSq)
          {
            bestDistSq = d2;
            bestTarget = candidate;
            found = true;
          }
        }
      }
      // Never allow a single zoom frame to teleport target across continents
      const double maxStep = std::max(distance * 0.1, uniformPanRate() * 20.0);
      if (!found || bestDistSq > maxStep * maxStep)
      {
        break;
      }
      target = bestTarget;
      updatePose();
      solved = true;
    }
    if (!solved)
    {
      // Fixpoint fallback: only apply small local corrections, never rotate the globe across hemispheres.
      const glm::dvec3 delta = anchor - groundPointClamped(pt.x, pt.y);
      const double maxDelta = uniformPanRate() * 2.0;
      if (glm::length(delta) < maxDelta)
      {
        rotateTarget(delta);
      }
    }
  }

  // Meters per screen pixel at the center point under the camera.
  double uniformPanRate() const { return 2.0 * distance * std::tan(glm::radians(fov) * 0.5) / viewportHeight; }

  // --- Mapbox globe drag pan ------------------------------------------------------------

  // handler_manager.ts _updateMapTransform (globe branch), verbatim behavior verified against
  // the production transform: the drag delta is rotated into the north-up frame
  // (panDelta.rotate(-tr.angle), tr.angle = -bearing) and applied as a web-mercator camera
  // translation; the center follows the camera ray. In target space the K blend cancels and
  // the center moves at the camera-to-center distance / focalPx ground meters per screen
  // pixel (the altitude never enters: pitch does not change the rate). The x-axis is
  // compensated at the latitude of the point under the cursor (MousePanHandler's around), the
  // y-axis at the center latitude. At nadir the grabbed point follows the cursor exactly at
  // every latitude and zoom (to within altitude / R); at pitch the north-south component
  // foreshortens on screen like Mapbox's (~cos(pitch)), east-west stays exact.
  void panDragBy(float dxPx, float dyPx, float cursorX, float cursorY)
  {
    const double latC = targetLatRad();
    const double pxToGround = distance / focalPx(); // cameraToCenterDistance / focalPx
    const double ch = std::cos(heading);
    const double sh = std::sin(heading);
    // panDelta.rotate(-tr.angle) with tr.angle = -heading (screen y down = map south):
    const double eastPx = dxPx * ch - dyPx * sh;
    const double southPx = dxPx * sh + dyPx * ch;
    // x-axis: mercatorScale at the point under the cursor. Atlasium clamps it to the mercator
    // domain; past the limb groundPointClamped gives the horizon tangent point (Mapbox's ray
    // miss falls back to MercatorCoordinate(0, 0), latitude 85.05).
    const double latG = glm::clamp(
      glm::radians(ecefToGeo(groundPointClamped(cursorX, cursorY)).latitude),
      -glm::radians(MAX_PAN_LATITUDE),
      glm::radians(MAX_PAN_LATITUDE));
    panTargetMercator(
      -eastPx * pxToGround / (2.0 * PI * SEMI_MAJOR * std::cos(latG)),
      -southPx * pxToGround / (2.0 * PI * SEMI_MAJOR * std::cos(latC)));
  }

  // camera.ts _ease (globe branch): easeTo offset pans (inertia fling, keyboard) divide the
  // rotated pixel offset by the globe worldSize — no latitude compensation. The worldSize is
  // frozen at ease start (EaseState::panWorldSize) so the pan amount is fixed in mercator
  // units for the whole ease, matching Mapbox's linear delta interpolation.
  void panOffsetBy(double dxPx, double dyPx, double worldSize)
  {
    const double ch = std::cos(heading);
    const double sh = std::sin(heading);
    // offsetAsPoint.rotate(-tr.angle) with tr.angle = -heading:
    const double eastPx = dxPx * ch - dyPx * sh;
    const double southPx = dxPx * sh + dyPx * ch;
    panTargetMercator(-eastPx / worldSize, -southPx / worldSize);
  }

  // Move the target by a web-mercator plane delta, keeping distance/tilt/heading (the
  // camera-to-target vector is invariant under the shared camera+center translation).
  void panTargetMercator(double dxMerc, double dyMerc)
  {
    const GeoCoords geo = ecefToGeo(target);
    const double mercX = mercatorXFromLngRad(glm::radians(geo.longitude)) + dxMerc;
    const double mercY = mercatorYFromLatRad(glm::radians(geo.latitude)) + dyMerc;
    target = ellipsoidToECEF(latRadFromMercatorY(mercY), lngRadFromMercatorX(mercX), 0.0);
  }

  // Web-mercator plane (EPSG:3857, unit world) round trips in radians, matching Mapbox's
  // mercatorXfromLng / mercatorYfromLat / lngFromMercatorX / latFromMercatorY.
  static double mercatorXFromLngRad(double lonRad) { return (lonRad + PI) / (2.0 * PI); }
  static double mercatorYFromLatRad(double latRad)
  {
    return 0.5 - std::log(std::tan(PI * 0.25 + latRad * 0.5)) / (2.0 * PI);
  }
  static double lngRadFromMercatorX(double x) { return x * 2.0 * PI - PI; }
  static double latRadFromMercatorY(double y) { return 2.0 * std::atan(std::exp(PI * (1.0 - 2.0 * y))) - PI * 0.5; }

  // getProjectionInterpolationT (adjustments.ts) for the globe projection: smoothstep over
  // the [3, 5] zoom range, shifted by log2(max(vw, vh) / 1024) for the viewport size.
  double globeScaleBlend(double zoom) const
  {
    const double size = static_cast<double>(viewportHeight) * std::max(aspect, 1.0f);
    const double adjustment = std::log2(std::min(GLOBE_SCALE_BLEND_REF_SIZE, size) / GLOBE_SCALE_BLEND_REF_SIZE);
    const double x = glm::clamp(
      (zoom - (GLOBE_SCALE_BLEND_ZOOM_MIN + adjustment)) /
        ((GLOBE_SCALE_BLEND_ZOOM_MAX + adjustment) - (GLOBE_SCALE_BLEND_ZOOM_MIN + adjustment)),
      0.0,
      1.0);
    return x * x * (3.0 - 2.0 * x);
  }

  // --- easeTo engine (camera.ts _ease) ---------------------------------------------------

  void stopEase() { ease_.active = false; }

  void easeTo(const EaseOptions& options)
  {
    if (viewportHeight <= 0.0f)
    {
      return;
    }
    stopEase();
    scrollReset();

    EaseState state;
    state.startTime = time_;
    state.duration = std::max(options.duration, 0.0);
    state.easing = options.easing.value_or(detail::defaultEase);
    state.latRad = targetLatRad();

    const double startZoom = zoomFromDistance(distance, state.latRad);
    const double startBearing = glm::degrees(heading);
    const double startPitch = glm::degrees(tilt);

    state.startZoom = startZoom;
    state.endZoom = options.zoom ? clampZoom(*options.zoom) : startZoom;
    state.startBearing = startBearing;
    // Mapbox _normalizeBearing: take the short way around the circle.
    state.endBearing = options.bearing ? startBearing + wrapDeg180(*options.bearing - startBearing) : startBearing;
    state.startPitch = startPitch;
    state.endPitch = options.pitch ? glm::clamp(*options.pitch, 0.0, MAX_PITCH_DEG) : startPitch;
    state.zoomChanged = options.zoom && state.endZoom != startZoom;
    state.bearingChanged = options.bearing && state.endBearing != startBearing;
    state.pitchChanged = options.pitch && state.endPitch != startPitch;

    if (options.offset)
    {
      state.hasFling = true;
      state.flingPx = *options.offset;
    }
    // camera.ts _ease (globe branch) freezes the worldSize for offset pans at ease start:
    // worldSize = focalPx * 2*pi*R * cos(lat*) / distance with cos(lat*) = 1/K, K the
    // GLOBE_SCALE_MATCH_LATITUDE-to-center-latitude scale blend at the start zoom (the
    // globe's conformal pixelsPerMeter has no latitude factor).
    const double kScale = glm::mix(
      1.0 / std::cos(glm::radians(GLOBE_SCALE_MATCH_LATITUDE)),
      1.0 / std::cos(state.latRad),
      globeScaleBlend(startZoom));
    state.panWorldSize = focalPx() * 2.0 * PI * SEMI_MAJOR / (kScale * distance);
    if (options.around)
    {
      state.hasAround = true;
      state.around = *options.around;
      state.aroundPoint = options.aroundPoint;
    }

    ease_ = state;
    ease_.active = true;
  }

  void easeFrame(double k)
  {
    const EaseState& state = ease_;
    if (state.zoomChanged)
    {
      distance = distanceFromZoom(glm::mix(state.startZoom, state.endZoom, k), state.latRad);
    }
    if (state.bearingChanged)
    {
      heading = glm::radians(glm::mix(state.startBearing, state.endBearing, k));
    }
    if (state.pitchChanged)
    {
      tilt = glm::radians(glm::mix(state.startPitch, state.endPitch, k));
    }
    updatePose();

    if (state.hasAround)
    {
      setLocationAtPoint(state.around, state.aroundPoint);
      return;
    }
    if (state.hasFling)
    {
      // Inertia/keyboard offset pan (Mapbox camera.ts _ease, globe branch: the rotated
      // offset divided by the globe worldSize frozen at ease start), fraction k per frame.
      const glm::dvec2 applied = state.flingPx * k;
      const glm::dvec2 delta = applied - ease_.flingApplied;
      ease_.flingApplied = applied;
      panOffsetBy(delta.x, delta.y, state.panWorldSize);
    }
  }

  // --- ScrollZoomHandler ---------------------------------------------------------------

  void scrollReset()
  {
    scrollActive_ = false;
    wheelEasingActive_ = false;
    gestureTimer_ = 0.0;
    prevEase_.reset();
  }

  // ScrollZoomHandler._smoothOutEasing: retune the ease bezier so successive wheel notches
  // continue at the current zoom velocity instead of re-accelerating every notch.
  UnitBezier smoothOutEasing(double duration)
  {
    UnitBezier easing = detail::defaultEase;
    if (prevEase_)
    {
      const double t = glm::clamp((time_ - prevEase_->start) / prevEase_->duration, 0.0, 1.0);
      const double speed = prevEase_->easing.solve(std::min(t + 0.01, 1.0)) - prevEase_->easing.solve(t);
      const double x = 0.27 / std::sqrt(speed * speed + 0.0001) * 0.01;
      const double y = std::sqrt(std::max(0.27 * 0.27 - x * x, 0.0));
      easing = UnitBezier(x, y, 0.25, 1.0);
    }
    prevEase_ = PrevEase{time_, duration, easing};
    return easing;
  }

  // ScrollZoomHandler.renderFrame: consume accumulated deltas into the target zoom,
  // pinned around the cursor ground point. Trackpad applies directly and linearly matching
  // Mapbox GL JS and macOS trackpad physics; Wheel applies 200 ms velocity-continuous cubic-bezier ease.
  void scrollRenderFrame(double dt)
  {
    if (!scrollActive_)
    {
      return;
    }

    double newZoom = currentZoom();

    if (scrollType_ == ScrollType::Trackpad)
    {
      // Trackpad: direct 1:1 linear zoom matching Mapbox GL JS and macOS trackpad physics
      newZoom = clampZoom(scrollTargetZoom_);
    }
    else // Wheel
    {
      if (wheelEasingActive_)
      {
        const double progress = std::min((time_ - wheelStartTime_) / SCROLL_EASE_S, 1.0);
        const double k = wheelEasing_.solve(progress);
        newZoom = glm::mix(wheelStartZoom_, scrollTargetZoom_, k);
        if (progress >= 1.0)
        {
          newZoom = scrollTargetZoom_;
          wheelEasingActive_ = false;
        }
      }
    }

    setZoom(newZoom);
    updatePose();
    setLocationAtPoint(scrollAroundCoord_, scrollAroundPoint_);

    // Gesture teardown timeout (Mapbox finishTimeout = 200 ms): keeps anchor locked across pauses
    gestureTimer_ -= dt;
    if (gestureTimer_ <= 0.0 && !wheelEasingActive_)
    {
      scrollActive_ = false;
      prevEase_.reset();
    }
  }

  // --- HandlerInertia --------------------------------------------------------------------

  void recordInertia(float panDx, float panDy, double bearingDelta, double pitchDelta)
  {
    drainInertia();
    inertiaSamples_.push_back({nowSeconds(), panDx, panDy, bearingDelta, pitchDelta});
  }

  void drainInertia()
  {
    const double cutoff = nowSeconds() - INERTIA_WINDOW_S;
    std::erase_if(inertiaSamples_, [cutoff](const InertiaSample& sample) { return sample.time < cutoff; });
  }

  // HandlerInertia.calculateEasing: speed = amount * linearity / duration clamped to
  // maxSpeed; the fling travels speed * duration / 2 under the unit-bezier ease-out.
  static std::pair<double, double> calculateInertia(
    double amount, double duration, double deceleration, double maxSpeed)
  {
    double speed = 0.0;
    if (duration <= 0.0)
    {
      speed = amount > 0.0 ? maxSpeed : -maxSpeed;
    }
    else
    {
      speed = glm::clamp(amount * INERTIA_LINEARITY / duration, -maxSpeed, maxSpeed);
    }
    const double easeDuration = std::abs(speed) / (deceleration * INERTIA_LINEARITY);
    return {speed * (easeDuration / 2.0), easeDuration};
  }

  // HandlerManager._onMoveEnd: turn the buffered gesture deltas into one inertial ease.
  void endGesture()
  {
    drainInertia();

    EaseOptions options;
    options.easing = UnitBezier(0.0, 0.0, 0.3, 1.0); // Mapbox defaultInertiaOptions
    options.duration = 0.0;
    bool any = false;

    if (inertiaSamples_.size() >= 2)
    {
      glm::dvec2 pan{0.0};
      double bearing = 0.0;
      double pitch = 0.0;
      for (const InertiaSample& sample : inertiaSamples_)
      {
        pan += glm::dvec2{sample.panDx, sample.panDy};
        bearing += sample.bearingDelta;
        pitch += sample.pitchDelta;
      }
      const double duration = std::max(inertiaSamples_.back().time - inertiaSamples_.front().time, 0.0);
      const InertiaSample& last = inertiaSamples_.back();

      const double panMag = glm::length(pan);
      // Cradle release: a final motion within the near-stop radius means the pointer
      // stopped before release; the drag must end with the pointer, not coast away.
      const bool cradle = last.panDx * last.panDx + last.panDy * last.panDy < NEAR_STOP_PX * NEAR_STOP_PX;
      if (panMag > 0.0 && !cradle)
      {
        const auto [amount, easeDuration] = calculateInertia(panMag, duration, PAN_DECELERATION, PAN_MAX_SPEED);
        options.offset = pan * (amount / panMag);
        options.duration = std::max(options.duration, easeDuration);
        any = true;
      }
      if (bearing != 0.0)
      {
        const auto [amount, easeDuration] =
          calculateInertia(bearing, duration, BEARING_DECELERATION, BEARING_MAX_SPEED);
        options.bearing = glm::degrees(heading) + glm::clamp(amount, -179.0, 179.0);
        options.duration = std::max(options.duration, easeDuration);
        any = true;
      }
      if (pitch != 0.0)
      {
        const auto [amount, easeDuration] = calculateInertia(pitch, duration, PITCH_DECELERATION, PITCH_MAX_SPEED);
        options.pitch = glm::degrees(tilt) + amount;
        options.duration = std::max(options.duration, easeDuration);
        any = true;
      }
    }
    inertiaSamples_.clear();

    // Mapbox bearingSnap: a gesture that ends within +/-7 deg of north snaps to north-up.
    const double endBearing = wrapDeg180(options.bearing.value_or(glm::degrees(heading)));
    if (endBearing != 0.0 && std::abs(endBearing) < BEARING_SNAP_DEG)
    {
      options.bearing = 0.0;
      if (!any)
      {
        options.duration = 0.5; // resetNorth with the easeTo default duration
      }
      any = true;
    }

    if (any)
    {
      easeTo(options);
    }
  }

  // --- Constraints (transform._constrain) --------------------------------------------------

  void constrain()
  {
    tilt = glm::clamp(tilt, 0.0, MAX_TILT);
    distance = glm::clamp(distance, minDistanceForTilt(), MAX_ALTITUDE);

    // Clamp the target latitude to ±MAX_PAN_LATITUDE on the target's own meridian so contact
    // with the clamp stays continuous (no spin at the pole).
    const glm::dvec3 targetNormal = geodeticNormal(target);
    const double targetLat = glm::asin(glm::clamp(targetNormal.z, -1.0, 1.0));
    constexpr double maxPanLat = glm::radians(MAX_PAN_LATITUDE);
    if (targetLat > maxPanLat || targetLat < -maxPanLat)
    {
      const double clampedLat = glm::clamp(targetLat, -maxPanLat, maxPanLat);
      const double lon = glm::atan(targetNormal.y, targetNormal.x);
      target = ellipsoidToECEF(clampedLat, lon, 0.0);
    }
  }
};

inline void EarthCamera::onMouseButton(bool down, Uint8 button, Uint8 clicks, float x, float y, bool ctrl, bool shift)
{
  if (!down)
  {
    if (gesture_ != Gesture::None && button == gestureButton_)
    {
      // DOM.suppressClick: a moved drag swallows the trailing double-click zoom.
      suppressClick_ = moved_;
      if (moved_)
      {
        endGesture();
      }
      else
      {
        inertiaSamples_.clear();
      }
      gesture_ = Gesture::None;
      armed_ = false;
      moved_ = false;
    }
    return;
  }

  stopEase(); // map._stop: any new gesture interrupts camera animations
  scrollReset();
  if (gesture_ != Gesture::None)
  {
    return; // MouseHandler: a second button press during a gesture is ignored
  }

  lastX_ = pressX_ = x;
  lastY_ = pressY_ = y;
  armed_ = false;
  moved_ = false;
  inertiaSamples_.clear();

  if (button == SDL_BUTTON_LEFT && clicks >= 2)
  {
    // ClickZoomHandler: zoomTo(zoom +- 1) around the clicked point.
    if (!suppressClick_ && viewportHeight > 0.0f)
    {
      EaseOptions options;
      options.zoom = currentZoom() + (shift ? -1.0 : 1.0);
      double hitDistance = 0.0;
      if (rayEllipsoid(x, y, hitDistance))
      {
        options.around = ecefToGeo(position + rayDir(x, y) * hitDistance);
        options.aroundPoint = {x, y};
      }
      easeTo(options);
    }
    suppressClick_ = false;
    return;
  }
  if (button == SDL_BUTTON_LEFT && !ctrl && !shift)
  {
    gesture_ = Gesture::Pan; // MousePanHandler
    gestureButton_ = button;
  }
  else if ((button == SDL_BUTTON_LEFT && ctrl) || button == SDL_BUTTON_RIGHT)
  {
    gesture_ = Gesture::Rotate; // MouseRotateHandler + MousePitchHandler: one drag does both
    gestureButton_ = button;
  }
  // Shift+left (box zoom) and middle-drag: no Mapbox camera gesture, intentionally unhandled.
}

inline void EarthCamera::onMouseMotion(float x, float y)
{
  if (gesture_ == Gesture::None)
  {
    return;
  }
  // MouseHandler: motions within the click tolerance are not a gesture; once armed, the
  // accumulated sub-tolerance motion from the press point is applied.
  if (!armed_)
  {
    const float tolerance = static_cast<float>(CLICK_TOLERANCE_PX);
    if (std::abs(x - pressX_) < tolerance && std::abs(y - pressY_) < tolerance)
    {
      return;
    }
    armed_ = true;
    moved_ = true;
  }
  const float dx = x - lastX_;
  const float dy = y - lastY_;
  lastX_ = x;
  lastY_ = y;

  if (gesture_ == Gesture::Pan)
  {
    // Mapbox globe-mode drag pan: the grabbed point follows the cursor (exact at nadir).
    panDragBy(dx, dy, x, y);
    recordInertia(dx, dy, 0.0, 0.0);
  }
  else // Rotate
  {
    const double bearingDelta = static_cast<double>(dx) * ROTATE_DEG_PER_PX;
    const double pitchDelta = static_cast<double>(dy) * PITCH_DEG_PER_PX;
    heading += glm::radians(bearingDelta);
    tilt = glm::clamp(tilt + glm::radians(pitchDelta), 0.0, MAX_TILT);
    recordInertia(0.0f, 0.0f, bearingDelta, pitchDelta);
  }
}

inline void EarthCamera::onMouseWheel(float scrollY, float px, float py, Sint32 integerY, bool shift)
{
  if (viewportHeight <= 0.0f)
  {
    return;
  }
  stopEase();
  suppressClick_ = false;

  // Discrete mouse wheels send whole ticks: scrollY is an integer matching integerY (>= 1.0).
  // Trackpads send high-precision fractional deltas (e.g. 0.1), even when SDL accumulates into integerY.
  if (!scrollActive_)
  {
    const bool isDiscreteWheel =
      (integerY != 0 && std::abs(scrollY - static_cast<float>(integerY)) < 0.01f && std::abs(scrollY) >= 0.99f);
    scrollType_ = isDiscreteWheel ? ScrollType::Wheel : ScrollType::Trackpad;

    scrollActive_ = true;
    scrollAroundPoint_ = {px, py};
    scrollAroundCoord_ = ecefToGeo(groundPointClamped(px, py));
    scrollTargetZoom_ = currentZoom();
    wheelStartZoom_ = currentZoom();
    wheelStartTime_ = time_;
    wheelEasingActive_ = false;
    prevEase_.reset();
  }
  gestureTimer_ = SCROLL_EASE_S;

  double value = -static_cast<double>(scrollY);
  double zoomRate = TRACKPAD_ZOOM_RATE;
  if (scrollType_ == ScrollType::Wheel)
  {
    value *= WHEEL_NOTCH_PX;
    zoomRate = (std::abs(value) > WHEEL_ZOOM_DELTA) ? WHEEL_ZOOM_RATE : TRACKPAD_ZOOM_RATE;
  }
  if (shift && value != 0.0)
  {
    value /= 4.0;
  }

  double scale = MAX_SCALE_PER_FRAME / (1.0 + std::exp(-std::abs(value * zoomRate)));
  if (value > 0.0 && scale != 0.0)
  {
    scale = 1.0 / scale;
  }
  const double deltaZoom = std::log2(scale);
  scrollTargetZoom_ = clampZoom(scrollTargetZoom_ + deltaZoom);

  if (scrollType_ == ScrollType::Wheel)
  {
    wheelStartZoom_ = currentZoom();
    wheelStartTime_ = time_;
    wheelEasing_ = smoothOutEasing(SCROLL_EASE_S);
    wheelEasingActive_ = true;
  }
}

inline void EarthCamera::onKeyDown(SDL_Scancode scancode, bool shift, bool ctrl, bool alt, bool meta)
{
  if (alt || ctrl || meta)
  {
    return; // KeyboardHandler: leave modified keys to browser/app shortcuts
  }

  int zoomDir = 0;
  int bearingDir = 0;
  int pitchDir = 0;
  int xDir = 0;
  int yDir = 0;
  switch (scancode)
  {
    case SDL_SCANCODE_EQUALS:
    case SDL_SCANCODE_KP_PLUS:
      zoomDir = 1;
      break;
    case SDL_SCANCODE_MINUS:
    case SDL_SCANCODE_KP_MINUS:
      zoomDir = -1;
      break;
    case SDL_SCANCODE_LEFT:
      if (shift)
      {
        bearingDir = -1;
      }
      else
      {
        xDir = -1;
      }
      break;
    case SDL_SCANCODE_RIGHT:
      if (shift)
      {
        bearingDir = 1;
      }
      else
      {
        xDir = 1;
      }
      break;
    case SDL_SCANCODE_UP:
      if (shift)
      {
        pitchDir = 1;
      }
      else
      {
        yDir = -1;
      }
      break;
    case SDL_SCANCODE_DOWN:
      if (shift)
      {
        pitchDir = -1;
      }
      else
      {
        yDir = 1;
      }
      break;
    default:
      return;
  }

  // KeyboardHandler: each keydown (OS key repeat included) is one 300 ms easeOut step.
  EaseOptions options;
  options.duration = 0.3;
  options.easing = detail::easeOutQuad;
  if (zoomDir != 0)
  {
    options.zoom = std::round(currentZoom()) + zoomDir * (shift ? 2.0 : 1.0);
  }
  if (bearingDir != 0)
  {
    options.bearing = glm::degrees(heading) + bearingDir * KEYBOARD_BEARING_STEP;
  }
  if (pitchDir != 0)
  {
    options.pitch = glm::degrees(tilt) + pitchDir * KEYBOARD_PITCH_STEP;
  }
  if (xDir != 0 || yDir != 0)
  {
    options.offset = glm::dvec2{-xDir * KEYBOARD_PAN_STEP, -yDir * KEYBOARD_PAN_STEP};
  }
  easeTo(options);
}

inline void EarthCamera::update(double dt)
{
  time_ += dt;

  scrollRenderFrame(dt);

  if (ease_.active)
  {
    const double t = ease_.duration <= 0.0 ? 1.0 : std::min((time_ - ease_.startTime) / ease_.duration, 1.0);
    easeFrame(t >= 1.0 ? 1.0 : ease_.easing.solve(t));
    if (t >= 1.0)
    {
      ease_.active = false;
    }
  }

  constrain();
  updatePose();
}

} // namespace atl
