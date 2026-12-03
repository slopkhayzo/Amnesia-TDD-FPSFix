#include "config.h"

#include <Windows.h>

#include <algorithm>
#include <cerrno>
#include <cwchar>
#include <cwctype>
#include <string_view>

namespace atdd::config {
namespace {

constexpr wchar_t kMissingValue[] = L"{7C190868-382E-4A3F-BB29-MISSING}";

std::wstring TrimAndLower(std::wstring value) {
    const auto isNotSpace = [](const wchar_t ch) { return std::iswspace(ch) == 0; };
    const auto first = std::find_if(value.begin(), value.end(), isNotSpace);
    const auto last = std::find_if(value.rbegin(), value.rend(), isNotSpace).base();
    if (first >= last) {
        return {};
    }

    std::wstring normalized(first, last);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](const wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return normalized;
}

// Optional overlay INI named by AMNESIATDD_FPSFIX_OVERLAY. Its keys win over
// the sibling INI, so test sessions can change settings without editing the
// installed file.
std::wstring g_overlayPath;

bool ReadValueFrom(const std::wstring& path,
                   const wchar_t* section,
                   const wchar_t* key,
                   std::wstring& value) {
    wchar_t buffer[512]{};
    const DWORD copied = GetPrivateProfileStringW(
        section, key, kMissingValue, buffer, static_cast<DWORD>(std::size(buffer)), path.c_str());
    if (copied == 0 || std::wstring_view(buffer) == kMissingValue) {
        return false;
    }
    value.assign(buffer, copied);
    return true;
}

bool ReadValue(const std::wstring& path,
               const wchar_t* section,
               const wchar_t* key,
               std::wstring& value) {
    if (!g_overlayPath.empty() && ReadValueFrom(g_overlayPath, section, key, value)) {
        return true;
    }
    return ReadValueFrom(path, section, key, value);
}

std::wstring Trim(const std::wstring& value) {
    const auto isNotSpace = [](const wchar_t ch) { return std::iswspace(ch) == 0; };
    const auto first = std::find_if(value.begin(), value.end(), isNotSpace);
    const auto last = std::find_if(value.rbegin(), value.rend(), isNotSpace).base();
    return first >= last ? std::wstring{} : std::wstring(first, last);
}

void ReadString(const std::wstring& path, const wchar_t* section, const wchar_t* key,
                std::wstring& value) {
    std::wstring raw;
    value = ReadValue(path, section, key, raw) ? Trim(raw) : std::wstring{};
}

bool ParseBool(const std::wstring& raw, bool& value) {
    const std::wstring normalized = TrimAndLower(raw);
    if (normalized == L"1" || normalized == L"true" || normalized == L"yes" ||
        normalized == L"on") {
        value = true;
        return true;
    }
    if (normalized == L"0" || normalized == L"false" || normalized == L"no" ||
        normalized == L"off") {
        value = false;
        return true;
    }
    return false;
}

bool ReadBool(const std::wstring& path,
              const wchar_t* section,
              const wchar_t* key,
              const bool defaultValue,
              bool& value,
              std::wstring& error) {
    std::wstring raw;
    if (!ReadValue(path, section, key, raw)) {
        value = defaultValue;
        return true;
    }
    if (ParseBool(raw, value)) {
        return true;
    }
    error = L"Invalid boolean value for [" + std::wstring(section) + L"] " + key + L": " + raw;
    return false;
}

bool ReadTargetFps(const std::wstring& path, unsigned int& value, std::wstring& error) {
    std::wstring raw;
    if (!ReadValue(path, L"Timing", L"TargetFPS", raw)) {
        value = 0;
        return true;
    }

    const std::wstring normalized = TrimAndLower(raw);
    if (normalized.empty() || normalized.front() == L'-') {
        error = L"Invalid [Timing] TargetFPS: " + raw;
        return false;
    }

    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(normalized.c_str(), &end, 10);
    if (errno == ERANGE || end == normalized.c_str() || *end != L'\0' || parsed > 1000UL) {
        error = L"Invalid [Timing] TargetFPS (expected 0..1000): " + raw;
        return false;
    }
    value = static_cast<unsigned int>(parsed);
    return true;
}

bool ReadBoundedUnsigned(const std::wstring& path,
                         const wchar_t* section,
                         const wchar_t* key,
                         const unsigned int defaultValue,
                         const unsigned int minimum,
                         const unsigned int maximum,
                         unsigned int& value,
                         std::wstring& error) {
    std::wstring raw;
    if (!ReadValue(path, section, key, raw)) {
        value = defaultValue;
        return true;
    }

    const std::wstring normalized = TrimAndLower(raw);
    if (normalized.empty() || normalized.front() == L'-') {
        error = L"Invalid unsigned value for [" + std::wstring(section) + L"] " + key +
                L": " + raw;
        return false;
    }

    errno = 0;
    wchar_t* end = nullptr;
    const bool hex = normalized.size() > 2 && normalized[0] == L'0' && normalized[1] == L'x';
    const wchar_t* digits = normalized.c_str() + (hex ? 2 : 0);
    const unsigned long parsed = std::wcstoul(digits, &end, hex ? 16 : 10);
    if (errno == ERANGE || end == digits || *end != L'\0' ||
        parsed < minimum || parsed > maximum) {
        error = L"Out-of-range value for [" + std::wstring(section) + L"] " + key +
                L" (expected " + std::to_wstring(minimum) + L".." +
                std::to_wstring(maximum) + L"): " + raw;
        return false;
    }
    value = static_cast<unsigned int>(parsed);
    return true;
}

bool ReadSession(const std::wstring& path, SessionSettings& session, std::wstring& error) {
    std::wstring mode;
    ReadString(path, L"Session", L"Mode", mode);
    mode = TrimAndLower(mode);
    if (mode.empty() || mode == L"off") {
        session.mode = SessionMode::off;
    } else if (mode == L"record") {
        session.mode = SessionMode::record;
    } else if (mode == L"play") {
        session.mode = SessionMode::play;
    } else if (mode == L"idle") {
        session.mode = SessionMode::idle;
    } else {
        error = L"Invalid [Session] Mode (off, record, play, idle): " + mode;
        return false;
    }
    ReadString(path, L"Session", L"OutputDir", session.outputDir);
    ReadString(path, L"Session", L"Recording", session.recordingPath);
    if (session.mode != SessionMode::off && session.outputDir.empty()) {
        error = L"[Session] OutputDir is required when a session is active";
        return false;
    }
    if ((session.mode == SessionMode::record || session.mode == SessionMode::play) &&
        session.recordingPath.empty()) {
        error = L"[Session] Recording is required for record and play sessions";
        return false;
    }
    return ReadBool(path, L"Session", L"AutoLoad", true, session.autoLoad, error) &&
           ReadBool(path, L"Session", L"Unattended", session.mode != SessionMode::record,
                    session.unattended, error) &&
           ReadBool(path, L"Session", L"QuitWhenDone", session.mode != SessionMode::record,
                    session.quitWhenDone, error) &&
           ReadBoundedUnsigned(path, L"Session", L"MenuDelayTicks", 180, 1, 36000,
                               session.menuDelayTicks, error) &&
           ReadBoundedUnsigned(path, L"Session", L"Seconds", 60, 1, 36000,
                               session.seconds, error) &&
           ReadBoundedUnsigned(path, L"Session", L"StartupTimeoutSeconds", 180, 10, 3600,
                               session.startupTimeoutSeconds, error) &&
           ReadBoundedUnsigned(path, L"Session", L"CaptureAtTick", 0, 0, 10000000,
                               session.captureAtTick, error) &&
           ReadBoundedUnsigned(path, L"Session", L"CaptureFrames", 90, 1, 1000,
                               session.captureFrames, error) &&
           ReadBoundedUnsigned(path, L"Session", L"CaptureEveryTicks", 0, 0, 1000000,
                               session.captureEveryTicks, error);
}

} // namespace

LoadResult Load(const std::wstring& path) {
    LoadResult result{};
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        result.error = L"Configuration file not found: " + path;
        return result;
    }

    auto& settings = result.settings;
    wchar_t overlay[MAX_PATH]{};
    const DWORD overlayLength = GetEnvironmentVariableW(
        L"AMNESIATDD_FPSFIX_OVERLAY", overlay, static_cast<DWORD>(std::size(overlay)));
    if (overlayLength > 0 && overlayLength < std::size(overlay)) {
        if (GetFileAttributesW(overlay) == INVALID_FILE_ATTRIBUTES) {
            result.error = L"Overlay INI named by AMNESIATDD_FPSFIX_OVERLAY not found: " +
                           std::wstring(overlay);
            return result;
        }
        g_overlayPath = overlay;
        settings.overlayPath = overlay;
    }
    if (!ReadBool(path, L"General", L"Enabled", true, settings.enabled, result.error) ||
        !ReadBool(path, L"General", L"Diagnostics", true, settings.diagnostics, result.error) ||
        !ReadBool(path, L"Telemetry", L"Enabled", true,
                  settings.telemetryEnabled, result.error) ||
        !ReadBool(path, L"Telemetry", L"MotionTrace", false,
                  settings.motionTraceEnabled, result.error) ||
        !ReadBoundedUnsigned(path, L"Telemetry", L"ReportIntervalSeconds", 5, 1, 60,
                             settings.telemetryReportIntervalSeconds, result.error) ||
        !ReadBool(path, L"Features", L"RenderUnlock", false,
                  settings.features.renderUnlock, result.error) ||
        !ReadBool(path, L"Features", L"PresentationLimiter", false,
                  settings.features.presentationLimiter, result.error) ||
        !ReadBool(path, L"Features", L"CameraInterpolation", false,
                  settings.features.cameraInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"HandsRootInterpolation", false,
                  settings.features.handsRootInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"WorldRootInterpolation", false,
                  settings.features.worldRootInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"HandsPoseInterpolation", false,
                  settings.features.handsPoseInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"WorldPoseInterpolation", false,
                  settings.features.worldPoseInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"RagdollPoseInterpolation", true,
                  settings.features.ragdollPoseInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"ParticleInterpolation", false,
                  settings.features.particleInterpolation, result.error) ||
        !ReadBool(path, L"Features", L"ImageTrailTiming", false,
                  settings.features.imageTrailTiming, result.error) ||
        !ReadBool(path, L"Features", L"MouseOverlay", false,
                  settings.features.mouseOverlay, result.error) ||
        !ReadTargetFps(path, settings.targetFps, result.error) ||
        !ReadBool(path, L"Telemetry", L"FrameTrace", false,
                  settings.frameTraceEnabled, result.error) ||
        !ReadBool(path, L"Experimental", L"EarlyPresent", true,
                  settings.earlyPresent, result.error) ||
        !ReadBool(path, L"Probe", L"Census", false, settings.census, result.error) ||
        !ReadBool(path, L"RenderThread", L"Enabled", true, settings.renderThread,
                  result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"StableFrames", 120, 1, 100000,
                             settings.renderThreadStableFrames, result.error) ||
        !ReadBool(path, L"RenderThread", L"FinishOnMove", false,
                  settings.renderThreadFinishOnMove, result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"PumpWhileWaiting", 1, 0, 2,
                             settings.renderThreadPumpWhileWaiting, result.error) ||
        !ReadBool(path, L"RenderThread", L"HiddenUploadWindow", true,
                  settings.renderThreadHiddenUploadWindow, result.error) ||
        !ReadBool(path, L"RenderThread", L"FreshQueriesAfterMove", true,
                  settings.renderThreadFreshQueries, result.error) ||
        !ReadBool(path, L"RenderThread", L"MarshalMainGl", true,
                  settings.renderThreadMarshalMainGl, result.error) ||
        !ReadBool(path, L"RenderThread", L"MarshalGlu", true,
                  settings.renderThreadMarshalGlu, result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"UploadSync", 2, 0, 2,
                             settings.renderThreadUploadSync, result.error) ||
        !ReadBool(path, L"RenderThread", L"ReuseOcclusion", false,
                  settings.renderThreadReuseOcclusion, result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"ReuseOcclusionAfterUs", 100, 0, 5000,
                             settings.renderThreadReuseOcclusionAfterUs, result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"StressMoves", 0, 0, 100000,
                             settings.renderThreadStressMoves, result.error) ||
        !ReadBool(path, L"RenderThread", L"AsyncPresent", true, settings.asyncPresent,
                  result.error) ||
        !ReadBool(path, L"RenderThread", L"Overlap", true, settings.overlap, result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"OverlapWaitAtMessage", 0, 0, 6,
                             settings.overlapWaitAtMessage, result.error) ||
        !ReadBoundedUnsigned(path, L"RenderThread", L"OverlapWaitAtRva", 0, 0, 0x10000000,
                             settings.overlapWaitAtRva, result.error) ||
        !ReadSession(path, settings.session, result.error)) {
        return result;
    }
    ReadString(path, L"Telemetry", L"FrameTracePath", settings.frameTracePath);

    result.ok = true;
    return result;
}

bool AnyBehavioralFeatureEnabled(const Features& features) {
    return features.renderUnlock || features.presentationLimiter ||
           features.cameraInterpolation || features.handsRootInterpolation ||
           features.worldRootInterpolation || features.handsPoseInterpolation ||
           features.worldPoseInterpolation || features.particleInterpolation ||
           features.imageTrailTiming || features.mouseOverlay;
}

} // namespace atdd::config
