// Android H.264 decoder using NDK MediaCodec.
// SSTV has no B-frames; decoding is in order with low latency requested.
// Try the native decoder first, then software decoding, then CRI.

#include "movie/movie_native.h"

#if defined(__ANDROID__)
#include "movie/movie_annexb.h"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <rex/logging/log_category.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <format>
#include <mutex>
#include <thread>

namespace sst::movie::native
{
  namespace
  {
    enum Choice
    {
      kPhone,
      kSoftware,
      kNone
    };

    std::atomic<int> g_choice{kPhone}; // Moves on when a decoder never gave a picture

    // The phone's own decoder: a second one can be refused (out of memory) while the first is still open, so a new one waits for the others to end
    std::mutex g_open_mutex;
    std::condition_variable g_open_changed;
    int g_open = 0;

    constexpr int32_t kYuv420Planar = 19, kYuv420SemiPlanar = 21, kYuv420Flexible = 0x7F420888;

    // SPS bit reader without emulation prevention bytes
    class Bits
    {
    public:
      explicit Bits(const std::vector<uint8_t> &nal)
      {
        for (size_t i = 1; i < nal.size(); ++i)
        {
          if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0)
            continue;

          bytes_.push_back(nal[i]);
        }
      }

      uint32_t Get(uint32_t n)
      {
        uint32_t v = 0;

        for (; n; --n, ++at_)
          v = v << 1 | (at_ / 8 < bytes_.size() ? bytes_[at_ / 8] >> (7 - at_ % 8) & 1 : 0);

        return v;
      }

      uint32_t Ue()
      {
        uint32_t zeros = 0;

        while (zeros < 31 && at_ / 8 < bytes_.size() && !Get(1))
          ++zeros;

        return (1u << zeros) - 1 + Get(zeros);
      }

      int32_t Se()
      {
        const uint32_t v = Ue();
        return v & 1 ? int32_t(v / 2 + 1) : -int32_t(v / 2);
      }

    private:
      std::vector<uint8_t> bytes_;
      size_t at_ = 0;
    };

    // Read coded dimensions; cropping comes from the output format.
    bool CodedSize(const std::vector<uint8_t> &sps, int32_t &width, int32_t &height)
    {
      Bits b(sps);
      const uint32_t profile = b.Get(8);
      b.Get(16);
      b.Ue();

      if (profile == 100 || profile == 110 || profile == 122 || profile == 244)
      {
        if (b.Ue() != 1) // 4:2:0 only
          return false;

        b.Ue();
        b.Ue();
        b.Get(1);

        if (b.Get(1))
        {
          for (int i = 0; i < 8; ++i)
          {
            if (!b.Get(1))
              continue;

            int last = 8, next = 8;

            for (int j = 0; j < (i < 6 ? 16 : 64); ++j)
            {
              if (next)
                next = (last + b.Se() + 256) & 255;

              last = next ? next : last;
            }
          }
        }
      }

      b.Ue();
      const uint32_t order = b.Ue();

      if (order == 0)
      {
        b.Ue();
      }
      else if (order == 1)
      {
        b.Get(1);
        b.Se();
        b.Se();

        for (uint32_t n = std::min(b.Ue(), 255u); n; --n)
          b.Se();
      }

      b.Ue();
      b.Get(1);
      width = int32_t(b.Ue() + 1) * 16;
      const int32_t rows = int32_t(b.Ue() + 1) * 16;
      height = b.Get(1) ? rows : rows * 2;
      return width >= 16 && width <= 4096 && height >= 16 && height <= 4096;
    }

    // Output plane layout (MediaImage2 from "image-data").
    struct Image
    {
      uint32_t type, planes, width, height, bit_depth, bit_depth_allocated;

      struct Plane
      {
        uint32_t offset;
        int32_t col_inc, row_inc;
        uint32_t horiz_subsampling, vert_subsampling;
      } plane[4];
    };

    static_assert(sizeof(Image) == 24 + 4 * 20);

    class McDecoder final : public HwDecoder
    {
    public:
      ~McDecoder() override
      {
        // Fall back if no frames were decoded.
        if (fed_ && !worked_)
          MoveOn();

        if (codec_)
        {
          if (started_)
            AMediaCodec_stop(codec_);

          AMediaCodec_delete(codec_);
        }

        if (counted_)
        {
          {
            std::lock_guard lock(g_open_mutex);
            --g_open;
          }

          g_open_changed.notify_all();
        }
      }

      // last: this kind's last try. When it doesn't start then, and no other one was in its way, it isn't tried again
      bool Init(int choice, bool last, const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
      {
        int32_t width = 0, height = 0;

        if (!CodedSize(sps, width, height))
        {
          error = "its SPS could not be read";
          return false;
        }

        choice_ = choice;
        bool alone = true;

        if (choice_ == kPhone)
        {
          std::unique_lock lock(g_open_mutex);
          alone = g_open_changed.wait_for(lock, std::chrono::milliseconds(600), []
                                          { return g_open == 0; });
          ++g_open;
          counted_ = true;
        }

        codec_ = choice_ == kPhone ? AMediaCodec_createDecoderByType("video/avc") : AMediaCodec_createCodecByName("c2.android.avc.decoder");

        if (!codec_)
        {
          error = "MediaCodec has no H.264 decoder";

          if (last && alone)
            MoveOn();

          return false;
        }

        std::vector<uint8_t> csd0, csd1;
        AppendNal(csd0, sps.data(), sps.size());
        AppendNal(csd1, pps.data(), pps.size());

        AMediaFormat *format = AMediaFormat_new();
        AMediaFormat_setString(format, "mime", "video/avc");
        AMediaFormat_setInt32(format, "width", width);
        AMediaFormat_setInt32(format, "height", height);
        AMediaFormat_setInt32(format, "color-format", kYuv420Flexible);
        AMediaFormat_setInt32(format, "max-input-size", std::max(width * height * 3 / 2, 1 << 20));
        AMediaFormat_setInt32(format, "low-latency", 1);
        AMediaFormat_setInt32(format, "priority", 0);
        AMediaFormat_setInt32(format, "operating-rate", 120);

        // Qualcomm-specific low-latency settings.
        AMediaFormat_setInt32(format, "vendor.qti-ext-dec-low-latency.enable", 1);
        AMediaFormat_setInt32(format, "vendor.qti-ext-dec-picture-order.enable", 1);
        AMediaFormat_setBuffer(format, "csd-0", csd0.data(), csd0.size());
        AMediaFormat_setBuffer(format, "csd-1", csd1.data(), csd1.size());
        media_status_t s = AMediaCodec_configure(codec_, format, nullptr, nullptr, 0);
        AMediaFormat_delete(format);

        if (s == AMEDIA_OK)
          s = AMediaCodec_start(codec_);

        if (s != AMEDIA_OK)
        {
          error = std::format("MediaCodec didn't start ({})", int(s));

          if (last && alone)
            MoveOn();

          return false;
        }

        sps_ = sps;
        pps_ = pps;
        started_ = true;
        width_ = stride_ = width;
        height_ = slice_ = height;
        return true;
      }

      bool Feed(const uint8_t *avcc, size_t size, bool key, int64_t index, std::string &error) override
      {
        // Include SPS and PPS in keyframes to recover after a flush.
        if (!AnnexB(avcc, size, key ? &sps_ : nullptr, key ? &pps_ : nullptr, bytes_))
        {
          error = "a bad frame in the .sstv";
          return false;
        }

        return Queue(bytes_.data(), bytes_.size(), index * kFrameUs, 0, error);
      }

      bool FeedEnd(std::string &error) override
      {
        return Queue(nullptr, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM, error);
      }

      bool Flush(std::string &error) override
      {
        if (const media_status_t s = AMediaCodec_flush(codec_); s != AMEDIA_OK)
        {
          error = std::format("AMediaCodec_flush failed ({})", int(s));
          return false;
        }

        return true;
      }

      int Take(Planar &out, int64_t &index, int wait_ms, std::string &error) override
      {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);

        do
        {
          AMediaCodecBufferInfo info = {};
          const ssize_t at = AMediaCodec_dequeueOutputBuffer(codec_, &info, 10000);

          if (at == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED)
          {
            ReadFormat();
            continue;
          }

          if (at == AMEDIACODEC_INFO_TRY_AGAIN_LATER || at == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
            continue;

          if (at < 0)
          {
            error = std::format("AMediaCodec_dequeueOutputBuffer failed ({})", int64_t(at));
            return -1;
          }

          bool copied = false;
          const bool picture = info.size > 0;

          if (picture)
          {
            size_t bytes = 0;
            const uint8_t *data = AMediaCodec_getOutputBuffer(codec_, size_t(at), &bytes);
            copied = data && Copy(data, bytes, out, error);
          }

          AMediaCodec_releaseOutputBuffer(codec_, size_t(at), false);

          if (!picture)
            continue;

          if (!copied)
          {
            if (error.empty())
              error = "MediaCodec's output buffer could not be read";

            return -1;
          }

          index = (info.presentationTimeUs + kFrameUs / 2) / kFrameUs;

          if (!worked_)
          {
            worked_ = true;
            REXLOG_INFO("[sst-movie] MediaCodec: {} decodes the movies ({}x{}, color format {}, stride {} x {}{})", choice_ == kPhone ? "the phone's H.264 decoder" : "Android's software H.264 decoder", out.width, out.height, color_, stride_, slice_, has_image_ ? ", planes from its image data" : "");
          }

          return 1;
        } while (std::chrono::steady_clock::now() < until);

        return 0;
      }

    private:
      static constexpr int64_t kFrameUs = 33333;

      // Advance to the next decoder type.
      void MoveOn()
      {
        int expected = choice_;
        g_choice.compare_exchange_strong(expected, choice_ + 1);
      }

      bool Queue(const uint8_t *data, size_t size, int64_t time, uint32_t flags, std::string &error)
      {
        const ssize_t in = AMediaCodec_dequeueInputBuffer(codec_, 200000);

        if (in < 0)
        {
          error = std::format("MediaCodec took no input ({})", int64_t(in));
          return false;
        }

        fed_ = true;
        size_t capacity = 0;
        uint8_t *input = AMediaCodec_getInputBuffer(codec_, size_t(in), &capacity);

        if (!input || capacity < size)
        {
          error = std::format("MediaCodec's input buffer holds {} bytes, the frame is {}", capacity, size);
          return false;
        }

        if (size)
          std::memcpy(input, data, size);

        if (const media_status_t s = AMediaCodec_queueInputBuffer(codec_, size_t(in), 0, size, uint64_t(time), flags); s != AMEDIA_OK)
        {
          error = std::format("AMediaCodec_queueInputBuffer failed ({})", int(s));
          return false;
        }

        return true;
      }

      void ReadFormat()
      {
        AMediaFormat *format = AMediaCodec_getOutputFormat(codec_);

        if (!format)
          return;

        AMediaFormat_getInt32(format, "width", &width_);
        AMediaFormat_getInt32(format, "height", &height_);
        stride_ = width_;
        slice_ = height_;
        int32_t v = 0;

        if (AMediaFormat_getInt32(format, "stride", &v) && v > 0)
          stride_ = v;

        if (AMediaFormat_getInt32(format, "slice-height", &v) && v > 0)
          slice_ = v;

        AMediaFormat_getInt32(format, "color-format", &color_);
        left_ = top_ = 0;
        int32_t l = 0, t = 0, r = 0, b = 0;

        if ((AMediaFormat_getInt32(format, "crop-left", &l) && AMediaFormat_getInt32(format, "crop-top", &t) && AMediaFormat_getInt32(format, "crop-right", &r) && AMediaFormat_getInt32(format, "crop-bottom", &b)) ||
            AMediaFormat_getRect(format, "crop", &l, &t, &r, &b))
        {
          if (l >= 0 && t >= 0 && r > l && b > t && r < 8192 && b < 8192)
          {
            left_ = l;
            top_ = t;
            width_ = r - l + 1;
            height_ = b - t + 1;
          }
        }

        void *data = nullptr;
        size_t size = 0;
        has_image_ = false;

        if (AMediaFormat_getBuffer(format, "image-data", &data, &size) && data && size >= sizeof(Image))
        {
          std::memcpy(&image_, data, sizeof(Image));
          has_image_ = image_.type == 1 && image_.planes == 3 && image_.bit_depth_allocated == 8 && image_.plane[1].horiz_subsampling == 2 && image_.plane[1].vert_subsampling == 2;
        }

        AMediaFormat_delete(format);
      }

      bool Copy(const uint8_t *data, size_t bytes, Planar &out, std::string &error)
      {
        // YUV plane offsets and strides.
        int64_t offset[3], col[3], row[3];

        if (has_image_)
        {
          for (int p = 0; p < 3; ++p)
          {
            offset[p] = image_.plane[p].offset;
            col[p] = image_.plane[p].col_inc;
            row[p] = image_.plane[p].row_inc;
          }
        }
        else if (color_ == kYuv420SemiPlanar || color_ == kYuv420Planar)
        {
          const bool semi = color_ == kYuv420SemiPlanar;
          const int64_t luma = int64_t(stride_) * slice_;
          offset[0] = 0;
          col[0] = 1;
          row[0] = stride_;
          offset[1] = luma;
          offset[2] = semi ? luma + 1 : luma + int64_t(stride_ / 2) * (slice_ / 2);
          col[1] = col[2] = semi ? 2 : 1;
          row[1] = row[2] = semi ? stride_ : stride_ / 2;
        }
        else
        {
          error = std::format("MediaCodec's color format {} is not known here", color_);
          return false;
        }

        const int w = width_ & ~1, h = height_ & ~1;

        for (int p = 0; p < 3; ++p)
        {
          const int pw = p ? w / 2 : w, ph = p ? h / 2 : h;
          offset[p] += (p ? top_ / 2 : top_) * row[p] + (p ? left_ / 2 : left_) * col[p];

          if (w < 2 || h < 2 || col[p] < 1 || row[p] < 1 || offset[p] < 0 || offset[p] + (ph - 1) * row[p] + (pw - 1) * col[p] >= int64_t(bytes))
          {
            error = std::format("MediaCodec's output buffer is {} bytes, too small for its {}x{} picture", bytes, width_, height_);
            return false;
          }
        }

        out.width = w;
        out.height = h;
        out.y.resize(size_t(w) * h);
        out.u.resize(size_t(w / 2) * (h / 2));
        out.v.resize(size_t(w / 2) * (h / 2));
        uint8_t *const planes[3] = {out.y.data(), out.u.data(), out.v.data()};

        for (int p = 0; p < 3; ++p)
        {
          const int pw = p ? w / 2 : w, ph = p ? h / 2 : h;
          const int64_t step = col[p];

          for (int r = 0; r < ph; ++r)
          {
            const uint8_t *src = data + offset[p] + r * row[p];
            uint8_t *dst = planes[p] + size_t(r) * pw;

            if (step == 1)
              std::memcpy(dst, src, size_t(pw));
            else if (step == 2)
              for (int c = 0; c < pw; ++c)
                dst[c] = src[2 * c];
            else
              for (int c = 0; c < pw; ++c)
                dst[c] = src[step * c];
          }
        }

        return true;
      }

      AMediaCodec *codec_ = nullptr;
      int choice_ = kPhone;
      bool counted_ = false, started_ = false, fed_ = false, worked_ = false, has_image_ = false;
      int32_t width_ = 0, height_ = 0, stride_ = 0, slice_ = 0, left_ = 0, top_ = 0, color_ = 0;
      Image image_ = {};
      std::vector<uint8_t> sps_, pps_, bytes_;
    };
  }

  std::unique_ptr<HwDecoder> CreateHwDecoder(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
  {
    // Each kind twice then the next one
    for (int choice = g_choice.load(); choice < kNone; ++choice)
    {
      for (int attempt = 0; attempt < 2; ++attempt)
      {
        if (attempt)
          std::this_thread::sleep_for(std::chrono::milliseconds(50));

        auto decoder = std::make_unique<McDecoder>();

        if (decoder->Init(choice, attempt == 1, sps, pps, error))
          return decoder;

        REXLOG_WARN("[sst-movie] {} refused: {}", choice == kPhone ? "the phone's H.264 decoder" : "Android's software H.264 decoder", error);
      }
    }

    if (error.empty())
      error = "neither of the phone's H.264 decoders gave a picture";

    return nullptr;
  }
}
#endif