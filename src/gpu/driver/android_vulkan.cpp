// Android: the phone's own Vulkan driver, or Mesa Turnip through adrenotools

#include "gpu/driver/android_vulkan.h"

#include "platform/android_app.h"
#include "platform/cvars.h"
#include "platform/paths.h"
#include <rex/logging/log_category.h>

#include "gpu/xenos/host/vulkan/vulkan_instance.h"

#include <adrenotools/driver.h>

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_messagebox.h>
#include <SDL3/SDL_stdinc.h>

#include <dlfcn.h>
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

SST_CVAR(std::string, android_gpu_driver, "auto", "Android: the Vulkan driver - auto (the phone's own when it can run the renderer, else Turnip), system (the phone's own), turnip (Mesa Turnip through adrenotools: "
                                                  "a driver .zip or .so in the app folder's gpu_driver/, else the one built into the APK)");
SST_CVAR(bool, android_gpu_turbo, false, "Android (Adreno): keep the GPU at its top clock while the game runs (adrenotools; the phone's thermal limits still apply). More heat for steadier frames");

SST_CVAR(std::string, android_tu_debug, "auto", "Android: TU_DEBUG flags for the bundled Turnip driver, e.g. sysmem or gmem (render in memory / in tiles); auto: sysmem on GPUs where it measured faster (Adreno 619), else none; none: the driver decides per pass");

namespace sst::gpu::android
{
  namespace
  {
    namespace fs = std::filesystem;

    constexpr const char *kBundledPackage = "gpu_driver/driver.zip"; // Bundled ZIP driver (APK asset)
    constexpr const char *kBundledDriver = "libvulkan_turnip.so";    // Bundled .so driver (APK native library directory)

    // Vulkan capabilities of the first GPU
    struct Probe
    {
      bool loaded = false;
      bool ok = false;
      std::string device, driver, missing;
      uint32_t api = 0;
    };

    Probe ProbeLibrary(void *lib)
    {
      Probe p;
      auto gipa = lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr")) : nullptr;

      if (!gipa)
        return p;

      auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
      VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
      app.pApplicationName = "sst_rematch driver check";
      app.apiVersion = VK_API_VERSION_1_3;
      VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
      ci.pApplicationInfo = &app;
      VkInstance instance = VK_NULL_HANDLE;

      if (!create || create(&ci, nullptr, &instance) != VK_SUCCESS)
        return p;

      p.loaded = true;
      auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
      auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
      auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(instance, "vkGetPhysicalDeviceProperties"));
      auto props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(instance, "vkGetPhysicalDeviceProperties2"));
      auto features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(instance, "vkGetPhysicalDeviceFeatures2"));
      uint32_t count = 1;
      VkPhysicalDevice gpu = VK_NULL_HANDLE;

      if (enumerate && props && enumerate(instance, &count, &gpu) >= VK_SUCCESS && count && gpu)
      {
        VkPhysicalDeviceProperties pp = {};
        props(gpu, &pp);
        p.device = pp.deviceName;
        p.api = pp.apiVersion;
        p.driver = std::format("driver {:08X}", pp.driverVersion);
        const bool v12 = VK_API_VERSION_MINOR(pp.apiVersion) >= 2, v13 = VK_API_VERSION_MINOR(pp.apiVersion) >= 3;

        if (props2 && v12)
        {
          VkPhysicalDeviceDriverProperties dp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
          VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
          p2.pNext = &dp;
          props2(gpu, &p2);
          p.driver = std::format("{} {}", dp.driverName, dp.driverInfo);
        }

        // Renderer requirements (gfx/vulkan Dev::Initialize)
        VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f12.pNext = v13 ? &f13 : nullptr;
        f2.pNext = v12 ? &f12 : nullptr;

        if (features2)
          features2(gpu, &f2);

        const std::pair<bool, const char *> needs[] = {
            {v13, "Vulkan 1.3"},
            {bool(f13.dynamicRendering), "dynamic rendering"},
            {bool(f2.features.shaderInt64), "64-bit shader integers"},
            {bool(f12.bufferDeviceAddress), "buffer device addresses"},
            {f12.runtimeDescriptorArray && f12.descriptorBindingPartiallyBound && f12.descriptorBindingVariableDescriptorCount && f12.descriptorBindingSampledImageUpdateAfterBind, "bindless descriptors"},
            {bool(f12.timelineSemaphore), "timeline semaphores"},
        };

        for (const auto &[have, what] : needs)
        {
          if (!have)
            p.missing += std::format("{}{}", p.missing.empty() ? "" : ", ", what);
        }

        p.ok = p.missing.empty();
      }
      else
      {
        p.missing = "a GPU";
      }

      if (destroy)
        destroy(instance, nullptr);

      return p;
    }

    std::string Describe(const Probe &p)
    {
      return std::format("{}, Vulkan {}.{}.{}, {}", p.device, VK_API_VERSION_MAJOR(p.api), VK_API_VERSION_MINOR(p.api), VK_API_VERSION_PATCH(p.api), p.driver);
    }

    std::vector<uint8_t> ReadFile(const fs::path &path)
    {
      std::ifstream in(path, std::ios::binary);
      return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    uint32_t Le16(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8; }
    uint32_t Le32(const uint8_t *p) { return Le16(p) | Le16(p + 2) << 16; }

    // Extract a ZIP entry (stored or deflated); empty on failure
    std::vector<uint8_t> ZipEntry(const std::vector<uint8_t> &zip, const std::string &want)
    {
      const size_t n = zip.size();

      if (n < 22)
        return {};

      // Find the end-of-central-directory record within the ZIP comment limit
      size_t eocd = n - 22;

      while (Le32(&zip[eocd]) != 0x06054B50)
      {
        if (eocd == 0 || n - eocd > 65557)
          return {};

        --eocd;
      }

      const uint32_t entries = Le16(&zip[eocd + 10]);
      size_t at = Le32(&zip[eocd + 16]);

      for (uint32_t i = 0; i < entries && at + 46 <= n && Le32(&zip[at]) == 0x02014B50; ++i)
      {
        const uint32_t method = Le16(&zip[at + 10]), packed = Le32(&zip[at + 20]), size = Le32(&zip[at + 24]);
        const uint32_t name_len = Le16(&zip[at + 28]), extra_len = Le16(&zip[at + 30]), comment_len = Le16(&zip[at + 32]);
        const size_t local = Le32(&zip[at + 42]);

        if (at + 46 + name_len > n)
          return {};

        const std::string name(reinterpret_cast<const char *>(&zip[at + 46]), name_len);
        at += 46 + name_len + extra_len + comment_len;

        if (name != want && fs::path(name).filename().string() != want)
          continue;

        if (local + 30 > n || Le32(&zip[local]) != 0x04034B50)
          return {};

        const size_t data = local + 30 + Le16(&zip[local + 26]) + Le16(&zip[local + 28]);

        if (data + packed > n)
          return {};

        std::vector<uint8_t> out(size);

        if (method == 0 && packed == size)
        {
          std::memcpy(out.data(), &zip[data], size);
          return out;
        }

        if (method != 8)
          return {};

        z_stream zs = {};

        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
          return {};

        zs.next_in = const_cast<Bytef *>(&zip[data]);
        zs.avail_in = packed;
        zs.next_out = out.data();
        zs.avail_out = size;
        const int r = inflate(&zs, Z_FINISH);
        inflateEnd(&zs);
        return r == Z_STREAM_END && zs.total_out == size ? out : std::vector<uint8_t>();
      }

      return {};
    }

    // List ZIP entries from the central directory
    std::vector<std::string> ZipNames(const std::vector<uint8_t> &zip)
    {
      std::vector<std::string> names;
      const size_t n = zip.size();

      if (n < 22)
        return names;

      size_t eocd = n - 22;

      while (Le32(&zip[eocd]) != 0x06054B50)
      {
        if (eocd == 0 || n - eocd > 65557)
          return names;

        --eocd;
      }

      const uint32_t entries = Le16(&zip[eocd + 10]);
      size_t at = Le32(&zip[eocd + 16]);

      for (uint32_t i = 0; i < entries && at + 46 <= n && Le32(&zip[at]) == 0x02014B50; ++i)
      {
        const uint32_t name_len = Le16(&zip[at + 28]), extra_len = Le16(&zip[at + 30]), comment_len = Le16(&zip[at + 32]);

        if (at + 46 + name_len > n)
          break;

        names.emplace_back(reinterpret_cast<const char *>(&zip[at + 46]), name_len);
        at += 46 + name_len + extra_len + comment_len;
      }

      return names;
    }

    // Driver library name from meta.json ("libraryName")
    std::string LibraryName(const std::vector<uint8_t> &meta)
    {
      const std::string text(meta.begin(), meta.end());
      size_t at = text.find("\"libraryName\"");

      if (at == std::string::npos || (at = text.find(':', at)) == std::string::npos || (at = text.find('"', at)) == std::string::npos)
        return {};

      const size_t end = text.find('"', at + 1);
      return end == std::string::npos ? std::string() : text.substr(at + 1, end - at - 1);
    }

    // Extract a ZIP's driver and supporting libraries, or a bare .so, into internal storage.
    // Reuse files if the source stamp matches; return the driver path or empty.
    fs::path UnpackDriver(const fs::path &to, const std::string &stamp, const std::string &source, const std::string &file_name, const std::function<std::vector<uint8_t>()> &read)
    {
      std::error_code ec;
      fs::create_directories(to, ec);

      // Reuse the previously unpacked driver if the source matches
      {
        std::ifstream marker(to / "imported.txt");
        std::string line, lib;

        if (std::getline(marker, line) && line == stamp && std::getline(marker, lib) && fs::exists(to / lib, ec))
          return to / lib;
      }

      const std::vector<uint8_t> bytes = read();
      std::vector<std::pair<std::string, std::vector<uint8_t>>> files;
      std::string lib;

      if (fs::path(file_name).extension() == ".zip")
      {
        lib = fs::path(LibraryName(ZipEntry(bytes, "meta.json"))).filename().string();
        std::vector<uint8_t> so = lib.empty() ? std::vector<uint8_t>() : ZipEntry(bytes, lib);

        if (so.empty())
        {
          REXLOG_WARN("[sst-gpu] Android: {} is not an adrenotools driver package (meta.json with libraryName, and that library)", source);
          return {};
        }

        files.emplace_back(lib, std::move(so));

        for (const std::string &name : ZipNames(bytes))
        {
          const std::string file = fs::path(name).filename().string();

          if (file == lib || fs::path(file).extension() != ".so")
            continue;

          std::vector<uint8_t> data = ZipEntry(bytes, name);

          if (!data.empty())
            files.emplace_back(file, std::move(data));
        }
      }
      else
      {
        if (bytes.empty())
          return {};

        lib = file_name;
        files.emplace_back(lib, bytes);
      }

      for (const auto &e : fs::directory_iterator(to, ec))
        fs::remove(e.path(), ec);

      size_t total = 0;

      for (const auto &[file, data] : files)
      {
        std::ofstream out(to / file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));

        if (!out)
          return {};

        total += data.size();
      }

      std::ofstream(to / "imported.txt") << stamp << '\n'
                                         << lib << '\n';
      REXLOG_INFO("[sst-gpu] Android: GPU driver {} unpacked from {} ({} libraries, {:.1f} MB)", lib, source, files.size(), double(total) / (1 << 20));
      return to / lib;
    }

    // Import the newest user-provided .zip or .so from gpu_driver/ into internal storage
    fs::path ImportPlayerDriver()
    {
      std::error_code ec;
      const fs::path from = sst::paths::DataDir() / "gpu_driver";
      fs::create_directories(from, ec);
      fs::path newest;
      fs::file_time_type newest_time{};

      for (const auto &e : fs::directory_iterator(from, ec))
      {
        const std::string ext = e.path().extension().string();

        if (e.is_regular_file(ec) && (ext == ".zip" || ext == ".so") && (newest.empty() || e.last_write_time(ec) > newest_time))
        {
          newest = e.path();
          newest_time = e.last_write_time(ec);
        }
      }

      if (newest.empty())
        return {};

      const std::string stamp = std::format("{} {} {}", newest.filename().string(), fs::file_size(newest, ec), newest_time.time_since_epoch().count());
      return UnpackDriver(sst::android::InternalDir() / "gpu_driver", stamp, newest.string(), newest.filename().string(), [&]
                          { return ReadFile(newest); });
    }

    // Import the APK's bundled driver ZIP into internal storage
    fs::path ImportBundledDriver()
    {
      size_t size = 0;
      void *data = SDL_LoadFile(kBundledPackage, &size);

      if (!data)
        return {};

      std::vector<uint8_t> bytes(static_cast<uint8_t *>(data), static_cast<uint8_t *>(data) + size);
      SDL_free(data);

      // Identify bundled driver changes by size and hash
      const std::string stamp = std::format("bundled {} {:016x}", size, std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size())));
      return UnpackDriver(sst::android::InternalDir() / "gpu_driver_bundled", stamp, std::string("the APK's ") + kBundledPackage, "driver.zip", [&]
                          { return bytes; });
    }

    // Loads Turnip through adrenotools, or returns nullptr on failure.
    void *OpenTurnip(std::string &which, const std::string &gpu)
    {
      fs::path driver = ImportPlayerDriver();
      std::error_code ec;

      if (driver.empty())
        driver = ImportBundledDriver();

      if (driver.empty() && fs::exists(sst::android::NativeLibraryDir() / kBundledDriver, ec))
        driver = sst::android::NativeLibraryDir() / kBundledDriver;

      if (driver.empty())
        return nullptr;

      // Turnip debug flags: sysmem for direct rendering, gmem for tiled rendering.
      std::string tu_debug = sst::cvars::android_tu_debug.Get();

      // Prefer sysmem on Adreno 619 for better performance.
      if (tu_debug == "auto")
        tu_debug = gpu.find("619") != std::string::npos ? "sysmem" : "";
      else if (tu_debug == "none")
        tu_debug.clear();

      if (!tu_debug.empty())
      {
        setenv("TU_DEBUG", tu_debug.c_str(), 1);
        REXLOG_INFO("[sst-gpu] Android: TU_DEBUG={} for Turnip on {} (sst_android_tu_debug {})", tu_debug, gpu, sst::cvars::android_tu_debug.Get());
      }

      const std::string hooks = sst::android::NativeLibraryDir().string() + "/", dir = driver.parent_path().string() + "/", name = driver.filename().string();
      void *lib = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr, hooks.c_str(), dir.c_str(), name.c_str(), nullptr, nullptr);
      which = driver.string();

      if (!lib)
        REXLOG_WARN("[sst-gpu] Android: adrenotools could not load {} (Android 9+, an Adreno GPU and the APK's hook libraries are needed)", which);

      return lib;
    }
  }

  void ChooseVulkanDriver()
  {
    static bool chosen = false;

    if (chosen)
      return;

    chosen = true;
    const std::string mode = sst::cvars::android_gpu_driver.Get();
    void *system = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    const Probe own = ProbeLibrary(system);

    if (own.loaded)
      REXLOG_INFO("[sst-gpu] Android: the phone's driver: {}{}", Describe(own), own.ok ? " - it can run the renderer" : std::format(" - it lacks {}", own.missing));
    else
      REXLOG_WARN("[sst-gpu] Android: the phone's Vulkan driver didn't start");

    if (sst::cvars::android_gpu_turbo.Get())
    {
      adrenotools_set_turbo(true);
      REXLOG_INFO("[sst-gpu] Android: GPU turbo on (sst.android_gpu_turbo)");
    }

    if (mode == "system" || (mode != "turnip" && own.ok))
    {
      rex::gpu::vulkan::SetAndroidVulkanLibrary(nullptr);
      REXLOG_INFO("[sst-gpu] Android: drawing with the phone's own Vulkan driver (sst.android_gpu_driver {})", mode);
      return;
    }

    std::string which;
    void *turnip = OpenTurnip(which, own.device);
    const Probe mesa = ProbeLibrary(turnip);

    if (turnip && mesa.ok)
    {
      rex::gpu::vulkan::SetAndroidVulkanLibrary(turnip);
      REXLOG_INFO("[sst-gpu] Android: drawing with {} ({}) through adrenotools", which, Describe(mesa));
      return;
    }

    if (turnip)
      REXLOG_WARN("[sst-gpu] Android: {} {}", which, mesa.loaded ? std::format("lacks {} ({}): not used", mesa.missing, Describe(mesa)) : std::string("didn't start: not used"));
    else
      REXLOG_WARN("[sst-gpu] Android: no Turnip driver (none in {}, none in the APK)", (sst::paths::DataDir() / "gpu_driver").string());

    rex::gpu::vulkan::SetAndroidVulkanLibrary(nullptr);

    if (own.ok)
      return;

    // Report unsupported drivers and suggest Turnip
    const std::string text = std::format("This phone's graphics driver ({}) can't run the game's renderer: it lacks {}.\n\n"
                                         "Adreno phones (Pixel 3 and others) can use the Mesa Turnip driver instead: put a Turnip driver .zip (an adrenotools package) in\n{}\nand start the game again.",
                                         own.loaded ? Describe(own) : std::string("not started"), own.loaded ? own.missing : std::string("Vulkan"), (sst::paths::DataDir() / "gpu_driver").string());
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "SST Rematch: graphics driver", text.c_str(), nullptr);
  }
}