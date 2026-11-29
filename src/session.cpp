#include "session.h"

#include "frame_trace.h"
#include "iat_hook.h"
#include "logger.h"
#include "session_recording.h"
#include "target_mapping.h"

#include <MinHook.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace atdd::session {
namespace {

using Mode = config::SessionMode;

using ExitMenuFn = void(__thiscall*)(void* menu, int exitMessage);
using MenuUpdateFn = void(__thiscall*)(void* menu, float step);
using LoadGameFn = void(__thiscall*)(void* saveHandler, const void* path);
using PollEventFn = int(__cdecl*)(void* event);
using GetModStateFn = int(__cdecl*)();
using GetWindowFlagsFn = std::uint32_t(__cdecl*)(void* window);
using SrandFn = void(__cdecl*)(unsigned int seed);

enum class Phase {
    waitingForMenu,
    waitingForLoad,
    startPending,  // the load returned; the session starts with the next tick
    running,
    finishing,     // done; quitting after a short grace period
    done,
};

constexpr int kExitMenuContinueGame = 3;   // eLuxMainMenuExit_ContinueGame
constexpr std::uint32_t kSdlQuit = 0x100;
constexpr std::uint32_t kSdlWindowShown = 0x4;
constexpr std::uint32_t kSdlWindowHidden = 0x8;
constexpr std::uint32_t kSdlWindowMinimized = 0x40;
constexpr std::uint32_t kSdlWindowInputFocus = 0x200;
constexpr std::uint32_t kSdlWindowMouseFocus = 0x400;
constexpr std::uint32_t kGraceTicks = 60;
constexpr float kDriftWarnMeters = 0.25F;
constexpr std::size_t kMouseXOffset = 0x30;
constexpr std::size_t kMouseYOffset = 0x34;

config::SessionSettings g_settings{};
bool g_active = false;
Phase g_phase = Phase::waitingForMenu;
target::SessionMapping g_targets{};

MenuUpdateFn g_originalMenuUpdate = nullptr;
LoadGameFn g_originalLoadGame = nullptr;
PollEventFn g_originalPollEvent = nullptr;
GetModStateFn g_originalGetModState = nullptr;
GetWindowFlagsFn g_originalGetWindowFlags = nullptr;
SrandFn g_srand = nullptr;

void* g_engine = nullptr;
bool g_inTick = false;
std::uint64_t g_sessionTick = 0;
std::uint64_t g_menuTicks = 0;
std::uint32_t g_graceTicks = 0;
ULONGLONG g_startedAt = 0;

// Recording.
std::vector<std::uint8_t> g_buffer;
HANDLE g_recordFile = INVALID_HANDLE_VALUE;
TickInput g_current{};
std::uint32_t g_markers = 0;
bool g_stopRequested = false;

// Playback (and idle: empty ticks).
std::vector<TickInput> g_ticks;
std::size_t g_eventIndex = 0;
bool g_liveDrained = false;
std::size_t g_recIndex = 0;              // the recorded tick being replayed
const TickInput* g_fed = nullptr;        // replayed this tick; nullptr while holding
std::vector<SdlEventBytes> g_tickEvents; // events served this tick
std::vector<SdlEventBytes> g_carry;      // key events of skipped recorded ticks
std::uint32_t g_heldModState = 0;
bool g_align = false;                    // the recording has camera samples
bool g_livePrevValid = false;
bool g_haveLivePrev = false;
std::uint64_t g_heldTicks = 0;
std::uint64_t g_skippedTicks = 0;
std::uint64_t g_holdRun = 0;
double g_driftSum = 0.0;
float g_driftMax = 0.0F;
std::uint64_t g_driftSamples = 0;
std::int64_t g_firstDriftTick = -1;

HANDLE g_trackFile = INVALID_HANDLE_VALUE;

const wchar_t* ModeName(const Mode mode) {
    switch (mode) {
    case Mode::record: return L"record";
    case Mode::play: return L"play";
    case Mode::idle: return L"idle";
    case Mode::off: break;
    }
    return L"off";
}

void Info(const std::wstring& text) {
    log::Write(log::Level::info, L"Session: " + text);
}

void Warn(const std::wstring& text) {
    log::Write(log::Level::warning, L"Session: " + text);
}

void WriteAll(const HANDLE file, const void* data, const std::size_t size) {
    DWORD written = 0;
    if (file != INVALID_HANDLE_VALUE && size > 0) {
        WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr);
    }
}

void FlushRecordBuffer() {
    WriteAll(g_recordFile, g_buffer.data(), g_buffer.size());
    g_buffer.clear();
}

bool g_quitRequested = false;

void Quit(const wchar_t* reason) {
    Info(std::wstring(L"quitting the game (") + reason + L")");
    g_quitRequested = true;
    if (g_engine != nullptr) {
        // cEngine::mbGameIsDone (+0x00); the main loop tests it every pass.
        *static_cast<volatile std::uint8_t*>(g_engine) = 1;
    }
    g_phase = Phase::done;
}

void BeginFinishing() {
    if (g_settings.quitWhenDone) {
        g_phase = Phase::finishing;
        g_graceTicks = kGraceTicks;
    } else {
        g_phase = Phase::done;
    }
}

void FinishRecording(const wchar_t* why) {
    FlushRecordBuffer();
    if (g_recordFile != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_recordFile);
        CloseHandle(g_recordFile);
        g_recordFile = INVALID_HANDLE_VALUE;
    }
    Info(std::wstring(L"recording finished (") + why + L"): " +
         std::to_wstring(g_sessionTick) + L" ticks, " + std::to_wstring(g_markers) +
         L" markers -> " + g_settings.recordingPath);
    BeginFinishing();
}

void FinishPlayback() {
    wchar_t text[320]{};
    std::swprintf(text, std::size(text),
                  L"playback finished: %llu recorded ticks in %llu ticks (%llu held, %llu "
                  L"skipped); camera drift mean %.3f m, max %.3f m over %llu samples; first "
                  L"recorded tick beyond %.2f m: %lld",
                  static_cast<unsigned long long>(g_recIndex),
                  static_cast<unsigned long long>(g_sessionTick),
                  static_cast<unsigned long long>(g_heldTicks),
                  static_cast<unsigned long long>(g_skippedTicks),
                  g_driftSamples > 0 ? g_driftSum / static_cast<double>(g_driftSamples) : 0.0,
                  static_cast<double>(g_driftMax),
                  static_cast<unsigned long long>(g_driftSamples),
                  static_cast<double>(kDriftWarnMeters),
                  static_cast<long long>(g_firstDriftTick));
    Info(text);
    BeginFinishing();
}

void WriteTrack(const std::uint64_t tick, const CameraSample& camera, const float drift) {
    if (g_trackFile == INVALID_HANDLE_VALUE) return;
    char line[200];
    const int length = std::snprintf(
        line, sizeof(line), "%llu,%d,%.4f,%.4f,%.4f,%.5f,%.5f,%.4f,%u\n",
        static_cast<unsigned long long>(tick), camera.valid ? 1 : 0,
        static_cast<double>(camera.x), static_cast<double>(camera.y),
        static_cast<double>(camera.z), static_cast<double>(camera.yaw),
        static_cast<double>(camera.pitch), static_cast<double>(drift), g_markers);
    if (length > 0) {
        WriteAll(g_trackFile, line, static_cast<std::size_t>(length));
    }
}

CameraSample ToSample(const camera::Pose* pose) {
    CameraSample sample{};
    if (pose != nullptr) {
        sample.valid = std::isfinite(pose->position.x) && std::isfinite(pose->position.y) &&
                       std::isfinite(pose->position.z);
        sample.x = pose->position.x;
        sample.y = pose->position.y;
        sample.z = pose->position.z;
        sample.yaw = pose->yaw;
        sample.pitch = pose->pitch;
    }
    return sample;
}

bool IsLiveInputEvent(const std::uint8_t* event) {
    std::uint32_t type = 0;
    std::memcpy(&type, event, sizeof(type));
    // Keyboard 0x300-0x3FF, mouse 0x400-0x4FF, joystick/controller 0x600-0x6FF,
    // touch and gestures 0x700-0x8FF.
    return (type >= 0x300 && type < 0x500) || (type >= 0x600 && type < 0x900);
}

// Chooses the recorded tick this live tick replays. A recorded tick r began in
// the state its predecessor ended in (gameplay when r-1 has a camera sample).
// Phases whose length follows the wall clock, such as the load screen after a
// map change (its time is reading time minus the measured load time), can end
// on different ticks: the replay then holds with no input while the game is
// still where the recording had already left, or skips recorded ticks (keeping
// their key events) while the recording still was where the game has left.
void SelectPlaybackTick() {
    g_fed = nullptr;
    g_tickEvents.clear();
    g_eventIndex = 0;
    g_liveDrained = false;
    std::uint64_t skipped = 0;
    while (g_recIndex < g_ticks.size()) {
        const bool recordedPrevious =
            g_recIndex == 0 ? g_livePrevValid : g_ticks[g_recIndex - 1].camera.valid;
        if (!g_align || !g_haveLivePrev || recordedPrevious == g_livePrevValid) {
            g_fed = &g_ticks[g_recIndex];
            break;
        }
        if (!g_livePrevValid) {
            break; // hold
        }
        const auto& events = g_ticks[g_recIndex].events;
        g_carry.insert(g_carry.end(), events.begin(), events.end());
        ++g_recIndex;
        ++skipped;
    }
    if (skipped > 0) {
        g_skippedTicks += skipped;
        Info(L"resynchronized: skipped " + std::to_wstring(skipped) +
             L" recorded ticks up to recorded tick " + std::to_wstring(g_recIndex) +
             L" (the game left a loading phase sooner than in the recording)");
    }
    if (g_fed == nullptr) {
        if (g_recIndex < g_ticks.size()) {
            ++g_heldTicks;
            ++g_holdRun;
        } else {
            FinishPlayback();
        }
        return;
    }
    if (g_holdRun > 0) {
        Info(L"resynchronized: held " + std::to_wstring(g_holdRun) +
             L" ticks before recorded tick " + std::to_wstring(g_recIndex) +
             L" (a loading phase lasted longer than in the recording)");
        g_holdRun = 0;
    }
    g_tickEvents.swap(g_carry);
    g_carry.clear();
    g_tickEvents.insert(g_tickEvents.end(), g_fed->events.begin(), g_fed->events.end());
    g_heldModState = g_fed->modState;
}

bool Replaying() {
    return g_phase == Phase::running && (g_settings.mode == Mode::play ||
                                         g_settings.mode == Mode::idle);
}

// --- hooks ----------------------------------------------------------------

void __fastcall MenuUpdateDetour(void* self, void*, const float step) {
    if (g_active && g_settings.autoLoad && g_phase == Phase::waitingForMenu && self != nullptr) {
        ++g_menuTicks;
        if (g_menuTicks >= g_settings.menuDelayTicks) {
            g_phase = Phase::waitingForLoad;
            Info(L"main menu up for " + std::to_wstring(g_menuTicks) +
                 L" ticks; continuing the newest save");
            reinterpret_cast<ExitMenuFn>(g_targets.mainMenuExitMenu)(self,
                                                                    kExitMenuContinueGame);
        }
    }
    g_originalMenuUpdate(self, step);
}

// The game's tWString (VS2010 std::wstring, x86): 8 inline wchar_t at +0x00,
// or a heap pointer there once capacity (+0x14) reaches 8; size at +0x10.
bool ReadGameWideString(const void* text, std::wstring& value) {
    if (text == nullptr) return false;
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(text, &memory, sizeof(memory)) != sizeof(memory) ||
        memory.State != MEM_COMMIT) {
        return false;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(text);
    std::uint32_t size = 0;
    std::uint32_t capacity = 0;
    std::memcpy(&size, bytes + 0x10, 4);
    std::memcpy(&capacity, bytes + 0x14, 4);
    if (size == 0 || size > capacity || capacity > 32767) return false;
    const wchar_t* data = reinterpret_cast<const wchar_t*>(bytes);
    if (capacity >= 8) {
        std::memcpy(&data, bytes, sizeof(data));
        if (data == nullptr ||
            VirtualQuery(data, &memory, sizeof(memory)) != sizeof(memory) ||
            memory.State != MEM_COMMIT) {
            return false;
        }
    }
    value.assign(data, size);
    return true;
}

std::wstring SaveCopyPath() {
    std::wstring path = g_settings.recordingPath;
    const std::size_t dot = path.find_last_of(L'.');
    const std::size_t slash = path.find_last_of(L"\\/");
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        path.resize(dot);
    }
    return path + L".sav";
}

// Record sessions start from whichever save the game loads; keep a copy next
// to the recording so playback can continue from exactly that save.
void BackUpLoadedSave(const void* pathString) {
    std::wstring source;
    if (!ReadGameWideString(pathString, source) || source.size() < 5 ||
        _wcsicmp(source.c_str() + source.size() - 4, L".sav") != 0) {
        Warn(L"could not read the path of the save being loaded; no copy kept");
        return;
    }
    const std::wstring target = SaveCopyPath();
    if (CopyFileW(source.c_str(), target.c_str(), FALSE)) {
        Info(L"save " + source + L" copied to " + target);
    } else {
        Warn(L"could not copy the save " + source + L" (Win32 error " +
             std::to_wstring(GetLastError()) + L")");
    }
}

void __fastcall LoadGameDetour(void* self, void*, const void* path) {
    if (!g_active) {
        g_originalLoadGame(self, path);
        return;
    }
    const bool starts = g_phase == Phase::waitingForLoad ||
                        (g_phase == Phase::waitingForMenu && !g_settings.autoLoad);
    if (starts && g_settings.mode == Mode::record) {
        BackUpLoadedSave(path);
    }
    // Loads draw on rand() (randomized animation starts); seed them the same
    // way in every session.
    if (g_srand != nullptr) {
        g_srand(kLoadSeed);
    }
    Info(L"save load started");
    g_originalLoadGame(self, path);
    if (starts) {
        g_phase = Phase::startPending;
        Info(L"save loaded; the session starts with the next tick");
    } else {
        Warn(L"a save was loaded during the session; the session no longer matches");
    }
}

int __cdecl PollEventDetour(void* event) {
    if (g_active && Replaying() && g_inTick && event != nullptr) {
        if (!g_liveDrained) {
            std::uint8_t discard[64]{};
            while (g_originalPollEvent(discard) != 0) {
                std::uint32_t type = 0;
                std::memcpy(&type, discard, sizeof(type));
                if (type == kSdlQuit) {
                    Warn(L"window close requested during playback; ignored");
                }
            }
            g_liveDrained = true;
        }
        if (g_eventIndex < g_tickEvents.size()) {
            std::memcpy(event, g_tickEvents[g_eventIndex].data(), kSdlEventSize);
            ++g_eventIndex;
            return 1;
        }
        return 0;
    }

    int result = g_originalPollEvent(event);
    if (!g_active || event == nullptr) {
        return result;
    }
    if (g_settings.unattended && !Replaying()) {
        // Unattended before the session starts: keep the user's keys and
        // clicks away from the menu.
        while (result != 0 && IsLiveInputEvent(static_cast<const std::uint8_t*>(event))) {
            result = g_originalPollEvent(event);
        }
    }
    if (result != 0 && g_settings.mode == Mode::record && g_phase == Phase::running &&
        g_inTick) {
        SdlEventBytes bytes{};
        std::memcpy(bytes.data(), event, kSdlEventSize);
        const std::int32_t scancode = KeyDownScancode(bytes);
        if (scancode == kSdlScancodeF11) {
            g_stopRequested = true;
        } else if (scancode == kSdlScancodeF9) {
            ++g_markers;
            Info(L"marker " + std::to_wstring(g_markers) + L" at tick " +
                 std::to_wstring(g_sessionTick));
        }
        g_current.events.push_back(bytes);
    }
    return result;
}

int __cdecl GetModStateDetour() {
    if (g_active && Replaying() && g_inTick) {
        return static_cast<int>(g_fed != nullptr ? g_fed->modState : g_heldModState);
    }
    const int value = g_originalGetModState();
    if (g_active && g_settings.mode == Mode::record && g_phase == Phase::running && g_inTick) {
        g_current.modState = static_cast<std::uint32_t>(value);
    }
    return value;
}

std::uint32_t __cdecl GetWindowFlagsDetour(void* window) {
    std::uint32_t flags = g_originalGetWindowFlags(window);
    if (g_active && g_settings.unattended && g_phase != Phase::done) {
        flags |= kSdlWindowShown | kSdlWindowInputFocus | kSdlWindowMouseFocus;
        flags &= ~(kSdlWindowHidden | kSdlWindowMinimized);
    }
    return flags;
}

bool ReadWholeFile(const std::wstring& path, std::vector<std::uint8_t>& data,
                   std::wstring& error) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = L"cannot open the recording " + path;
        return false;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    if (size.QuadPart <= 0 || size.QuadPart > 512LL * 1024 * 1024) {
        CloseHandle(file);
        error = L"recording has an implausible size: " + path;
        return false;
    }
    data.resize(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr);
    CloseHandle(file);
    if (!ok || read != data.size()) {
        error = L"cannot read the recording " + path;
        return false;
    }
    return true;
}

} // namespace

bool Active() noexcept {
    return g_active;
}

std::uint64_t CurrentTick() noexcept {
    if (!g_active || g_phase != Phase::running) return 0;
    return g_settings.mode == Mode::record ? g_sessionTick : g_recIndex;
}

bool Prepare(const HMODULE executable, const config::SessionSettings& settings,
             std::wstring& error) {
    if (settings.mode == Mode::off) {
        return true;
    }
    g_settings = settings;
    if (!target::ResolveSessionTargets(executable, g_targets, error)) {
        error = L"session targets: " + error;
        return false;
    }
    std::wstring importError;
    void** srandSlot = iat::FindSlot(executable, "srand", importError);
    if (srandSlot == nullptr) {
        error = L"session: srand import: " + importError;
        return false;
    }
    g_srand = reinterpret_cast<SrandFn>(*srandSlot);

    CreateDirectoryW(settings.outputDir.c_str(), nullptr);
    if (GetFileAttributesW(settings.outputDir.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = L"session: output folder unavailable: " + settings.outputDir;
        return false;
    }

    if (settings.mode == Mode::play) {
        std::vector<std::uint8_t> data;
        if (!ReadWholeFile(settings.recordingPath, data, error)) {
            return false;
        }
        ParseResult parsed = Parse(data.data(), data.size());
        if (!parsed.ok) {
            error = L"session: " + std::wstring(parsed.error.begin(), parsed.error.end());
            return false;
        }
        if (parsed.header.tickRateHz != 60) {
            error = L"session: the recording is not at 60 Hz";
            return false;
        }
        g_ticks = std::move(parsed.ticks);
        for (const TickInput& tick : g_ticks) {
            if (tick.camera.valid) {
                g_align = true;
                break;
            }
        }
        Info(L"recording loaded: " + std::to_wstring(g_ticks.size()) + L" ticks" +
             (parsed.truncatedTail ? L" (a partial last tick was ignored)" : L""));
    } else if (settings.mode == Mode::idle) {
        g_ticks.assign(static_cast<std::size_t>(settings.seconds) * 60U, TickInput{});
    } else if (settings.mode == Mode::record) {
        g_recordFile = CreateFileW(settings.recordingPath.c_str(), GENERIC_WRITE,
                                   FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_recordFile == INVALID_HANDLE_VALUE) {
            error = L"session: cannot create the recording " + settings.recordingPath;
            return false;
        }
        AppendHeader(Header{}, g_buffer);
    }

    const std::wstring trackPath = settings.outputDir + L"\\track.csv";
    g_trackFile = CreateFileW(trackPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const char header[] = "session_tick,valid,x,y,z,yaw,pitch,drift,markers\n";
    WriteAll(g_trackFile, header, sizeof(header) - 1);

    g_phase = settings.autoLoad ? Phase::waitingForMenu : Phase::waitingForLoad;
    g_startedAt = GetTickCount64();
    g_active = true;
    Info(std::wstring(L"mode ") + ModeName(settings.mode) + L", output " +
         settings.outputDir +
         (settings.autoLoad ? L", continuing the newest save"
                            : L", starting with the save loaded in the game") +
         (settings.unattended ? L", unattended" : L""));
    return true;
}

bool QueueHooks(std::wstring& error) {
    if (!g_active) {
        return true;
    }
    MH_STATUS status = MH_CreateHook(g_targets.mainMenuUpdate, &MenuUpdateDetour,
                                     reinterpret_cast<void**>(&g_originalMenuUpdate));
    if (status == MH_OK) {
        status = MH_CreateHook(g_targets.saveHandlerLoadGame, &LoadGameDetour,
                               reinterpret_cast<void**>(&g_originalLoadGame));
    }
    if (status == MH_OK) {
        status = MH_QueueEnableHook(g_targets.mainMenuUpdate);
    }
    if (status == MH_OK) {
        status = MH_QueueEnableHook(g_targets.saveHandlerLoadGame);
    }
    if (status != MH_OK) {
        error = L"session hooks: " + std::wstring(MH_StatusToString(status),
                                                  MH_StatusToString(status) +
                                                      std::strlen(MH_StatusToString(status)));
        return false;
    }
    return true;
}

bool PatchImports(const HMODULE executable, std::wstring& error) {
    if (!g_active) {
        return true;
    }
    struct Import {
        const char* name;
        void* replacement;
        void** original;
    };
    const Import imports[] = {
        {"SDL_PollEvent", reinterpret_cast<void*>(&PollEventDetour),
         reinterpret_cast<void**>(&g_originalPollEvent)},
        {"SDL_GetModState", reinterpret_cast<void*>(&GetModStateDetour),
         reinterpret_cast<void**>(&g_originalGetModState)},
        {"SDL_GetWindowFlags", reinterpret_cast<void*>(&GetWindowFlagsDetour),
         reinterpret_cast<void**>(&g_originalGetWindowFlags)},
    };
    for (const Import& import : imports) {
        void** slot = iat::FindSlot(executable, import.name, error);
        if (slot == nullptr || !iat::Patch(slot, import.replacement, import.original, error)) {
            error = std::wstring(L"session import ") +
                    std::wstring(import.name, import.name + std::strlen(import.name)) +
                    L": " + error;
            return false;
        }
    }
    return true;
}

void OnEngine(void* engine) noexcept {
    g_engine = engine;
}

void OnEngineExit() noexcept {
    if (!g_active) return;
    if (g_settings.mode == Mode::record && g_recordFile != INVALID_HANDLE_VALUE) {
        FinishRecording(L"the game quit");
    }
    if (g_trackFile != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_trackFile);
        CloseHandle(g_trackFile);
        g_trackFile = INVALID_HANDLE_VALUE;
    }
    g_active = false;
}

void OnTickBegin() noexcept {
    if (!g_active) return;
    g_inTick = true;

    switch (g_phase) {
    case Phase::waitingForMenu:
    case Phase::waitingForLoad:
        // With someone at the keyboard the session simply waits for their load.
        if (g_settings.unattended &&
            GetTickCount64() - g_startedAt > g_settings.startupTimeoutSeconds * 1000ULL) {
            Warn(L"no save was loaded within the startup timeout");
            Quit(L"startup timeout");
        }
        return;
    case Phase::startPending:
        g_phase = Phase::running;
        g_sessionTick = 0;
        Info(L"session started");
        break;
    case Phase::finishing:
        if (g_graceTicks == 0 || --g_graceTicks == 0) {
            Quit(L"session complete");
        }
        return;
    case Phase::running:
        break;
    case Phase::done:
        if (g_quitRequested && g_engine != nullptr) {
            *static_cast<volatile std::uint8_t*>(g_engine) = 1; // until the loop ends
        }
        return;
    }

    if (g_settings.mode == Mode::record) {
        frame_trace::SetSessionTick(g_sessionTick);
        if (g_srand != nullptr) {
            g_srand(TickSeed(g_sessionTick));
        }
        g_current = TickInput{};
        return;
    }
    SelectPlaybackTick();
    frame_trace::SetSessionTick(g_recIndex);
    if (g_srand != nullptr) {
        g_srand(TickSeed(g_recIndex));
    }
}

void OnTickEnd(const camera::Pose* pose) noexcept {
    if (!g_active) return;
    g_inTick = false;
    if (g_phase != Phase::running) return;

    const CameraSample camera = ToSample(pose);
    if (g_settings.mode == Mode::record) {
        g_current.camera = camera;
        g_current.markers = g_markers;
        AppendTick(g_current, g_buffer);
        if (g_buffer.size() > 64 * 1024) {
            FlushRecordBuffer();
        }
        WriteTrack(g_sessionTick, camera, 0.0F);
        ++g_sessionTick;
        if (g_stopRequested) {
            FinishRecording(L"F11");
        } else if (g_sessionTick >= static_cast<std::uint64_t>(g_settings.seconds) * 60U) {
            FinishRecording(L"time limit");
        }
        return;
    }

    g_livePrevValid = camera.valid;
    g_haveLivePrev = true;
    ++g_sessionTick;
    if (g_fed == nullptr) {
        return; // held: no recorded tick was used
    }
    const float drift = PositionDistance(camera, g_fed->camera);
    g_markers = g_fed->markers;
    if (drift >= 0.0F) {
        g_driftSum += drift;
        ++g_driftSamples;
        if (drift > g_driftMax) g_driftMax = drift;
        if (drift > kDriftWarnMeters && g_firstDriftTick < 0) {
            g_firstDriftTick = static_cast<std::int64_t>(g_recIndex);
            Warn(L"camera drifted beyond 0.25 m from the recording at recorded tick " +
                 std::to_wstring(g_recIndex));
        }
    }
    WriteTrack(g_recIndex, camera, drift);
    ++g_recIndex;
    g_fed = nullptr;
    if (g_recIndex >= g_ticks.size()) {
        FinishPlayback();
    }
}

void OnMouseUpdated(void* mouse) noexcept {
    if (!g_active || mouse == nullptr || g_phase != Phase::running || !g_inTick) return;
    auto* bytes = static_cast<std::uint8_t*>(mouse);
    if (g_settings.mode == Mode::record) {
        std::memcpy(&g_current.mouseX, bytes + kMouseXOffset, 4);
        std::memcpy(&g_current.mouseY, bytes + kMouseYOffset, 4);
        return;
    }
    const std::int32_t x = g_fed != nullptr ? g_fed->mouseX : 0;
    const std::int32_t y = g_fed != nullptr ? g_fed->mouseY : 0;
    std::memcpy(bytes + kMouseXOffset, &x, 4);
    std::memcpy(bytes + kMouseYOffset, &y, 4);
}

} // namespace atdd::session
