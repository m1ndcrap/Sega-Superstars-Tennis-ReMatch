// crash report

#include "debug/crash_log.h"
#include "debug/exception_text.h"
#include "gpu/d3d12_setup.h"

#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>
#include "platform/paths.h"
#include <rex/memory.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/thread_state.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <cstring>
#include <format>
#include <cstdio>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <cxxabi.h>
#include <sys/uio.h>
#include <unistd.h>

#if defined(__ANDROID__) && __ANDROID_API__ < 33
// Bionic's backtrace() arrived in API 33: below it, the unwinder's own walk
#include <unwind.h>

namespace
{
  struct UnwindWalk
  {
    void **frames;
    int count, max;
  };

  _Unwind_Reason_Code UnwindFrame(_Unwind_Context *context, void *arg)
  {
    auto *walk = static_cast<UnwindWalk *>(arg);

    if (const uintptr_t pc = _Unwind_GetIP(context); pc && walk->count < walk->max)
      walk->frames[walk->count++] = reinterpret_cast<void *>(pc);

    return walk->count < walk->max ? _URC_NO_REASON : _URC_END_OF_STACK;
  }

  int backtrace(void **frames, int max)
  {
    UnwindWalk walk = {frames, 0, max};
    _Unwind_Backtrace(UnwindFrame, &walk);
    return walk.count;
  }
}
#else
#include <execinfo.h>
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach.h>
#if TARGET_OS_IPHONE
#include <mach/vm_map.h> // (iOS has no mach_vm.h; vm_read_overwrite is the same call on 64-bit)
#include <os/proc.h>     // os_proc_available_memory
#else
#include <mach/mach_vm.h>
#endif
#include <pthread.h>
#include <sys/mman.h>
#include <cstddef>
#include "debug/address_space.h"
#include <fcntl.h>
#include <cerrno>
#include <thread>
#endif

#include <atomic>

#include <rex/platform/exception_handler.h>
#endif

namespace sst::debug
{
#if defined(_WIN32)
  namespace
  {
    struct HostFunc
    {
      uintptr_t host;
      uint32_t guest;
    };

    std::vector<HostFunc> g_funcs; // sorted by host address (built at install: the handler must not allocate much)
    LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;

    std::string Describe(uintptr_t addr)
    {
      HMODULE module = nullptr;
      char name[MAX_PATH] = "?";

      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(addr), &module) && module)
      {
        GetModuleFileNameA(module, name, MAX_PATH);
        const char *slash = std::max(std::strrchr(name, '\\'), std::strrchr(name, '/'));
        std::string out = std::format("{}+0x{:X}", slash ? slash + 1 : name, addr - reinterpret_cast<uintptr_t>(module));

        if (module == GetModuleHandleA(nullptr) && !g_funcs.empty())
        {
          auto it = std::upper_bound(g_funcs.begin(), g_funcs.end(), addr, [](uintptr_t a, const HostFunc &f)
                                     { return a < f.host; });

          if (it != g_funcs.begin())
          {
            --it;
            out += std::format(" (in or after sub_{:08X}, +0x{:X})", it->guest, addr - it->host);
          }
        }

        return out;
      }

      return std::format("0x{:X}", addr);
    }

    // Reads a big-endian guest word; false when the page is not readable
    bool ReadGuest(uint8_t *base, uint32_t addr, uint32_t &out)
    {
      if (!base || addr < 0x1000)
        return false;

      const uint8_t *p = base + addr + rex::memory::detail::PhysicalHostOffset(addr); // as the recompiled code addresses it
      MEMORY_BASIC_INFORMATION mbi{};

      if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;

      out = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
      return true;
    }

    // The crashing thread's guest registers (its PPCContext) and the top of its guest stack
    std::string DescribeGuest()
    {
      auto *ts = rex::kernel::ThreadState::Get();

      if (!ts || !ts->GetContext())
        return "[sst-crash] no guest thread state\n";

      const PPCContext &c = *ts->GetContext();
      const PPCRegister *r[32] = {&c.r0, &c.r1, &c.r2, &c.r3, &c.r4, &c.r5, &c.r6, &c.r7, &c.r8, &c.r9, &c.r10, &c.r11, &c.r12, &c.r13, &c.r14, &c.r15,
                                  &c.r16, &c.r17, &c.r18, &c.r19, &c.r20, &c.r21, &c.r22, &c.r23, &c.r24, &c.r25, &c.r26, &c.r27, &c.r28, &c.r29, &c.r30, &c.r31};
      std::string out = std::format("[sst-crash] guest thread {:X}: lr {:08X} ctr {:08X}\n", ts->GetThreadID(), uint32_t(c.lr), c.ctr.u32);

      for (int i = 0; i < 32; i += 4)
        out += std::format("[sst-crash]   r{:<2} {:08X}  r{:<2} {:08X}  r{:<2} {:08X}  r{:<2} {:08X}\n", i, r[i]->u32, i + 1, r[i + 1]->u32, i + 2, r[i + 2]->u32, i + 3, r[i + 3]->u32);

      uint8_t *base = ts->GetAddressSpace() ? ts->GetAddressSpace()->GetVirtualMembase() : nullptr;
      const uint32_t sp = c.r1.u32;

      for (int row = 0; row < 24; ++row)
      {
        std::string line = std::format("[sst-crash]   sp+{:03X}:", row * 16);

        for (int col = 0; col < 4; ++col)
        {
          uint32_t v = 0;
          line += ReadGuest(base, sp + row * 16 + col * 4, v) ? std::format(" {:08X}", v) : " ????????";
        }

        out += line + "\n";
      }

      // Words at the register values that look like guest heap pointers (the object being updated, its vtable)
      for (int i = 3; i < 32; ++i)
      {
        const uint32_t a = r[i]->u32;
        uint32_t v0, v1, v2, v3;

        if (a >= 0x40000000 && !(a >= 0x82000000 && a < 0x83000000) && ReadGuest(base, a, v0) && ReadGuest(base, a + 4, v1) && ReadGuest(base, a + 8, v2) && ReadGuest(base, a + 12, v3))
          out += std::format("[sst-crash]   [r{}={:08X}] {:08X} {:08X} {:08X} {:08X}\n", i, a, v0, v1, v2, v3);
      }

      return out;
    }

    // Host call stack from a context (unwind tables; leaf functions via [rsp])
    std::string Stack(CONTEXT ctx)
    {
      std::string out;
#if defined(_M_X64) || defined(__x86_64__)
      for (int frame = 0; frame < 32 && ctx.Rip; ++frame)
      {
        out += std::format("[sst-crash]   #{:02} {}\n", frame, Describe(uintptr_t(ctx.Rip)));
        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);

        if (!fn)
        {
          ctx.Rip = *reinterpret_cast<DWORD64 *>(ctx.Rsp);
          ctx.Rsp += 8;
          continue;
        }

        void *handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx, &handler_data, &establisher, nullptr);
      }
#endif
      return out;
    }

    volatile LONG g_reported = 0;

    void WriteReport(const std::string &report)
    {
      REXLOG_ERROR("{}", report);

      if (FILE *f = std::fopen((sst::paths::DataDir() / "sst_crash.txt").string().c_str(), "w"))
      {
        std::fputs(report.c_str(), f);
        std::fclose(f);
      }
    }

    // abort() / std::terminate / invalid CRT parameters end the process with a fast fail (0xC0000409), skipping the exception filter: report this thread's stack first
    void ReportHere(const char *why)
    {
      if (InterlockedExchange(&g_reported, 1) != 0)
        return;

      sst::gpu::DumpDeviceRemoved(); // a lost graphics device ends the process through abort(): log why first

      CONTEXT ctx{};
      RtlCaptureContext(&ctx);
      std::string report = std::format("[sst-crash] {} on host thread {}\n", why, GetCurrentThreadId());
      report += Stack(ctx);
      report += DescribeGuest();
      WriteReport(report);
    }

    void OnTerminate()
    {
      std::string why = "std::terminate";

      if (std::exception_ptr e = std::current_exception())
      {
        try
        {
          std::rethrow_exception(e);
        }
        catch (const std::exception &x)
        {
          why = std::format("std::terminate: uncaught exception: {}", x.what());
        }
        catch (...)
        {
          why = "std::terminate: uncaught non-standard exception: " + sst::debug::CurrentExceptionText();
        }
      }

      ReportHere(why.c_str());
      std::abort();
    }

    void OnAbortSignal(int)
    {
      ReportHere("abort()");
    }

    void OnInvalidParameter(const wchar_t *, const wchar_t *, const wchar_t *, unsigned int, uintptr_t)
    {
      ReportHere("CRT invalid parameter");
      std::abort();
    }

    LONG WINAPI Filter(EXCEPTION_POINTERS *info)
    {
      if (info && info->ExceptionRecord && info->ContextRecord && InterlockedExchange(&g_reported, 1) == 0)
      {
        const EXCEPTION_RECORD &rec = *info->ExceptionRecord;
        std::string report = std::format("[sst-crash] exception 0x{:08X} at {}", uint32_t(rec.ExceptionCode), Describe(reinterpret_cast<uintptr_t>(rec.ExceptionAddress)));

        if (rec.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec.NumberParameters >= 2)
          report += std::format(" ({} 0x{:X})", rec.ExceptionInformation[0] == 1 ? "write" : rec.ExceptionInformation[0] == 8 ? "execute"
                                                                                                                              : "read",
                                rec.ExceptionInformation[1]);

        report += std::format(" on host thread {}\n", GetCurrentThreadId());
        report += Stack(*info->ContextRecord);
        report += DescribeGuest();
        WriteReport(report);
      }

      return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
    }
  }

  void InstallCrashLog()
  {
    if (g_funcs.empty())
    {
      for (const PPCFuncMapping *m = kPPCFuncMappings; m->address && m->host; ++m)
        g_funcs.push_back({reinterpret_cast<uintptr_t>(m->host), uint32_t(m->address)});

      std::sort(g_funcs.begin(), g_funcs.end(), [](const HostFunc &a, const HostFunc &b)
                { return a.host < b.host; });
    }

    // A windowed app's stderr goes nowhere: redirect it to a file so assert() messages are kept
    {
      const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);

      if (!err || err == INVALID_HANDLE_VALUE)
      {
        FILE *f = nullptr;
        _wfreopen_s(&f, (sst::paths::DataDir() / "sst_stderr.txt").wstring().c_str(), L"w", stderr);

        if (f)
          setvbuf(stderr, nullptr, _IONBF, 0);
      }
    }

    g_previous = SetUnhandledExceptionFilter(Filter);
    std::set_terminate(OnTerminate);
    std::signal(SIGABRT, OnAbortSignal);
    _set_invalid_parameter_handler(OnInvalidParameter);
    _set_abort_behavior(0, _WRITE_ABORT_MSG); // no message box
    REXLOG_INFO("[sst-crash] crash report installed ({} recompiled functions)", g_funcs.size());
  }
#else
  // POSIX: the SDK owns SIGSEGV / SIGILL, so the report is an extra ExceptionHandler after the runtime's; it writes the report, restores the default action and declines
  namespace
  {
    struct HostFunc
    {
      uintptr_t host;
      uint32_t guest;
    };

    std::vector<HostFunc> g_funcs; // sorted by host address (built at install)
    uintptr_t g_exe_base = 0;
    std::atomic<bool> g_reported{false};

    std::string Describe(uintptr_t addr)
    {
      Dl_info info{};

      if (!dladdr(reinterpret_cast<void *>(addr), &info) || !info.dli_fbase)
        return std::format("0x{:X}", addr);

      const char *name = info.dli_fname ? info.dli_fname : "?";
      const char *slash = std::strrchr(name, '/');
      std::string out = std::format("{}+0x{:X}", slash ? slash + 1 : name, addr - reinterpret_cast<uintptr_t>(info.dli_fbase));

      if (info.dli_sname)
        out += std::format(" ({})", info.dli_sname);

      if (reinterpret_cast<uintptr_t>(info.dli_fbase) == g_exe_base && !g_funcs.empty())
      {
        auto it = std::upper_bound(g_funcs.begin(), g_funcs.end(), addr, [](uintptr_t a, const HostFunc &f)
                                   { return a < f.host; });

        // Only inside the recompiled range: the next function bounds it; past the last one is host code
        if (it != g_funcs.begin() && addr - std::prev(it)->host < (it != g_funcs.end() ? 0x40000u : 0x4000u))
        {
          --it;
          out += std::format(" (in or after sub_{:08X}, +0x{:X})", it->guest, addr - it->host);
        }
      }

      return out;
    }

    // This host thread's id (as in the debugger)
    uint64_t HostThreadId()
    {
#if defined(__APPLE__)
      uint64_t id = 0;
      pthread_threadid_np(nullptr, &id);
      return id;
#else
      return uint64_t(gettid());
#endif
    }

    // Copies 4 bytes of this process's memory; false when the page isn't readable
    bool ReadOwnMemory(const void *from, uint8_t (&to)[4])
    {
#if defined(__APPLE__) && TARGET_OS_IPHONE
      vm_size_t got = 0;
      return vm_read_overwrite(mach_task_self(), vm_address_t(uintptr_t(from)), 4, vm_address_t(uintptr_t(to)), &got) == KERN_SUCCESS && got == 4;
#elif defined(__APPLE__)
      mach_vm_size_t got = 0;
      return mach_vm_read_overwrite(mach_task_self(), mach_vm_address_t(uintptr_t(from)), 4, mach_vm_address_t(uintptr_t(to)), &got) == KERN_SUCCESS && got == 4;
#else
      const iovec local = {to, 4};
      const iovec remote = {const_cast<void *>(from), 4};
      return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == 4;
#endif
    }

    // Reads a big-endian guest word; false when the page is not readable
    bool ReadGuest(uint8_t *base, uint32_t addr, uint32_t &out)
    {
      if (!base || addr < 0x1000)
        return false;

      uint8_t b[4];

      if (!ReadOwnMemory(base + addr + rex::memory::detail::PhysicalHostOffset(addr), b))
        return false;

      out = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
      return true;
    }

    // The guest registers of the crashing thread and the top of its guest stack (as on Windows)
    std::string DescribeGuest()
    {
      auto *ts = rex::kernel::ThreadState::Get();

      if (!ts || !ts->GetContext())
        return "[sst-crash] no guest thread state\n";

      const PPCContext &c = *ts->GetContext();
      const PPCRegister *r[32] = {&c.r0, &c.r1, &c.r2, &c.r3, &c.r4, &c.r5, &c.r6, &c.r7, &c.r8, &c.r9, &c.r10, &c.r11, &c.r12, &c.r13, &c.r14, &c.r15, &c.r16, &c.r17, &c.r18, &c.r19, &c.r20, &c.r21, &c.r22, &c.r23, &c.r24, &c.r25, &c.r26, &c.r27, &c.r28, &c.r29, &c.r30, &c.r31};
      std::string out = std::format("[sst-crash] guest thread {:X}: lr {:08X} ctr {:08X}\n", ts->GetThreadID(), uint32_t(c.lr), c.ctr.u32);

      for (int i = 0; i < 32; i += 4)
        out += std::format("[sst-crash]   r{:<2} {:08X}  r{:<2} {:08X}  r{:<2} {:08X}  r{:<2} {:08X}\n", i, r[i]->u32, i + 1, r[i + 1]->u32, i + 2, r[i + 2]->u32, i + 3, r[i + 3]->u32);

      uint8_t *base = ts->GetAddressSpace() ? ts->GetAddressSpace()->GetVirtualMembase() : nullptr;
      const uint32_t sp = c.r1.u32;

      for (int row = 0; row < 24; ++row)
      {
        std::string line = std::format("[sst-crash]   sp+{:03X}:", row * 16);

        for (int col = 0; col < 4; ++col)
        {
          uint32_t v = 0;
          line += ReadGuest(base, sp + row * 16 + col * 4, v) ? std::format(" {:08X}", v) : " ????????";
        }

        out += line + "\n";
      }

      for (int i = 3; i < 32; ++i)
      {
        const uint32_t a = r[i]->u32;
        uint32_t v0, v1, v2, v3;

        if (a >= 0x40000000 && !(a >= 0x82000000 && a < 0x83000000) && ReadGuest(base, a, v0) && ReadGuest(base, a + 4, v1) && ReadGuest(base, a + 8, v2) && ReadGuest(base, a + 12, v3))
          out += std::format("[sst-crash]   [r{}={:08X}] {:08X} {:08X} {:08X} {:08X}\n", i, a, v0, v1, v2, v3);
      }

      return out;
    }

    // Host call stack of this thread (from the signal handler the unwinder steps through the signal frame)
    std::string Stack(uintptr_t pc)
    {
      std::string out = pc ? std::format("[sst-crash]   at {}\n", Describe(pc)) : std::string();
      void *frames[64];
      const int n = backtrace(frames, 64);
      int first = 0;

      // Skip the report's own frames and the signal trampoline: start at the faulting frame
      for (int i = 0; pc && i < n; ++i)
      {
        if (reinterpret_cast<uintptr_t>(frames[i]) == pc)
        {
          first = i + 1;
          break;
        }
      }

      for (int i = first; i < n; ++i)
        out += std::format("[sst-crash]   #{:02} {}\n", i, Describe(reinterpret_cast<uintptr_t>(frames[i])));

      return out;
    }

#if defined(__APPLE__)
    // stderr through a pipe: a thread copies it to the old stderr and the log, keeping the last 4 KB for crash reports (Metal's assertion messages land there)
    int g_err_read = -1, g_err_old = -1;
    char g_err_tail[4096];
    std::atomic<size_t> g_err_len{0};

    void KeepStderr(const char *data, size_t n)
    {
      size_t len = g_err_len.load(std::memory_order_relaxed);

      if (n >= sizeof(g_err_tail))
      {
        data += n - sizeof(g_err_tail);
        n = sizeof(g_err_tail);
      }

      if (len + n > sizeof(g_err_tail))
      {
        const size_t drop = len + n - sizeof(g_err_tail);
        std::memmove(g_err_tail, g_err_tail + drop, len - drop);
        len -= drop;
      }

      std::memcpy(g_err_tail + len, data, n);
      g_err_len.store(len + n, std::memory_order_release);
    }

    void StderrThread()
    {
      char buf[1024];
      std::string line;

      for (;;)
      {
        const ssize_t n = read(g_err_read, buf, sizeof(buf));

        if (n < 0 && errno == EAGAIN)
        {
          usleep(20000);
          continue;
        }

        if (n <= 0)
          return;

        if (g_err_old >= 0)
          (void)!write(g_err_old, buf, size_t(n));

        KeepStderr(buf, size_t(n));

        for (ssize_t i = 0; i < n; ++i)
        {
          if (buf[i] == '\n')
          {
            if (!line.empty() && line.find("[sst-stderr]") == std::string::npos)
              REXLOG_WARN("[sst-stderr] {}", line);

            line.clear();
          }
          else if (line.size() < 2000)
          {
            line += buf[i];
          }
        }
      }
    }

    void CaptureStderr()
    {
      int fds[2];

      if (pipe(fds) != 0)
        return;

      g_err_old = dup(STDERR_FILENO);
      fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

      if (dup2(fds[1], STDERR_FILENO) < 0)
      {
        close(fds[0]);
        close(fds[1]);
        return;
      }

      close(fds[1]);
      g_err_read = fds[0];
      setvbuf(stderr, nullptr, _IONBF, 0);
      std::thread(StderrThread).detach();
    }

    // A crash report: the pipe's unread text first, then the last 4 KB
    std::string StderrTail()
    {
      if (g_err_read < 0)
        return {};

      char buf[1024];
      ssize_t n;

      while ((n = read(g_err_read, buf, sizeof(buf))) > 0)
        KeepStderr(buf, size_t(n));

      const size_t len = std::min(g_err_len.load(std::memory_order_acquire), sizeof(g_err_tail));

      if (!len)
        return {};

      std::string out = "[sst-crash] stderr (last 4 KB):\n";
      std::string text(g_err_tail, len);
      size_t start = 0;

      while (start < text.size())
      {
        size_t end = text.find('\n', start);
        end = end == std::string::npos ? text.size() : end;

        if (end > start)
          out += "[sst-crash]   " + text.substr(start, end - start) + "\n";

        start = end + 1;
      }

      return out;
    }
#endif

    void WriteReport(const std::string &report_in)
    {
      std::string report = report_in;
#if defined(__APPLE__)
      report += StderrTail();
#endif
#if defined(__APPLE__) && TARGET_OS_IPHONE
      report += std::format("[sst-crash] {} MB left before iOS's memory limit\n", os_proc_available_memory() >> 20);
#endif
#if defined(__APPLE__)
      {
        task_vm_info_data_t vi = {};
        mach_msg_type_number_t n = TASK_VM_INFO_COUNT;

        if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &n) == KERN_SUCCESS)
          report += std::format("[sst-crash] footprint {} MB (peak {} MB); address space {} MB in {} regions, {:#x} to {:#x}\n", vi.phys_footprint >> 20,
                                n * sizeof(natural_t) >= offsetof(task_vm_info_data_t, ledger_phys_footprint_peak) + sizeof(vi.ledger_phys_footprint_peak) ? uint64_t(vi.ledger_phys_footprint_peak) >> 20 : 0ull, vi.virtual_size >> 20, vi.region_count,
                                n * sizeof(natural_t) >= offsetof(task_vm_info_data_t, max_address) + sizeof(vi.max_address) ? uint64_t(vi.min_address) : 0ull, n * sizeof(natural_t) >= offsetof(task_vm_info_data_t, max_address) + sizeof(vi.max_address) ? uint64_t(vi.max_address) : 0ull);

        report += "[sst-crash] " + sst::debug::AddressSpaceSummary() + "\n";
      }
#endif
      REXLOG_ERROR("{}", report);

      // The run's first report starts the file; later ones are appended
      static std::atomic<bool> written{false};
      const char *mode = written.exchange(true) ? "a" : "w";

      if (FILE *f = std::fopen((sst::paths::DataDir() / "sst_crash.txt").string().c_str(), mode))
      {
        std::fputs(report.c_str(), f);
        std::fclose(f);
      }

      rex::log::Flush();
    }

    // 16 MB of address space held back and released when a crash is reported (writing a report allocates)
    void *g_crash_reserve = nullptr;

    void ReleaseCrashReserve()
    {
#if defined(__APPLE__)
      if (void *r = g_crash_reserve)
      {
        g_crash_reserve = nullptr;
        munmap(r, 16u << 20);
      }
#endif
    }

    void ReportHere(const char *why)
    {
      if (g_reported.exchange(true))
        return;

      ReleaseCrashReserve();
      std::string report = std::format("[sst-crash] {} on host thread {}\n", why, HostThreadId());
      report += Stack(0);
      report += DescribeGuest();
      WriteReport(report);
    }

    void OnTerminate()
    {
      std::string why = "std::terminate";

      if (std::exception_ptr e = std::current_exception())
      {
        try
        {
          std::rethrow_exception(e);
        }
        catch (const std::exception &x)
        {
          why = std::format("std::terminate: uncaught exception: {}", x.what());
        }
        catch (...)
        {
          why = "std::terminate: uncaught non-standard exception: " + sst::debug::CurrentExceptionText();
        }
      }

      ReportHere(why.c_str());
      std::abort();
    }

    void OnAbortSignal(int)
    {
      ReportHere("abort()");
    }

    bool OnException(rex::platform::Exception *ex, void *)
    {
      if (!g_reported.exchange(true))
      {
        ReleaseCrashReserve();
        std::string report;

        if (ex->GetCode() == rex::platform::Exception::Code::kAccessViolation)
          report = std::format("[sst-crash] access violation ({} 0x{:X})", ex->GetAccessViolationOperation() == rex::platform::Exception::AccessViolationOperation::kWrite ? "write" : "read", ex->GetFaultAddress());
        else
          report = "[sst-crash] illegal instruction";

        report += std::format(" at {} on host thread {}\n", Describe(uintptr_t(ex->GetPC())), HostThreadId());
        report += Stack(uintptr_t(ex->GetPC()));
        report += DescribeGuest();
        WriteReport(report);
      }

      // Nothing handles it: the default action ends the process when the instruction faults again
      struct sigaction dfl = {};
      dfl.sa_handler = SIG_DFL;
      sigaction(SIGSEGV, &dfl, nullptr);
      sigaction(SIGILL, &dfl, nullptr);
      sigaction(SIGBUS, &dfl, nullptr);

      // Queued until the handler returns, so the process ends even if the instruction wouldn't fault again (a signal sent with kill)
      raise(ex->GetCode() == rex::platform::Exception::Code::kAccessViolation ? SIGSEGV : SIGILL);
      return false;
    }
  }

  void InstallCrashLog()
  {
    if (g_funcs.empty())
    {
      for (const PPCFuncMapping *m = kPPCFuncMappings; m->address && m->host; ++m)
        g_funcs.push_back({reinterpret_cast<uintptr_t>(m->host), uint32_t(m->address)});

      std::sort(g_funcs.begin(), g_funcs.end(), [](const HostFunc &a, const HostFunc &b)
                { return a.host < b.host; });
    }

    Dl_info self{};

    if (dladdr(reinterpret_cast<void *>(&InstallCrashLog), &self))
      g_exe_base = reinterpret_cast<uintptr_t>(self.dli_fbase);

    void *warm[1];
    backtrace(warm, 1); // loads the unwinder now, not inside the signal handler

    rex::platform::ExceptionHandler::Install(OnException, nullptr);
    std::set_terminate(OnTerminate);
    std::signal(SIGABRT, OnAbortSignal);
#if defined(__APPLE__)
    CaptureStderr();

    if (void *r = mmap(nullptr, 16u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0); r != MAP_FAILED)
      g_crash_reserve = r;
#endif
    REXLOG_INFO("[sst-crash] crash report installed ({} recompiled functions)", g_funcs.size());
  }

  // For the CPU sampler: the recompiled function an address is in ("sub_XXXXXXXX"), or its symbol / library; "" when unknown
  std::string FunctionName(uintptr_t addr)
  {
    Dl_info info{};

    if (!dladdr(reinterpret_cast<void *>(addr), &info) || !info.dli_fbase)
      return {};

    if (reinterpret_cast<uintptr_t>(info.dli_fbase) == g_exe_base && !g_funcs.empty())
    {
      auto it = std::upper_bound(g_funcs.begin(), g_funcs.end(), addr, [](uintptr_t a, const HostFunc &f)
                                 { return a < f.host; });

      // Unless the symbol table has a closer function: our hooks are REX_FUNCs, so code after a hook would otherwise be charged to it
      if (it != g_funcs.begin() && addr - std::prev(it)->host < (it != g_funcs.end() ? 0x40000u : 0x4000u) &&
          !(info.dli_sname && reinterpret_cast<uintptr_t>(info.dli_saddr) > std::prev(it)->host))
        return std::format("sub_{:08X}", std::prev(it)->guest);
    }

    if (info.dli_sname)
    {
      int status = 0;
      char *d = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status);
      std::string name = status == 0 && d ? d : info.dli_sname;
      std::free(d);

      for (size_t at; (at = name.find("(anonymous namespace)::")) != std::string::npos;)
        name.erase(at, 23);

      // The generated body of a hooked function: "__imp__sub_X" - shown as the hook's "sub_X (generated)"
      if (name.rfind("__imp__sub_", 0) == 0)
        name = name.substr(7) + " (generated)";

      // The function name without its parameter list
      if (const size_t paren = name.find('('); paren != std::string::npos && paren > 0)
        name.resize(paren);

      return name.size() > 60 ? name.substr(0, 60) : name;
    }

    const char *file = info.dli_fname ? info.dli_fname : "?";
    const char *slash = std::strrchr(file, '/');
    return std::format("{}+0x{:X}", slash ? slash + 1 : file, addr - reinterpret_cast<uintptr_t>(info.dli_fbase));
  }
#endif
}