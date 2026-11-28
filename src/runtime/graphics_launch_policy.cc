#include "runtime/graphics_launch_policy.h"

#include "runtime/frame_rate_policy.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace mocktail {
namespace runtime {
namespace {

constexpr char kVulkanClientSettingsOverrides[] =
    R"({"FStringGraphicsVulkanShaderMTDenyPattern":"4318:.*"})";

constexpr const char* kIcdDirectories[] = {
    "/usr/share/vulkan/icd.d",
    "/etc/vulkan/icd.d",
    "/usr/local/share/vulkan/icd.d",
};

#if defined(__aarch64__)
constexpr char kNativeArchitecture[] = "aarch64";

constexpr const char* kForeignArchitectures[] = {
    "i686",  "i586", "i486",  "i386",    "x86_64",  "x86.",
    "amd64", "armhf", "armv7", "ppc64", "riscv64", "s390x",
};
#else
constexpr char kNativeArchitecture[] = "x86_64";

constexpr const char* kForeignArchitectures[] = {
    "i686", "i586", "i486", "i386",   "x86.",   "aarch64",
    "arm64", "armhf", "armv7", "ppc64", "riscv64", "s390x",
};
#endif

struct HostGpus {
  bool intel = false;
  bool nvidia = false;
  bool amd = false;
};

bool ForeignArchitecture(const std::string& name) {
  for (const char* architecture : kForeignArchitectures) {
    if (name.find(architecture) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool SetValue(const char* name, const std::string& value, std::string* error) {
  if (setenv(name, value.c_str(), 1) == 0) {
    return true;
  }
  if (error != nullptr) {
    *error = std::string("cannot publish resolved graphics setting: ") + name;
  }
  return false;
}

bool SetDefault(const char* name, const std::string& value,
                std::string* error) {
  const char* current = std::getenv(name);
  if (current != nullptr && current[0] != '\0') {
    return true;
  }
  return SetValue(name, value, error);
}

bool IsStrictOpenGlName(const std::string& name) {
  return name == "opengl" || name == "gles";
}

bool EnvIsOff(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr &&
         (std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0 ||
          std::strcmp(value, "igpu") == 0);
}

bool ParsePciVendor(const std::string& raw, unsigned int* vendor) {
  if (vendor == nullptr || raw.empty()) {
    return false;
  }
  char* end = nullptr;
  const unsigned long parsed = std::strtoul(raw.c_str(), &end, 16);
  if (end == raw.c_str() || parsed > 0xffffUL) {
    return false;
  }
  *vendor = static_cast<unsigned int>(parsed);
  return true;
}

// Enumerate /sys/class/drm once instead of probing card0..card15 by name.
// On a typical host /sys/class/drm contains one or two `cardN` symlinks plus
// `renderD*` and `cardN-*` connector nodes; a directory listing is therefore
// one opendir instead of up to sixteen failing open() calls. Only `cardN`
// entries (card followed by decimal digits) have a `device/vendor` file.
HostGpus DetectHostGpus() {
  HostGpus gpus;
  std::error_code error;
  const std::filesystem::path drm_root("/sys/class/drm");
  for (std::filesystem::directory_iterator it(drm_root, error), end;
       !error && it != end; it.increment(error)) {
    const std::string name = it->path().filename().string();
    if (name.size() < 5 || name.compare(0, 4, "card") != 0) {
      continue;
    }
    const std::string_view suffix(name.data() + 4, name.size() - 4);
    if (std::any_of(suffix.begin(), suffix.end(),
                    [](char c) { return c < '0' || c > '9'; })) {
      continue;
    }
    std::ifstream input(it->path() / "device" / "vendor");
    std::string raw;
    unsigned int vendor = 0;
    if (!(input >> raw) || !ParsePciVendor(raw, &vendor)) {
      continue;
    }
    if (vendor == 0x8086) {
      gpus.intel = true;
    } else if (vendor == 0x10de) {
      gpus.nvidia = true;
    } else if (vendor == 0x1002) {
      gpus.amd = true;
    }
    if (gpus.intel && gpus.nvidia && gpus.amd) {
      break;
    }
  }
  return gpus;
}

std::string FindIcdFile(const char* filename_needle) {
  if (filename_needle == nullptr || filename_needle[0] == '\0') {
    return {};
  }
  std::vector<std::filesystem::path> directories;
  for (const char* directory : kIcdDirectories) {
    directories.emplace_back(directory);
  }
  return SelectVulkanIcdManifest(directories, filename_needle);
}

std::string SelectHardwareIcd(const HostGpus& gpus) {
  const bool prefer_discrete = !EnvIsOff("DRI_PRIME") &&
                               !EnvIsOff("__NV_PRIME_RENDER_OFFLOAD");
  if (prefer_discrete && gpus.nvidia) {
    std::string nvidia = FindIcdFile("nvidia_icd");
    if (nvidia.empty()) {
      nvidia = FindIcdFile("nouveau_icd");
    }
    if (!nvidia.empty()) {
      return nvidia;
    }
  }
  if (prefer_discrete && gpus.amd) {
    const std::string amd = FindIcdFile("radeon_icd");
    if (!amd.empty()) {
      return amd;
    }
  }
  if (gpus.intel) {
    std::string intel = FindIcdFile("intel_icd");
    if (intel.empty()) {
      intel = FindIcdFile("intel_hasvk_icd");
    }
    return intel;
  }
  if (gpus.nvidia) {
    std::string nvidia = FindIcdFile("nvidia_icd");
    if (nvidia.empty()) {
      nvidia = FindIcdFile("nouveau_icd");
    }
    return nvidia;
  }
  if (gpus.amd) {
    return FindIcdFile("radeon_icd");
  }
  return {};
}

// Match Mesa ANV: 75% of RAM when the machine has more than 4GiB, else 50%.
// Forcing 50 on an 8GiB UHD 620 iGPU advertises a smaller Vk heap than ANV
// would, which increases BO eviction inside GEM_EXECBUFFER2. MemTotal does
// not change after boot, so the result is cached and the returned pointer
// refers to a string literal with static storage duration.
const char* AnvSysMemLimitPercent() {
  static const char* const cached = []() -> const char* {
    std::ifstream input("/proc/meminfo");
    std::string key;
    unsigned long kb = 0;
    std::string unit;
    while (input >> key >> kb >> unit) {
      if (key == "MemTotal:") {
        return kb > 4UL * 1024UL * 1024UL ? "75" : "50";
      }
    }
    return "50";
  }();
  return cached;
}

bool ApplyVulkanIcdPolicy(const HostGpus& gpus, std::string* error) {
  // Drop software/emulation ICDs even when the user already pinned a driver
  // list. Old loaders ignore this variable.
  if (!SetDefault("VK_LOADER_DRIVERS_DISABLE",
                  "lvp_icd:dzn_icd:virtio_icd", error)) {
    return false;
  }
  const char* existing_files = std::getenv("VK_DRIVER_FILES");
  const char* existing_icds = std::getenv("VK_ICD_FILENAMES");
  if ((existing_files != nullptr && existing_files[0] != '\0') ||
      (existing_icds != nullptr && existing_icds[0] != '\0')) {
    return true;
  }
  const std::string icd = SelectHardwareIcd(gpus);
  if (icd.empty()) {
    return true;
  }
  std::fprintf(stderr, "  [runtime] vulkan ICD=%s\n", icd.c_str());
  return SetDefault("VK_DRIVER_FILES", icd, error) &&
         SetDefault("VK_ICD_FILENAMES", icd, error);
}

bool RadvIcdSelected() {
  const char* manifests = std::getenv("VK_DRIVER_FILES");
  if (manifests == nullptr || manifests[0] == '\0') {
    manifests = std::getenv("VK_ICD_FILENAMES");
  }
  if (manifests == nullptr || manifests[0] == '\0') {
    return false;
  }
  std::string_view remaining(manifests);
  while (!remaining.empty()) {
    const std::size_t separator = remaining.find(':');
    const std::filesystem::path manifest{remaining.substr(0, separator)};
    const std::string filename = manifest.filename().string();
    if (filename.rfind("radeon_icd.", 0) != 0 || manifest.extension() != ".json") {
      return false;
    }
    if (separator == std::string_view::npos) {
      return true;
    }
    remaining.remove_prefix(separator + 1);
  }
  return false;
}

bool UsesCpuTextureOptions() {
  for (const char* name : {"MOCKTAIL_TEXTURE_OVERRIDE_DIR",
                            "MOCKTAIL_TEXTURE_DUMP_DIR",
                            "MOCKTAIL_SMALL_TEXTURE_UPSCALE"}) {
    const char* value = std::getenv(name);
    if (value != nullptr && value[0] != '\0') {
      return true;
    }
  }
  const char* advertise = std::getenv("MOCKTAIL_ADVERTISE_ETC2");
  return advertise != nullptr && std::strcmp(advertise, "0") == 0;
}

}  // namespace

std::string SelectVulkanIcdManifest(
    const std::vector<std::filesystem::path>& directories,
    std::string_view vendor) {
  if (vendor.empty()) {
    return {};
  }
  for (const std::filesystem::path& directory : directories) {
    std::error_code error;
    std::vector<std::string> names;
    for (std::filesystem::directory_iterator iterator(directory, error), end;
         !error && iterator != end; iterator.increment(error)) {
      // Cheap extension check first: vendor ICD directories routinely
      // contain non-JSON files (README, .so, .conf), so skipping them before
      // is_regular_file() avoids an unnecessary stat per non-JSON entry.
      const std::filesystem::path& path = iterator->path();
      if (path.extension() != ".json") {
        continue;
      }
      if (!iterator->is_regular_file(error)) {
        continue;
      }
      const std::string name = path.filename().string();
      if (name.find(vendor) == std::string::npos ||
          ForeignArchitecture(name)) {
        continue;
      }
      names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    std::string generic;
    for (const std::string& name : names) {
      const std::string path = (directory / name).string();
      if (access(path.c_str(), R_OK) != 0) {
        continue;
      }
      if (name.find(kNativeArchitecture) != std::string::npos) {
        return path;
      }
      if (generic.empty()) {
        generic = path;
      }
    }
    if (!generic.empty()) {
      return generic;
    }
  }
  return {};
}

bool ApplyGraphicsLaunchPolicy(const RuntimeConfig& config,
                               std::string* error) {
  if (!RuntimeConfig::IsValidPresentMode(config.present_mode())) {
    if (error != nullptr) *error = "cannot apply an invalid present mode";
    return false;
  }
  if (config.present_mode() != "auto" &&
      unsetenv("MESA_VK_WSI_PRESENT_MODE") != 0) {
    if (error != nullptr) *error = "cannot clear Mesa present mode override";
    return false;
  }
  if (config.graphics_backend() == GraphicsBackend::kUnknown) {
    if (error != nullptr) {
      *error = "cannot apply an unknown graphics backend";
    }
    return false;
  }

  const bool direct_vulkan =
      config.graphics_backend() == GraphicsBackend::kVulkan;
  if (!SetValue("MOCKTAIL_GRAPHICS_BACKEND",
                config.graphics_backend_name(), error) ||
      !SetValue("MOCKTAIL_PRELOAD_VULKAN_SHIM",
                direct_vulkan ? "1" : "0", error) ||
      !SetDefault("MOCKTAIL_REQUIRE_REAL_GRAPHICS", "1", error)) {
    return false;
  }

  if (IsStrictOpenGlName(config.graphics_backend_name()) &&
      (!SetValue("MOCKTAIL_DISABLE_AUTO_ANGLE_FALLBACK", "1", error) ||
       !SetValue("MOCKTAIL_SOFTWARE_WINDOW_FALLBACK", "0", error))) {
    return false;
  }


  if (config.graphics_backend() == GraphicsBackend::kSystem &&
      config.present_mode() == "auto") {
    if (!SetValue("MOCKTAIL_PRESENT_MODE", "fifo", error)) {
      return false;
    }
  }

  if (!SetValue("MOCKTAIL_DISABLE_MSAA", "1", error) ||
      !SetValue("MOCKTAIL_TEXTURE_QUALITY", "low", error) ||
      !SetValue("MOCKTAIL_RENDER_SCALE", "0.1", error)) {
    return false;
  }

  if (!SetValue("DFIntDebugFRMQualityLevelOverride", "0", error) ||
      !SetValue("DFFlagTextureQualityOverrideEnabled", "true", error) ||
      !SetValue("DFIntTextureQualityOverride", "0", error) ||
      !SetValue("FIntDebugForceMSAASamples", "0", error) ||
      !SetValue("DFFlagDebugPauseVoxelizer", "false", error) ||
      !SetValue("FFlagDebugSkyGray", "true", error) ||
      !SetValue("FIntFRMMaxGrassDistance", "0", error) ||
      !SetValue("FIntFRMMinGrassDistance", "0", error) ||
      !SetValue("FFlagDisableAnimations", "True", error) ||
      !SetValue("DFIntDebugDisablePostProcess", "1", error) ||
      !SetValue("FIntMaxConcurrentParticles", "0", error) ||
      !SetValue("FFlagDisableShadows", "True", error) ||
      !SetValue("FIntDebugDisableBloom", "1", error)) {
    return false;
  }

  if (direct_vulkan) {
    const HostGpus gpus = DetectHostGpus();
    if (!SetDefault("MOCKTAIL_CLIENT_SETTINGS_OVERRIDES_JSON",
                    kVulkanClientSettingsOverrides, error) ||
        !ApplyVulkanIcdPolicy(gpus, error)) {
      return false;
    }

    if (gpus.intel && !SetDefault("ANV_SYS_MEM_LIMIT", AnvSysMemLimitPercent(), error)) {
      return false;
    }

    if (gpus.intel &&
        !SetDefault("MESA_VK_ENABLE_SUBMIT_THREAD", "1", error)) {
      return false;
    }
    if (RadvIcdSelected() &&
        !SetDefault("vk_require_etc2",
                    UsesCpuTextureOptions() ? "false" : "true", error)) {
      return false;
    }

    if (gpus.intel && !gpus.nvidia && !gpus.amd &&
        !SetDefault("MOCKTAIL_GRAPHICS_QUALITY", "0", error)) {
      return false;
    }
  }
  return true;
}

}  // namespace runtime
}  // namespace mocktail
