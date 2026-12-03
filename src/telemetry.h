#pragma once

#include "config.h"

#include <Windows.h>

#include <string>

namespace atdd::telemetry {

// Development layers added for the render-thread work (plan Phases 0, 0b, 1).
struct Extensions {
    bool frameTrace = false;
    std::wstring frameTracePath;
    bool earlyPresent = true;
    // Holds every frame to at least 1/targetFps, waiting before the frame is
    // drawn (plan Phase 9, on the main thread for now). 0 = off.
    unsigned int limiterTargetFps = 0;
    bool census = false;
    std::wstring censusPath;
    std::wstring crashReportPath;          // render thread: fatal-exception stacks
    bool renderThread = true;               // plan Phase 3 (serial render thread)
    unsigned int renderThreadStableFrames = 120;
    bool renderThreadFinishOnMove = false;
    unsigned int renderThreadPumpWhileWaiting = 1;
    bool renderThreadHiddenUploadWindow = true;
    bool renderThreadFreshQueries = true;
    bool renderThreadMarshalMainGl = true;
    bool renderThreadMarshalGlu = true;
    unsigned int renderThreadUploadSync = 2;
    bool renderThreadReuseOcclusion = false;
    unsigned int renderThreadReuseOcclusionAfterUs = 100;
    unsigned int renderThreadStressMoves = 0;
    bool asyncPresent = true;               // the present overlaps the next pass
    bool overlap = true;                    // the next ticks overlap the render
    unsigned int overlapWaitAtMessage = 0;  // bisect: tick waits at message N
    unsigned int overlapWaitAtRva = 0;      // bisect: tick waits at this code address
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
