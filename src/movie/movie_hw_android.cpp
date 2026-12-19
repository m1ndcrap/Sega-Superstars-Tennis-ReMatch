// Android: use CRI decoding until native H.264 support is available.
// MediaCodec requires low-latency mode (Android 11+) for frame-by-frame decoding.

#include "movie/movie_native.h"

#if defined(__ANDROID__)
namespace sst::movie::native
{
  std::unique_ptr<HwDecoder> CreateHwDecoder(const std::vector<uint8_t> &, const std::vector<uint8_t> &, std::string &error)
  {
    error = "no H.264 decoder on Android yet (the game's own decoder plays the movie)";
    return nullptr;
  }
}
#endif