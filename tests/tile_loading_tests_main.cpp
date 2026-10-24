#include "tile_loading_test_support.hpp"

int main()
{
  using namespace atl::test;
  if (!SDL_Init(0))
  {
    std::cerr << "SDL initialization failed: " << SDL_GetError() << '\n';
    return EXIT_FAILURE;
  }
  testPlanner();
  testTileKey();
  testTileRenderResolver();
  testRetryClassification();
  testTileMemoryBudget();
  testAssetStore();
  testUV();
  testLodSse();
  testEarthCamera();
  testTerrarium();
  testTileDisplacement();
  testTileSkirt();
  testTileNormals();
  testElevationStreamer();
  testDecodePool();
  testMapboxUrl();
  testFetchPoolCache();
  testFetchPoolMissingOffline();
  testFetchPoolMaxZoom();
  testFetchPoolCurlFileUrl();
  testFetchPoolCacheRetention();
  testFetchPoolStop();
  testFlyby();
  SDL_Quit();
  if (failures != 0)
    return EXIT_FAILURE;
  std::cout << "Tile streaming public-contract tests passed\n";
  return EXIT_SUCCESS;
}
