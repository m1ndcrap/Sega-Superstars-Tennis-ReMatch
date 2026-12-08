// Linux H.264 decoder using FFmpeg (movie_native.h), with CRI as fallback.
// Loads libavcodec 58-62 at runtime using shared AVPacket / AVFrame fields.
// Single-threaded, low-delay decoding (one frame per packet, no B-frames).

#include "movie/movie_native.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include "movie/movie_annexb.h"

#include <dlfcn.h>

#include <cstring>
#include <format>
#include <mutex>

namespace sst::movie::native
{
  namespace
  {
    // FFmpeg struct fields unchanged since FFmpeg 4
    struct AvPacketHead
    {
      void *buf;
      int64_t pts, dts;
      uint8_t *data;
      int size;
    };

    struct AvFrameHead
    {
      uint8_t *data[8];
      int linesize[8];
      uint8_t **extended_data;
      int width, height, nb_samples, format;
    };

    constexpr int kCodecH264 = 27, kYuv420p = 0, kYuvj420p = 12, kEagain = -11, kLogError = 16;

    struct Av
    {
      const void *(*find_decoder)(int) = nullptr;
      void *(*alloc_context)(const void *) = nullptr;
      int (*open)(void *, const void *, void **) = nullptr;
      void (*free_context)(void **) = nullptr;
      int (*send_packet)(void *, const void *) = nullptr;
      int (*receive_frame)(void *, void *) = nullptr;
      void *(*packet_alloc)() = nullptr;
      int (*new_packet)(void *, int) = nullptr;
      void (*packet_unref)(void *) = nullptr;
      void (*packet_free)(void **) = nullptr;
      void *(*frame_alloc)() = nullptr;
      void (*frame_unref)(void *) = nullptr;
      void (*frame_free)(void **) = nullptr;
      int (*opt_set)(void *, const char *, const char *, int) = nullptr;
      void (*log_set_level)(int) = nullptr;
      std::string library, error;
      bool ok = false;
    };

    template <typename F>
    bool Bind(void *lib, const char *name, F &f)
    {
      f = reinterpret_cast<F>(dlsym(lib, name));
      return f != nullptr;
    }

    const Av &Load()
    {
      static Av av;
      static std::once_flag once;

      std::call_once(once, []
                     {
        void *lib = nullptr;

        for (const char *name : {"libavcodec.so.62", "libavcodec.so.61", "libavcodec.so.60", "libavcodec.so.59", "libavcodec.so.58"})
        {
          if ((lib = dlopen(name, RTLD_NOW | RTLD_LOCAL)))
          {
            av.library = name;
            break;
          }
        }

        if (!lib)
        {
          av.error = "no FFmpeg (libavcodec 58-62) on this system";
          return;
        }

        // dlsym also resolves libavutil symbols through libavcodec
        const bool bound = Bind(lib, "avcodec_find_decoder", av.find_decoder) && Bind(lib, "avcodec_alloc_context3", av.alloc_context) &&
                           Bind(lib, "avcodec_open2", av.open) && Bind(lib, "avcodec_free_context", av.free_context) && Bind(lib, "avcodec_send_packet", av.send_packet) &&
                           Bind(lib, "avcodec_receive_frame", av.receive_frame) && Bind(lib, "av_packet_alloc", av.packet_alloc) && Bind(lib, "av_new_packet", av.new_packet) &&
                           Bind(lib, "av_packet_unref", av.packet_unref) && Bind(lib, "av_packet_free", av.packet_free) && Bind(lib, "av_frame_alloc", av.frame_alloc) &&
                           Bind(lib, "av_frame_unref", av.frame_unref) && Bind(lib, "av_frame_free", av.frame_free) && Bind(lib, "av_opt_set", av.opt_set) &&
                           Bind(lib, "av_log_set_level", av.log_set_level);

        if (!bound)
        {
          av.error = std::format("{} lacks a function this needs", av.library);
          return;
        }

        av.log_set_level(kLogError);
        av.ok = true; });

      return av;
    }

    class FfDecoder final : public HwDecoder
    {
    public:
      explicit FfDecoder(const Av &av) : av_(av) {}

      ~FfDecoder() override
      {
        if (frame_)
          av_.frame_free(&frame_);

        if (packet_)
          av_.packet_free(&packet_);

        if (ctx_)
          av_.free_context(&ctx_);
      }

      bool Init(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
      {
        sps_ = sps;
        pps_ = pps;
        const void *codec = av_.find_decoder(kCodecH264);

        if (!codec)
          return error = std::format("{} has no H.264 decoder", av_.library), false;

        ctx_ = av_.alloc_context(codec);
        packet_ = av_.packet_alloc();
        frame_ = av_.frame_alloc();

        if (!ctx_ || !packet_ || !frame_)
          return error = "FFmpeg allocation failed", false;

        // Single-threaded, low-delay decoding
        av_.opt_set(ctx_, "threads", "1", 0);
        av_.opt_set(ctx_, "flags", "+low_delay", 0);

        if (const int r = av_.open(ctx_, codec, nullptr); r < 0)
          return error = std::format("avcodec_open2 failed ({})", r), false;

        return true;
      }

      bool Decode(const uint8_t *avcc, size_t size, Planar &out, std::string &error) override
      {
        if (!AnnexB(avcc, size, first_ ? &sps_ : nullptr, first_ ? &pps_ : nullptr, stream_))
          return error = "a NAL unit runs past the frame", false;

        first_ = false;

        if (av_.new_packet(packet_, int(stream_.size())) < 0)
          return error = "av_new_packet failed", false;

        std::memcpy(reinterpret_cast<AvPacketHead *>(packet_)->data, stream_.data(), stream_.size());
        const int sent = av_.send_packet(ctx_, packet_);
        av_.packet_unref(packet_);

        if (sent < 0)
          return error = std::format("avcodec_send_packet failed ({})", sent), false;

        const int r = av_.receive_frame(ctx_, frame_);

        if (r == kEagain)
          return error = "no picture for the frame", false;

        if (r < 0)
          return error = std::format("avcodec_receive_frame failed ({})", r), false;

        const bool ok = Copy(*reinterpret_cast<const AvFrameHead *>(frame_), out);
        av_.frame_unref(frame_);
        return ok || (error = "not a 4:2:0 picture", false);
      }

    private:
      static bool Copy(const AvFrameHead &f, Planar &out)
      {
        if ((f.format != kYuv420p && f.format != kYuvj420p) || f.width <= 0 || f.height <= 0)
          return false;

        const int w = f.width, h = f.height, cw = w / 2, ch = h / 2;
        out.width = w;
        out.height = h;
        out.y.resize(size_t(w) * h);
        out.u.resize(size_t(cw) * ch);
        out.v.resize(size_t(cw) * ch);

        for (int r = 0; r < h; ++r)
          std::memcpy(&out.y[size_t(r) * w], f.data[0] + size_t(r) * f.linesize[0], size_t(w));

        for (int r = 0; r < ch; ++r)
        {
          std::memcpy(&out.u[size_t(r) * cw], f.data[1] + size_t(r) * f.linesize[1], size_t(cw));
          std::memcpy(&out.v[size_t(r) * cw], f.data[2] + size_t(r) * f.linesize[2], size_t(cw));
        }

        return true;
      }

      const Av &av_;
      void *ctx_ = nullptr, *packet_ = nullptr, *frame_ = nullptr;
      std::vector<uint8_t> sps_, pps_, stream_;
      bool first_ = true;
    };
  }

  std::unique_ptr<HwDecoder> CreateHwDecoder(const std::vector<uint8_t> &sps, const std::vector<uint8_t> &pps, std::string &error)
  {
    const Av &av = Load();

    if (!av.ok)
    {
      error = av.error;
      return nullptr;
    }

    auto decoder = std::make_unique<FfDecoder>(av);

    if (!decoder->Init(sps, pps, error))
      return nullptr;

    return decoder;
  }
}
#endif