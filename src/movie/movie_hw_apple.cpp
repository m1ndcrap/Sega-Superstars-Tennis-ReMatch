// Apple H.264 hardware decoder using VideoToolbox (movie_native.h)

#include "movie/movie_native.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <cstring>
#include <format>

namespace sst::movie::native
{
  namespace
  {
    class VtDecoder final : public HwDecoder
    {
    public:
      ~VtDecoder() override
      {
        if (session_)
        {
          VTDecompressionSessionInvalidate(session_);
          CFRelease(session_);
        }

        if (format_)
          CFRelease(format_);
      }

      bool Init(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
      {
        const uint8_t *sets[2] = {sps.data(), pps.data()};
        const size_t sizes[2] = {sps.size(), pps.size()};
        OSStatus s = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, sets, sizes, 4, &format_);

        if (s != noErr || !format_)
        {
          error = std::format("CMVideoFormatDescriptionCreateFromH264ParameterSets failed ({})", int(s));
          return false;
        }

        // Bi-planar 4:2:0, video range to match the source
        int32_t pixel_format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pixel_format);
        const void *keys[1] = {kCVPixelBufferPixelFormatTypeKey};
        const void *values[1] = {number};
        CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(number);

        VTDecompressionOutputCallbackRecord callback;
        callback.decompressionOutputCallback = &VtDecoder::Output;
        callback.decompressionOutputRefCon = this;
        s = VTDecompressionSessionCreate(kCFAllocatorDefault, format_, nullptr, attributes, &callback, &session_);
        CFRelease(attributes);

        if (s != noErr || !session_)
        {
          session_ = nullptr;
          error = std::format("VTDecompressionSessionCreate failed ({})", int(s));
          return false;
        }

        return true;
      }

      bool Decode(const uint8_t *avcc, size_t size, Planar &out, std::string &error) override
      {
        CMBlockBufferRef block = nullptr;

        // Borrow input bytes without taking ownership
        OSStatus s = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, const_cast<uint8_t *>(avcc), size, kCFAllocatorNull, nullptr, 0, size, 0, &block);

        if (s != kCMBlockBufferNoErr || !block)
        {
          error = std::format("CMBlockBufferCreateWithMemoryBlock failed ({})", int(s));
          return false;
        }

        CMSampleBufferRef sample = nullptr;
        const size_t sample_size = size;
        s = CMSampleBufferCreateReady(kCFAllocatorDefault, block, format_, 1, 0, nullptr, 1, &sample_size, &sample);

        if (s != noErr || !sample)
        {
          CFRelease(block);
          error = std::format("CMSampleBufferCreateReady failed ({})", int(s));
          return false;
        }

        out_ = &out;
        got_ = false;
        status_ = noErr;
        VTDecodeInfoFlags info = 0;

        // Decode in order and wait for the callback before releasing buffers
        s = VTDecompressionSessionDecodeFrame(session_, sample, 0, nullptr, &info);
        VTDecompressionSessionWaitForAsynchronousFrames(session_);
        CFRelease(sample);
        CFRelease(block);
        out_ = nullptr;

        if (s != noErr || status_ != noErr || !got_)
        {
          error = std::format("VTDecompressionSessionDecodeFrame failed ({} / {}{})", int(s), int(status_), got_ ? "" : ", no picture");
          return false;
        }

        return true;
      }

    private:
      static void Output(void *refcon, void *, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime)
      {
        auto *self = static_cast<VtDecoder *>(refcon);

        if (status != noErr || !image || !self->out_)
        {
          self->status_ = status != noErr ? status : OSStatus(-1);
          return;
        }

        self->got_ = self->Copy(image, *self->out_);

        if (!self->got_)
          self->status_ = OSStatus(-2);
      }

      bool Copy(CVImageBufferRef image, Planar &out)
      {
        const OSType format = CVPixelBufferGetPixelFormatType(image);
        const bool biplanar = format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        const bool planar = format == kCVPixelFormatType_420YpCbCr8Planar;

        if ((!biplanar && !planar) || CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
          return false;

        const int w = int(CVPixelBufferGetWidthOfPlane(image, 0)), h = int(CVPixelBufferGetHeightOfPlane(image, 0));
        const int cw = w / 2, ch = h / 2;
        out.width = w;
        out.height = h;
        out.y.resize(size_t(w) * h);
        out.u.resize(size_t(cw) * ch);
        out.v.resize(size_t(cw) * ch);

        const auto *y = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, 0));
        const size_t y_pitch = CVPixelBufferGetBytesPerRowOfPlane(image, 0);

        for (int r = 0; r < h; ++r)
          std::memcpy(&out.y[size_t(r) * w], y + r * y_pitch, size_t(w));

        if (biplanar)
        {
          const auto *uv = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, 1));
          const size_t uv_pitch = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
          const int rows = std::min<int>(ch, int(CVPixelBufferGetHeightOfPlane(image, 1)));

          for (int r = 0; r < rows; ++r)
          {
            const uint8_t *src = uv + r * uv_pitch;
            uint8_t *u = &out.u[size_t(r) * cw], *v = &out.v[size_t(r) * cw];

            for (int c = 0; c < cw; ++c)
            {
              u[c] = src[2 * c];
              v[c] = src[2 * c + 1];
            }
          }
        }
        else
        {
          for (int p = 1; p <= 2; ++p)
          {
            const auto *src = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, p));
            const size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(image, p);
            std::vector<uint8_t> &dst = p == 1 ? out.u : out.v;

            for (int r = 0; r < ch; ++r)
              std::memcpy(&dst[size_t(r) * cw], src + r * pitch, size_t(cw));
          }
        }

        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        return true;
      }

      CMVideoFormatDescriptionRef format_ = nullptr;
      VTDecompressionSessionRef session_ = nullptr;
      Planar *out_ = nullptr;
      bool got_ = false;
      OSStatus status_ = noErr;
    };
  }

  std::unique_ptr<HwDecoder> CreateHwDecoder(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
  {
    auto decoder = std::make_unique<VtDecoder>();

    if (!decoder->Init(sps, pps, error))
      return nullptr;

    return decoder;
  }
}

#endif