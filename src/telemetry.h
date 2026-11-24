#pragma once

#include "config.h"

#include <Windows.h>

#include <string>

namespace atdd::telemetry {

// Development layers added for the render-thread work (plan Phases 0, 0b, 1).
struct Extensions {
    bool frameTrace = false;
    std::wstring frameTracePath;
    bool earlyPresent = false;
    // Holds every frame to at least 1/targetFps, waiting before the frame is
    // drawn (plan Phase 9, on the main thread for now). 0 = off.
    unsigned int limiterTargetFps = 0;
    bool census = false;
    std::wstring censusPath;
    bool renderThread = false;              // plan Phase 3 (serial render thread)
    unsigned int renderThreadStableFrames = 120;
    bool asyncPresent = true;               // the present overlaps the next pass
    config::SessionSettings session{};
};

[[nodiscard]] bool Initialize(HMODULE executable,
                              const Extensions& extensions,
                              bool telemetryEnabled,
                              bool renderUnlockEnabled,
                              bool cameraInterpolationEnabled,
                              bool handsInterpolationEnabled,
                              bool worldInterpolationEnabled,
                              bool handsPoseInterpolationEnabled,
                              bool worldPoseInterpolationEnabled,
                              bool ragdollPoseInterpolationEnabled,
                              bool particleInterpolationEnabled,
                              bool imageTrailTimingEnabled,
                              bool mouseAuditEnabled,
                              bool motionTraceEnabled,
                              const std::wstring& motionTracePath,
                              unsigned int reportIntervalSeconds,
                              std::wstring& error);

} // namespace atdd::telemetry
