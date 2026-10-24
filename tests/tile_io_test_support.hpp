#pragma once

#include "tile_loading_test_support.hpp"

namespace atl::test
{

using namespace std::chrono_literals;

template <typename Predicate>
bool waitUntil(Predicate&& predicate, std::chrono::milliseconds timeout = 2s)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (predicate())
      return true;
    std::this_thread::sleep_for(1ms);
  }
  return predicate();
}

inline std::optional<TileLoadResult> popEventually(TileDecodePool& pool)
{
  std::optional<TileLoadResult> result;
  return waitUntil(
           [&]
           {
             result = pool.tryPopResult();
             return result.has_value();
           })
           ? std::move(result)
           : std::nullopt;
}

struct TemporaryRoot
{
  explicit TemporaryRoot(std::string_view label)
      : path(
          std::filesystem::temp_directory_path() /
          ("atlasium_tile_tests_" + std::string(label) + "_" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
  {
    std::filesystem::create_directories(path);
  }

  ~TemporaryRoot()
  {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }

  std::filesystem::path path;
};

inline bool writeOneByOneJpeg(const std::filesystem::path& path)
{
  std::filesystem::create_directories(path.parent_path());
  const std::array<unsigned char, 3> pixel{255, 0, 0};
  tjhandle compressor = tjInitCompress();
  if (compressor == nullptr)
    return false;
  unsigned char* jpeg = nullptr;
  unsigned long jpegBytes = 0;
  const int result = tjCompress2(compressor, pixel.data(), 1, 0, 1, TJPF_RGB, &jpeg, &jpegBytes, TJSAMP_444, 100, 0);
  tjDestroy(compressor);
  if (result != 0)
    return false;
  std::ofstream output(path, std::ios::binary);
  output.write(reinterpret_cast<const char*>(jpeg), static_cast<std::streamsize>(jpegBytes));
  tjFree(jpeg);
  return static_cast<bool>(output);
}

inline std::uint32_t crc32Update(std::uint32_t crc, std::uint8_t byte)
{
  crc ^= byte;
  for (int bit = 0; bit < 8; ++bit)
  {
    crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc;
}

inline void appendU32be(std::vector<std::byte>& out, std::uint32_t value)
{
  out.push_back(std::byte{static_cast<std::uint8_t>(value >> 24)});
  out.push_back(std::byte{static_cast<std::uint8_t>(value >> 16)});
  out.push_back(std::byte{static_cast<std::uint8_t>(value >> 8)});
  out.push_back(std::byte{static_cast<std::uint8_t>(value)});
}

inline void appendPngChunk(std::vector<std::byte>& out, std::string_view type, const std::vector<std::byte>& data)
{
  const std::size_t chunkStart = out.size();
  appendU32be(out, static_cast<std::uint32_t>(data.size()));
  for (const char c : type)
  {
    out.push_back(std::byte{static_cast<std::uint8_t>(c)});
  }
  out.insert(out.end(), data.begin(), data.end());
  std::uint32_t crc = 0xFFFFFFFFu; // covers type + data (CRC-32/ISO-HDLC)
  for (std::size_t i = chunkStart + 4; i < out.size(); ++i)
  {
    crc = crc32Update(crc, std::to_integer<std::uint8_t>(out[i]));
  }
  appendU32be(out, ~crc);
}

inline std::uint32_t adler32Of(const std::vector<std::byte>& data)
{
  std::uint32_t a = 1;
  std::uint32_t b = 0;
  for (const std::byte v : data)
  {
    a = (a + std::to_integer<std::uint8_t>(v)) % 65521;
    b = (b + a) % 65521;
  }
  return (b << 16) | a;
}

inline void encodeTerrariumPixel(std::byte* pixel, float height)
{
  const std::uint32_t value = static_cast<std::uint32_t>((static_cast<double>(height) + 32768.0) * 256.0 + 0.5);
  pixel[0] = std::byte{static_cast<std::uint8_t>(value / 65536)};
  pixel[1] = std::byte{static_cast<std::uint8_t>((value / 256) % 256)};
  pixel[2] = std::byte{static_cast<std::uint8_t>(value % 256)};
  pixel[3] = std::byte{255};
}

// Hand-written stored-block zlib stream; Wuffs decodes it (the flyby's real AWS fixtures exercise compressed input).
inline bool writeTestPngRgba(const std::filesystem::path& path, const std::vector<std::byte>& rgba)
{
  if (rgba.size() != TILE_RGBA_BYTES)
  {
    return false;
  }

  constexpr std::size_t kRowBytes = TILE_RGBA_BYTES / HEIGHTFIELD_RESOLUTION;
  std::vector<std::byte> raw; // per scanline: filter byte + RGBA row
  raw.reserve(HEIGHTFIELD_RESOLUTION * (kRowBytes + 1));
  for (std::uint32_t y = 0; y < HEIGHTFIELD_RESOLUTION; ++y)
  {
    raw.push_back(std::byte{0x00}); // filter: none
    const auto row = rgba.begin() + static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(kRowBytes);
    raw.insert(raw.end(), row, row + static_cast<std::ptrdiff_t>(kRowBytes));
  }

  std::vector<std::byte> idat{std::byte{0x78}, std::byte{0x01}}; // zlib: deflate, 32 KiB window
  std::size_t offset = 0;
  do
  {
    const std::size_t blockSize = std::min<std::size_t>(65535, raw.size() - offset);
    const bool final = offset + blockSize >= raw.size();
    idat.push_back(final ? std::byte{0x01} : std::byte{0x00}); // BFINAL | BTYPE=00 (stored)
    idat.push_back(std::byte{static_cast<std::uint8_t>(blockSize & 0xFF)});
    idat.push_back(std::byte{static_cast<std::uint8_t>(blockSize >> 8)});
    const std::uint16_t nlen = static_cast<std::uint16_t>(~static_cast<std::uint16_t>(blockSize));
    idat.push_back(std::byte{static_cast<std::uint8_t>(nlen & 0xFF)});
    idat.push_back(std::byte{static_cast<std::uint8_t>(nlen >> 8)});
    idat.insert(
      idat.end(),
      raw.begin() + static_cast<std::ptrdiff_t>(offset),
      raw.begin() + static_cast<std::ptrdiff_t>(offset + blockSize));
    offset += blockSize;
  } while (offset < raw.size());
  appendU32be(idat, adler32Of(raw));

  std::vector<std::byte> file{
    std::byte{0x89},
    std::byte{0x50},
    std::byte{0x4E},
    std::byte{0x47},
    std::byte{0x0D},
    std::byte{0x0A},
    std::byte{0x1A},
    std::byte{0x0A}};
  std::vector<std::byte> ihdr;
  appendU32be(ihdr, TILE_PIXEL_WIDTH);
  appendU32be(ihdr, TILE_PIXEL_HEIGHT);
  ihdr.push_back(std::byte{8}); // bit depth
  ihdr.push_back(std::byte{6}); // color type: RGBA
  ihdr.push_back(std::byte{0}); // compression
  ihdr.push_back(std::byte{0}); // filter
  ihdr.push_back(std::byte{0}); // interlace
  appendPngChunk(file, "IHDR", ihdr);
  appendPngChunk(file, "IDAT", idat);
  appendPngChunk(file, "IEND", {});

  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary);
  output.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
  return static_cast<bool>(output);
}

inline std::optional<TileFetchResult> popFetchEventually(TileFetchPool& pool)
{
  std::optional<TileFetchResult> result;
  return waitUntil(
           [&]
           {
             result = pool.tryPopResult();
             return result.has_value();
           })
           ? std::move(result)
           : std::nullopt;
}

inline std::size_t countRegularFiles(const std::filesystem::path& root)
{
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
  {
    if (entry.is_regular_file())
    {
      ++count;
    }
  }
  return count;
}

inline std::size_t discardCallback(char*, std::size_t size, std::size_t count, void*) { return size * count; }

} // namespace atl::test
