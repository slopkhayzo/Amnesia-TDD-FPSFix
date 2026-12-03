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
    unsigned int captureEveryTicks = 0; // 0: consecutive frames; else one frame per N ticks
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
    bool earlyPresent = true;      // Phase 0b: present right after the frame
    bool census = false;           // [Probe] Census: GL and GL-layer calls by phase
    bool renderThread = true;      // [RenderThread] Enabled
    unsigned int renderThreadStableFrames = 120;
    // [RenderThread] FinishOnMove (diagnostic): glFinish on the game's context
    // before it leaves a thread. It did not prevent the driver hang (a DXGI
    // sent-message deadlock, see render_thread.cpp WaitFor).
    bool renderThreadFinishOnMove = false;
    // [RenderThread] PumpWhileWaiting: what the main thread (the window's thread)
    // does with window messages while it waits for the render thread:
    // 0 = nothing, 1 = messages sent by other threads, 2 = all (what
    // SDL_PumpEvents does: input becomes SDL events for the game's next poll).
    unsigned int renderThreadPumpWhileWaiting = 1;
    // [RenderThread] HiddenUploadWindow: the main thread's upload context is
    // current on a hidden 1x1 window of its own, not on the game window the
    // render thread's context presents to.
    bool renderThreadHiddenUploadWindow = true;
    // [RenderThread] FreshQueriesAfterMove: an occlusion query begun for the
    // first time since the context moved to another thread gets a new GL name.
    // (Reading back a query last issued on the other thread can hang the
    // NVIDIA driver in the first frame after the move.)
    bool renderThreadFreshQueries = true;
    // [RenderThread] MarshalMainGl: GL calls of the main thread run on the render
    // thread instead of moving the context back (gl_marshal.h).
    bool renderThreadMarshalMainGl = true;
    // [RenderThread] MarshalGlu: GLU too (off only to reproduce swapped textures).
    bool renderThreadMarshalGlu = true;
    // [RenderThread] UploadSync: 0 fence every job (CPU wait), 1 fence only
    // after main-thread GL (CPU wait), 2 as 1 with a GPU-side wait.
    unsigned int renderThreadUploadSync = 2;
    // [RenderThread] ReuseOcclusion: a culling query still pending after
    // ReuseOcclusionAfterUs is answered from the node's previous result
    // (occlusion.h). Off by default: may show newly visible objects a frame late.
    bool renderThreadReuseOcclusion = false;
    unsigned int renderThreadReuseOcclusionAfterUs = 100;
    // [RenderThread] StressMoves (diagnostic): move the context back every N
    // frames it spends on the render thread; 0 = off.
    unsigned int renderThreadStressMoves = 0;
    bool asyncPresent = true;      // [RenderThread] AsyncPresent
    bool overlap = true;           // [RenderThread] Overlap
    // [RenderThread] OverlapWaitAtMessage (diagnostic bisect): the tick waits for the
    // frame in flight at the start of updater message 4, 5 or 6; 0 = off.
    unsigned int overlapWaitAtMessage = 0;
    // [RenderThread] OverlapWaitAtRva (diagnostic bisect, build-specific): the tick
    // waits for the frame in flight when it reaches this code address; 0 = off.
    unsigned int overlapWaitAtRva = 0;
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
