#pragma once

#include <string>

namespace atdd::config {

struct Features {
    bool renderUnlock = false;
    bool presentationLimiter = false;
    bool cameraInterpolation = false;
    bool handsRootInterpolation = false;
    bool worldRootInterpolation = false;
    bool handsPoseInterpolation = false;
    bool worldPoseInterpolation = false;
    // Subordinate to WorldPoseInterpolation. Kept enabled by default so older
    // INIs retain articulated-prop/ragdoll smoothing unless explicitly isolated.
    bool ragdollPoseInterpolation = true;
    bool particleInterpolation = false;
    bool imageTrailTiming = false;
    bool mouseOverlay = false;
};

enum class SessionMode {
    off,
    record, // record input from the save the session loads
    play,   // replay a recording unattended
    idle,   // load, stand still for Seconds, quit (frame-time baselines)
};

struct SessionSettings {
    SessionMode mode = SessionMode::off;
    std::wstring outputDir;
    std::wstring recordingPath;
    bool autoLoad = true;          // continue the newest save from the main menu
    bool unattended = true;        // report focus to the game, ignore live input
    bool quitWhenDone = true;
    unsigned int menuDelayTicks = 180;
    unsigned int seconds = 60;     // idle length; record limit
    unsigned int startupTimeoutSeconds = 180;
    unsigned int captureAtTick = 0;  // burst capture from this session tick (0: off)
    unsigned int captureFrames = 90;
};

struct Settings {
    bool enabled = true;
    bool diagnostics = true;
    bool telemetryEnabled = true;
    bool motionTraceEnabled = false;
    unsigned int telemetryReportIntervalSeconds = 5;
    Features features{};
    unsigned int targetFps = 0;
    bool frameTraceEnabled = false;
    std::wstring frameTracePath;   // empty: beside the ASI, or the session folder
    bool earlyPresent = false;     // Phase 0b: present right after the frame
    bool census = false;           // [Probe] Census: GL and GL-layer calls by phase
    bool renderThread = false;     // [RenderThread] Enabled
    unsigned int renderThreadStableFrames = 120;
    bool asyncPresent = true;      // [RenderThread] AsyncPresent
    SessionSettings session{};
    std::wstring overlayPath;
};

struct LoadResult {
    bool ok = false;
    Settings settings{};
    std::wstring error;
};

[[nodiscard]] LoadResult Load(const std::wstring& path);
[[nodiscard]] bool AnyBehavioralFeatureEnabled(const Features& features);

} // namespace atdd::config
