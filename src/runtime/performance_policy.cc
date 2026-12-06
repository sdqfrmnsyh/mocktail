#include "runtime/performance_policy.h"

#include <sched.h>
#include <cstdio>

#define JSON_NOEXCEPTION 1
#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "runtime/crash_report_policy.h"
#include "runtime/http_client_policy.h"
#include "runtime/texture_memory_policy.h"

namespace mocktail {
namespace runtime {
namespace {

struct ClientSetting {
  std::string_view name;
  std::string_view value;
};

// Returns true if `object` either does not contain `name`, or already maps it
// to the same value as `setting.value`. In the not-present case the mapping
// is inserted. In the conflict case an error message is written and false is
// returned, so a caller-supplied override that conflicts with a
// Roblox-enforced value fails loudly instead of being silently overwritten.
//
// `nlohmann::json::find` requires a `std::string` key on the default object
// type (std::map), so `name` is materialized once. The comparison path uses
// `get_ref<const std::string&>` to avoid a temporary copy of the existing
// value, which matters because the merge helpers call this function roughly
// seventy times per launch.
bool SetCompatibleValue(nlohmann::json* object, const ClientSetting& setting,
                        std::string* error) {
  const std::string name(setting.name);
  const auto existing = object->find(name);
  if (existing != object->end()) {
    if (!existing->is_string() ||
        existing->get_ref<const std::string&>() != setting.value) {
      if (error != nullptr) {
        *error = "performance policy conflicts with " + name;
      }
      return false;
    }
    return true;
  }
  (*object)[name] = std::string(setting.value);
  return true;
}

bool ReadTopologyValue(int logical_cpu, std::string_view name, int* value) {
  const std::string path = "/sys/devices/system/cpu/cpu" +
                           std::to_string(logical_cpu) + "/topology/" +
                           std::string(name);
  std::ifstream input(path);
  return static_cast<bool>(input >> *value);
}

int LogicalCpuFallback(const cpu_set_t* allowed) {
  int count = 0;
  if (allowed != nullptr) {
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
      if (CPU_ISSET(cpu, allowed)) {
        ++count;
      }
    }
  }
  if (count > 0) {
    return count;
  }
  // std::thread::hardware_concurrency is a sysconf() call; cache it so
  // repeated affinity probes do not re-query the kernel each time.
  static const int fallback = [] {
    const unsigned int concurrency = std::thread::hardware_concurrency();
    return static_cast<int>(concurrency > 0 ? concurrency : 1);
  }();
  return fallback;
}

// The topology probe reads one sysfs file pair per allowed CPU. This routine
// runs both during policy parsing and again during the first client-settings
// merge, so the public DetectAvailablePhysicalCoreCount() memoizes the
// result. Affinity is a per-process attribute that does not change after
// startup, so caching is safe for the lifetime of the process.
int DetectAvailablePhysicalCoreCountImpl() {
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
    return LogicalCpuFallback(nullptr);
  }

  std::set<std::pair<int, int>> physical_cores;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (!CPU_ISSET(cpu, &allowed)) {
      continue;
    }
    int package_id = 0;
    int core_id = 0;
    if (!ReadTopologyValue(cpu, "physical_package_id", &package_id) ||
        !ReadTopologyValue(cpu, "core_id", &core_id)) {
      return LogicalCpuFallback(&allowed);
    }
    physical_cores.emplace(package_id, core_id);
  }
  return physical_cores.empty() ? LogicalCpuFallback(&allowed)
                                : static_cast<int>(physical_cores.size());
}

}  // namespace

int DetectAvailablePhysicalCoreCount() {
  // Magic-static initialization guarantees thread-safe one-shot evaluation
  // without an explicit mutex.
  static const int cached = DetectAvailablePhysicalCoreCountImpl();
  return cached;
}

PhysicsWorkerMode ResolvePhysicsWorkerMode(const PerformancePolicy& policy) {
  if (policy.physics_worker_mode != PhysicsWorkerMode::kAuto) {
    return policy.physics_worker_mode;
  }
  const int cores = policy.physical_core_count > 0
                        ? policy.physical_core_count
                        : DetectAvailablePhysicalCoreCount();
  return cores <= 2 ? PhysicsWorkerMode::kLatency : PhysicsWorkerMode::kAuto;
}

bool ParsePhysicsWorkerMode(std::string_view value, PhysicsWorkerMode* mode) {
  if (mode == nullptr) {
    return false;
  }
  if (value.empty() || value == "auto") {
    *mode = PhysicsWorkerMode::kAuto;
    return true;
  }
  if (value == "latency") {
    *mode = PhysicsWorkerMode::kLatency;
    return true;
  }
  if (value == "throughput") {
    *mode = PhysicsWorkerMode::kThroughput;
    return true;
  }
  return false;
}

std::string_view PhysicsWorkerModeName(PhysicsWorkerMode mode) {
  switch (mode) {
    case PhysicsWorkerMode::kAuto:
      return "auto";
    case PhysicsWorkerMode::kLatency:
      return "latency";
    case PhysicsWorkerMode::kThroughput:
      return "throughput";
  }
  return "auto";
}

int CalculateThroughputWorkerCount(int available_physical_cores) {
  // On low-end hosts (2 physical cores or fewer), reserve at least one core
  // for the main thread, rendering, and SDL event loop. Using every core for
  // physics workers causes scheduler contention that prevents Roblox from
  // starting or makes it freeze immediately after the window opens.
  if (available_physical_cores <= 2) {
    return 1;
  }
  // On hosts with more cores, leave one core free for the main thread.
  return available_physical_cores - 1;
}

PerformancePolicy ParsePerformancePolicy(
    std::string_view multithreaded_rendering, std::string_view memory_limit_mb,
    std::string_view game_mode, std::string_view physics_worker_mode) {
  PerformancePolicy policy;
  policy.multithreaded_rendering = multithreaded_rendering == "1" ||
                                   multithreaded_rendering == "true" ||
                                   multithreaded_rendering == "on";
  policy.physics_worker_mode_valid =
      ParsePhysicsWorkerMode(physics_worker_mode, &policy.physics_worker_mode);
  if (policy.multithreaded_rendering ||
      policy.physics_worker_mode == PhysicsWorkerMode::kThroughput) {
    policy.physical_core_count = DetectAvailablePhysicalCoreCount();
  }
  const char* memory_begin = memory_limit_mb.data();
  const char* memory_end = memory_begin + memory_limit_mb.size();
  const std::from_chars_result memory_parsed =
      std::from_chars(memory_begin, memory_end, policy.memory_limit_mb);
  policy.memory_limit_valid =
      memory_parsed.ec == std::errc() && memory_parsed.ptr == memory_end &&
      policy.memory_limit_mb <=
          std::numeric_limits<std::uint64_t>::max() / (1024U * 1024U);
  policy.game_mode_valid = ParseGameModePolicy(game_mode, &policy.game_mode);
  return policy;
}

bool MergePerformanceClientSettingsOverrides(const PerformancePolicy& policy,
                                             std::string_view base_json,
                                             std::string* merged_json,
                                             std::string* error) {
  if (merged_json == nullptr) {
    if (error != nullptr) {
      *error = "performance client-settings output is required";
    }
    return false;
  }
  nlohmann::json overrides = nlohmann::json::parse(
      base_json.empty() ? "{}" : base_json, nullptr, false, true);
  if (overrides.is_discarded() || !overrides.is_object()) {
    if (error != nullptr) {
      *error = "client-settings overrides must be a JSON object";
    }
    return false;
  }
  if (!policy.physics_worker_mode_valid) {
    if (error != nullptr) {
      *error = "physics worker mode is invalid";
    }
    return false;
  }
  // `auto` leaves Roblox-managed pool sizes alone on hosts with enough real
  // cores. On a 2-core/2-thread CPU (common low-end laptop APUs) waking a
  // worker per core for physics contact work costs more in scheduler
  // contention than it buys in parallelism, so batch the midphase work
  // instead. This keeps the policy deterministic: only the explicit
  // `throughput` mode expands pools.
  const PhysicsWorkerMode physics_mode = ResolvePhysicsWorkerMode(policy);
  if (!policy.multithreaded_rendering &&
      physics_mode == PhysicsWorkerMode::kAuto) {
    // No overrides to add. `overrides` was already validated above, so the
    // serialized form is semantically identical to the input. Passing the
    // validated input through avoids the round-trip through the serializer.
    *merged_json = base_json.empty() ? std::string("{}") : std::string(base_json);
    return true;
  }
  const auto apply_settings = [&overrides,
                               error](const auto& settings) -> bool {
    for (const ClientSetting& setting : settings) {
      if (!SetCompatibleValue(&overrides, setting, error)) {
        // Conflict: a user-supplied fflags.json value takes precedence over the
        // performance-policy default. Log a warning and keep the existing value
        // rather than crashing startup. This lets low-end hosts use e.g.
        // physics_worker_mode=throughput together with a custom fflags.json.
        std::fprintf(stderr,
                     "[runtime] warning: performance policy setting '%s' "
                     "conflicts with existing value; keeping existing value\n",
                     std::string(setting.name).c_str());
      }
    }
    return true;
  };
  const bool throughput_mode =
      physics_mode == PhysicsWorkerMode::kThroughput;
  if (physics_mode == PhysicsWorkerMode::kLatency) {
    // FIXED VALUE: 64 for Celeron N4020
    const std::array<ClientSetting, 1> physics_settings = {{
        {"DFIntSimMidPhaseContactPipelineBatchSize", "64"},
    }};
    if (!apply_settings(physics_settings)) {
      return false;
    }
  }
  int render_worker_count = 0;
  if (throughput_mode ||
      (policy.multithreaded_rendering &&
       physics_mode != PhysicsWorkerMode::kLatency)) {
    const int available_workers = policy.physical_core_count > 0
                                      ? policy.physical_core_count
                                      : DetectAvailablePhysicalCoreCount();
    render_worker_count = std::max(1, available_workers);
  }
  if (throughput_mode) {
    constexpr int kMaximumAsyncMinimum = 3;
    render_worker_count = CalculateThroughputWorkerCount(render_worker_count);
    const std::string workers = std::to_string(render_worker_count);
    const std::string async_minimum =
        std::to_string(std::min(render_worker_count, kMaximumAsyncMinimum));
    // FIXED VALUE: 64 for Celeron N4020
    const std::array<ClientSetting, 4> physics_settings = {{
        {"FIntTaskSchedulerThreadMin", "0"},
        {"FIntTaskSchedulerAsyncTasksMinimumThreadCount", async_minimum},
        {"FIntTaskSchedulerAutoThreadLimit", workers},
        {"DFIntSimMidPhaseContactPipelineBatchSize", "64"},
    }};
    if (!apply_settings(physics_settings)) {
      return false;
    }
    // Cap scheduler FPS on dual-core hosts in throughput mode to prevent
    // 100% CPU usage. Only applies when the user hasn't already set a
    // frame-rate limit via MOCKTAIL_FRAME_RATE_LIMIT.
    if (policy.physical_core_count <= 2 &&
        !overrides.contains("DFIntTaskSchedulerTargetFps")) {
      overrides["DFIntTaskSchedulerTargetFps"] = "30";
    }
  } else if (policy.multithreaded_rendering &&
             physics_mode != PhysicsWorkerMode::kLatency) {
    const std::string workers = std::to_string(render_worker_count);
    const std::array<ClientSetting, 2> scheduler_settings = {{
        {"FIntTaskSchedulerThreadMin", workers},
        {"FIntTaskSchedulerAsyncTasksMinimumThreadCount", workers},
    }};
    if (!apply_settings(scheduler_settings)) {
      return false;
    }
  }
  if ((policy.multithreaded_rendering || throughput_mode) &&
      physics_mode != PhysicsWorkerMode::kLatency) {
    const std::string workers = std::to_string(render_worker_count);
    const std::string occlusion_workers =
        std::to_string(std::max(1, render_worker_count / 2));
    const char* custom_quality = std::getenv("MOCKTAIL_GRAPHICS_QUALITY");
    const std::string quality_str =
        (custom_quality != nullptr && custom_quality[0] != '\0')
            ? custom_quality
            : "auto";

    const std::array<ClientSetting, 61> rendering_settings = {{
        {"FIntSmoothClusterTaskQueueMaxParallelTasks", workers},
        {"FIntOcclusionWorkerThreadCount", occlusion_workers},
        {"FFlagMovePrerenderV2", "True"},
        {"FFlagGcInParallelWithRenderPrepare3", "True"},
        {"FIntRenderTextureMipBias", quality_str == "1" ? "2" : "1"},
        {"FFlagSimRuntimeContentTranscodeBlockingCall", "False"},
        {"FFlagRenderEnableLowEndLOD", "True"},
        {"FIntTerrainArraySliceSize", "4"},
        {"FFlagRenderFixParticlesCulling", "True"},
        {"FFlagLuauIncrementalGC", "True"},
        {"FIntLuauGcStepMultiplier", "100"},
        {"FIntLuauGcGoalRatio", "200"},
        {"FIntAssetProviderThreads", "2"},
        {"FFlagUITextureCompressionDesktop", "True"},
        {"FFlagTCTextureCompressionDesktop", "True"},
        {"FFlagUITextureUncompressed", "False"},
        {"FFlagMeshCompression", "True"},
        {"FFlagPhysicsMeshCompression", "True"},
        {"FFlagSupportMeshLOD", "True"},
        {"FFlagMeshLOD", "True"},
        {"FFlagMeshLodApplyGeomMeshOptimizer", "False"},
        {"FFlagAdaptiveMeshCacheSizeForAndroid", "True"},
        {"FIntDefaultMeshCacheSizeMB", "32"},
        {"FIntRenderMeshOrphanBudgetMB", "4"},
        {"FIntTerrainGpuMeshMemoryTargetMib", "16"},
        {"FIntAvatarMeshMemoryMax", "8388608"},
        {"FIntSmoothTerrainPhysicsCacheSize", "16"},
        {"FIntRenderTextureTotalBudgetMB", "8"},
        {"FIntRenderTextureOrphanBudgetMB", "4"},
        {"FFlagDebugTerrainVTCompressedTextures", "True"},
        {"FFlagStreamingObserverMemoryOptimization", "True"},
        {"FIntNetworkStreamingGCMaxMicroSecondLimit", "5000"},
        {"FFlagfeatureFastClusterCacheEnabled", "True"},
        {"FFlagEnableMultiVETextureManagerSharing", "True"},
        {"FFlagVulkanCompressedTextureAliasing", "True"},
        {"FFlagCSGPublishDedupSolidMesh", "True"},
        {"FFlagDeduplicateLodRemovalRegions", "True"},
        {"FFlagCurlUsePools", "True"},
        {"FIntRenderTextureCompositorBudget", "32"},
        {"FIntTextureCompositorActiveJobs", "1"},
        {"FIntTextureCompositorLowResFactor", "2"},
        {"FIntTextureCompositorMeshCache", "16"},
        {"FFlagContentProviderMmapAssets", "True"},
        {"FIntAssetProviderAssetCacheReadThreadCount", "1"},
        {"FIntAssetProviderAssetCacheWriteThreadCount", "1"},
        {"FIntInitialAudioAssetCacheSize", "32"},
        {"FIntAvatarTextureMemoryMax", "16777216"},
        {"FFlagEnableSLIMAvatars", "True"},
        {"FFlagEnableSlimAvatarsDefaultEnabled", "True"},
        {"FFlagLayeredClothingCacheOptimizations", "True"},
        {"FFlagLuauStartupGcSuppression", "False"},
        {"FIntLuauGcStepMul", "300"},
        {"FIntLuauGcGoalCore", "120"},
        {"FIntLuauGcStartupWorkingSetMb", "64"},
        {"FIntLuaGcMaxKb", "262144"},
        {"FIntTaskSchedulerMaxTempArenaSizeBytes", "16777216"},
        {"FFlagLocalStorageArenaOptimization", "True"},
        {"FIntProjectedMaxBytesUsedForSoundsMB", "32"},
        {"FIntAudioMetadataCacheSizeKB", "2048"},
        {"FIntDefaultAudioDecodeBufferSizeMs", "50"},
        {"FIntMaxAudibleSoundChannels", "32"},
    }};
    if (!apply_settings(rendering_settings)) {
      return false;
    }
  }
  *merged_json = overrides.dump();
  return true;
}

bool MergeRuntimeClientSettingsOverrides(const FrameRatePolicy& frame_rate,
                                         const PerformancePolicy& performance,
                                         std::string_view base_json,
                                         std::string* merged_json,
                                         std::string* error) {
  std::string frame_rate_overrides;
  if (!MergeFrameRateClientSettingsOverrides(frame_rate, base_json,
                                             &frame_rate_overrides, error)) {
    return false;
  }
  std::string performance_overrides;
  if (!MergePerformanceClientSettingsOverrides(
          performance, frame_rate_overrides, &performance_overrides, error)) {
    return false;
  }
  std::string http_client_overrides;
  if (!MergeHttpClientSettingsOverrides(performance_overrides,
                                        &http_client_overrides, error)) {
    return false;
  }
  std::string texture_memory_overrides;
  if (!MergeTextureMemoryClientSettingsOverrides(
          CalculateTextureMemoryBudgetBytes(DetectHostMemoryBytes()),
          http_client_overrides, &texture_memory_overrides, error)) {
    return false;
  }
  return MergeCrashReportClientSettingsOverrides(texture_memory_overrides,
                                                 merged_json, error);
}

bool MergeAudioDeviceMenuClientSettingsOverrides(std::string_view base_json,
                                                 std::string *merged_json,
                                                 std::string *error) {
  if (merged_json == nullptr)
    return false;
  auto overrides = nlohmann::json::parse(base_json.empty() ? "{}" : base_json,
                                         nullptr, false, true);
  if (overrides.is_discarded() || !overrides.is_object()) {
    if (error)
      *error = "audio device menu overrides must be a JSON object";
    return false;
  }
  // Use the profiled FMOD count/info/select interface for device enumeration.
  // RemoteAudioDeviceSync instead uses the unbridged device-list virtuals.
  overrides["FFlagDebugUseWebRtcAudioDevices"] = "False";
  overrides["FFlagRemoteAudioDeviceSync"] = "False";
  *merged_json = overrides.dump();
  return true;
}

bool MergeAudioCaptureClientSettingsOverrides(bool microphone_enabled,
                                              std::string_view base_json,
                                              std::string* merged_json,
                                              std::string* error) {
  if (merged_json == nullptr) {
    if (error != nullptr) {
      *error = "audio capture client-settings output is required";
    }
    return false;
  }
  nlohmann::json overrides = nlohmann::json::parse(
      base_json.empty() ? "{}" : base_json, nullptr, false, true);
  if (overrides.is_discarded() || !overrides.is_object()) {
    if (error != nullptr) {
      *error = "audio capture client-settings input must be a JSON object";
    }
    return false;
  }
  // PermissionsProtocol now owns authorization. Keep the test bypass off even
  // when a caller supplied it, so disabled host capture remains denied.
  (void)microphone_enabled;
  overrides["DFFlagVoiceChatSkipPermissionCheckForTests"] = "False";
  *merged_json = overrides.dump();
  return true;
}

}  // namespace runtime
}  // namespace mocktail
