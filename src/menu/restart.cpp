// Restart the game from the VIDEO page

#include "menu/restart.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cwchar>
#include <string>
#else
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#include <crt_externs.h>
#include <mach-o/dyld.h>
#endif
#elif defined(__ANDROID__)
#include "platform/android_app.h"
#endif

extern char **environ;
#endif

namespace sst::menu
{
#ifdef _WIN32
  namespace
  {
    constexpr const wchar_t *kParentVar = L"SST_RESTART_PARENT";
  }

  bool RestartGame()
  {
    wchar_t exe[MAX_PATH] = {};

    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH))
      return false;

    std::wstring command_line = GetCommandLineW(); // Preserve arguments

    // Pass parent PID so the new process waits for exit
    SetEnvironmentVariableW(kParentVar, std::to_wstring(GetCurrentProcessId()).c_str());
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    const BOOL ok = CreateProcessW(exe, command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi); // Preserve working directory
    SetEnvironmentVariableW(kParentVar, nullptr);

    if (!ok)
      return false;

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
  }

  void WaitForRestartParent()
  {
    wchar_t value[32] = {};

    if (!GetEnvironmentVariableW(kParentVar, value, 32))
      return;

    SetEnvironmentVariableW(kParentVar, nullptr);
    const DWORD pid = DWORD(std::wcstoul(value, nullptr, 10));

    if (!pid)
      return;

    if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid))
    {
      WaitForSingleObject(h, 15000);
      CloseHandle(h);
    }
  }

  void ExitSoon(unsigned ms)
  {
    CreateThread(
        nullptr, 0,
        [](LPVOID param) -> DWORD
        {
          Sleep(DWORD(reinterpret_cast<uintptr_t>(param)));
          TerminateProcess(GetCurrentProcess(), 0);
          return 0;
        },
        reinterpret_cast<LPVOID>(uintptr_t(ms)), 0, nullptr);
  }
#else
  namespace
  {
    constexpr const char *kParentVar = "SST_RESTART_PARENT";

#if !(defined(__APPLE__) && TARGET_OS_IPHONE) && !defined(__ANDROID__)
    // Read arguments (macOS: argv, Linux: /proc/self/cmdline)
    std::vector<std::string> Arguments()
    {
      std::vector<std::string> args;
#if defined(__APPLE__)
      const int argc = *_NSGetArgc();
      char **argv = *_NSGetArgv();

      for (int i = 0; i < argc && argv[i]; ++i)
        args.emplace_back(argv[i]);
#else
      std::ifstream file("/proc/self/cmdline", std::ios::binary);
      std::string arg;

      while (std::getline(file, arg, '\0'))
        args.push_back(arg);
#endif

      return args;
    }

    // Executable path (macOS: dyld, Linux: /proc/self/exe)
    std::string ExecutablePath()
    {
#if defined(__APPLE__)
      uint32_t size = 1024;
      std::string path(size, '\0');

      if (_NSGetExecutablePath(path.data(), &size) != 0) // Resize if needed
      {
        path.assign(size, '\0');

        if (_NSGetExecutablePath(path.data(), &size) != 0)
          return {};
      }

      path.resize(std::strlen(path.c_str()));
      return path;
#else
      return "/proc/self/exe";
#endif
    }
#endif
  }

#if defined(__APPLE__) && TARGET_OS_IPHONE
  // iOS cannot spawn a new process; settings apply on relaunch
  bool RestartGame()
  {
    return false;
  }
#elif defined(__ANDROID__)
  // Android: the activity's helper process opens the game again once this one has ended (ExitSoon)
  bool RestartGame()
  {
    return sst::android::Restart();
  }
#else
  bool RestartGame()
  {
    std::vector<std::string> args = Arguments();

    if (args.empty())
      return false;

    std::vector<char *> argv;

    for (std::string &a : args)
      argv.push_back(a.data());

    argv.push_back(nullptr);

    // Pass parent PID and preserve arguments and working directory
    setenv(kParentVar, std::to_string(getpid()).c_str(), 1);
    pid_t child = 0;
    const std::string exe = ExecutablePath();

    if (exe.empty())
      return false;

    const int rc = posix_spawn(&child, exe.c_str(), nullptr, nullptr, argv.data(), environ);
    unsetenv(kParentVar);
    return rc == 0;
  }
#endif

  void WaitForRestartParent()
  {
    const char *value = std::getenv(kParentVar);

    if (!value)
      return;

    const pid_t pid = pid_t(std::strtol(value, nullptr, 10));
    unsetenv(kParentVar);

    if (pid <= 0)
      return;

    for (int i = 0; i < 300 && (kill(pid, 0) == 0 || errno == EPERM); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  void ExitSoon(unsigned ms)
  {
    std::thread([ms]
                {
      std::this_thread::sleep_for(std::chrono::milliseconds(ms));
      _exit(0); })
        .detach();
  }
#endif

  // iOS closes the app instead of restarting
#if defined(__APPLE__) && TARGET_OS_IPHONE
  bool RestartCloses() { return true; }
#else
  bool RestartCloses() { return false; }
#endif
}