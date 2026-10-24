#include "tile_loading_test_support.hpp"

namespace atl::test
{

void testEarthCamera()
{
  const float width = 1440.0f;
  const float height = 900.0f;
  const GeoCoords geo{39.811124, 30.528396};
  const glm::dvec3 N = geodeticNormal(glm::radians(geo.latitude), glm::radians(geo.longitude));
  const glm::dvec3 north = groundNorth(N);
  const glm::dvec3 east = glm::cross(north, N);

  auto makeCameraAt = [](double distance, double tiltDeg, GeoCoords at, float vh, float vw)
  {
    EarthCamera cam;
    cam.viewportHeight = vh;
    cam.aspect = vw / vh;
    cam.target = geoToECEF(at);
    cam.distance = distance;
    cam.tilt = glm::radians(tiltDeg);
    cam.update(1.0);
    return cam;
  };
  // ECEF ground point under a screen pixel (ray vs. scaled ellipsoid).
  auto groundAtCursor = [&](const EarthCamera& cam, float px, float py) -> glm::dvec3
  {
    const double ndcX = 2.0 * px / (cam.viewportHeight * cam.aspect) - 1.0;
    const double ndcY = 1.0 - 2.0 * py / cam.viewportHeight;
    const double halfTan = std::tan(glm::radians(cam.fov) * 0.5);
    const glm::dvec3 right = glm::dvec3(cam.getRight());
    const glm::dvec3 screenUp = glm::normalize(glm::cross(right, glm::dvec3(cam.getFront())));
    const glm::dvec3 dir =
      glm::normalize(glm::dvec3(cam.getFront()) + right * (ndcX * halfTan * cam.aspect) + screenUp * (ndcY * halfTan));
    const glm::dvec3 o = cam.position / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const glm::dvec3 d = dir / glm::dvec3(SEMI_MAJOR, SEMI_MAJOR, SEMI_MINOR);
    const double a = glm::dot(d, d);
    const double b = glm::dot(o, d);
    const double c = glm::dot(o, o) - 1.0;
    const double t = (-b - glm::sqrt(b * b - a * c)) / a;
    return cam.position + dir * t;
  };
  auto makeCamera = [&]() { return makeCameraAt(30'000.0, 0.0, geo, height, width); };
  EarthCamera camera = makeCamera();

  // Nadir: directly above the target, looking straight down along -N.
  expect(glm::distance(camera.position, camera.target + N * camera.distance) < 1.0, "nadir camera sits above target");
  expect(glm::dot(glm::dvec3(camera.getFront()), -N) > 0.999, "nadir camera looks straight down");

  // Tilt clamps at the Mapbox maxPitch of 85 deg.
  camera.tilt = glm::radians(89.0f);
  camera.update(0.0);
  const double frontUp = std::abs(glm::dot(glm::dvec3(camera.getFront()), N));
  expect(std::abs(frontUp - std::cos(glm::radians(85.0))) < 0.01, "tilt clamps at the 85 deg Mapbox maxPitch");
  camera.tilt = 0.0;
  camera.update(0.0);

  // Tilt past 180 must never flip under the globe: the pose uses the clamped angle even when
  // the public tilt member is written out of range directly.
  camera.tilt = glm::radians(135.0f);
  camera.update(0.0);
  expect(
    std::abs(glm::dot(glm::dvec3(camera.getFront()), N)) - std::cos(glm::radians(85.0)) < 0.01,
    "tilt past 90 never flips the view");
  camera.tilt = 0.0;
  camera.update(0.0);

  // Nadir up-vector is heading-aware: the exact-nadir fallback matches the tilt->0+ limit, so
  // dragging through pitch 0 rolls the view by the heading, not a jump to north.
  camera.heading = glm::radians(45.0);
  camera.tilt = glm::radians(0.0);
  camera.update(0.0);
  const glm::dvec3 headingUp = glm::normalize(north * std::cos(camera.heading) + east * std::sin(camera.heading));
  expect(glm::dot(glm::dvec3(camera.up), headingUp) > 0.999, "nadir up matches the heading-aware limit");
  camera.heading = 0.0;
  camera.tilt = 0.0;
  camera.update(0.0);

  // Left-drag right: map follows the cursor, so the target pans screen-left (east = screen right at
  // north-up nadir).
  const glm::dvec3 beforePan = camera.target;
  camera.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  camera.onMouseMotion(width * 0.5f + 10.0f, height * 0.5f);
  camera.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 10.0f, height * 0.5f, false, false);
  expect(glm::dot(camera.target - beforePan, east) < 0.0, "drag right pans target screen-left");

  // Right-drag up tilts toward the horizon (Mapbox MousePitchHandler: -0.5 deg/px).
  camera.tilt = 0.0;
  camera.update(0.0);
  camera.onMouseButton(true, SDL_BUTTON_RIGHT, 1, width * 0.5f, height * 0.5f, false, false);
  camera.onMouseMotion(width * 0.5f, height * 0.5f - 100.0f);
  camera.onMouseButton(false, SDL_BUTTON_RIGHT, 1, width * 0.5f, height * 0.5f - 100.0f, false, false);
  expect(camera.tilt > 0.0, "right-drag up tilts toward the horizon");
  expect(std::abs(camera.tilt - glm::radians(50.0)) < 1.0e-6, "100 px pitch drag tilts exactly 50 deg");

  // Wheel up (positive) zooms in; easing settles within one long update.
  const double beforeZoom = camera.distance;
  camera.onMouseWheel(1.0f, width * 0.5f, height * 0.5f, 1, false);
  camera.update(10.0);
  expect(camera.distance < beforeZoom, "scroll up zooms in");

  // Zoom out clamps at the full-globe ceiling (never deep space).
  for (int i = 0; i < 400; ++i)
  {
    camera.onMouseWheel(-1.0f, width * 0.5f, height * 0.5f, -1, false);
    camera.update(1.0);
  }
  expect(std::abs(camera.distance - EarthCamera::MAX_ALTITUDE) < 1.0, "zoom out clamps at max altitude");

  // Zoom in clamps at the terrain floor (never into the crust).
  camera.tilt = 0.0;
  camera.update(0.0);
  for (int i = 0; i < 700; ++i)
  {
    camera.onMouseWheel(1.0f, width * 0.5f, height * 0.5f, 1, false);
    camera.update(1.0);
  }
  expect(std::abs(camera.distance - EarthCamera::MIN_ALTITUDE) < 1.0, "zoom in clamps at min altitude");

  // Double-click right of center flies the target toward the clicked point and halves the distance.
  EarthCamera fly = makeCamera();
  const glm::dvec3 beforeFly = fly.target;
  fly.onMouseButton(true, SDL_BUTTON_LEFT, 2, width * 0.75f, height * 0.5f, false, false);
  for (int i = 0; i < 200; ++i)
  {
    fly.update(1.0 / 60.0);
  }
  expect(glm::dot(fly.target - beforeFly, east) > 0.0, "double-click flies target toward the clicked point");
  expect(fly.distance < 25'000.0, "double-click zooms in toward the point");

  // Arrow key pans north (Mapbox KeyboardHandler: 300 ms easeOut per keydown).
  const glm::dvec3 beforeKey = fly.target;
  fly.onKeyDown(SDL_SCANCODE_UP, false, false, false, false);
  for (int i = 0; i < 60; ++i)
  {
    fly.update(1.0 / 60.0);
  }
  expect(glm::dot(fly.target - beforeKey, north) > 0.0, "arrow up pans north");

  // Click tolerance: jitter below 3 px never starts a pan (Mapbox click tolerance).
  EarthCamera jitter = makeCamera();
  const glm::dvec3 beforeJitter = jitter.target;
  jitter.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  jitter.onMouseMotion(width * 0.5f + 2.0f, height * 0.5f + 1.0f);
  jitter.onMouseMotion(width * 0.5f + 2.0f, height * 0.5f - 2.0f);
  jitter.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 2.0f, height * 0.5f - 2.0f, false, false);
  expect(glm::distance(jitter.target, beforeJitter) < 1.0e-6, "sub-tolerance jitter never pans");

  // A moved drag suppresses the trailing double-click zoom.
  EarthCamera suppress = makeCamera();
  suppress.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  suppress.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
  suppress.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
  const double beforeSuppress = suppress.distance;
  suppress.onMouseButton(true, SDL_BUTTON_LEFT, 2, width * 0.5f + 40.0f, height * 0.5f, false, false);
  suppress.update(10.0);
  expect(suppress.distance >= beforeSuppress - 1.0e-9, "double-click after a drag is suppressed");

  // Release after a fast drag flings the pan (GE feather), then decays to a stop.
  EarthCamera fling = makeCamera();
  fling.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  for (int i = 1; i <= 5; ++i)
  {
    fling.onMouseMotion(width * 0.5f + 20.0f * i, height * 0.5f);
  }
  fling.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 100.0f, height * 0.5f, false, false);
  const glm::dvec3 atRelease = fling.target;
  bool flung = false;
  for (int i = 0; i < 60; ++i)
  {
    fling.update(1.0 / 60.0);
    if (glm::distance(fling.target, atRelease) > 1.0)
    {
      flung = true;
    }
  }
  for (int i = 0; i < 600; ++i)
  {
    fling.update(1.0 / 60.0);
  }
  const glm::dvec3 settled = fling.target;
  fling.update(1.0);
  expect(flung, "release after a fast drag flings the pan");
  expect(glm::distance(fling.target, settled) < 1.0e-6, "fling decays to a stop");

  // Cradle release (final motion within the near-stop radius) must not fling: a
  // decelerating drag stops with the pointer instead of coasting away.
  EarthCamera cradle = makeCamera();
  cradle.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  const float cradleSteps[][2] = {
    {width * 0.5f + 20.0f, height * 0.5f},
    {width * 0.5f + 40.0f, height * 0.5f + 5.0f},
    {width * 0.5f + 47.0f, height * 0.5f + 8.0f}};
  for (const auto& s : cradleSteps)
  {
    cradle.onMouseMotion(s[0], s[1]);
  }
  const glm::dvec3 cradleTarget = cradle.target;
  cradle.onMouseButton(false, SDL_BUTTON_LEFT, 1, cradleSteps[2][0], cradleSteps[2][1], false, false);
  bool cradleCoasts = false;
  for (int i = 0; i < 60; ++i)
  {
    cradle.update(1.0 / 60.0);
    if (glm::distance(cradle.target, cradleTarget) > 1.0)
    {
      cradleCoasts = true;
    }
  }
  expect(!cradleCoasts, "cradle release does not fling");

  // Zoom keeps the world point under the cursor fixed (GE zoom-to-cursor): wheel in off-center,
  // settle with per-frame updates, the ground point under the same cursor pixel must not move.
  EarthCamera cursorZoom = makeCamera();
  const float anchorPx = width * 0.75f;
  const float anchorPy = height * 0.5f;
  const glm::dvec3 beforeZoomHit = groundAtCursor(cursorZoom, anchorPx, anchorPy);
  cursorZoom.onMouseWheel(1.0f, anchorPx, anchorPy, 1, false);
  for (int i = 0; i < 200; ++i)
  {
    cursorZoom.update(1.0 / 60.0);
  }
  const glm::dvec3 afterZoomHit = groundAtCursor(cursorZoom, anchorPx, anchorPy);
  expect(glm::distance(beforeZoomHit, afterZoomHit) < 100.0, "zoom keeps the point under the cursor fixed");

  // Mapbox globe-mode drag pan (handler_manager.ts _updateMapTransform): the mercatorScale
  // compensation cancels the camera's longitude compression and the K blend cancels, so the
  // center moves at the camera-to-center distance / focalPx meters per screen pixel — pitch
  // never enters the rate. At nadir the grabbed point follows the cursor exactly.
  const double panPx = std::hypot(15.0, 6.0);
  const double focal = height * 0.5 / std::tan(glm::radians(75.0) * 0.5);
  const double expectedPan = panPx * 30'000.0 / focal;
  EarthCamera mercatorPan = makeCameraAt(30'000.0, 0.0, geo, height, width);
  mercatorPan.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  for (int step = 1; step <= 4; ++step)
  {
    const glm::dvec3 beforeMercator = mercatorPan.target;
    mercatorPan.onMouseMotion(width * 0.5f + 15.0f * step, height * 0.5f + 6.0f * step);
    mercatorPan.update(1.0 / 60.0);
    const double motion = glm::distance(mercatorPan.target, beforeMercator);
    expect(motion > expectedPan * 0.95 && motion < expectedPan * 1.05, "drag pans at the Mapbox mercator rate");
  }
  mercatorPan.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 60.0f, height * 0.5f + 24.0f, false, false);

  // The rate is the camera-to-center distance (not the altitude): 60 deg tilt halves the
  // altitude but the target rate is unchanged, exactly as the production transform does.
  EarthCamera tiltedPan = makeCameraAt(30'000.0, 60.0, geo, height, width);
  tiltedPan.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.62f, height * 0.25f, false, false);
  for (int step = 1; step <= 4; ++step)
  {
    const glm::dvec3 beforeTilted = tiltedPan.target;
    tiltedPan.onMouseMotion(width * 0.62f + 15.0f * step, height * 0.25f + 6.0f * step);
    tiltedPan.update(1.0 / 60.0);
    const double motion = glm::distance(tiltedPan.target, beforeTilted);
    expect(motion > expectedPan * 0.95 && motion < expectedPan * 1.05, "tilted drag pans at the center-distance rate");
  }
  tiltedPan.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.62f + 60.0f, height * 0.25f + 24.0f, false, false);

  // The anchored ground rate turns the same horizontal drag through 1/cos(latC) more
  // longitude at 60 N than at the equator (the mercator x unit compresses by cos(latC));
  // the mercatorScale(latC) compensation cancels it exactly, leaving no residual factor.
  const auto lonTurnAt = [&](double latDeg)
  {
    EarthCamera cam = makeCameraAt(30'000.0, 0.0, GeoCoords{latDeg, 0.0}, height, width);
    const double before = glm::radians(ecefToGeo(cam.target).longitude);
    cam.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
    cam.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
    cam.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
    return std::abs(glm::radians(ecefToGeo(cam.target).longitude) - before);
  };
  const double lonTurn60 = lonTurnAt(60.0);
  const double lonTurn0 = lonTurnAt(0.0);
  expect(lonTurn60 > lonTurn0 * 1.7 && lonTurn60 < lonTurn0 * 2.3, "x pan rate follows the anchored ground rate");

  // panDelta.rotate(-tr.angle) with tr.angle = -heading: with east-up (heading 90), screen
  // right is map south, so the camera/center move north — the grabbed point follows the
  // cursor right (south on screen).
  EarthCamera headingPan = makeCameraAt(30'000.0, 0.0, geo, height, width);
  headingPan.heading = glm::radians(90.0);
  headingPan.update(0.0);
  const glm::dvec3 beforeHeading = headingPan.target;
  headingPan.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  headingPan.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
  headingPan.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
  expect(
    glm::dot(headingPan.target - beforeHeading, north) > 1.0, "east-up heading: drag right moves the center north");

  // High-altitude globe rotation: the same mercator translation reads as a rigid rotation;
  // the target stays on the ellipsoid at the rate distance / (focalPx * cos(latC)) per px.
  EarthCamera globeRotate = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  const double globeRadius = glm::length(globeRotate.target);
  const glm::dvec3 globeBefore = globeRotate.target;
  const double expectedRotate = 40.0 * 10'000'000.0 / focal;
  globeRotate.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  globeRotate.onMouseMotion(width * 0.5f + 40.0f, height * 0.5f);
  globeRotate.update(1.0 / 60.0);
  const double rotated = glm::distance(globeRotate.target, globeBefore);
  globeRotate.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 40.0f, height * 0.5f, false, false);
  expect(
    std::abs(glm::length(globeRotate.target) - globeRadius) < 1.0, "high-altitude pan keeps the target on the globe");
  expect(
    rotated > expectedRotate * 0.95 && rotated < expectedRotate * 1.05,
    "high-altitude pan rotates at the mercator rate");

  // Pole clamp (Mapbox transform._constrain): dragging toward the pole stops at
  // ±MAX_PAN_LATITUDE; the camera stays finite and does not flip/spin at the pole.
  EarthCamera pole = makeCameraAt(30'000.0, 0.0, GeoCoords{84.0, 30.0}, height, width);
  for (int step = 0; step < 8; ++step)
  {
    pole.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
    pole.onMouseMotion(width * 0.5f, height * 0.5f + 200.0f);
    pole.update(1.0 / 60.0);
    pole.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f + 200.0f, false, false);
    pole.update(1.0 / 60.0);
  }
  const glm::dvec3 poleN = geodeticNormal(pole.target);
  const double poleLatDeg = glm::degrees(glm::asin(glm::clamp(poleN.z, -1.0, 1.0)));
  expect(poleLatDeg <= 85.06, "panning toward the pole stops at the latitude clamp");
  expect(poleLatDeg > 83.0, "panning toward the pole still moves before the clamp");
  expect(
    std::isfinite(pole.target.x) && std::isfinite(pole.target.y) && std::isfinite(pole.target.z),
    "pole clamp keeps the target finite");
  expect(std::isfinite(pole.position.x) && std::isfinite(pole.position.z), "pole clamp keeps the camera pose finite");
  // Sliding along the clamp (east-west drag) must not flip the basis: the orbit direction
  // keeps pointing away from the target.
  const glm::dvec3 beforeOrbit = pole.position - pole.target;
  pole.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  pole.onMouseMotion(width * 0.5f + 150.0f, height * 0.5f);
  pole.update(1.0 / 60.0);
  pole.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 150.0f, height * 0.5f, false, false);
  pole.update(1.0 / 60.0);
  expect(
    glm::dot(beforeOrbit, pole.position - pole.target) > 0.0,
    "sliding along the pole clamp keeps the camera orientation");

  // Far zoom (globe smaller than the screen): a drag from the globe into space must keep
  // rotating the globe about its center — never drift the target off the sphere or lose it.
  EarthCamera farGlobe = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  const double farRadius = glm::length(farGlobe.target);
  const glm::dvec3 farStart = farGlobe.target;
  farGlobe.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f, height * 0.5f, false, false);
  for (int step = 1; step <= 7; ++step)
  {
    farGlobe.onMouseMotion(width * 0.5f + 45.0f * step, height * 0.5f); // ends past the limb
    farGlobe.update(1.0 / 60.0);
  }
  farGlobe.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 315.0f, height * 0.5f, false, false);
  farGlobe.update(1.0 / 60.0);
  expect(std::abs(glm::length(farGlobe.target) - farRadius) < 1.0, "far-zoom drag keeps the target on the globe");
  expect(
    std::isfinite(farGlobe.target.x) && std::isfinite(farGlobe.target.y) && std::isfinite(farGlobe.target.z),
    "far-zoom drag keeps the target finite");
  expect(glm::distance(farGlobe.target, farStart) > 1000.0, "far-zoom drag keeps rotating the globe");
  expect(std::abs(farGlobe.distance - 10'000'000.0) < 1.0, "far-zoom drag does not zoom");

  // Press and drag entirely in space past the limb must still rotate the globe (the drag
  // latitude clamps to the horizon tangent point, never losing contact).
  EarthCamera spaceDrag = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  const glm::dvec3 spaceStart = spaceDrag.target;
  spaceDrag.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f + 300.0f, height * 0.5f, false, false);
  for (int step = 1; step <= 5; ++step)
  {
    spaceDrag.onMouseMotion(width * 0.5f + 300.0f + 20.0f * step, height * 0.5f + 5.0f * step);
    spaceDrag.update(1.0 / 60.0);
  }
  spaceDrag.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 400.0f, height * 0.5f + 25.0f, false, false);
  spaceDrag.update(1.0 / 60.0);
  expect(glm::distance(spaceDrag.target, spaceStart) > 1000.0, "dragging in space keeps rotating the globe");
  expect(std::isfinite(spaceDrag.target.x) && std::isfinite(spaceDrag.target.z), "space drag keeps the target finite");

  // Off-sphere rotation must stay bounded: the drag rate is cursor-independent (altitude /
  // focalPx per px), so a 20 px motion past the limb moves the target the same distance as
  // on the globe — no compensation term that could blow up.
  EarthCamera spaceSpin = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  spaceSpin.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f + 300.0f, height * 0.5f, false, false);
  double maxEventMotion = 0.0;
  for (int step = 1; step <= 5; ++step)
  {
    const glm::dvec3 before = spaceSpin.target;
    spaceSpin.onMouseMotion(width * 0.5f + 300.0f + 20.0f * step, height * 0.5f);
    spaceSpin.update(1.0 / 60.0);
    maxEventMotion = std::max(maxEventMotion, glm::distance(spaceSpin.target, before));
  }
  spaceSpin.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 400.0f, height * 0.5f, false, false);
  double expectedPerEvent = 20.0 * 10'000'000.0 / focal;
  expectedPerEvent *= 1.05; // mercator round trip and reprojection only (no cursor-latitude term)
  expect(maxEventMotion < expectedPerEvent, "off-sphere drag rotates at a bounded rate");

  // The drag formula has no cursor term at all, so crossing the limb cannot change the
  // per-event rate: every 25 px motion moves the target the same ground distance.
  EarthCamera boundary = makeCameraAt(10'000'000.0, 0.0, geo, height, width);
  boundary.onMouseButton(true, SDL_BUTTON_LEFT, 1, width * 0.5f + 150.0f, height * 0.5f, false, false);
  std::vector<double> motions;
  const double centerRate = 25.0 * 10'000'000.0 / focal;
  for (int step = 1; step <= 20; ++step) // out past the limb
  {
    const glm::dvec3 before = boundary.target;
    boundary.onMouseMotion(width * 0.5f + 150.0f + 25.0f * step, height * 0.5f);
    boundary.update(1.0 / 60.0);
    motions.push_back(glm::distance(boundary.target, before));
  }
  for (int step = 19; step >= 0; --step) // back in
  {
    const glm::dvec3 before = boundary.target;
    boundary.onMouseMotion(width * 0.5f + 150.0f + 25.0f * step, height * 0.5f);
    boundary.update(1.0 / 60.0);
    motions.push_back(glm::distance(boundary.target, before));
  }
  boundary.onMouseButton(false, SDL_BUTTON_LEFT, 1, width * 0.5f + 150.0f, height * 0.5f, false, false);
  double maxRatio = 0.0;
  double maxMotion = 0.0;
  for (std::size_t i = 1; i < motions.size(); ++i)
  {
    maxRatio = std::max(maxRatio, motions[i] / motions[i - 1]);
    maxMotion = std::max(maxMotion, motions[i]);
  }
  // Peak ratio ~1.0 (uniform rate), peak motion ~1.0x center.
  expect(maxRatio < 1.5, "limb crossing keeps the pan rate continuous (no snap)");
  expect(maxMotion < centerRate * 1.5, "limb crossing pan rate stays bounded");

  // A single fast trackpad flick (large scrollY per event) must not slam the zoom:
  // the per-event step is clamped to at most 2x.
  EarthCamera flickZoom = makeCamera();
  flickZoom.onMouseWheel(10.0f, width * 0.5f, height * 0.5f, 0, false);
  for (int i = 0; i < 300; ++i)
  {
    flickZoom.update(1.0 / 60.0);
  }
  expect(flickZoom.distance > 14'000.0, "one wheel event zooms at most one step");

  // The default start pose must select a non-empty set of leaves at a fetchable depth.
  const glm::dvec3 startTarget = geoToECEF(geo);
  EarthCamera start = makeCameraAt(30'000.0, 60.0, geo, 1080.0f, 1920.0f);
  // Regression: post-construction target assignment must not ease toward the default zero
  // (default member initializers captured the default-constructed state).
  expect(glm::distance(start.target, startTarget) < 1.0e-3, "start target survives first update");
  const TileLodSelection startSelection = TileLodSelector().selectVisibleTiles(
    start,
    {.maxScreenSpaceErrorPx = 8.0, .maxLevel = MAPBOX_DEFAULT_MAX_ZOOM},
    {.maxScreenSpaceErrorPx = 4.0, .maxLevel = TERRARIUM_MAX_ZOOM});
  expect(!startSelection.imageryTargets.empty(), "start pose selects imagery targets");
  if (!startSelection.imageryTargets.empty())
  {
    const std::uint32_t maxImageryTarget = maxLeafLevel(startSelection.imageryTargets);
    expect(maxImageryTarget <= MAPBOX_DEFAULT_MAX_ZOOM, "start imagery targets are at a fetchable zoom");
    expect(maxImageryTarget >= 6, "start pose is not zoomed out to an empty globe");
  }
}

} // namespace atl::test
