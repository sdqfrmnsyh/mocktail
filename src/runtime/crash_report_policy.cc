#include "runtime/crash_report_policy.h"

#define JSON_NOEXCEPTION 1
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace mocktail {
namespace runtime {
namespace {

struct ClientSetting {
  std::string_view name;
  std::string_view value;
};

// The supported Android payloads contain both native FastVariables and
// Java-side client settings. Keep the whole telemetry family fail-closed:
// crash reports, analytics, session reports, performance stats, diag
// reporter, ephemeral counters, points/engagement, and device-identity
// sharing. Java bytecode is not normally executed by the pseudo-JVM, but an
// APK update must not turn that implementation detail into an upload path.
//
// Categories below:
//   * Crash reporting     (Backtrace, Crashpad, PLCrashReporter, hang monitor)
//   * Analytics / events  (EventsIngest, AnalyticsService, RobloxAnalytics)
//   * Session reports     (SessionReport, SessionTracking)
//   * Performance stats   (ClientPerf, PerformanceStats, PerfMetrics)
//   * Diagnostics         (DiagReporter, RobloxDiag)
//   * Generic telemetry   (Telemetry, PerformanceTelemetry, Metrics)
//   * Device identity     (ShareDeviceInfo, ShareDeviceId)
//   * Client status       (ClientStatusReporting)
//   * Points / engagement (PointsService, UserFeedbackIngest)
//   * Game join analytics (GameJoinAnalytics)
//   * Login reporting     (ReportPlayerLogin)
//   * Data sharing        (DataSharing)
//
// Every URL string is emptied and every percentage / sample-rate is zeroed,
// so even if a future APK re-enables one code path there is neither an
// endpoint to send to nor a sample to take.
constexpr ClientSetting kCrashReportSettings[] = {
    // ---- Crash reporting: Crashpad -----------------------------------
    {"DFFlagUseCrashpad", "False"},
    {"FFlagUseCrashpad", "False"},
    {"UseCrashpad", "False"},
    {"UseAppCrashpadReporterAndroid", "False"},
    {"FFlagUseAppCrashpadReporterForAndroidHangMonitor", "False"},
    {"FFlagUseCrashpadDirectlyForAndroidHangMonitor", "False"},
    {"EnableAppHangMonitor", "False"},
    {"CrashpadUploadToBacktraceUrl", ""},
    {"CrashpadUploadToBacktraceAndroidPlayerToken", ""},
    {"CrashpadUploadToBacktraceAndroidPlayerToken_PlaceFilter", ""},
    {"DFStringCrashpadUploadToBacktraceAndroidPlayerToken", ""},
    {"DFStringCrashpadUploadToBacktraceAndroidPlayerToken_PlaceFilter", ""},
    {"CrashpadUploadAttachmentKiloByteLimit", "0"},
    {"DFIntCrashUploadAttachmentKiloByteLimit", "0"},
    {"DFIntCrashReportingHundredthsPercentage", "0"},
    {"CrashUploadToBacktraceBaseUrl", ""},
    {"DFStringCrashUploadToBacktraceBaseUrl", ""},
    {"CrashUploadToBacktracePercentage", "0"},
    {"DFIntCrashUploadToBacktracePercentage", "0"},
    {"DFIntCrashUploadToBacktracePercentage_DataCenterFilter", ""},
    {"DFIntCrashUploadToBacktracePercentage_PlaceFilter", ""},
    {"CrashUploadToBacktraceRolloutMinimumEnabled", "False"},
    {"DFFlagCrashUploadToBacktraceRolloutMinimumEnabled", "False"},
    {"CrashUploadToBacktraceRolloutMinimumPercentage", "0"},
    {"DFIntCrashUploadToBacktraceRolloutMinimumPercentage", "0"},

    // ---- Crash reporting: error / Java / ANR -------------------------
    {"ErrorUploadToBacktraceBaseUrl", ""},
    {"DFStringErrorUploadToBacktraceBaseUrl", ""},
    {"ErrorUploadToBacktraceLuaAppToken", ""},
    {"DFStringErrorUploadToBacktraceLuaAppToken", ""},
    {"JavaCrashUploadToBacktracePercentage", "0"},
    {"JavaCrashUploadToBacktraceUrl", ""},
    {"JavaCrashUploadToBacktraceToken", ""},
    {"JavaANRUploadToBacktracePercentage", "0"},
    {"DFFlagReportCrashReasonWithTelemetry", "False"},
    {"DFFlagUseCrashReportLogGroup", "False"},
    {"DFFlagEnableCrashHandlerSessionDurationAndroid", "False"},
    {"DFFlagCrashMetricStorageEnableBufferConstantReporting", "False"},
    {"DFIntCrashMetricStorageHundredthPercentageSent", "0"},
    {"DFIntSessionReportCrashErrorEventIngestThrottleHundredthsPercent", "0"},
    {"DFIntSessionReportCrashErrorPointsThrottleHundredthsPercent", "0"},
    {"FIntCoreScriptBacktraceErrorReportPercentage", "0"},
    {"FIntLuaAppBacktraceErrorReportPercentage", "0"},
    {"FStringCoreScriptBacktraceErrorUploadToken", ""},

    // ---- Crash reporting: Backtrace reporter flags -------------------
    {"FFlagBacktraceReporterSourceCodeFieldAndEndpoint2", "False"},
    {"FFlagUserAgentInBacktraceReports", "False"},
    {"FFlagEnableBacktraceRobloxChannel2", "False"},
    {"FStringBacktraceLogTags", ""},
    {"BacktraceLogSize", "0"},
    {"DFIntBacktraceMetricKitUploadHundrethsPercent", "0"},
    {"FFlagEnableBacktraceMetricKitReporter2", "False"},
    {"FFlagEnableBacktraceMetricKitReporter3", "False"},
    {"FFlagenableBacktraceMetricKitReporterMinidump", "False"},
    {"FFlagEnablePLCrashReporterApi", "False"},

    // ---- Crash reporting: inferred crash -----------------------------
    {"DFFlagInferredCrashReportToBacktrace", "False"},
    {"DFFlagInferredCrashReportToBacktrace2", "False"},
    {"InferredCrashReportToBacktrace", "False"},
    {"InferredCrashReportToBacktraceRegister", "False"},
    {"DFFlagInferredCrashReportToBacktraceRegister", "False"},
    {"InferredCrashReportSynchronous", "False"},
    {"DFFlagInferredCrashReportSynchronous", "False"},
    {"FFlagInferredCrashReportSynchronous", "False"},
    {"InferredCrashReportToBacktraceHundredthPercent", "0"},
    {"DFIntInferredCrashReportToBacktraceHundredthPercent", "0"},
    {"InferredCrashReportToBacktraceThrottleHundredthsPercentage", "0"},
    {"DFIntInferredCrashReportToBacktraceThrottleHundredthsPercentage", "0"},
    {"InferredCrashReportBacktraceToken", ""},
    {"DFStringInferredCrashReportBacktraceToken", ""},
    {"InferredCrashReportBacktraceTokenSync", ""},
    {"DFStringInferredCrashReportBacktraceTokenSync", ""},
    {"DFFlagObtainAndroidInferredCrashExitLog", "False"},
    {"DFFlagStoreUniqueIdInferredCrashSystem", "False"},
    {"FFlagLuaAppInferredCrashReportOnStateChange", "False"},
    {"FFlagVideoSessionTrackingOnInferredCrash", "False"},
    {"SkipReportingIsolatedProcessAsInferredCrash", "True"},

    // ---- Crash reporting: isolated ads -------------------------------
    {"FFlagEnableIsolatedAdsBacktrace", "False"},
    {"FFlagEnableIsolatedAdsBacktraceAnrDetection", "False"},
    {"FIntIsolatedAdsBacktraceCrashUploadPercent", "0"},
    {"FIntIsolatedAdsBacktraceAnrUploadPercent", "0"},

    // ---- Analytics / event ingest ------------------------------------
    {"FFlagEnableAnalyticsService", "False"},
    {"DFFlagEnableAnalyticsService", "False"},
    {"FFlagAnalyticsServiceEnabled", "False"},
    {"DFFlagAnalyticsServiceEnabled", "False"},
    {"FFlagEnableAnalytics", "False"},
    {"DFFlagEnableAnalytics", "False"},
    {"FFlagEnableEventsIngest", "False"},
    {"DFFlagEnableEventsIngest", "False"},
    {"FStringAnalyticsServiceUrl", ""},
    {"DFStringAnalyticsServiceUrl", ""},
    {"FStringRobloxAnalyticsUrl", ""},
    {"DFStringRobloxAnalyticsUrl", ""},
    {"FStringEventsIngestBaseUrl", ""},
    {"DFStringEventsIngestBaseUrl", ""},
    {"FStringRobloxEventIngestUrl", ""},
    {"DFStringRobloxEventIngestUrl", ""},
    {"FIntAnalyticsHundredthsPercentage", "0"},
    {"DFIntAnalyticsHundredthsPercentage", "0"},

    // ---- Ephemeral counters -----------------------------------------
    {"FFlagEnableEphemeralCounters", "False"},
    {"DFFlagEnableEphemeralCounters", "False"},
    {"FFlagEnableCountersService", "False"},
    {"DFFlagEnableCountersService", "False"},

    // ---- Session reports --------------------------------------------
    {"FFlagEnableSessionReport", "False"},
    {"DFFlagEnableSessionReport", "False"},
    {"FFlagEnableSessionReport2", "False"},
    {"DFFlagEnableSessionReport2", "False"},
    {"FFlagEnableSessionTracking", "False"},
    {"DFFlagEnableSessionTracking", "False"},
    {"FIntSessionReportIntervalSeconds", "0"},
    {"DFIntSessionReportIntervalSeconds", "0"},

    // ---- Performance stats / client perf ----------------------------
    {"FFlagEnablePerformanceStats", "False"},
    {"DFFlagEnablePerformanceStats", "False"},
    {"FIntPerformanceStatsHundredthsPercentage", "0"},
    {"DFIntPerformanceStatsHundredthsPercentage", "0"},
    {"FIntPerformanceStatsSampleRate", "0"},
    {"DFIntPerformanceStatsSampleRate", "0"},
    {"FFlagClientPerfMetricsEnabled", "False"},
    {"DFFlagClientPerfMetricsEnabled", "False"},
    {"FFlagClientPerfEnabled", "False"},
    {"DFFlagClientPerfEnabled", "False"},
    {"FStringClientPerfUploadUrl", ""},
    {"DFStringClientPerfUploadUrl", ""},
    {"FIntClientPerfUploadHundredthsPercentage", "0"},
    {"DFIntClientPerfUploadHundredthsPercentage", "0"},

    // ---- Diag reporter ----------------------------------------------
    {"FFlagEnableDiagReporter", "False"},
    {"DFFlagEnableDiagReporter", "False"},
    {"FFlagUseRobloxDiag", "False"},
    {"DFFlagUseRobloxDiag", "False"},
    {"FFlagEnableRobloxDiagSendReport", "False"},
    {"DFFlagEnableRobloxDiagSendReport", "False"},
    {"FStringDiagUploadUrl", ""},
    {"DFStringDiagUploadUrl", ""},
    {"FStringRobloxDiagUploadUrl", ""},
    {"DFStringRobloxDiagUploadUrl", ""},

    // ---- Generic telemetry / metrics --------------------------------
    {"FFlagEnableTelemetry", "False"},
    {"DFFlagEnableTelemetry", "False"},
    {"FFlagEnablePerformanceTelemetry", "False"},
    {"DFFlagEnablePerformanceTelemetry", "False"},
    {"FIntPerformanceTelemetrySampleRate", "0"},
    {"DFIntPerformanceTelemetrySampleRate", "0"},
    {"FStringTelemetryUrl", ""},
    {"DFStringTelemetryUrl", ""},
    {"FStringRobloxTelemetryUrl", ""},
    {"DFStringRobloxTelemetryUrl", ""},
    {"FStringRobloxMetricsUrl", ""},
    {"DFStringRobloxMetricsUrl", ""},
    {"FIntTelemetrySendInterval", "0"},
    {"DFIntTelemetrySendInterval", "0"},

    // ---- Device identity sharing ------------------------------------
    {"FFlagShareDeviceInfo", "False"},
    {"DFFlagShareDeviceInfo", "False"},
    {"FFlagShareDeviceId", "False"},
    {"DFFlagShareDeviceId", "False"},
    {"FFlagEnableDeviceTelemetry", "False"},
    {"DFFlagEnableDeviceTelemetry", "False"},

    // ---- Client status reporting ------------------------------------
    {"FFlagEnableClientStatusReporting", "False"},
    {"DFFlagEnableClientStatusReporting", "False"},
    {"FIntClientStatusReportingRateHundredthsPercentage", "0"},
    {"DFIntClientStatusReportingRateHundredthsPercentage", "0"},

    // ---- Points / engagement ----------------------------------------
    {"FFlagEnablePointsService", "False"},
    {"DFFlagEnablePointsService", "False"},
    {"FFlagEnableUserFeedbackIngest", "False"},
    {"DFFlagEnableUserFeedbackIngest", "False"},

    // ---- Game join analytics ----------------------------------------
    {"FFlagEnableGameJoinAnalytics", "False"},
    {"DFFlagEnableGameJoinAnalytics", "False"},
    {"FIntGameJoinAnalyticsRateHundredthsPercentage", "0"},
    {"DFIntGameJoinAnalyticsRateHundredthsPercentage", "0"},

    // ---- Login reporting --------------------------------------------
    {"FFlagReportPlayerLogin", "False"},
    {"DFFlagReportPlayerLogin", "False"},

    // ---- Data sharing / privacy -------------------------------------
    {"FFlagEnableDataSharing", "False"},
    {"DFFlagEnableDataSharing", "False"},
};

bool HasPrefix(std::string_view value, std::string_view prefix) {
  return value.size() >= prefix.size() &&
         value.substr(0, prefix.size()) == prefix;
}

bool IsFastVariable(std::string_view name) {
  constexpr std::string_view kPrefixes[] = {
      "DFFlag", "DFInt", "DFString", "FFlag", "FInt", "FString",
  };
  for (const std::string_view prefix : kPrefixes) {
    if (HasPrefix(name, prefix)) {
      return true;
    }
  }
  return false;
}

bool ParseOverrideObject(std::string_view base_json, std::string_view label,
                         nlohmann::json* overrides, std::string* error) {
  *overrides = nlohmann::json::parse(base_json.empty() ? "{}" : base_json,
                                     nullptr, false, true);
  if (!overrides->is_discarded() && overrides->is_object()) {
    return true;
  }
  if (error != nullptr) {
    *error = std::string(label) + " must be a JSON object";
  }
  return false;
}

}  // namespace

bool MergeCrashReportClientSettingsOverrides(std::string_view base_json,
                                             std::string* merged_json,
                                             std::string* error) {
  if (merged_json == nullptr) {
    if (error != nullptr) {
      *error = "crash-report client-settings output is required";
    }
    return false;
  }

  nlohmann::json overrides;
  if (!ParseOverrideObject(base_json, "client-settings overrides", &overrides,
                           error)) {
    return false;
  }

  for (const ClientSetting& setting : kCrashReportSettings) {
    overrides[std::string(setting.name)] = std::string(setting.value);
  }
  *merged_json = overrides.dump();
  return true;
}

bool MergeCrashReportFastFlagsOverrides(std::string_view base_json,
                                        std::string* merged_json,
                                        std::string* error) {
  if (merged_json == nullptr) {
    if (error != nullptr) {
      *error = "crash-report fast-flags output is required";
    }
    return false;
  }

  nlohmann::json overrides;
  if (!ParseOverrideObject(base_json, "fast-flags overrides", &overrides,
                           error)) {
    return false;
  }
  for (const ClientSetting& setting : kCrashReportSettings) {
    if (IsFastVariable(setting.name)) {
      overrides[std::string(setting.name)] = std::string(setting.value);
    }
  }
  *merged_json = overrides.dump();
  return true;
}

}  // namespace runtime
}  // namespace mocktail
