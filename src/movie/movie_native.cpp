// Native movie decoding (movie_native.h)
//
// CRI picture step: criVmpv sub_825436C8 ("Failed MPV_SearchDelim()" / "Failed MPV_DecodeFrm()"):
// - MPV_DecodePicAtr (sub_825493F8): parse headers up to the first slice; track display order with MpegIndex.
// - CRI allocates a B-picture buffer or moves I / P reference frames.
// - MPV_DecodeFrm (sub_825470B0): replace slices with the .sstv display frame (Y at +0x30, then U / V; pitches +0x1E / +0x1C). CRI bookkeeping is unchanged.
// - Select native decoding at the first picture if the .sstv opens, decodes and matches the size and frame structure; otherwise use CRI throughout.

#include "movie/movie_native.h"

#include "movie/movie_mpeg_index.h"
#include "platform/paths.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include "platform/guest_space.h"

#include <format>
#include <future>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif

SST_CVAR(bool, movie_native, true, "Movies with a converted copy (tools/movie_convert.py: <name>.sstv next to the .sfd) are decoded by the video hardware instead of CRI's MPEG decoder on the CPU (Apple: VideoToolbox; Windows: Media Foundation, DXVA where it can; Linux: the system's FFmpeg; Android: MediaCodec)");

namespace sst::movie::native
{
  namespace
  {
    inline uint8_t *GuestPtr(uint8_t *base, uint32_t addr)
    {
      return base + addr + rex::memory::detail::PhysicalHostOffset(addr);
    }

    inline uint32_t Load32(uint8_t *base, uint32_t addr)
    {
      uint32_t v;
      std::memcpy(&v, GuestPtr(base, addr), 4);
      return std::byteswap(v);
    }

    inline uint16_t Load16(uint8_t *base, uint32_t addr)
    {
      uint16_t v;
      std::memcpy(&v, GuestPtr(base, addr), 2);
      return std::byteswap(v);
    }

    inline void Store32(uint8_t *base, uint32_t addr, uint32_t v)
    {
      v = std::byteswap(v);
      std::memcpy(GuestPtr(base, addr), &v, 4);
    }

    bool Plausible(uint32_t addr, uint32_t size = 0)
    {
      return addr >= 0x10000000u && addr <= 0xFFFFF000u && size <= 0xFFFFF000u - addr;
    }

    std::string Lower(std::string s)
    {
      std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c)
                     { return char(std::tolower(c)); });
      return s;
    }

    // Case-insensitive path lookup, including on case-sensitive filesystems
    std::filesystem::path FindIgnoringCase(const std::filesystem::path &root, const std::string &relative)
    {
      std::filesystem::path cur = root;
      std::error_code ec;
      size_t at = 0;

      while (at < relative.size())
      {
        size_t end = relative.find('/', at);

        if (end == std::string::npos)
          end = relative.size();

        const std::string part = relative.substr(at, end - at);
        at = end + 1;

        if (part.empty())
          continue;

        if (std::filesystem::exists(cur / part, ec))
        {
          cur /= part;
          continue;
        }

        const std::string want = Lower(part);
        std::filesystem::path hit;

        for (const auto &entry : std::filesystem::directory_iterator(cur, ec))
        {
          if (Lower(entry.path().filename().string()) == want)
          {
            hit = entry.path();
            break;
          }
        }

        if (hit.empty())
          return {};

        cur = hit;
      }

      return cur;
    }

    // .sstv file layout: tools/movie_convert.py
    class SstvFile
    {
    public:
      ~SstvFile()
      {
        if (f_)
          std::fclose(f_);
      }

      bool Open(const std::filesystem::path &path, std::string &error)
      {
        f_ = std::fopen(path.string().c_str(), "rb");

        if (!f_)
        {
          error = "can't open it";
          return false;
        }

        uint8_t h[56];

        if (std::fread(h, 1, sizeof(h), f_) != sizeof(h) || std::memcmp(h, "SSTV0001", 8) != 0)
        {
          error = "not a .sstv (or an older format: convert it again)";
          return false;
        }

        auto u32 = [&](int at)
        { return uint32_t(h[at]) | uint32_t(h[at + 1]) << 8 | uint32_t(h[at + 2]) << 16 | uint32_t(h[at + 3]) << 24; };
        width = u32(8);
        height = u32(12);
        frames = u32(16);
        mpeg_pictures = u32(20);
        const uint32_t sps_size = u32(28), pps_size = u32(32), index_at = u32(36);
        first_timecode = int64_t(uint64_t(u32(48)) | uint64_t(u32(52)) << 32);

        if (!frames || frames > 1000000 || !sps_size || sps_size > 4096 || !pps_size || pps_size > 4096)
        {
          error = "a damaged header";
          return false;
        }

        sps.resize(sps_size);
        pps.resize(pps_size);
        std::vector<uint8_t> raw(size_t(frames) * 16);

        if (std::fread(sps.data(), 1, sps_size, f_) != sps_size || std::fread(pps.data(), 1, pps_size, f_) != pps_size || std::fseek(f_, long(index_at), SEEK_SET) != 0 || std::fread(raw.data(), 1, raw.size(), f_) != raw.size())
        {
          error = "cut short";
          return false;
        }

        index.resize(frames);

        for (uint32_t k = 0; k < frames; ++k)
        {
          const uint8_t *e = &raw[size_t(k) * 16];
          uint64_t off = 0;

          for (int b = 7; b >= 0; --b)
            off = off << 8 | e[b];

          index[k] = {off, uint32_t(e[8]) | uint32_t(e[9]) << 8 | uint32_t(e[10]) << 16 | uint32_t(e[11]) << 24, e[12]};
        }

        if (!(index[0].flags & 1))
        {
          error = "its first frame isn't a key frame";
          return false;
        }

        return true;
      }

      bool Read(uint32_t k, std::vector<uint8_t> &out)
      {
        const Entry &e = index[k];
        out.resize(e.size);
        return std::fseek(f_, long(e.offset), SEEK_SET) == 0 && std::fread(out.data(), 1, e.size, f_) == e.size;
      }

      struct Entry
      {
        uint64_t offset;
        uint32_t size;
        uint8_t flags;
      };

      uint32_t width = 0, height = 0, frames = 0, mpeg_pictures = 0;
      int64_t first_timecode = -1;
      std::vector<uint8_t> sps, pps;
      std::vector<Entry> index;

    private:
      std::FILE *f_ = nullptr;
    };

    struct Stats
    {
      uint32_t frames = 0, seeks = 0, decoded = 0, failures = 0, wraps = 0, restarts = 0;
      double decode_ms = 0, copy_ms = 0;
    };

#if !defined(__ANDROID__)
    // Decode .sstv frames on demand; cache the last 8 for CRI's decode order. Seek from the preceding key frame on backward or long forward jumps.
    class Player
    {
    public:
      bool Open(const std::filesystem::path &path, std::string &error)
      {
        if (!file_.Open(path, error))
          return false;

        hw_ = CreateHwDecoder(file_.sps, file_.pps, error);
        return hw_ != nullptr;
      }

      const SstvFile &File() const { return file_; }

      const Planar *Get(int64_t want, Stats &stats, std::string &error)
      {
        if (want < 0)
          return nullptr;

        uint32_t k = uint32_t(want % file_.frames);
        stats.wraps += want >= int64_t(file_.frames);

        for (Slot &s : ring_)
        {
          if (s.index == int64_t(k))
            return &s.pic;
        }

        for (int attempt = 0; attempt < 2; ++attempt)
        {
          if (next_ > k || k - next_ > 90 || attempt)
          {
            uint32_t key = k;

            while (key > 0 && !(file_.index[key].flags & 1))
              --key;

            next_ = key;
            stats.seeks++;
          }

          bool ok = true;

          while (next_ <= k)
          {
            Slot *slot = &ring_[0];

            for (Slot &s : ring_)
            {
              if (s.serial < slot->serial)
                slot = &s;
            }

            slot->index = -1;
            slot->serial = ++serial_;
            const auto t0 = std::chrono::steady_clock::now();

            if (!file_.Read(next_, bytes_))
            {
              error = "a read failed";
              return nullptr;
            }

            if (!hw_->Decode(bytes_.data(), bytes_.size(), slot->pic, error))
            {
              ok = false;
              break;
            }

            stats.decode_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            stats.decoded++;
            slot->index = next_++;
          }

          if (ok)
          {
            for (Slot &s : ring_)
            {
              if (s.index == int64_t(k))
                return &s.pic;
            }

            return nullptr;
          }

          // Recreate a lost decoder (e.g. after iOS backgrounding) and retry from a key frame
          std::string again;
          hw_ = CreateHwDecoder(file_.sps, file_.pps, again);
          stats.restarts++;

          if (!hw_)
          {
            error += "; a new decoder failed too: " + again;
            return nullptr;
          }

          for (Slot &s : ring_)
          {
            s.index = -1;
            s.serial = 0;
          }
        }

        return nullptr;
      }

    private:
      struct Slot
      {
        int64_t index = -1;
        uint64_t serial = 0; // Decode order for oldest-first eviction
        Planar pic;
      };

      SstvFile file_;
      std::unique_ptr<HwDecoder> hw_;
      std::array<Slot, 8> ring_;
      uint32_t next_ = 0;
      uint64_t serial_ = 0;
      std::vector<uint8_t> bytes_;
    };

    using MoviePlayer = Player;
#else
    // Android: the same on a thread of its own, a few frames ahead, so CRI's thread never waits for the decoder (each picture takes the hardware several ms, start to end)
    class AheadPlayer
    {
    public:
      ~AheadPlayer()
      {
        {
          std::lock_guard lock(mutex_);
          quit_ = true;
        }

        wake_.notify_all();

        if (thread_.joinable())
          thread_.join();
      }

      bool Open(const std::filesystem::path &path, std::string &error)
      {
        if (!file_.Open(path, error))
          return false;

        hw_ = CreateHwDecoder(file_.sps, file_.pps, error);
        return hw_ != nullptr;
      }

      const SstvFile &File() const { return file_; }

      // The picture stays valid for the next kAhead calls or so (the oldest of the ring is overwritten first)
      const Planar *Get(int64_t want, Stats &stats, std::string &error)
      {
        if (want < 0 || !file_.frames)
          return nullptr;

        const int64_t k = want % file_.frames;
        std::unique_lock lock(mutex_);
        want_ = k;

        if (!thread_.joinable())
          thread_ = std::thread([this]
                                { Main(); });

        wake_.notify_all();
        const Slot *slot = Find(k);

        // (the first picture: up to two decoders are tried)
        if (!slot && !dead_)
          done_.wait_for(lock, std::chrono::milliseconds(shown_ ? 300 : 3000), [&]
                         { return dead_ || (slot = Find(k)) != nullptr; });

        stats.wraps += want >= int64_t(file_.frames);
        stats.seeks += std::exchange(stats_.seeks, 0);
        stats.decoded += std::exchange(stats_.decoded, 0);
        stats.restarts += std::exchange(stats_.restarts, 0);
        stats.decode_ms += std::exchange(stats_.decode_ms, 0.0);

        if (!slot)
        {
          error = error_.empty() ? "it wasn't decoded in time" : error_;
          return nullptr;
        }

        shown_ = true;
        return &slot->pic;
      }

    private:
      static constexpr int64_t kAhead = 4;

      struct Slot
      {
        int64_t index = -1;
        uint64_t serial = 0; // Decode order for oldest-first eviction
        Planar pic;
      };

      const Slot *Find(int64_t k) const
      {
        for (const Slot &s : ring_)
        {
          if (s.index == k)
            return &s;
        }

        return nullptr;
      }

      int64_t KeyFrame(int64_t k) const
      {
        while (k > 0 && !(file_.index[size_t(k)].flags & 1))
          --k;

        return k;
      }

      bool Pending() const
      {
        return !Find(want_) || next_ <= std::min<int64_t>(want_ + kAhead, int64_t(file_.frames) - 1);
      }

      // The next picture from the decoder. One frame in, one picture out, unless it holds pictures back: then it gets more frames first.
      bool Next(Planar &out, int64_t &k, std::string &error)
      {
        const int64_t count = int64_t(file_.frames);

        if (feed_ < 0)
        {
          feed_ = next_;
          ended_ = false;
        }

        for (;;)
        {
          for (; feed_ < count && feed_ - next_ < depth_; ++feed_)
          {
            if (!file_.Read(uint32_t(feed_), bytes_))
            {
              error = "a read failed";
              return false;
            }

            if (!hw_->Feed(bytes_.data(), bytes_.size(), file_.index[size_t(feed_)].flags & 1, feed_, error))
              return false;
          }

          const bool more = feed_ < count && depth_ < 10;
          const int got = hw_->Take(out, k, more || (feed_ >= count && !ended_) ? 60 : 500, error);

          if (got)
            return got > 0;

          if (more)
          {
            ++depth_;
          }
          else if (feed_ >= count && !ended_)
          {
            if (!hw_->FeedEnd(error))
              return false;

            ended_ = true;
          }
          else
          {
            error = std::format("MediaCodec gave no picture for {} frames", feed_ - next_);
            return false;
          }
        }
      }

      void Main()
      {
        sst::android::HelperThread("movie");
        std::unique_lock lock(mutex_);
        uint32_t failed = 0;
        bool flush = false;

        for (;;)
        {
          wake_.wait(lock, [&]
                     { return quit_ || (!dead_ && Pending()); });

          if (quit_)
            return;

          if (!Find(want_) && (next_ > want_ || KeyFrame(want_) > next_))
          {
            next_ = KeyFrame(want_);
            stats_.seeks++;
            flush = feed_ > 0;
            feed_ = -1;
          }

          Slot *slot = &ring_[0];

          for (Slot &s : ring_)
          {
            if (s.serial < slot->serial)
              slot = &s;
          }

          slot->index = -1;
          slot->serial = ++serial_;
          lock.unlock();

          const auto t0 = std::chrono::steady_clock::now();
          std::string error;
          int64_t k = next_;
          const bool ok = (!std::exchange(flush, false) || hw_->Flush(error)) && Next(slot->pic, k, error);
          const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

          // A lost decoder (the app was in the background) or one that gives no pictures: a new one, from a key frame
          const bool renew = !ok && ++failed <= 3;
          std::string again;

          if (renew)
          {
            hw_.reset();
            hw_ = CreateHwDecoder(file_.sps, file_.pps, again);
          }

          lock.lock();

          if (ok)
          {
            failed = 0;
            error_.clear();
            slot->index = k;
            next_ = k + 1;
            stats_.decoded++;
            stats_.decode_ms += ms;
          }
          else
          {
            error_ = error;

            if (renew && hw_)
            {
              stats_.restarts++;
              next_ = KeyFrame(want_);
              feed_ = -1;
            }
            else
            {
              dead_ = true;

              if (!again.empty())
                error_ += "; a new decoder failed too: " + again;
            }
          }

          done_.notify_all();
        }
      }

      SstvFile file_;
      std::unique_ptr<HwDecoder> hw_; // (the thread's once it runs)
      std::vector<uint8_t> bytes_;    // (the thread's)
      std::mutex mutex_;
      std::condition_variable wake_, done_;
      std::array<Slot, 12> ring_;
      int64_t want_ = 0, next_ = 0;
      int64_t feed_ = -1, depth_ = 1; // The next frame to go in (-1: start at next_), and how many are in the decoder at once
      bool ended_ = false;
      uint64_t serial_ = 0;
      Stats stats_;
      std::string error_;
      bool quit_ = false, dead_ = false, shown_ = false;
      std::thread thread_;
    };

    using MoviePlayer = AheadPlayer;
#endif

    enum class Mode
    {
      undecided,
      hardware,
      cri
    };

    struct Movie
    {
      std::string name;
      Mode mode = Mode::undecided;
      MpegIndex mpeg;
      std::unique_ptr<MoviePlayer> player;
#if defined(__ANDROID__)
      Planar last; // The picture that stays once the player ended for the next movie
      uint32_t last_shown = 0;
#endif
      Stats stats;
      uint32_t errors_logged = 0, failed_in_row = 0, waited = 0; // waited: pictures seen before the first picture
    };

    std::mutex g_mutex;
    std::unordered_map<uint32_t, Movie> g_movies;     // By CRI MPV decoder handle
    std::string g_next;                               // Next movie from the script
    std::string g_last;                               // Last assigned movie, for restarts without a script
    int64_t g_next_timecode = 0, g_last_timecode = 0; // First GOP timecodes from .sstv (0 if absent)
    std::chrono::steady_clock::time_point g_last_report;

    // resource/movie/SST.sfd -> <game>/resource/movie/SST.sstv
    std::filesystem::path SstvPath(std::string name)
    {
      std::replace(name.begin(), name.end(), '\\', '/');

      if (const size_t colon = name.find(':'); colon != std::string::npos)
        name = name.substr(colon + 1);

      if (const size_t dot = name.rfind('.'); dot != std::string::npos && name.find('/', dot) == std::string::npos)
        name = name.substr(0, dot);

      return FindIgnoringCase(sst::paths::GameDataRoot(), name + ".sstv");
    }

    std::string Short(const std::string &name)
    {
      const size_t slash = name.find_last_of("/\\");
      return slash == std::string::npos ? name : name.substr(slash + 1);
    }

#if defined(__ANDROID__)
    // Setting a decoder up takes 0.1-0.2 s, more than the movie needs to get to its first picture: started on another thread as soon as the script asks for the movie
    struct Prepared
    {
      std::filesystem::path path;
      std::future<std::unique_ptr<MoviePlayer>> player;
    };

    Prepared g_prepared;

    // Ending a decoder waits for it, up to 0.1 s: not on the game's thread
    void DropLater(std::unique_ptr<MoviePlayer> player)
    {
      if (player)
        std::thread([p = std::move(player)]() mutable
                    { p.reset(); })
            .detach();
    }

    void DropLater(Prepared &prepared)
    {
      if (prepared.player.valid())
        std::thread([f = std::move(prepared.player)]() mutable
                    { f.get().reset(); })
            .detach();

      prepared = {};
    }

    void Prepare(const std::filesystem::path &path)
    {
      if (g_prepared.player.valid() && g_prepared.path == path)
        return;

      DropLater(g_prepared);
      std::promise<std::unique_ptr<MoviePlayer>> promise;
      g_prepared = {path, promise.get_future()};
      std::thread([path, promise = std::move(promise)]() mutable
                  {
        auto player = std::make_unique<MoviePlayer>();
        std::string error;
        Stats stats;

        // Nothing to report: Decide tries again itself
        if (!player->Open(path, error) || !player->Get(0, stats, error))
          player.reset();

        promise.set_value(std::move(player)); })
          .detach();
    }
#endif

    // Choose native decoding at the first picture
    void Decide(Movie &m)
    {
      if (m.mode != Mode::undecided)
        return;

      m.mode = Mode::cri;

      if (!sst::cvars::movie_native.Get() || m.name.empty())
        return;

      const std::filesystem::path path = SstvPath(m.name);

      if (path.empty())
      {
        REXLOG_INFO("[sst-movie] '{}': no converted copy ({}.sstv under {}) - CRI decodes it on the CPU (tools/movie_convert.py makes one)", Short(m.name), Short(m.name).substr(0, Short(m.name).rfind('.')), sst::paths::GameDataRoot().string());
        return;
      }

      std::unique_ptr<MoviePlayer> player;
      std::string error;

#if defined(__ANDROID__)
      if (g_prepared.player.valid() && g_prepared.path == path)
      {
        const auto t0 = std::chrono::steady_clock::now();
        player = g_prepared.player.get();
        g_prepared = {};
        REXLOG_INFO("[sst-movie] '{}': decoder set up ahead{}, waited {:.0f} ms for it", Short(m.name), player ? "" : " failed", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
      }
#endif

      const bool ready = player != nullptr;

      if (!ready)
        player = std::make_unique<MoviePlayer>();

      if (!ready && !player->Open(path, error))
      {
        REXLOG_WARN("[sst-movie] '{}': {} not used: {} - CRI decodes it", Short(m.name), path.filename().string(), error);
        return;
      }

      const SstvFile &f = player->File();

      if (int(f.width) != m.mpeg.width || int(f.height) != m.mpeg.height || m.mpeg.picture_structure != 3)
      {
        REXLOG_WARN("[sst-movie] '{}': {} not used: it is {}x{}, the movie {}x{}{} - CRI decodes it", Short(m.name), path.filename().string(), f.width, f.height, m.mpeg.width, m.mpeg.height, m.mpeg.picture_structure != 3 ? " in field pictures" : "");
        return;
      }

      // Verify the first frame decodes before replacing CRI
      Stats probe;

      if (!player->Get(0, probe, error))
      {
        REXLOG_WARN("[sst-movie] '{}': {} not used: the first frame didn't decode ({}) - CRI decodes it", Short(m.name), path.filename().string(), error);
        return;
      }

      REXLOG_INFO("[sst-movie] '{}': decoded by the video hardware from {} ({}x{}, {} frames{})", Short(m.name), path.filename().string(), f.width, f.height, f.frames, f.frames == f.mpeg_pictures ? "" : std::format("; the converter counted {} MPEG pictures: frames may be off", f.mpeg_pictures));
      m.player = std::move(player);
      m.mode = Mode::hardware;
    }

    // Count slice bytes until the next non-slice start code
    uint32_t SliceBytes(const uint8_t *p, uint32_t n)
    {
      for (uint32_t i = 0; i + 3 < n; ++i)
      {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] == 0 || p[i + 3] > 0xAF))
          return i;
      }

      return n;
    }

    void Report(Movie &m)
    {
      const auto now = std::chrono::steady_clock::now();

      if (now - g_last_report < std::chrono::seconds(10))
        return;

      g_last_report = now;
      Stats &s = m.stats;

      if (!s.frames)
        return;

      REXLOG_INFO("[sst-movie] video hardware, last period: {} frames of '{}' ({} decoded, {:.2f} ms each; copies {:.2f} ms each), {} jumps back to a key frame, {} past the end (played again from the start), {} failed, {} new decoders; GOPs {} (time codes agreed {}, disagreed {}, loops {})",
                  s.frames, Short(m.name), s.decoded, s.decoded ? s.decode_ms / s.decoded : 0.0, s.copy_ms / s.frames, s.seeks, s.wraps, s.failures, s.restarts, m.mpeg.gops, m.mpeg.timecode_agreed, m.mpeg.timecode_disagreed, m.mpeg.loops);

      s = Stats{};
    }

    // Copy the decoded picture into CRI's frame buffer
    void WriteFrame(uint8_t *base, Movie &m, uint32_t frame)
    {
      const uint32_t y_at = Load32(base, frame + 0x30);
      const int w16 = (m.mpeg.width + 15) & ~15, h16 = (m.mpeg.height + 15) & ~15;
      const uint32_t y_pitch = uint32_t((w16 + 127) & ~127), c_pitch = uint32_t((w16 / 2 + 127) & ~127);
      const uint32_t u_at = y_at + y_pitch * uint32_t(h16), v_at = u_at + c_pitch * uint32_t(h16 / 2);

      if (!Plausible(y_at, y_pitch * h16 + 2 * c_pitch * (h16 / 2)))
      {
        if (m.errors_logged++ < 4)
          REXLOG_WARN("[sst-movie] '{}': frame buffer {:08X} (frame {:08X}) out of range: picture left as it was", Short(m.name), y_at, frame);

        return;
      }

      // Check CRI's stored pitches against the expected layout
      if (const uint16_t py = Load16(base, frame + 0x1E), pc = Load16(base, frame + 0x1C); (py && py != y_pitch) || (pc && pc != c_pitch))
      {
        if (m.errors_logged++ < 4)
          REXLOG_WARN("[sst-movie] '{}': CRI's frame pitches {} / {}, expected {} / {}", Short(m.name), py, pc, y_pitch, c_pitch);
      }

      std::string error;
#if defined(__ANDROID__)
      const Planar *pic = m.player ? m.player->Get(m.mpeg.index, m.stats, error) : !m.last.y.empty() && ++m.last_shown <= 90 ? &m.last
                                                                                                                             : nullptr;

      if (!pic && !m.player)
        error = "its decoder ended for the next movie";
#else
      const Planar *pic = m.player->Get(m.mpeg.index, m.stats, error);
#endif
      const auto t1 = std::chrono::steady_clock::now();

      if (!pic)
      {
        m.stats.failures++;

        if (m.errors_logged++ < 8)
          REXLOG_WARN("[sst-movie] '{}': frame {} not available ({}): picture left as it was", Short(m.name), m.mpeg.index, error);

#if defined(__ANDROID__)
        // The decoder is gone for good: CRI goes on (its picture is whole again at its next I picture)
        if (++m.failed_in_row == 10)
        {
          REXLOG_WARN("[sst-movie] '{}': 10 frames in a row not available - CRI decodes the rest", Short(m.name));
          m.mode = Mode::cri;
        }
#endif

        return;
      }

      m.failed_in_row = 0;

      const int rows = std::min(pic->height, h16), cols = std::min<int>(pic->width, int(y_pitch));

      for (int r = 0; r < rows; ++r)
        std::memcpy(GuestPtr(base, y_at + uint32_t(r) * y_pitch), &pic->y[size_t(r) * pic->width], size_t(cols));

      const int cw = pic->width / 2, crows = std::min(pic->height / 2, h16 / 2), ccols = std::min<int>(cw, int(c_pitch));

      for (int r = 0; r < crows; ++r)
      {
        std::memcpy(GuestPtr(base, u_at + uint32_t(r) * c_pitch), &pic->u[size_t(r) * cw], size_t(ccols));
        std::memcpy(GuestPtr(base, v_at + uint32_t(r) * c_pitch), &pic->v[size_t(r) * cw], size_t(ccols));
      }

      m.stats.frames++;
      m.stats.copy_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    }
  }

  void OnPlay(const std::string &name)
  {
    std::lock_guard lock(g_mutex);

    // Queue the movie and its first GOP timecode for DecodePicAtr
    g_next = name;
    g_next_timecode = 0;

    if (sst::cvars::movie_native.Get())
    {
      if (const std::filesystem::path path = SstvPath(name); !path.empty())
      {
        SstvFile f;
        std::string error;

        if (f.Open(path, error) && f.first_timecode > 0)
          g_next_timecode = f.first_timecode;

#if defined(__ANDROID__)
        // The phone may refuse a second decoder while the first is open: the last movie's ends now (its last picture stays until the new one's first)
        for (auto &[mpv, movie] : g_movies)
        {
          if (!movie.player)
            continue;

          if (const Planar *pic = movie.player->Get(movie.mpeg.index, movie.stats, error))
            movie.last = *pic;

          movie.last_shown = 0;
          DropLater(std::move(movie.player));
        }

        Prepare(path);
#endif
      }
    }
  }
}

using namespace sst::movie::native;
using sst::movie::MpegIndex;

extern "C" void __imp__sub_825493F8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_825470B0(PPCContext &__restrict, uint8_t *);

// MPV_DecodePicAtr(mpv, {ptr, len}, &used): track picture headers
extern "C" REX_FUNC(sub_825493F8)
{
  const uint32_t mpv = ctx.r3.u32, chunk = ctx.r4.u32;

  if (Plausible(chunk))
  {
    const uint32_t ptr = Load32(base, chunk), len = Load32(base, chunk + 4);

    if (Plausible(ptr, std::min<uint32_t>(len, 4096)) && len)
    {
      std::lock_guard lock(g_mutex);
      Movie &m = g_movies[mpv];

      // 4 KB covers sequence, extension, GOP and picture headers plus quantiser matrices
      const uint8_t *p = GuestPtr(base, ptr);
      const uint32_t n = std::min<uint32_t>(len, 4096);

      MpegIndex probe;
      const bool picture = probe.Feed(p, n, ptr);
      const bool start = picture && probe.StartOfMovie(!g_next.empty() ? g_next_timecode : g_last_timecode);

      if (start && (m.mode == Mode::undecided || !g_next.empty()))
      {
        // Assign the queued movie or restart the last movie on this handle
        Movie fresh;
        fresh.name = !g_next.empty() ? g_next : g_last;
        g_last_timecode = !g_next.empty() ? g_next_timecode : g_last_timecode;
        g_next.clear();
        g_last = fresh.name;
        fresh.mpeg = probe;
#if defined(__ANDROID__)
        DropLater(std::move(m.player));
#endif
        m = std::move(fresh);
        Decide(m);
      }
      else if (m.mode == Mode::undecided)
      {
        if (picture && ++m.waited == 300)
        {
          REXLOG_INFO("[sst-movie] MPEG decoder {:08X}: a movie's first picture never came by (an I picture at time code 0 after a sequence "
                      "header) - CRI decodes what it plays",
                      mpv);
          m.mode = Mode::cri;
        }
      }
      else if (m.mode == Mode::hardware)
      {
        // Reset indexing if CRI probed the first GOP before playback
        if (start && m.mpeg.gops <= 1)
          m.mpeg = probe;
        else
          m.mpeg.Feed(p, n, ptr);
      }
    }
  }

  __imp__sub_825493F8(ctx, base);
}

// MPV_DecodeFrm(mpv, {ptr, len}, &used, frame): use .sstv frames when native decoding is active
extern "C" REX_FUNC(sub_825470B0)
{
  const uint32_t mpv = ctx.r3.u32, chunk = ctx.r4.u32, used = ctx.r5.u32, frame = ctx.r6.u32;

  {
    std::lock_guard lock(g_mutex);
    auto it = g_movies.find(mpv);

    if (it != g_movies.end() && it->second.mode == Mode::hardware && Plausible(chunk) && Plausible(used) && Plausible(frame))
    {
      Movie &m = it->second;
      const uint32_t ptr = Load32(base, chunk), len = Load32(base, chunk + 4);

      if (Plausible(ptr, len))
      {
        WriteFrame(base, m, frame);
        Store32(base, used, SliceBytes(GuestPtr(base, ptr), len));
        Report(m);
        ctx.r3.u64 = 0;
        return;
      }
    }
  }

  __imp__sub_825470B0(ctx, base);
}