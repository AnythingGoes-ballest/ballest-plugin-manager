#include <functional>
#include "testchannel.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "assets.hpp"
#include "campaigns.hpp"
#include "cosmetics.hpp"
#include "engine.hpp"
#include "draw.hpp"
#include "postprocess.hpp"
#include "prefabs.hpp"
#include "game.hpp"
#include "hud.hpp"
#include "race.hpp"
#include "input.hpp"
#include "nativeghost.hpp"
#include "splitref.hpp"
#include "localrecords.hpp"
#include "leaderboard.hpp"
#include "log.hpp"
#include "editor.hpp"
#include "manager.hpp"
#include "ux.hpp"
#include "widgets.hpp"
#include "models.hpp"
#include "plugins.hpp"
#include "registry.hpp"
#include "replay.hpp"
#include "settings.hpp"
#include "tracks.hpp"
#include "ui.hpp"
#if __has_include("sandbox.hpp")
#include "sandbox.hpp"
#include "together.hpp"
#include "lobby.hpp"
#include "createpage.hpp"
#define HOST_HAS_SANDBOX 1
#endif

namespace testchannel {

bool MutationsAllowed() {
#ifdef HOST_HAS_SANDBOX
    return sandbox::Complete();
#else
    return false;
#endif
}

namespace {

// The commands that only read the game or the host, allowed in any game. Every other command changes something (a
// test channel command once teleported a ball into the goal and the time reached the real leaderboard), so it runs
// only when MutationsAllowed().
bool ReadOnlyCommand(const std::string& name) {
    static const std::set<std::string> kReadOnly = {
        "state", "fps", "soundstate", "checkpoints", "openstate", "functions", "instances", "props", "find", "struct",
        "viewtarget", "materials", "watch", "children", "fnbytes", "matparams", "race", "ballstate", "ballsave", "hud",
        "widgetpath", "strprop", "objprop", "listprop", "dumptypes", "objbytes", "membytes", "objarray", "cosmetics",
        "skinmats", "sandbox", "sandboxtest", "splitref", "nghost", "nametags", "localrec", "ghostlook", "fade", "waitframes",
        "wait", "racerun", "agentstate", "render", "seq", "repeat", "gamekeys"};
    return kReadOnly.count(name) > 0;
}

long long gHostFrames = 0;              // host frames so far, and where the last "fps" started counting
long long gFpsFrames = 0;
double gFpsSince = -1;
std::vector<std::pair<int, ULONGLONG>> gPostedUps;     // keys posted down, and when to let them go
struct FrameWait {
    long long frame;            // the host frame to reply at
    std::string command;
    long long request;          // the agent pipe request waiting for it, or 0
};
std::vector<FrameWait> gFrameWaits;     // "waitframes" / "wait"

std::vector<std::string> Words(const std::string& s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size();) {
        size_t j = s.find(' ', i);
        if (j == std::string::npos) j = s.size();
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

// Live, non-default instances of a class, filtered by path fragments joined with '+' (all must appear).
std::vector<eng::Obj> Instances(const std::string& className, const std::string& filter) {
    std::vector<std::string> parts;
    for (size_t start = 0; start <= filter.size();) {
        size_t end = filter.find('+', start);
        if (end == std::string::npos) end = filter.size();
        if (end > start) parts.push_back(filter.substr(start, end - start));
        start = end + 1;
    }
    std::vector<eng::Obj> out;
    eng::Obj cls = eng::FindClass(className);
    // a filter naming "Default__" takes the class default object too (a function library has no other instance)
    bool defaults = false;
    for (const auto& part : parts) defaults = defaults || part.find("Default__") != std::string::npos;
    eng::ForEachObject([&](eng::Obj o) {
        if (!eng::IsA(o, cls) || (eng::IsDefaultObject(o) && !defaults)) return true;
        const std::string path = eng::PathOf(o);
        for (const auto& part : parts)
            if (path.find(part) == std::string::npos) return true;
        out.push_back(o);
        return true;
    });
    return out;
}

std::string Hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[4];
    for (size_t i = 0; i < n && i < 64; ++i) {
        std::snprintf(b, sizeof b, "%02x", p[i]);
        s += b;
    }
    return s;
}

// --- the agent pipe -------------------------------------------------------------------------------------------------
// A sandboxed test copy also takes commands through a named pipe, \\.\pipe\ballest-test-<game pid> (tools/agent.py):
// one command per line, each answered with one line of JSON, {"id", "frame", "lines": [...]}, holding exactly that
// command's own replies. Commands sent together run together on the next frame, in order. "waitframes" / "wait",
// "render" and a "drive" for some frames answer once they're done. No file and no log round trip: about one frame per
// command (measured 2026-10-24: the file channel through sandbox.py took about 6 s a command).
using Args = std::vector<std::string>;
std::string Arg(const Args& a, size_t i);
std::vector<std::string>* gCapture = nullptr;  // the reply lines of the pipe request being run
long long gRunningRequest = 0;                 // that request's id (0: none, the file or the console)
bool gDeferred = false;                        // the command running answers later (Finish)
std::map<long long, std::vector<std::string>> gWaiting;     // deferred requests: their lines so far

std::mutex gPipeLock;
std::condition_variable gPipeReady;
std::deque<std::pair<long long, std::string>> gPipeIn;      // requests from the pipe thread, for the game thread
std::map<long long, std::string> gPipeOut;                  // answers (a JSON line each) for the pipe thread
bool gPipeStarted = false;
long long gHostFramesForReply = 0;

std::string Json(const std::string& s) {
    std::string out = "\"";
    for (const unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            out += b;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

void Answer(long long id, const std::vector<std::string>& lines) {
    std::string json = "{\"id\":" + std::to_string(id) + ",\"frame\":" + std::to_string(gHostFramesForReply) + ",\"lines\":[";
    for (size_t i = 0; i < lines.size(); ++i) json += (i ? "," : "") + Json(lines[i]);
    json += "]}";
    {
        std::lock_guard<std::mutex> lock(gPipeLock);
        gPipeOut[id] = json;
    }
    gPipeReady.notify_all();
}

void Report(const std::string& line) {
    hostlog::Info("test: " + line);
    if (gCapture) gCapture->push_back(line);
}

// The command running answers later: Finish(the id this returns, its last line). 0 when no pipe request waits.
long long Defer() {
    gDeferred = gRunningRequest != 0;
    return gRunningRequest;
}

void Finish(long long request, const std::string& line) {
    Report(line);
    if (request == 0) return;
    std::vector<std::string> lines;
    if (const auto it = gWaiting.find(request); it != gWaiting.end()) {
        lines = it->second;
        gWaiting.erase(it);
    }
    lines.push_back(line);
    Answer(request, lines);
}

// The pipe's own thread: one client at a time; every line it sends is queued for the game thread, and the answers go
// back in the same order.
void ServePipe(std::wstring name) {
    long long next = 0;
    for (;;) {
        HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 16,
                                       1 << 16, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(1000);
            continue;
        }
        if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(pipe);
            continue;
        }
        std::string pending;
        char chunk[4096];
        DWORD read = 0;
        bool open = true;
        while (open && ReadFile(pipe, chunk, sizeof chunk, &read, nullptr) && read > 0) {
            pending.append(chunk, read);
            std::vector<long long> ids;
            for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
                std::string line = pending.substr(0, nl);
                pending.erase(0, nl + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line.empty()) continue;
                ids.push_back(++next);
                std::lock_guard<std::mutex> lock(gPipeLock);
                gPipeIn.push_back({next, line});
            }
            for (const long long id : ids) {
                std::string answer;
                {
                    std::unique_lock<std::mutex> lock(gPipeLock);
                    gPipeReady.wait(lock, [&] { return gPipeOut.count(id) > 0; });
                    answer = gPipeOut[id] + "\n";
                    gPipeOut.erase(id);
                }
                DWORD wrote = 0;
                if (!WriteFile(pipe, answer.data(), static_cast<DWORD>(answer.size()), &wrote, nullptr)) {
                    open = false;
                    break;
                }
            }
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
}

void Run(const std::string& cmd);

bool ToolPrefix(const std::string& word, std::string* why);

// Requests that came through the pipe, run on the game thread with their replies captured.
void RunPipeRequests() {
    std::deque<std::pair<long long, std::string>> requests;
    {
        std::lock_guard<std::mutex> lock(gPipeLock);
        requests.swap(gPipeIn);
    }
    for (const auto& [id, command] : requests) {
        std::vector<std::string> lines;
        std::string why;
        // (dev_session.py's "reply <cmd>" and "quick <cmd>": through the pipe every command is answered, so the command runs)
        const std::string run = command.rfind("reply ", 0) == 0 || command.rfind("quick ", 0) == 0 ? command.substr(6) : command;
        if (ToolPrefix(run.substr(0, run.find(' ')), &why)) {
            hostlog::Warn("test: refused '" + command + "' through the agent pipe: " + why);
            Answer(id, {"refused: " + why});
            continue;
        }
        gCapture = &lines;
        gRunningRequest = id;
        gDeferred = false;
        Run(run);
        gCapture = nullptr;
        gRunningRequest = 0;
        if (gDeferred) gWaiting[id] = lines;
        else Answer(id, lines);
    }
}

// --- agent commands: the state in one line, a picture of the screen, the ball driven -----------------------------------
std::string Num(double v, int digits = 3) {
    char b[48];
    std::snprintf(b, sizeof b, "%.*f", digits, std::isfinite(v) ? v : 0.0);
    return b;
}

std::string Bool(bool b) { return b ? "true" : "false"; }

struct DriveNow {
    double x = 0, y = 0;
    long long frames = 0;
    bool on = false;
};
DriveNow gDriveNow;                         // what "drive" is doing (for the state)

// Everything an agent needs to decide its next move, as one JSON object.
std::string AgentState() {
    const auto& t = race::CurrentTrack();
    double x = 0, y = 0, bx = 0, by = 0, bz = 0, vx = 0, vy = 0, vz = 0;
    bool jump = false;
    race::Input(&x, &y, &jump);
    const bool ball = race::BallPosition(&bx, &by, &bz);
    race::BallVelocity(&vx, &vy, &vz);
    editor::Vec3 cam;
    editor::Rot look;
    if (eng::Obj controller = game::PlayerController())
        if (eng::Obj manager = eng::ReadObj(controller, "PlayerCameraManager")) {
            cam = eng::Call(manager, "GetCameraLocation").ReturnAs<editor::Vec3>();
            look = eng::Call(manager, "GetCameraRotation").ReturnAs<editor::Rot>();
        }
    std::string j = "{\"frame\":" + std::to_string(gHostFrames) + ",\"seconds\":" + Num(game::Seconds());
    j += ",\"on_track\":" + Bool(race::OnTrack()) + ",\"active\":" + Bool(race::Active()) + ",\"complete\":" + Bool(race::Complete());
    j += ",\"paused\":" + Bool(race::Paused()) + ",\"practice\":" + Bool(race::Practice());
    j += ",\"editor\":" + Bool(editor::Open()) + ",\"editor_testing\":" + Bool(race::EditorTesting());
    j += ",\"run\":" + std::to_string(race::RunId()) + ",\"restarts\":" + std::to_string(race::Restarts());
    j += ",\"falls\":" + std::to_string(race::Falls()) + ",\"respawns\":" + std::to_string(race::Respawns());
    j += ",\"checkpoint\":" + std::to_string(race::CurrentCheckpoint()) + ",\"checkpoints\":" + std::to_string(race::CheckpointCount());
    j += ",\"track\":{\"key\":" + Json(t.key) + ",\"name\":" + Json(t.name) + ",\"author_time\":" + Num(t.authorTime) + "}";
    if (ball)
        j += ",\"ball\":{\"pos\":[" + Num(bx, 1) + "," + Num(by, 1) + "," + Num(bz, 1) + "],\"vel\":[" + Num(vx, 1) + "," + Num(vy, 1) + "," +
             Num(vz, 1) + "],\"speed\":" + Num(std::sqrt(vx * vx + vy * vy + vz * vz), 1) + "}";
    else
        j += ",\"ball\":null";
    j += ",\"input\":{\"x\":" + Num(x, 2) + ",\"y\":" + Num(y, 2) + ",\"jump\":" + Bool(jump) + "}";
    j += ",\"drive\":" + (gDriveNow.on ? "{\"x\":" + Num(gDriveNow.x, 2) + ",\"y\":" + Num(gDriveNow.y, 2) + ",\"frames_left\":" +
                                            std::to_string(gDriveNow.frames) + "}" : std::string("null"));
    j += ",\"camera\":{\"pos\":[" + Num(cam.x, 1) + "," + Num(cam.y, 1) + "," + Num(cam.z, 1) + "],\"pitch\":" + Num(look.pitch, 1) +
         ",\"yaw\":" + Num(look.yaw, 1) + ",\"roll\":" + Num(look.roll, 1) + "}";
    j += ",\"ui\":" + Json(ui::Status());
    return j + "}";
}

// "render [name]": the game's own screenshot of the whole screen, HUD and plugin windows included (the console's "shot
// showui"; measured 2026-10-24 on a headless copy: about 120 ms to a complete file), moved to <data folder>\<name>.png.
struct Render {
    long long request = 0;
    std::wstring target;
    FILETIME after{};
    double deadline = 0;
};
std::vector<Render> gRenders;

// The game's Saved folder: -userdir's, as a test copy runs with one, else the player's own.
std::wstring SavedDir() {
    const std::wstring line = GetCommandLineW();
    const size_t at = line.find(L"-userdir=");
    if (at != std::wstring::npos) {
        size_t start = at + 9, end;
        if (start < line.size() && line[start] == L'"') end = line.find(L'"', ++start);
        else end = line.find(L' ', start);
        std::wstring dir = line.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'"')) dir.pop_back();
        return dir + L"\\Saved";
    }
    wchar_t local[MAX_PATH] = {};
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    return std::wstring(local) + L"\\Ballest\\Saved";
}

void StartRender(const std::string& name) {
    Render r;
    r.request = Defer();
    std::string safe;
    for (const char c : name.empty() ? std::string("render") : name)
        safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ? c : '_';
    r.target = hostlog::DataDir() + L"\\" + eng::Widen(safe) + L".png";
    GetSystemTimeAsFileTime(&r.after);
    r.deadline = game::Seconds() + 5;
    const std::wstring command = L"shot showui";
    eng::Obj library = eng::FindCdo("KismetSystemLibrary");
    eng::Params p(eng::FunctionOn(library, "ExecuteConsoleCommand"));
    p.Set("WorldContextObject", game::PlayerController());
    p.Set("Command", eng::FString{command.c_str(), static_cast<int32_t>(command.size() + 1), static_cast<int32_t>(command.size() + 1)});
    if (!eng::Invoke(library, p)) return Finish(r.request, "render -> failed (no console)");
    gRenders.push_back(r);
}

// Each frame: a screenshot written since a render asked for it, complete (it can be opened alone), moved into place.
void WatchRenders() {
    if (gRenders.empty()) return;
    const std::wstring folder = SavedDir() + L"\\Screenshots\\Windows\\";
    for (auto it = gRenders.begin(); it != gRenders.end();) {
        WIN32_FIND_DATAW fd;
        std::wstring found;
        FILETIME newest = it->after;
        HANDLE find = FindFirstFileW((folder + L"ScreenShot*.png").c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                if (CompareFileTime(&fd.ftLastWriteTime, &newest) > 0) {
                    newest = fd.ftLastWriteTime;
                    found = folder + fd.cFileName;
                }
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
        bool done = false;
        if (!found.empty()) {
            HANDLE f = CreateFileW(found.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                CloseHandle(f);
                if (MoveFileExW(found.c_str(), it->target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    Finish(it->request, "render -> " + eng::Narrow(it->target.c_str(), static_cast<int>(it->target.size())));
                    done = true;
                }
            }
        }
        if (!done && game::Seconds() > it->deadline) {
            Finish(it->request, "render -> failed (no screenshot in 5 s)");
            done = true;
        }
        it = done ? gRenders.erase(it) : it + 1;
    }
}

// "drive <x> <y> [frames] [jump]": the played ball's move input (x right, y forward, -1..1) as the controller gives it
// (BP_RollingBall.Server_ExecuteMove: one call holds until the next; measured for Upside Down), sent every frame for
// that many frames and then let go, answered then with the state (no frames: held until the next drive; "drive 0 0"
// lets go). "jump" presses the jump key first, as the game takes it (the ball's IA_Jump input event 3: measured
// 2026-10-24, the press; events 4 and 5 do nothing), so its cooldown, ground check and choice of jump all apply.
struct Drive {
    double x = 0, y = 0;
    long long frames = 0;                   // frames left
    bool on = false, hold = false;
    long long request = 0;
} gDrive;

// The jump key as the game takes it: the ball's input event for IA_Jump (one of InpActEvt_IA_Jump_K2Node_
// EnhancedInputActionEvent_<n>), called with a pressed value, so its own cooldown, ground check and jump buffer apply
// (ball_physics_spec: it then picks JumpUp on flat ground, else JumpFromNormal).
bool JumpEvent(eng::Obj ball, int n) {
    eng::Obj fn = ball ? eng::FunctionOn(ball, ("InpActEvt_IA_Jump_K2Node_EnhancedInputActionEvent_" + std::to_string(n)).c_str()) : nullptr;
    if (!fn) return false;
    eng::Params p(fn);
    uint8_t value[32] = {};                 // FInputActionValue: its value (an FVector of doubles), then its type (0: bool)
    const double one = 1.0;
    std::memcpy(value, &one, sizeof one);
    if (!p.SetArg(0, value, sizeof value)) return false;
    return eng::Invoke(ball, p);
}

bool SendMove(double x, double y) {
    eng::Obj ball = race::PlayedBallActor();
    return ball && eng::Call(ball, "Server_ExecuteMove", ui::widgets::Vec2{x, y}).Invoked();
}

void StartDrive(const Args& a, const std::string& c) {
    if (gDrive.on && gDrive.request) Finish(gDrive.request, "drive -> replaced");
    gDrive = {};
    const double x = std::clamp(std::atof(Arg(a, 1).c_str()), -1.0, 1.0), y = std::clamp(std::atof(Arg(a, 2).c_str()), -1.0, 1.0);
    const bool jump = Arg(a, 3) == "jump" || Arg(a, 4) == "jump";
    const long long frames = Arg(a, 3) == "jump" ? 0 : std::max(0, std::atoi(Arg(a, 3).c_str()));
    eng::Obj ball = race::PlayedBallActor();
    if (!ball) return Report(c + " -> no ball");
    if (jump && !JumpEvent(ball, 3)) Report(c + " -> jump failed");
    if (!SendMove(x, y)) return Report(c + " -> the move didn't reach the ball");
    if (x == 0 && y == 0 && frames == 0) return Report(c + " -> let go");
    gDrive.x = x;
    gDrive.y = y;
    gDrive.on = true;
    gDrive.hold = frames == 0;
    gDrive.frames = frames;
    if (gDrive.hold) return Report(c + " -> holding");
    gDrive.request = Defer();
}

void DriveFrame() {
    gDriveNow = {gDrive.x, gDrive.y, gDrive.hold ? 0 : gDrive.frames, gDrive.on};
    if (!gDrive.on) return;
    if (!race::PlayedBallActor()) {
        gDrive.on = false;
        if (gDrive.request || !gDrive.hold) Finish(gDrive.request, "drive -> the ball went away");
        return;
    }
    if (gDrive.hold || --gDrive.frames > 0) {
        SendMove(gDrive.x, gDrive.y);
        return;
    }
    SendMove(0, 0);
    gDrive.on = false;
    Finish(gDrive.request, "drive -> done " + AgentState());
}


// "gamekey <key> [frames]", "gamehold <key> 1|0", "gamekeys": the game's own keys without a window (a headless copy has
// none to post to). The game reads every key through Enhanced Input: the player's active mappings (the
// EnhancedActionMappings its contexts make, a key and an action each, with that mapping's modifiers and triggers) say
// which actions a key drives now, and each is injected with Enhanced Input's own InjectInputForAction, every frame while
// the key is held: what the key itself would do (W's swizzle into IA_Move included). <key> is a Windows key code (as
// "post" takes) or the engine's key name (T, SpaceBar, Escape, LeftMouseButton, ...).
std::string KeyName(const std::string& key) {
    if (key.empty() || !std::all_of(key.begin(), key.end(), [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)); }))
        return key;
    const int vk = std::atoi(key.c_str());
    static const char* const kDigits[] = {"Zero", "One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine"};
    if (vk >= 'A' && vk <= 'Z') return std::string(1, static_cast<char>(vk));
    if (vk >= '0' && vk <= '9') return kDigits[vk - '0'];
    if (vk >= VK_F1 && vk <= VK_F12) return "F" + std::to_string(vk - VK_F1 + 1);
    static const std::map<int, const char*> kNames = {
        {VK_LBUTTON, "LeftMouseButton"}, {VK_RBUTTON, "RightMouseButton"}, {VK_MBUTTON, "MiddleMouseButton"},
        {VK_BACK, "BackSpace"}, {VK_TAB, "Tab"}, {VK_RETURN, "Enter"}, {VK_SHIFT, "LeftShift"}, {VK_CONTROL, "LeftControl"},
        {VK_MENU, "LeftAlt"}, {VK_CAPITAL, "CapsLock"}, {VK_ESCAPE, "Escape"}, {VK_SPACE, "SpaceBar"}, {VK_PRIOR, "PageUp"},
        {VK_NEXT, "PageDown"}, {VK_END, "End"}, {VK_HOME, "Home"}, {VK_LEFT, "Left"}, {VK_UP, "Up"}, {VK_RIGHT, "Right"},
        {VK_DOWN, "Down"}, {VK_INSERT, "Insert"}, {VK_DELETE, "Delete"}, {VK_LSHIFT, "LeftShift"}, {VK_RSHIFT, "RightShift"},
        {VK_LCONTROL, "LeftControl"}, {VK_RCONTROL, "RightControl"}, {VK_LMENU, "LeftAlt"}, {VK_RMENU, "RightAlt"},
        {VK_OEM_1, "Semicolon"}, {VK_OEM_PLUS, "Equals"}, {VK_OEM_COMMA, "Comma"}, {VK_OEM_MINUS, "Hyphen"},
        {VK_OEM_PERIOD, "Period"}, {VK_OEM_2, "Slash"}, {VK_OEM_3, "Tilde"}, {VK_OEM_4, "LeftBracket"},
        {VK_OEM_5, "Backslash"}, {VK_OEM_6, "RightBracket"}, {VK_OEM_7, "Apostrophe"},
    };
    const auto it = kNames.find(vk);
    return it != kNames.end() ? it->second : key;
}

struct KeyMapping {
    eng::Obj action = nullptr;
    std::string key;
    const uint8_t* modifiers = nullptr;     // the mapping's TArray<UInputModifier*> and TArray<UInputTrigger*> (16 bytes each)
    const uint8_t* triggers = nullptr;
};

// The player's active key mappings now (empty with no player, or before its contexts are applied).
std::vector<KeyMapping> KeyMappings() {
    std::vector<KeyMapping> out;
    eng::Obj controller = game::PlayerController();
    eng::Obj input = controller ? eng::ReadObj(controller, "PlayerInput") : nullptr;
    const eng::Prop list = input ? eng::FindProp(eng::ClassOf(input), "EnhancedActionMappings") : eng::Prop{};
    const eng::Prop element = eng::InnerOf(list);
    const eng::Obj type = eng::StructOf(element);
    const eng::Prop action = type ? eng::FindProp(type, "Action") : eng::Prop{}, key = type ? eng::FindProp(type, "Key") : eng::Prop{};
    const eng::Prop modifiers = type ? eng::FindProp(type, "Modifiers") : eng::Prop{};
    const eng::Prop triggers = type ? eng::FindProp(type, "Triggers") : eng::Prop{};
    if (!action || !key || !modifiers || !triggers || element.size <= 0) return out;
    struct { uint8_t* data; int32_t num, max; } arr{};
    std::memcpy(&arr, reinterpret_cast<const uint8_t*>(input) + list.offset, sizeof arr);
    if (!arr.data || arr.num <= 0 || arr.num > 4096) return out;
    for (int32_t i = 0; i < arr.num; ++i) {
        const uint8_t* m = arr.data + static_cast<ptrdiff_t>(i) * element.size;
        KeyMapping k;
        std::memcpy(&k.action, m + action.offset, sizeof k.action);
        uint32_t name[2];                   // FKey: its FName first
        std::memcpy(name, m + key.offset, sizeof name);
        k.key = eng::Name(name[0], static_cast<int32_t>(name[1]));
        k.modifiers = m + modifiers.offset;
        k.triggers = m + triggers.offset;
        if (k.action) out.push_back(k);
    }
    return out;
}

// One frame of the key on every action it's mapped to; the actions' names.
std::vector<std::string> InjectKey(const std::string& key) {
    std::vector<std::string> reached;
    static eng::Obj inject = nullptr;
    if (!inject) inject = eng::FindFunction(eng::FindClass("EnhancedInputSubsystemInterface"), "InjectInputForAction");
    const auto subsystems = Instances("EnhancedInputLocalPlayerSubsystem", "");
    if (!inject || subsystems.empty()) return reached;
    for (const KeyMapping& k : KeyMappings()) {
        if (_stricmp(k.key.c_str(), key.c_str()) != 0) continue;
        uint8_t type = 0;                   // EInputActionValueType: 0 bool, 1-3 axes; a key's value is 1 on X either way
        eng::ReadBytes(k.action, "ValueType", &type, sizeof type);
        uint8_t value[32] = {};             // FInputActionValue: an FVector of doubles, then its type
        const double one = 1.0;
        std::memcpy(value, &one, sizeof one);
        value[24] = type;
        eng::Params p(inject);
        p.Set("Action", k.action);
        p.Set("RawValue", value, sizeof value);
        p.Set("Modifiers", k.modifiers, 16);
        p.Set("Triggers", k.triggers, 16);
        if (eng::Invoke(subsystems.front(), p)) reached.push_back(eng::ObjName(k.action));
    }
    return reached;
}

struct GameKey {
    std::string key;
    long long frames = 0;                   // frames left; -1 while held by gamehold
    long long request = 0;
    std::set<std::string> reached;
};
std::vector<GameKey> gGameKeys;

std::string Joined(const std::set<std::string>& names) {
    std::string out;
    for (const auto& n : names) out += (out.empty() ? "" : ", ") + n;
    return out;
}

void StartGameKey(const std::string& key, long long frames, const std::string& c) {
    const std::string name = KeyName(key);
    if (name.empty()) return Report(c + " -> which key? (a key code or a name: T, SpaceBar, Escape, ...)");
    gGameKeys.erase(std::remove_if(gGameKeys.begin(), gGameKeys.end(), [&](const GameKey& k) {
        if (_stricmp(k.key.c_str(), name.c_str()) != 0) return false;
        if (k.request) Finish(k.request, "gamekey " + k.key + " -> replaced");
        return true;
    }), gGameKeys.end());
    if (frames == 0) return Report(c + " -> let go");
    GameKey k;
    k.key = name;
    k.frames = frames;
    const auto now = InjectKey(name);
    if (now.empty())                        // (menus read Enter and the arrows through Slate focus, not Enhanced Input)
        return Report(c + " -> nothing is mapped to " + name + " now (gamekeys lists what is; a menu button takes tap <x> <y>)");
    k.reached.insert(now.begin(), now.end());
    if (frames < 0) {
        gGameKeys.push_back(k);
        return Report(c + " -> holding " + name + ": " + Joined(k.reached));
    }
    k.request = Defer();
    gGameKeys.push_back(k);
}

void GameKeyFrame() {
    for (auto it = gGameKeys.begin(); it != gGameKeys.end();) {
        if (it->frames < 0 || --it->frames > 0) {
            for (const auto& a : InjectKey(it->key)) it->reached.insert(a);
            ++it;
            continue;
        }
        Finish(it->request, "gamekey " + it->key + " -> " + Joined(it->reached));
        it = gGameKeys.erase(it);
    }
}

std::string GameKeys() {
    std::map<std::string, std::set<std::string>> byKey;
    for (const KeyMapping& k : KeyMappings()) byKey[k.key].insert(eng::ObjName(k.action));
    std::string out;
    for (const auto& [key, actions] : byKey) out += (out.empty() ? "" : "; ") + key + ": " + Joined(actions);
    return out.empty() ? "none (no player, or its input contexts aren't applied yet)" : out;
}


// "tap <x> <y>" and "hover <x> <y> | hover off": a click (or the pointer) at a position in the screen's pixels, the same
// pixels as a "render" picture, without a window or a mouse (a headless copy has neither). It goes to what's on top
// there: the plugin manager's window (it reads the pointer: a simulated one, pressed and let go over two frames), then a
// plugin window's button, then the game's own buttons (the smallest UMG Button there that is visible all the way up:
// its OnPressed, OnReleased and OnClicked handlers called in that order, as a click calls them).
double PixelsPerUnit() {
    const double scale = game::ViewportScale();
    return scale > 0.01 ? scale : 1.0;
}

struct Tap {
    long long request = 0;
    int step = -1;                          // frames since it began; -1: none
    double x = 0, y = 0;                    // widget units
} gTap;
bool gHovering = false;

bool VisibleAllTheWayUp(eng::Obj widget) {
    for (int depth = 0; widget && depth < 64; ++depth) {
        if (!eng::Call(widget, "IsVisible").ReturnBool()) return false;
        eng::Obj parent = eng::Call(widget, "GetParent").ReturnObj();
        widget = parent;
    }
    return true;
}

// The game's UMG Button at that position (widget units), the smallest of those visible there; null if none.
eng::Obj GameButtonAt(double x, double y) {
    eng::Obj cls = eng::FindClass("Button"), best = nullptr;
    double bestArea = 1e18;
    if (!cls) return nullptr;
    std::vector<eng::Obj> candidates;
    eng::ForEachObject([&](eng::Obj o) {
        if (eng::IsA(o, cls) && !eng::IsDefaultObject(o)) candidates.push_back(o);
        return true;
    });
    for (eng::Obj b : candidates) {
        const ux::Rect r = ux::Bounds(b);
        if (!r.ok || x < r.x || y < r.y || x > r.x + r.w || y > r.y + r.h || r.w * r.h >= bestArea) continue;
        if (!eng::Call(b, "GetIsEnabled").ReturnBool() || !VisibleAllTheWayUp(b)) continue;
        best = b;
        bestArea = r.w * r.h;
    }
    return best;
}

// A dynamic multicast delegate's handlers (FMulticastScriptDelegate: a TArray of FScriptDelegate, each a weak object
// pointer and a function name; 16 bytes, measured), each called with no parameters (a button's events take none).
int CallHandlers(eng::Obj object, const char* property) {
    struct Entry {
        int32_t index, serial;
        uint32_t name;
        int32_t number;
    };
    struct { Entry* data; int32_t num, max; } list{};
    if (!eng::ReadBytes(object, property, &list, sizeof list) || !list.data || list.num <= 0 || list.num > 64) return 0;
    const std::vector<Entry> entries(list.data, list.data + list.num);
    int called = 0;
    for (const Entry& e : entries) {
        eng::Obj target = eng::ObjectAt(e.index);
        const std::string function = eng::Name(e.name, e.number);
        if (target && !function.empty() && eng::FunctionOn(target, function.c_str()) && eng::Call(target, function.c_str()).Invoked()) ++called;
    }
    return called;
}

void StartTap(const Args& a, const std::string& c) {
    const double px = std::atof(Arg(a, 1).c_str()), py = std::atof(Arg(a, 2).c_str());
    const double x = px / PixelsPerUnit(), y = py / PixelsPerUnit();
    if (manager::IsOpen()) {                // the plugin manager's window takes the pointer, inside or out (outside closes it)
        if (gTap.step >= 0 && gTap.request) Finish(gTap.request, "tap -> replaced");
        gTap = {Defer(), 0, x, y};
        game::SetMouseOverride(true, x, y);
        if (!gTap.request) Report(c + " -> the plugin manager's window");
        return;
    }
    std::string what;
    if (ui::SimulateClickAt(x, y, &what)) return Report(c + " -> plugin window button '" + what + "'");
    if (eng::Obj button = GameButtonAt(x, y)) {
        eng::Obj owner = eng::OuterOf(eng::OuterOf(button));     // (its widget tree, then the user widget)
        if (editor::TabTapped(owner)) return Report(c + " -> a plugin's tab in the editor");
        if (createpage::TabTapped(owner)) return Report(c + " -> a plugin's tab on the Create page");
        const int pressed = CallHandlers(button, "OnPressed"), released = CallHandlers(button, "OnReleased"),
                  clicked = CallHandlers(button, "OnClicked");
        return Report(c + " -> game button " + eng::ObjName(button) + (owner ? " in " + eng::ObjName(owner) : std::string()) +
                      " (handlers: pressed " + std::to_string(pressed) + ", released " + std::to_string(released) + ", clicked " +
                      std::to_string(clicked) + ")");
    }
    Report(c + " -> nothing clickable there");
}

// The plugin manager's tap, one step a frame: the pointer there, then the button down, then up, then the real mouse back.
void TapFrame() {
    if (gTap.step < 0) return;
    const int step = gTap.step++;
    game::SetMouseOverride(true, gTap.x, gTap.y);
    if (step == 1) input::SimulateHeld(input::PrimaryButton(), true);
    if (step == 3) input::SimulateHeld(input::PrimaryButton(), false);
    if (step < 5) return;
    if (!gHovering) game::SetMouseOverride(false);
    gTap.step = -1;
    Finish(gTap.request, "tap -> the plugin manager's window");
}

void Hover(const Args& a, const std::string& c) {
    if (Arg(a, 1) == "off") {
        gHovering = false;
        game::SetMouseOverride(false);
        return Report(c + " -> the real mouse again");
    }
    gHovering = true;
    game::SetMouseOverride(true, std::atof(Arg(a, 1).c_str()) / PixelsPerUnit(), std::atof(Arg(a, 2).c_str()) / PixelsPerUnit());
    Report(c + " -> ok");
}


// --- more for agents: sequences over frames, reloading the map, the editor camera ----------------------------------------
// "seq a || b || c": one command a frame, in order, answered together after the last; "repeat <n> <command>": the same
// command on each of n frames (sampling). Their steps' own replies are collected (a step that would answer later, such
// as waitframes, only writes its reply to the log).
struct Sequence {
    long long request = 0;
    std::vector<std::string> steps;
    size_t next = 0;
    int gap = 1;                            // frames from one step to the next
    int wait = 0;                           // frames left before the next step
    std::vector<std::string> lines;
};
std::vector<Sequence> gSequences;

void StartSequence(std::vector<std::string> steps, const std::string& c, int gap = 1) {
    if (steps.empty()) return Report(c + " -> nothing to run");
    if (steps.size() > 10000) return Report(c + " -> too many steps (10000 at most)");
    Sequence s;
    s.request = Defer();
    s.steps = std::move(steps);
    s.gap = std::clamp(gap, 1, 600);
    gSequences.push_back(std::move(s));
}

void SequenceFrame() {
    for (size_t i = 0; i < gSequences.size();) {
        Sequence& s = gSequences[i];
        if (s.wait > 0) {
            --s.wait;
            ++i;
            continue;
        }
        s.wait = s.gap - 1;
        std::vector<std::string>* const outerCapture = gCapture;
        const long long outerRequest = gRunningRequest;
        gCapture = &s.lines;
        gRunningRequest = 0;                // (a step's own deferred answer goes to the log only)
        Run(s.steps[s.next++]);
        gCapture = outerCapture;
        gRunningRequest = outerRequest;
        if (s.next < s.steps.size()) {
            ++i;
            continue;
        }
        const Sequence done = std::move(s);
        gSequences.erase(gSequences.begin() + static_cast<std::ptrdiff_t>(i));
        if (done.request == 0) {
            Report("seq -> done (" + std::to_string(done.steps.size()) + " frames)");
            continue;
        }
        if (auto it = gWaiting.find(done.request); it != gWaiting.end())
            it->second.insert(it->second.end(), done.lines.begin(), done.lines.end());
        else
            gWaiting[done.request] = done.lines;
        Finish(done.request, "seq -> done (" + std::to_string(done.steps.size()) + " frames)");
    }
}

std::vector<std::string> SplitSteps(const std::string& rest) {
    std::vector<std::string> out;
    for (size_t start = 0; start <= rest.size();) {
        size_t end = rest.find("||", start);
        if (end == std::string::npos) end = rest.size();
        std::string step = rest.substr(start, end - start);
        while (!step.empty() && step.front() == ' ') step.erase(0, 1);
        while (!step.empty() && step.back() == ' ') step.pop_back();
        if (!step.empty()) out.push_back(step);
        start = end + 2;
    }
    return out;
}

// "reloadmap": the map opened last through the test channel, opened again the same way: a workshop map ("openworkshop")
// straight away, a saved create-mode map ("openmap") by going to the main menu and opening it from the Create page again
// (the editor starts afresh from the file; plugins keep running), a level ("open") straight away. Answered once it's
// open again (on a track, or the editor up), or after 60 s.
std::string gLastOpen;                      // the last openworkshop / openmap / open command
struct Reload {
    long long request = 0;
    int stage = 0;                          // 1: waiting for the main menu (openmap), 2: waiting for the map
    double deadline = 0, nextTry = 0;
    std::string command;
} gReload;

bool CreatePageEntry(const std::string& fragment, bool open) {
    for (eng::Obj o : Instances("WBP_TrackLibraryEntry_C", "Transient")) {
        const eng::Prop p = eng::FindProp(eng::ClassOf(o), "AssociatedPath");
        if (!p || eng::ReadFString(o + p.offset).find(fragment) == std::string::npos) continue;
        return !open || eng::Call(o, "LoadMapForEdit").Invoked();
    }
    return false;
}

void StartReload(const std::string& c) {
    if (gLastOpen.empty()) return Report(c + " -> no map opened through the test channel yet (openworkshop / openmap / open)");
    if (gReload.stage) return Report(c + " -> already reloading");
    gReload = {};
    gReload.command = gLastOpen;
    gReload.deadline = game::Seconds() + 60;
    if (gLastOpen.rfind("openmap ", 0) == 0) {
        if (!game::OpenLevel("Map_MainMenu")) return Report(c + " -> the main menu didn't open");
        gReload.stage = 1;
    } else {
        Run(gLastOpen);
        gReload.stage = 2;
        gReload.nextTry = game::Seconds() + 2;     // (the old map is still up for a moment)
    }
    gReload.request = Defer();
}

void ReloadFrame() {
    if (!gReload.stage) return;
    const double now = game::Seconds();
    if (now > gReload.deadline) {
        gReload.stage = 0;
        return Finish(gReload.request, "reloadmap -> not open again in 60 s (" + gReload.command + ")");
    }
    if (now < gReload.nextTry) return;
    gReload.nextTry = now + 0.5;
    if (gReload.stage == 1) {
        if (!CreatePageEntry(gReload.command.substr(8), false)) return;     // the Create page's entries not there yet
        CreatePageEntry(gReload.command.substr(8), true);
        gReload.stage = 2;
        gReload.nextTry = now + 2;
        return;
    }
    const bool editorMap = gReload.command.rfind("openmap ", 0) == 0;
    if (editorMap ? !editor::Open() : !race::OnTrack()) return;
    gReload.stage = 0;
    Finish(gReload.request, "reloadmap -> open again (" + gReload.command + ")");
}

// "editorcam": the track editor's camera (its pawn's location, the controller's rotation) as JSON; "editorcam <x> <y> <z>
// [<pitch> <yaw>]" moves it there (and turns it).
std::string EditorCam() {
    eng::Obj controller = game::PlayerController();
    eng::Obj pawn = controller ? eng::Call(controller, "K2_GetPawn").ReturnObj() : nullptr;
    if (!pawn || !editor::Open()) return "";
    const editor::Vec3 at = eng::Call(pawn, "K2_GetActorLocation").ReturnAs<editor::Vec3>();
    const editor::Rot r = eng::Call(controller, "GetControlRotation").ReturnAs<editor::Rot>();
    return "{\"pos\":[" + Num(at.x, 1) + "," + Num(at.y, 1) + "," + Num(at.z, 1) + "],\"pitch\":" + Num(r.pitch, 1) + ",\"yaw\":" +
           Num(r.yaw, 1) + ",\"roll\":" + Num(r.roll, 1) + "}";
}

void EditorCamCommand(const Args& a, const std::string& c) {
    eng::Obj controller = game::PlayerController();
    eng::Obj pawn = controller ? eng::Call(controller, "K2_GetPawn").ReturnObj() : nullptr;
    if (!pawn || !editor::Open()) return Report(c + " -> not in the track editor");
    // "editorcam lookat <x> <y> <z>": turned to face that point; "editorcam frame <piece id> [distance]": moved back from
    // that piece along the way the camera looks (default 1500), facing it
    if (Arg(a, 1) == "lookat" || Arg(a, 1) == "frame") {
        editor::Vec3 target;
        if (Arg(a, 1) == "lookat") {
            target = {std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str()), std::atof(Arg(a, 4).c_str())};
        } else {
            const int id = std::atoi(Arg(a, 2).c_str());
            eng::Obj piece = id >= 0 && id < eng::NumObjects() ? eng::ObjectAt(id) : nullptr;
            if (!piece || !eng::FunctionOn(piece, "K2_GetActorLocation")) return Report(c + " -> no piece " + Arg(a, 2));
            target = eng::Call(piece, "K2_GetActorLocation").ReturnAs<editor::Vec3>();
            const double distance = a.size() > 3 ? std::atof(Arg(a, 3).c_str()) : 1500.0;
            const editor::Vec3 f = editor::ViewForward();
            eng::Params p(eng::FunctionOn(pawn, "K2_SetActorLocation"));
            p.Set("NewLocation", editor::Vec3{target.x - f.x * distance, target.y - f.y * distance, target.z - f.z * distance});
            p.Set("bSweep", uint8_t{0});
            p.Set("bTeleport", uint8_t{1});
            eng::Invoke(pawn, p);
        }
        const editor::Vec3 at = eng::Call(pawn, "K2_GetActorLocation").ReturnAs<editor::Vec3>();
        const editor::Rot look = eng::Call(eng::FindCdo("KismetMathLibrary"), "FindLookAtRotation", at, target).ReturnAs<editor::Rot>();
        eng::Call(controller, "SetControlRotation", editor::Rot{look.pitch, look.yaw, 0});
        return Report("editorcam " + EditorCam());
    }
    if (a.size() >= 4) {
        eng::Params p(eng::FunctionOn(pawn, "K2_SetActorLocation"));
        p.Set("NewLocation", editor::Vec3{std::atof(Arg(a, 1).c_str()), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str())});
        p.Set("bSweep", uint8_t{0});
        p.Set("bTeleport", uint8_t{1});
        if (!eng::Invoke(pawn, p)) return Report(c + " -> the camera didn't move");
        if (a.size() >= 6) {
            const editor::Rot r{std::atof(Arg(a, 4).c_str()), std::atof(Arg(a, 5).c_str()), 0};
            eng::Call(controller, "SetControlRotation", r);
        }
    }
    Report("editorcam " + EditorCam());
}

// Prefixes that belong to the tools, not to the game: through the pipe they'd run as unknown commands. Refused by name,
// with what to send instead.
bool ToolPrefix(const std::string& word, std::string* why) {
    static const std::map<std::string, std::string> kTools = {
        {"sleep", "'sleep <s>' is a tool step: through the pipe use 'waitframes <n>' (30 frames a second headless)"},
        {"waiteditor", "'waiteditor' is a dev_session.py step: through the pipe poll 'agentstate' (\"editor\": true) or use reloadmap / openmap and wait"},
        {"waitstate", "'waitstate <regex>' is a tool step: through the pipe poll 'state' or 'agentstate'"},
        {"shot", "'shot <name>' is a tool step: through the pipe use 'render <name>'"},
    };
    const auto it = kTools.find(word);
    if (it == kTools.end()) return false;
    *why = it->second;
    return true;
}

// --- measurement commands ------------------------------------------------------------------------------------------

void Functions(const std::string& className) {
    eng::Obj cls = eng::FindClass(className);
    for (const auto& name : eng::FunctionNames(cls)) Report(className + "." + eng::Describe(eng::FindFunction(cls, name)));
}

void Props(const std::string& className, const std::string& filter) {
    const auto list = Instances(className, filter);
    if (list.empty()) return Report("no instance of " + className);
    eng::Obj o = list.front();
    Report("props of " + eng::PathOf(o));
    for (const auto& name : eng::PropertyNames(eng::ClassOf(o))) {
        const eng::Prop p = eng::FindProp(eng::ClassOf(o), name);
        Report("  " + name + " (" + eng::KindOf(p) + ") @" + hostlog::Hex(p.offset) + " size " + std::to_string(p.size) + " = " +
               Hex(o + p.offset, p.size));
    }
}

// "uitree <Class> [filter]": the widget tree of the first live (not default) instance of a class, one line a widget:
// depth, class, name, visibility (0 visible ... 4 self-hit-test-invisible), into user widgets' own trees. For measuring
// the game's UI.
void UiTree(const std::string& className, const std::string& filter, const std::string& startName) {
    const auto list = Instances(className, filter);
    if (list.empty()) return Report("no instance of " + className);
    std::string out;
    int lines = 0;
    std::function<void(eng::Obj, int)> walk = [&](eng::Obj w, int depth) {
        if (!w || depth > 40 || lines > 1500) return;
        uint8_t vis = 255;
        eng::ReadBytes(w, "Visibility", &vis, 1);
        out += "\n" + std::string(static_cast<size_t>(depth) * 2, ' ') + eng::ObjName(eng::ClassOf(w)) + " " + eng::ObjName(w) + " v" + std::to_string(vis);
        ++lines;
        if (eng::FindProp(eng::ClassOf(w), "WidgetTree")) {
            eng::Obj tree = eng::ReadObj(w, "WidgetTree");
            if (eng::Obj root = tree ? eng::ReadObj(tree, "RootWidget") : nullptr) walk(root, depth + 1);
        }
        if (eng::FunctionOn(w, "GetChildrenCount")) {
            const int32_t n = eng::Call(w, "GetChildrenCount").ReturnAs<int32_t>(0);
            for (int32_t i = 0; i < n && i < 200; ++i) walk(eng::Call(w, "GetChildAt", i).ReturnObj(), depth + 1);
        } else if (eng::FindProp(eng::ClassOf(w), "Content") && eng::FunctionOn(w, "GetContent")) {
            walk(eng::Call(w, "GetContent").ReturnObj(), depth + 1);
        }
        for (const char* slot : {"HeaderContent", "BodyContent"})          // an ExpandableArea's two parts
            if (eng::FindProp(eng::ClassOf(w), slot)) walk(eng::ReadObj(w, slot), depth + 1);
    };
    // "uitree <Class> <filter> <widget name>": from that widget of the instance's tree down
    eng::Obj start = list.front();
    if (!startName.empty())
        if (eng::Obj tree = eng::FindProp(eng::ClassOf(start), "WidgetTree") ? eng::ReadObj(start, "WidgetTree") : nullptr)
            eng::ForEachObject([&](eng::Obj o) {
                if (eng::ObjName(o) != startName || eng::OuterOf(o) != tree) return true;
                start = o;
                return false;
            });
    walk(start, 0);
    Report("uitree " + eng::PathOf(list.front()) + ":" + out);
}

// "whotext <text>": every live TextBlock (and subclass) showing that text, by path. For measuring the game's UI.
// "edhistory": the editor's undo history (BallestHistoryManager): its transactions, the last serial, and how many
// changes the open transaction holds. For measuring which calls make history entries.
void EdHistory() {
    eng::Obj cls = eng::FindClass("SKGMLEGizmoWorldSubsystem"), sub = nullptr;
    if (cls)
        eng::ForEachObject([&](eng::Obj o) {
            if (!eng::IsA(o, cls) || eng::IsDefaultObject(o)) return true;
            sub = o;
            return false;
        });
    eng::Obj manager = sub ? eng::ReadObj(sub, "HistoryManager") : nullptr;
    if (!manager) return Report("edhistory: no history manager");
    uint64_t serial = 0;
    struct { void* data; int32_t num, max; } transactions{}, active{};
    eng::ReadBytes(manager, "LastSerial", &serial, sizeof serial);
    eng::ReadBytes(manager, "Transactions", &transactions, sizeof transactions);
    eng::ReadBytes(manager, "ActiveTransaction", &active, sizeof active);   // (its first field: measured as an array)
    Report("edhistory: transactions=" + std::to_string(transactions.num) + " serial=" + std::to_string(serial) +
           " active=" + std::to_string(active.num));
}

void WhoText(const std::string& want) {
    eng::Obj cls = eng::FindClass("TextBlock"), lib = eng::FindCdo("KismetTextLibrary");
    if (!cls || !lib || want.empty()) return Report("whotext: nothing to look for");
    std::string out;
    int n = 0;
    eng::ForEachObject([&](eng::Obj o) {
        if (!eng::IsA(o, cls) || eng::IsDefaultObject(o) || n >= 20) return true;
        size_t size = 0;
        const eng::Params text = eng::Call(o, "GetText");
        const uint8_t* t = text.Return(&size);
        eng::Params conv(eng::FunctionOn(lib, "Conv_TextToString"));
        if (!t || !conv.SetArg(0, t, size) || !eng::Invoke(lib, conv)) return true;
        const uint8_t* r = conv.Return();
        if (!r || eng::ReadFString(r).find(want) == std::string::npos) return true;
        out += "\n" + eng::PathOf(o);
        ++n;
        return true;
    });
    Report("whotext '" + want + "': " + std::to_string(n) + out);
}

void Find(const std::string& fragment) {
    int shown = 0;
    eng::ForEachObject([&](eng::Obj o) {
        if (eng::ObjName(o).find(fragment) == std::string::npos) return true;
        Report("found " + eng::ObjName(eng::ClassOf(o)) + " " + eng::PathOf(o));
        return ++shown < 60;
    });
}

void Struct(const std::string& className, const std::string& function) {
    eng::Obj fn = eng::FindFunction(eng::FindClass(className), function);
    if (!fn) return Report("no function " + className + "." + function);
    for (const auto& param : eng::ParamsOf(fn)) {
        eng::Obj st = eng::StructOf(eng::FindProp(fn, param.name));
        if (!st) continue;
        Report(param.name + " is " + eng::ObjName(st));
        for (const auto& field : eng::PropertyNames(st)) {
            const eng::Prop fp = eng::FindProp(st, field);
            Report("  " + field + " @" + hostlog::Hex(fp.offset) + " size " + std::to_string(fp.size) + " " + eng::KindOf(fp) +
                   (eng::StructOf(fp) ? " " + eng::ObjName(eng::StructOf(fp)) : ""));
        }
    }
}

// "pov <filter>": watches a leaderboard entry's replay the way the game does, by handing the entry's own GhostKey
// (read, not built) to BP_MyPlayerController.PlayerWantsToPOVGhost. Calling the entry's Blueprint helpers directly
// hung the game once and crashed it once, so nothing on the entry is called.
void Pov(const std::string& filter) {
    const auto list = Instances("WBP_LeaderboardEntry_C", filter);
    if (list.empty()) return Report("no leaderboard entry matching " + filter);
    eng::Obj entry = list.front();
    bool hasKey = false;
    uint8_t key[96];
    if (!eng::ReadBool(entry, "bHasGhostKey", &hasKey) || !hasKey || !eng::ReadBytes(entry, "GhostKey", key, sizeof key))
        return Report("pov: " + eng::PathOf(entry) + " has no ghost key");
    eng::Obj controller = game::PlayerController();
    eng::Params p(eng::FunctionOn(controller, "PlayerWantsToPOVGhost"));
    const bool ok = p.Set("GhostKey", key, sizeof key) && eng::Invoke(controller, p);
    Report("pov " + eng::PathOf(entry) + (ok ? " -> ok" : " -> FAILED"));
}

void CallNoArgs(const std::string& className, const std::string& function, const std::string& filter) {
    const auto list = Instances(className, filter);
    if (list.empty()) return Report("no instance of " + className);
    const eng::Params p = eng::Call(list.front(), function.c_str());
    size_t size = 0;
    const uint8_t* ret = p.Return(&size);
    std::string result = ret ? " return " + Hex(ret, size) : "";
    if (ret && size == sizeof(eng::Obj))
        if (eng::Obj o = p.ReturnObj(); eng::IsLive(o)) result += " (" + eng::PathOf(o) + ")";
    Report("call " + eng::Describe(p.Fn()) + " on " + eng::PathOf(list.front()) + (p.Invoked() ? " ok" : " FAILED") + result);
}

// "callx <Class> <Function> [filter] | arg | arg ...": a call with arguments, for measuring the game.
//   i:5  f:1.5  d:1.5  u8:3  b:1  s:text (FString)  t:text (FText)  n:name (FName)  o:Class[,filter] (an object)
//   v:x,y,z (FVector)
// Every output parameter and the return value are reported (hex, and the object's path for pointers).
void CallWithArgs(const std::string& cmd) {
    std::vector<std::string> parts;
    for (size_t start = 0;;) {
        const size_t bar = cmd.find('|', start);
        std::string part = cmd.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
        while (!part.empty() && part.front() == ' ') part.erase(0, 1);
        while (!part.empty() && part.back() == ' ') part.pop_back();
        parts.push_back(part);
        if (bar == std::string::npos) break;
        start = bar + 1;
    }
    const std::vector<std::string> head = Words(parts[0]);
    auto word = [&](size_t i) { return i < head.size() ? head[i] : std::string(); };
    const auto list = Instances(word(1), word(3));
    if (list.empty()) return Report("no instance of " + word(1));
    eng::Obj target = list.front();
    eng::Params p(eng::FunctionOn(target, word(2).c_str()));
    std::vector<eng::Params> keepAlive;              // text and names built for arguments
    std::vector<std::wstring> strings;
    strings.reserve(parts.size());
    for (size_t i = 1; i < parts.size(); ++i) {
        const std::string& a = parts[i];
        const size_t colon = a.find(':');
        const std::string type = a.substr(0, colon), value = colon == std::string::npos ? "" : a.substr(colon + 1);
        const int index = static_cast<int>(i - 1);
        // A string, text, name or object written into a parameter of another kind is the same size but not the same
        // thing (a string written into an out FText hung the game once), so those kinds are checked.
        const auto params = eng::ParamsOf(p.Fn());
        std::vector<eng::ParamInfo> inputs;
        for (const auto& param : params)
            if (!param.isReturn) inputs.push_back(param);
        if (index >= static_cast<int>(inputs.size())) return Report("callx: more arguments than parameters");
        const std::string kind = eng::KindOf(eng::FindProp(p.Fn(), inputs[index].name));
        const std::string wanted = type == "s" ? "StrProperty" : type == "t" ? "TextProperty" : type == "n" ? "NameProperty" : "";
        if ((!wanted.empty() && kind != wanted) || (type == "o" && kind.find("Object") == std::string::npos && kind.find("Class") == std::string::npos))
            return Report("callx: argument " + std::to_string(i) + " (" + a + ") does not fit " + inputs[index].name + ", a " + kind);
        if (type == "i") p.SetArg(index, static_cast<int32_t>(std::atoi(value.c_str())));
        else if (type == "f") p.SetArg(index, static_cast<float>(std::atof(value.c_str())));
        else if (type == "d") p.SetArg(index, std::atof(value.c_str()));
        else if (type == "u8") p.SetArg(index, static_cast<uint8_t>(std::atoi(value.c_str())));
        else if (type == "b") p.SetArg(index, static_cast<uint8_t>(value == "1" || value == "true"));
        else if (type == "s" || type == "n") {
            strings.push_back(eng::Widen(value));
            const std::wstring& w = strings.back();
            const eng::FString fs{w.c_str(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
            if (type == "s") {
                p.SetArg(index, fs);
            } else {
                keepAlive.push_back(eng::Call(eng::FindCdo("KismetStringLibrary"), "Conv_StringToName", fs));
                size_t size = 0;
                const uint8_t* name = keepAlive.back().Return(&size);
                if (name) p.SetArg(index, name, size);
            }
        } else if (type == "t") {
            keepAlive.push_back(eng::MakeText(value));
            size_t size = 0;
            const uint8_t* text = keepAlive.back().Return(&size);
            if (text) p.SetArg(index, text, size);
        } else if (type == "o") {
            const size_t comma = value.find(',');
            const auto objects = Instances(value.substr(0, comma), comma == std::string::npos ? "" : value.substr(comma + 1));
            p.SetArg(index, objects.empty() ? nullptr : objects.front());
        } else if (type == "v") {
            double v[3] = {0, 0, 0};
            std::sscanf(value.c_str(), "%lf,%lf,%lf", &v[0], &v[1], &v[2]);
            p.SetArg(index, v, sizeof v);
        } else if (type == "v2") {                   // a Vector2D: x,y
            double v[2] = {0, 0};
            std::sscanf(value.c_str(), "%lf,%lf", &v[0], &v[1]);
            p.SetArg(index, v, sizeof v);
        } else {
            return Report("callx: unknown argument type '" + type + "'");
        }
    }
    const bool ok = eng::Invoke(target, p);
    std::string result;
    for (const auto& param : eng::ParamsOf(p.Fn())) {
        if (!param.isOut && !param.isReturn) continue;
        size_t size = 0;
        const uint8_t* bytes = p.Get(param.name.c_str(), &size);
        if (!bytes) continue;
        result += " " + param.name + "=" + Hex(bytes, size);
        eng::Obj o = nullptr;
        if (size == sizeof o) {
            std::memcpy(&o, bytes, sizeof o);
            if (eng::IsLive(o)) result += " (" + eng::PathOf(o) + ")";
        }
    }
    Report("callx " + eng::Describe(p.Fn()) + " on " + eng::PathOf(target) + (ok ? " ok" : " FAILED") + result);
}

// "materials [fragment]": loaded materials (UMaterial) whose blend mode is not opaque, with the mode, for finding one
// to reuse. EBlendMode: 0 opaque, 1 masked, 2 translucent, 3 additive, 4 modulate.
// "watch <leaderboard entry filter>": the game's replay camera follows that entry's ghost, which keeps playing in a
// race after "pov": BP_MyPlayerController.Start_FreeCam, then its AC_GhostFollowCam is given the entry's GhostKey
// (SetNativeGhostSource) and follows it. A long-running replay view for testing replay features.
void Watch(const std::string& filter) {
    const auto list = Instances("WBP_LeaderboardEntry_C", filter);
    if (list.empty()) return Report("no leaderboard entry matching " + filter);
    uint8_t key[96];
    bool hasKey = false;
    if (!eng::ReadBool(list.front(), "bHasGhostKey", &hasKey) || !hasKey || !eng::ReadBytes(list.front(), "GhostKey", key, sizeof key))
        return Report("watch: no ghost key");
    eng::Obj controller = game::PlayerController();
    eng::Call(controller, "Start_FreeCam");
    eng::Obj freeCam = eng::Call(controller, "GetViewTarget").ReturnObj();
    eng::Obj followCam = eng::ReadObj(freeCam, "AC_GhostFollowCam");
    eng::Obj ghosts = eng::Call(eng::FindCdo("SubsystemBlueprintLibrary"), "GetWorldSubsystem", controller,
                                eng::FindClass("BallestGhostWorldSubsystem")).ReturnObj();
    if (!followCam || !ghosts) return Report("watch: no follow camera or ghost subsystem");
    eng::Params source(eng::FunctionOn(followCam, "SetNativeGhostSource"));
    const bool ok = source.Set("Subsystem", ghosts) && source.Set("Key", key, sizeof key) && eng::Invoke(followCam, source);
    eng::Call(followCam, "SetGhostFollowEnabled", uint8_t{1});
    Report(std::string("watch -> ") + (ok && source.ReturnBool() ? "following" : "not following"));
}

// "objitem <Class> [filter]": the raw bytes of that object's entry in the global object array (FUObjectItem), for
// measuring the flag bits (root set and the like).
void ObjItem(const std::string& cls, const std::string& filter) {
    const auto list = Instances(cls, filter);
    if (list.empty()) return Report("no instance of " + cls);
    for (size_t n = 0; n < list.size() && n < 3; ++n) {
        eng::Obj o = list[n];
        int32_t index = -1;
        std::memcpy(&index, o + 0xC, 4);
        const uint8_t* item = eng::ItemOf(index);
        Report("objitem " + eng::PathOf(o) + " index " + std::to_string(index) + ": " + (item ? Hex(item, 24) : std::string("?")));
    }
}

void Materials(const std::string& fragment) {
    eng::Obj cls = eng::FindClass("Material");
    int shown = 0;
    eng::ForEachObject([&](eng::Obj o) {
        if (!eng::IsA(o, cls) || eng::IsDefaultObject(o)) return true;
        uint8_t mode = 0;
        if (!eng::ReadBytes(o, "BlendMode", &mode, 1) || mode == 0) return true;
        const std::string path = eng::PathOf(o);
        if (!fragment.empty() && path.find(fragment) == std::string::npos) return true;
        Report("material " + std::to_string(mode) + " " + path);
        return ++shown < 200;
    });
    Report("materials: " + std::to_string(shown) + " shown");
}

// The camera fade on each ball (the game's BallestCameraFadeComponent, from 2026-10-06): its settings and every mesh it
// has given fade materials, with the materials before and after.
void Fade(const std::string& filter) {
    auto names = [](const uint8_t* arr) {
        struct { eng::Obj* data; int32_t num, max; } h;
        std::memcpy(&h, arr, sizeof h);
        std::string out;
        for (int i = 0; i < h.num && i < 16; ++i) out += (i ? ", " : "") + (h.data[i] ? eng::PathOf(h.data[i]) : std::string("null"));
        return "[" + out + "]";
    };
    for (eng::Obj ball : Instances("BP_RollingBall_C", filter)) {
        eng::Obj fade = eng::ReadObj(ball, "CameraProximityFade");
        if (!fade) { Report("fade: " + eng::PathOf(ball) + " has none"); continue; }
        bool on = false;
        float start = 0, full = 0, pad = 0;
        eng::ReadBool(fade, "bFadeEnabled", &on);
        eng::ReadBytes(fade, "StartClearance", &start, 4);
        eng::ReadBytes(fade, "FullFadeClearance", &full, 4);
        eng::ReadBytes(fade, "VisualBoundsPadding", &pad, 4);
        struct { uint8_t* data; int32_t num, max; } snaps{};
        eng::ReadBytes(fade, "MaterialSnapshots", &snaps, sizeof snaps);
        Report("fade: " + eng::PathOf(ball) + " enabled " + std::to_string(on) + " start " + std::to_string(start) +
               " full " + std::to_string(full) + " padding " + std::to_string(pad) + " body " +
               eng::PathOf(eng::ReadObj(fade, "RadialBody")) + " snapshots " + std::to_string(snaps.num));
        for (int i = 0; i < snaps.num && i < 32; ++i) {
            const uint8_t* e = snaps.data + i * 0x48;
            eng::Obj mesh;
            std::memcpy(&mesh, e, sizeof mesh);
            std::string data;                   // the mesh's custom primitive data (floats)
            struct { float* data; int32_t num, max; } cpd{};
            if (mesh && eng::ReadBytes(mesh, "CustomPrimitiveData", &cpd, sizeof cpd))
                for (int k = 0; k < cpd.num && k < 8; ++k) data += " " + std::to_string(cpd.data[k]);
            Report("fade:   " + (mesh ? eng::PathOf(mesh) : std::string("null")) + " data" + data + " overrides " + names(e + 0x08) +
                   " originals " + names(e + 0x18) + " applied " + names(e + 0x28));
        }
    }
}

void ViewTarget() {
    eng::Obj controller = game::PlayerController();
    Report("controller " + eng::PathOf(controller) + " view target " + eng::PathOf(eng::Call(controller, "GetViewTarget").ReturnObj()));
}

std::string gSavedBall;                 // ballsave / ballload

using Args = std::vector<std::string>;

std::string Arg(const Args& a, size_t i) { return i < a.size() ? a[i] : std::string(); }

void Run(const std::string& cmd) {
    static const std::map<std::string, void (*)(const Args&, const std::string&)> commands = {
        {"state", [](const Args&, const std::string&) { Report("state " + ui::Status() + " | plugins: " + plugins::Summary()); }},
        {"click", [](const Args&, const std::string& c) { Report(c + (ui::SimulateClick(c.substr(6)) ? " -> ok" : " -> no such button")); }},
        {"select", [](const Args&, const std::string& c) {          // select <first option> <index> (the option may have spaces)
             const std::string rest = c.size() > 7 ? c.substr(7) : "";
             const size_t space = rest.find_last_of(' ');
             const std::string first = space == std::string::npos ? rest : rest.substr(0, space);
             const int index = space == std::string::npos ? 0 : std::atoi(rest.c_str() + space + 1);
             Report(c + (ui::SimulateSelect(first, index) ? " -> ok" : " -> no such dropdown"));
         }},
        {"slider", [](const Args& a, const std::string& c) {
             ui::SimulateSlider(static_cast<float>(std::atof(Arg(a, 1).c_str())));
             Report(c);
         }},
        {"submit", [](const Args&, const std::string& c) { Report(c + (ui::SimulateSubmit(c.substr(7)) ? " -> ok" : " -> no text input")); }},
        {"type", [](const Args&, const std::string& c) { Report(c + (ui::SimulateType(c.substr(5)) ? " -> ok" : " -> no text input")); }},
        {"press", [](const Args& a, const std::string& c) {
             input::Simulate(std::atoi(Arg(a, 1).c_str()));
             Report(c);
         }},
        {"post", [](const Args& a, const std::string& c) {       // post <vk> [ms]: a key pressed in the game's own window
             const int vk = std::atoi(Arg(a, 1).c_str());
             HWND w = static_cast<HWND>(game::WindowHandle());
             if (vk <= 0 || vk > 255) return Report(c + " -> which key?");
             if (!w)                                                // headless: the key through Enhanced Input instead
                 return StartGameKey(Arg(a, 1), std::max(1, std::atoi(Arg(a, 2).c_str()) / 33), c);
             const LPARAM scan = static_cast<LPARAM>(MapVirtualKeyW(static_cast<UINT>(vk), 0)) << 16;
             PostMessageW(w, WM_KEYDOWN, static_cast<WPARAM>(vk), 1 | scan);
             gPostedUps.push_back({vk, GetTickCount64() + static_cast<ULONGLONG>(std::max(30, std::atoi(Arg(a, 2).c_str())))});
             Report(c + " -> ok");
         }},
        {"splitref", [](const Args&, const std::string&) { Report(splitref::Status()); }},
        {"nghost", [](const Args&, const std::string&) { Report(nativeghost::SessionDescription()); }},    // the game's ghost session and records
        {"nghostload", [](const Args& a, const std::string&) {    // nghostload <steamid> <replay json file>: handed to the game's ghosts
             std::string text, error;
             if (FILE* f = _wfopen(eng::Widen(Arg(a, 2)).c_str(), L"rb")) {
                 char b[65536];
                 for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) text.append(b, n);
                 fclose(f);
             }
             Report("nghostload " + Arg(a, 1) + ": " + (text.empty() ? std::string("can't read the file") :
                                                         nativeghost::Load(Arg(a, 1), text, &error) ? std::string("ok") : error));
         }},
        {"nghostopen", [](const Args& a, const std::string&) {    // nghostopen <board name>: a ghost session for this local map
             std::string error;
             Report("nghostopen: " + (nativeghost::OpenSession(Arg(a, 1), &error) ? nativeghost::SessionDescription() : error));
         }},
        {"nghostrival", [](const Args& a, const std::string&) {   // nghostrival <steamid> <replay json file>: as one of the game's rivals
             std::string text, error;
             if (FILE* f = _wfopen(eng::Widen(Arg(a, 2)).c_str(), L"rb")) {
                 char b[65536];
                 for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) text.append(b, n);
                 fclose(f);
             }
             Report("nghostrival " + Arg(a, 1) + ": " + (text.empty() ? std::string("can't read the file") :
                                                          nativeghost::LoadAsRival(Arg(a, 1), text, &error) ? std::string("ok") : error));
         }},
        {"nghostsel", [](const Args& a, const std::string&) {     // nghostsel <steamid> <0 inherit|1 show|2 hide>
             std::string error;
             Report("nghostsel " + Arg(a, 1) + " " + Arg(a, 2) + ": " +
                    (nativeghost::Select(Arg(a, 1), std::atoi(Arg(a, 2).c_str()), &error) ? std::string("ok") : error));
         }},
        {"rowhover", [](const Args& a, const std::string& c) {    // rowhover <i|-1>: as if the mouse were over row i's tile
             leaderboard::TestHoverRow(std::atoi(Arg(a, 1).c_str()));
             Report(c + " -> ok");
         }},
        {"rowtoggle", [](const Args& a, const std::string& c) {   // rowtoggle <i>: a click on the leaderboard row i's ghost toggle
             leaderboard::TestGhostRow(std::atoi(Arg(a, 1).c_str()));
             Report(c + " -> ok");
         }},
        {"tagname", [](const Args& a, const std::string&) { Report("tagname: " + nativeghost::RenameTags(Arg(a, 1), Arg(a, 2))); }},
        {"assetplugin", [](const Args& a, const std::string&) {    // assetplugin <id>: gate + mount its assets/ (as at start)
             const std::string id = Arg(a, 1);
             const int n = id.empty() || id.find_first_of("\\/.") != std::string::npos ? 0
                         : assets::MountPluginAssets(id, plugins::Dir() + L"\\" + eng::Widen(id) + L"\\assets");
             Report("assetplugin " + id + ": mounted " + std::to_string(n));
         }},
        {"assetreload", [](const Args& a, const std::string&) {    // assetreload <plugin id>: newer assets/ build, no restart
             // assetreload <plugin id>: reloads the plugin, which mounts any newer build in its assets/ folder. Re-wear its
             // ball after (wear ball -; wear ball <id>) so the model is rebuilt from the newest build.
             const std::string id = Arg(a, 1);
             const ULONGLONG t0 = GetTickCount64();
             plugins::Unload(id);
             assets::CollectGarbage();
             const bool ok = plugins::Load(id);
             Report("assetreload " + id + ": " + (ok ? "reloaded" : "load failed") + " in " +
                    std::to_string(GetTickCount64() - t0) + " ms");
         }},
        {"localrec", [](const Args&, const std::string& c) {        // localrec <level name>: the game's record for it
             const std::string level = c.size() > 9 ? c.substr(9) : "";
             double best = 0;
             int splits = 0, samples = 0;
             const bool found = localrecords::Read(level, &best, &splits, &samples);
             Report("localrec '" + level + "': " + (found ? "best " + std::to_string(best) + " s, " + std::to_string(splits) + " splits, " +
                                                            std::to_string(samples) + " samples" : std::string("none")) + ", medal " + std::to_string(localrecords::Medal(level)));
         }},
        {"localclear", [](const Args&, const std::string& c) {      // localclear <level name>
             std::string error;
             Report("localclear: " + (localrecords::Clear(c.size() > 11 ? c.substr(11) : "", &error) ? std::string("ok") : error));
         }},
        {"savetest", [](const Args&, const std::string& c) {        // savetest <level>: the game's own Run Fixup Save of a 900 s record
             const std::string level = c.size() > 9 ? c.substr(9) : "";
             eng::Obj controller = game::PlayerController();
             eng::Obj gi = controller ? eng::Call(eng::FindCdo("GameplayStatics"), "GetGameInstance", controller).ReturnObj() : nullptr;
             eng::Params p(gi ? eng::FunctionOn(gi, "Run Fixup Save") : nullptr);
             if (!p.Fn()) return Report("savetest: no Run Fixup Save");
             std::vector<uint8_t> record(static_cast<size_t>(p.SizeOf("Highscore")), 0);
             const std::wstring w = eng::Widen(level);
             const eng::FString name{w.c_str(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
             std::memcpy(record.data(), &name, sizeof name);
             const double best = 900.0;
             std::memcpy(record.data() + 0x10, &best, sizeof best);
             p.Set("Highscore", record.data(), record.size());
             p.Set("LevelName", name);
             Report(std::string("savetest: ") + (eng::Invoke(gi, p) ? "called" : "failed"));
         }},
        {"localsuppress", [](const Args&, const std::string& c) {   // localsuppress <level name>
             std::string error;
             Report("localsuppress: " + (localrecords::Suppress(c.size() > 14 ? c.substr(14) : "", &error) ? std::string("ok") : error));
         }},
        {"ghostlook", [](const Args&, const std::string&) { Report("ghostlook: " + nativeghost::Appearance()); }},
        {"nametags", [](const Args&, const std::string&) { Report("nametags: " + nativeghost::NameTags()); }},
        {"nghostwatch", [](const Args& a, const std::string&) {   // nghostwatch <steamid>: the game's replay mode for that ghost
             std::string error;
             Report("nghostwatch: " + (nativeghost::Watch(Arg(a, 1), &error) ? std::string("in replay mode") : error));
         }},
        {"nghostas", [](const Args& a, const std::string&) { Report("nghostas: " + nativeghost::DebugReopenAs(Arg(a, 1))); }},
        {"povtest", [](const Args& a, const std::string&) { Report("povtest: " + nativeghost::DebugWatch(Arg(a, 1))); }},
        {"stoppov", [](const Args&, const std::string& c) {         // the game's own exit from replay mode (PlayerWantsToStopPOV)
             Report(c + (nativeghost::StopWatching() ? " -> ok" : " -> not in replay mode"));
         }},
        {"rowclick", [](const Args& a, const std::string& c) {    // rowclick <i>: a click on the leaderboard's extra row i
             leaderboard::TestClickRow(std::atoi(Arg(a, 1).c_str()));
             Report(c + " -> ok");
         }},
        {"rowsscroll", [](const Args& a, const std::string& c) {  // rowsscroll <offset>: the rows' list scrolled there
             leaderboard::TestScroll(static_cast<float>(std::atof(Arg(a, 1).c_str())));
             Report(c + " -> ok");
         }},
        {"rowstab", [](const Args&, const std::string& c) {      // rowstab: as if the leaderboard's rows button were clicked
             leaderboard::TestToggleTab();
             Report(c + " -> ok");
         }},
        {"rowpin", [](const Args& a, const std::string& c) {      // rowpin <i>: a click on the extra row i's rank (pin)
             leaderboard::TestPinRow(std::atoi(Arg(a, 1).c_str()));
             Report(c + " -> ok");
         }},
        {"clickat", [](const Args& a, const std::string& c) {    // clickat <x> <y>: a left click posted to the game's window
             HWND w = static_cast<HWND>(game::WindowHandle());       // (client pixels); the real mouse isn't moved
             if (!w) return StartTap(a, c);                          // headless: a tap at the same pixel
             const LPARAM at = MAKELPARAM(std::atoi(Arg(a, 1).c_str()), std::atoi(Arg(a, 2).c_str()));
             PostMessageW(w, WM_MOUSEMOVE, 0, at);
             PostMessageW(w, WM_LBUTTONDOWN, MK_LBUTTON, at);
             PostMessageW(w, WM_LBUTTONUP, 0, at);
             Report(c + " -> ok");
         }},
        {"mouseat", [](const Args& a, const std::string& c) {    // mouseat <x> <y> | mouseat off: where plugins see the mouse
             const bool on = Arg(a, 1) != "off";                     // (widget units); the real mouse isn't moved
             game::SimulateMouse(on, std::atof(Arg(a, 1).c_str()), std::atof(Arg(a, 2).c_str()));
             Report(c);
         }},
        {"hold", [](const Args& a, const std::string& c) {       // hold <vk> 1|0: a key or button held, for posted clicks
             input::SimulateHeld(std::atoi(Arg(a, 1).c_str()), Arg(a, 2) != "0");
             Report(c);
         }},
        {"fakereplay", [](const Args& a, const std::string&) { replay::Simulate(Arg(a, 1) == "on", a.size() > 2 ? std::atof(Arg(a, 2).c_str()) : 30); }},
        {"replaytime", [](const Args&, const std::string&) {
             Report("replay time " + std::to_string(replay::Time()) + " of " + std::to_string(replay::Length()));
         }},
        {"install", [](const Args& a, const std::string& c) {
             registry::Install(Arg(a, 1));
             Report(c + " -> " + (registry::Pending(Arg(a, 1)).empty() ? "nothing to do" : registry::Pending(Arg(a, 1))));
         }},
        {"remove", [](const Args& a, const std::string& c) {
             registry::Remove(Arg(a, 1));
             Report(c + " -> " + (registry::Pending(Arg(a, 1)).empty() ? "nothing to do" : registry::Pending(Arg(a, 1))));
         }},
        {"setting", [](const Args& a, const std::string& c) {
             const auto& list = settings::List();
             for (size_t i = 0; i < list.size(); ++i)
                 if (list[i].pluginId == Arg(a, 1) && list[i].variable == Arg(a, 2)) {
                     // the value is the rest of the line (it may have spaces)
                     const size_t at = c.find(Arg(a, 2)) + Arg(a, 2).size() + 1;
                     const std::string value = at < c.size() ? c.substr(at) : "";
                     return Report(c + (settings::Set(i, value) ? " -> " + settings::Get(i) : " -> not a value"));
                 }
             Report(c + " -> no such setting");
         }},
        {"editor", [](const Args& a, const std::string&) {
             if (Arg(a, 1) == "rotatecontext") editor::ForceRotateContext(Arg(a, 2) == "on");
             if (Arg(a, 1) == "pieces") return Report(editor::PiecesStatus());
             if (Arg(a, 1) == "budget") {                   // editor budget [limit]: used of limit, and set the limit
                 if (a.size() > 2) editor::SetBudgetLimit(-2, std::atoi(Arg(a, 2).c_str()));
                 return Report("editor budget " + std::to_string(editor::BudgetUsed()) + " of " + std::to_string(editor::BudgetLimit()));
             }
             if (Arg(a, 1) == "screen") {                   // editor screen <id>: where the piece's middle is, in window pixels
                 double x = 0, y = 0;
                 const bool on = editor::ScreenPosition(std::atoi(Arg(a, 2).c_str()), &x, &y);
                 const float scale = eng::Call(eng::FindCdo("WidgetLayoutLibrary"), "GetViewportScale", game::PlayerController()).ReturnAs<float>(0.0f);
                 char buf[128];
                 std::snprintf(buf, sizeof buf, "editor screen %s: %s %.0f,%.0f", Arg(a, 2).c_str(), on ? "on screen" : "off screen", x * scale, y * scale);
                 return Report(buf);
             }
             if (Arg(a, 1) == "call") Report(Arg(a, 2) + (editor::CallHandler(Arg(a, 2)) ? " -> ok" : " -> failed"));
             if (Arg(a, 1) == "clicks") {
                 editor::SetWatchingClicks(Arg(a, 2) != "off");
                 Report(std::string("editor clicks ") + (Arg(a, 2) != "off" ? "watched" : "left to the game"));
             }
             if (Arg(a, 1) == "select") {                   // editor select <id>,<id>,...
                 std::vector<int> ids;
                 const std::string list = Arg(a, 2);
                 for (size_t i = 0; i < list.size(); i = list.find(',', i) == std::string::npos ? list.size() : list.find(',', i) + 1)
                     ids.push_back(std::atoi(list.c_str() + i));
                 editor::Select(ids);
             }
             Report(editor::Status());
         }},
        {"openworkshop", [](const Args& a, const std::string& c) {  // openworkshop <published file id>: as the host's Tracks API
             gLastOpen = c;
             Report(c + (tracks::OpenWorkshop(std::strtoull(Arg(a, 1).c_str(), nullptr, 10)) ? " -> started" : " -> failed: " + tracks::OpenState()));
         }},
        {"teleport", [](const Args& a, const std::string& c) {       // teleport <x> <y> <z>: the ball being played
             Report(c + (race::MoveBall(std::atof(Arg(a, 1).c_str()), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str()))
                             ? " -> ok" : " -> no ball"));
         }},
        {"fps", [](const Args&, const std::string& c) {            // fps: the average frame rate since the last "fps"
             const double now = game::Seconds();
             if (gFpsSince >= 0 && now > gFpsSince)
                 Report(c + " -> " + std::to_string(static_cast<double>(gHostFrames - gFpsFrames) / (now - gFpsSince)) + " frames a second over " +
                        std::to_string(now - gFpsSince) + " s");
             else
                 Report(c + " -> counting from now");
             gFpsSince = now;
             gFpsFrames = gHostFrames;
         }},
        {"pp", [](const Args& a, const std::string& c) {           // pp <setting> <x> [y z w]: a post-process setting (test filter)
             std::string error;
             const bool ok = postprocess::Set(-2, Arg(a, 1), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str()),
                                              std::atof(Arg(a, 4).c_str()), a.size() > 5 ? std::atof(Arg(a, 5).c_str()) : 1.0, &error);
             Report(c + (ok ? " -> ok" : " -> " + error));
         }},
        {"ppweight", [](const Args& a, const std::string& c) {     // ppweight <0..1>: the test filter's strength; ppclear: none
             Report(c + (postprocess::Weight(-2, std::atof(Arg(a, 1).c_str())) ? " -> ok" : " -> failed"));
         }},
        {"ppclear", [](const Args&, const std::string& c) {
             postprocess::Clear(-2);
             Report(c + " -> ok");
         }},
        {"console", [](const Args&, const std::string& c) {        // console <command>: an engine console command (t.MaxFPS 30)
             const std::wstring command = eng::Widen(c.size() > 8 ? c.substr(8) : "");
             eng::Obj lib = eng::FindCdo("KismetSystemLibrary");
             eng::Params p(eng::FunctionOn(lib, "ExecuteConsoleCommand"));
             p.Set("WorldContextObject", game::PlayerController());
             p.Set("Command", eng::FString{command.c_str(), static_cast<int32_t>(command.size() + 1), static_cast<int32_t>(command.size() + 1)});
             Report(c + (eng::Invoke(lib, p) ? " -> ok" : " -> failed"));
         }},
        {"prefab", [](const Args&, const std::string& c) {         // prefab <line>: a line through the game's own console
             const prefabs::Reply r = prefabs::RunLine(c.size() > 7 ? c.substr(7) : "");
             Report(c + (r.ran ? " -> " : " -> failed: ") + r.text + " | folder " + prefabs::Folder());
         }},
        {"editorundo", [](const Args&, const std::string& c) {    // editorundo: the editor's Undo (as Ctrl+Z), then its piece count
             const bool ok = editor::Undo();
             Report(c + (ok ? " -> ok, " : " -> failed, ") + std::to_string(editor::Pieces().size()) + " pieces");
         }},
        {"piececount", [](const Args&, const std::string& c) { Report(c + " -> " + std::to_string(editor::Pieces().size())); }},
        {"prefabplace", [](const Args& a, const std::string& c) {  // prefabplace <name> [raw|dx]: Prefabs::Spawn + Editor::MoveSelection by dx (raw: the bare console line), timed
             const double t0 = game::Seconds();
             const int o0 = eng::NumObjects();
             std::vector<int> made;
             prefabs::Reply r;
             if (Arg(a, 2) == "raw") {
                 r = prefabs::RunLine("ballest.editor.spawnprefab " + Arg(a, 1));
                 made = editor::Selection();
             } else {
                 r = prefabs::Spawn(Arg(a, 1), &made);
             }
             const double t1 = game::Seconds();
             const int o1 = eng::NumObjects();
             char line[256];
             std::snprintf(line, sizeof line, " | %zu pieces, spawn %.0f ms, objects %d -> %d", made.size(), (t1 - t0) * 1000, o0, o1);
             std::string out = c + " -> " + r.text + line;
             if (Arg(a, 2) != "raw" && !made.empty()) {
                 const bool moved = editor::MoveSelection({std::atof(Arg(a, 2).c_str()), 0, 0});
                 std::snprintf(line, sizeof line, "; move %s %.0f ms, objects -> %d, selected %zu", moved ? "ok" : "failed",
                               (game::Seconds() - t1) * 1000, eng::NumObjects(), editor::Selection().size());
                 out += line;
             }
             Report(out);
         }},
        {"spin", [](const Args& a, const std::string& c) {         // spin <x> <y> <z>: the ball's spin (degrees a second)
             eng::Obj pawn = eng::Call(game::PlayerController(), "K2_GetPawn").ReturnObj();
             eng::Obj sphere = pawn ? eng::ReadObj(pawn, "Sphere") : nullptr;
             if (!sphere) return Report(c + " -> no ball");
             struct V { double x, y, z; } v{std::atof(Arg(a, 1).c_str()), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str())};
             eng::Params p(eng::FunctionOn(sphere, "SetPhysicsAngularVelocityInDegrees"));
             p.Set("NewAngVel", v);
             p.Set("bAddToCurrent", uint8_t{0});
             Report(c + (eng::Invoke(sphere, p) ? " -> ok" : " -> failed"));
         }},
        {"playsound", [](const Args&, const std::string& c) {      // playsound <file.wav or game sound path>: Draw::Sound
             Report(c + (draw::Sound(c.size() > 10 ? c.substr(10) : "", 1, 1) ? " -> ok" : " -> failed"));
         }},
        {"soundstate", [](const Args&, const std::string& c) {     // soundstate: whether the last custom sound is playing
             Report(c + " -> " + draw::LastSoundState());
         }},
        {"fling", [](const Args& a, const std::string& c) {        // fling <vx> <vy> <vz>: the ball's velocity (cm/s), as a hit gives it
             eng::Obj pawn = eng::Call(game::PlayerController(), "K2_GetPawn").ReturnObj();
             eng::Obj sphere = pawn ? eng::ReadObj(pawn, "Sphere") : nullptr;
             if (!sphere) return Report(c + " -> no ball");
             struct V { double x, y, z; } v{std::atof(Arg(a, 1).c_str()), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str())};
             eng::Params p(eng::FunctionOn(sphere, "SetPhysicsLinearVelocity"));
             p.Set("NewVel", v);
             p.Set("bAddToCurrent", uint8_t{0});
             Report(c + (eng::Invoke(sphere, p) ? " -> ok" : " -> failed"));
         }},
        {"checkpoints", [](const Args&, const std::string&) {      // the map's checkpoints, the current one, the counters
             Report("checkpoints " + std::to_string(race::CheckpointCount()) + ", current " + std::to_string(race::CurrentCheckpoint()) +
                    " | restarts " + std::to_string(race::Restarts()) + " respawns " + std::to_string(race::Respawns()) +
                    " falls " + std::to_string(race::Falls()));
             for (int i = 0; i < race::CheckpointCount(); ++i) {
                 double x = 0, y = 0, z = 0;
                 double tx = 0, ty = 0, tz = 0;
                 race::CheckpointPosition(i, &x, &y, &z);
                 const bool trigger = race::CheckpointTrigger(i, &tx, &ty, &tz);
                 char line[160];
                 std::snprintf(line, sizeof line, "  %d at %.0f %.0f %.0f, trigger %s%.0f %.0f %.0f", i, x, y, z, trigger ? "" : "(none) ", tx, ty, tz);
                 Report(line);
             }
         }},
        {"openstate", [](const Args&, const std::string&) { Report("openstate " + tracks::OpenState()); }},
        {"openlocallist", [](const Args& a, const std::string& c) {  // openlocallist <index> <file>|<file>|...
             std::vector<std::string> names;
             const std::string rest = c.substr(c.find(' ', 14) + 1);
             for (size_t at = 0; at <= rest.size();) {
                 const size_t bar = rest.find('|', at);
                 names.push_back(rest.substr(at, bar == std::string::npos ? std::string::npos : bar - at));
                 if (bar == std::string::npos) break;
                 at = bar + 1;
             }
             Report(c + (tracks::OpenLocalList(names, std::atoi(Arg(a, 1).c_str())) ? " -> ok" : " -> failed: " + tracks::OpenState()));
         }},
        {"openlocal", [](const Args&, const std::string& c) {     // openlocal <map file name>: a saved map raced (Tracks::OpenLocal)
             Report(c + (tracks::OpenLocal(c.substr(10)) ? " -> ok" : " -> failed: " + tracks::OpenState()));
         }},
        {"open", [](const Args& a, const std::string& c) {
             if (Arg(a, 1) != "Map_MainMenu") gLastOpen = c;
             Report(c + (game::OpenLevel(Arg(a, 1)) ? " -> ok" : " -> failed"));
         }},
        {"functions", [](const Args& a, const std::string&) { Functions(Arg(a, 1)); }},
        {"instances", [](const Args& a, const std::string&) {
             for (eng::Obj o : Instances(Arg(a, 1), Arg(a, 2))) Report("instance " + eng::PathOf(o));
         }},
        {"props", [](const Args& a, const std::string&) { Props(Arg(a, 1), Arg(a, 2)); }},
        {"find", [](const Args& a, const std::string&) { Find(Arg(a, 1)); }},
        {"edhistory", [](const Args&, const std::string&) { EdHistory(); }},
        {"whotext", [](const Args&, const std::string& c) { WhoText(c.size() > 8 ? c.substr(8) : ""); }},
        {"uitree", [](const Args& a, const std::string&) { UiTree(Arg(a, 1), Arg(a, 2) == "-" ? "" : Arg(a, 2), Arg(a, 3)); }},
        {"objects", [](const Args&, const std::string&) {          // objects: UObjects held now (garbage not yet
             int held = 0;                                           // collected included), and the table's size
             const int size = eng::NumObjects();
             for (int i = 0; i < size; ++i) held += eng::ObjectAt(i) ? 1 : 0;
             Report("objects " + std::to_string(held) + " of a table of " + std::to_string(size));
         }},
        {"struct", [](const Args& a, const std::string&) { Struct(Arg(a, 1), Arg(a, 2)); }},
        {"call", [](const Args& a, const std::string&) { CallNoArgs(Arg(a, 1), Arg(a, 2), Arg(a, 3)); }},
        {"callx", [](const Args&, const std::string& c) { CallWithArgs(c); }},
        {"viewtarget", [](const Args&, const std::string&) { ViewTarget(); }},
        {"pov", [](const Args& a, const std::string&) { Pov(Arg(a, 1)); }},
        {"fade", [](const Args& a, const std::string&) { Fade(Arg(a, 1)); }},
        {"setfloat", [](const Args& a, const std::string& c) {    // setfloat <Class> <filter> <property> <value>: on each
             const float v = std::strtof(Arg(a, 4).c_str(), nullptr);
             int n = 0;
             for (eng::Obj o : Instances(Arg(a, 1), Arg(a, 2))) n += eng::WriteBytes(o, Arg(a, 3), &v, sizeof v) ? 1 : 0;
             Report(c + " -> " + std::to_string(n) + " set");
         }},
        {"materials", [](const Args& a, const std::string&) { Materials(Arg(a, 1)); }},
        {"watch", [](const Args& a, const std::string&) { Watch(Arg(a, 1)); }},
        {"objitem", [](const Args& a, const std::string&) { ObjItem(Arg(a, 1), Arg(a, 2)); }},
        {"loadglass", [](const Args&, const std::string&) { Report(replay::TestLoadGlass()); }},
        {"crash", [](const Args& a, const std::string&) {
             if (a.size() > 1) return plugins::CrashNext(Arg(a, 1));     // "crash <plugin id>": in that plugin's next call
             Report("crash: faulting in host code now");
             *static_cast<volatile int*>(nullptr) = 1;
         }},
        {"cosmetic", [](const Args& a, const std::string&) {
             const std::string kind = Arg(a, 1), id = Arg(a, 2), what = Arg(a, 3);
             const bool ok = kind == "ball"  ? cosmetics::AddBall(id, id, eng::Widen(what), L"")
                             : kind == "hat" ? cosmetics::AddHat(id, id, what, a.size() > 4 ? std::atof(Arg(a, 4).c_str()) : 1, L"")
                                             : cosmetics::AddBfx(id, id, what, std::atof(Arg(a, 4).c_str()), L"");
             Report("cosmetic " + kind + " " + id + (ok ? " -> ok" : " -> failed"));
         }},
        {"cosmetics", [](const Args&, const std::string&) { Report(cosmetics::Status()); }},
        {"movetrace", [](const Args& a, const std::string& c) {    // movetrace on|off: log models' moves and the ball's fall
             models::TraceMoves(Arg(a, 1) == "on");
             Report(c + " -> ok");
         }},
        {"wear", [](const Args& a, const std::string& c) {        // wear ball|hat|bfx <custom id> ("-" for the game's own)
             const cosmetics::Kind kind = Arg(a, 1) == "hat" ? cosmetics::Kind::Hat : Arg(a, 1) == "bfx" ? cosmetics::Kind::Bfx : cosmetics::Kind::Ball;
             Report(c + (cosmetics::Equip(kind, Arg(a, 2) == "-" ? "" : Arg(a, 2)) ? " -> ok" : " -> failed"));
         }},
        {"cosmodel", [](const Args& a, const std::string& c) {    // cosmodel ball|hat <id> <model file> [ball image]
             std::string text;
             if (FILE* f = _wfopen(eng::Widen(Arg(a, 3)).c_str(), L"rb")) {
                 char buf[4096];
                 for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
                 fclose(f);
             }
             const bool ok = Arg(a, 1) == "ball" ? cosmetics::AddBall(Arg(a, 2), Arg(a, 2), eng::Widen(Arg(a, 4)), L"", text)
                                                 : cosmetics::AddHat(Arg(a, 2), Arg(a, 2), "", 1, L"", text);
             Report(c + (ok ? " -> ok" : " -> failed"));
         }},
        {"cosmetictile", [](const Args& a, const std::string& c) {
             Report(c + (cosmetics::ClickTile(std::atoi(Arg(a, 1).c_str())) ? " -> ok" : " -> failed"));
         }},
        {"cosmode", [](const Args& a, const std::string& c) {      // cosmode public|local: the Customize page's mode
             Report(c + (cosmetics::SetLocalMode(Arg(a, 1) == "local") ? " -> ok" : " -> no page"));
         }},
        {"extratab", [](const Args& a, const std::string& c) {     // extratab <slot> | extratab -: an extra's tab, or the page's own
             Report(c + (cosmetics::ShowExtraTab(Arg(a, 1) == "-" ? "" : Arg(a, 1)) ? " -> ok" : " -> failed"));
         }},
        {"wearextra", [](const Args& a, const std::string& c) {    // wearextra <slot> <id> ("-" for none)
             Report(c + (cosmetics::EquipExtra(Arg(a, 1), Arg(a, 2) == "-" ? "" : Arg(a, 2)) ? " -> ok" : " -> failed"));
         }},
        {"extratile", [](const Args& a, const std::string& c) {    // extratile <n>: presses a tile on the shown extra tab
             Report(c + (cosmetics::ClickExtraTile(std::atoi(Arg(a, 1).c_str())) ? " -> ok" : " -> failed"));
         }},
        {"children", [](const Args& a, const std::string&) {       // children <owner class> <property>: a panel's children
             const auto owners = Instances(Arg(a, 1), "Transient");
             if (owners.empty()) return Report("children: no " + Arg(a, 1));
             eng::Obj panel = eng::ReadObj(owners.front(), Arg(a, 2));
             const int32_t n = eng::Call(panel, "GetChildrenCount").ReturnAs<int32_t>(-1);
             Report("children of " + eng::PathOf(panel) + ": " + std::to_string(n));
             for (int32_t i = 0; i < n && i < 40; ++i) {
                 eng::Obj c = eng::Call(panel, "GetChildAt", i).ReturnObj();
                 Report("  " + std::to_string(i) + " " + eng::ObjName(eng::ClassOf(c)) + " " + eng::PathOf(c));
             }
         }},
        {"loadasset", [](const Args& a, const std::string&) {
             eng::Obj o = cosmetics::LoadAsset(eng::Widen(Arg(a, 1)));
             Report("loadasset " + Arg(a, 1) + " -> " + (o ? eng::PathOf(o) : std::string("null")));
         }},
        {"fnbytes", [](const Args& a, const std::string&) {       // a UFunction's words; exe pointers marked
             eng::Obj fn = eng::FindFunction(eng::FindClass(Arg(a, 1)), Arg(a, 2));
             if (!fn) return Report("fnbytes: no function");
             std::string line;
             for (int off = 0; off < 0x100; off += 8) {
                 uint64_t v = 0;
                 std::memcpy(&v, fn + off, 8);
                 line += hostlog::Hex(off) + "=" + hostlog::Hex(v) + (eng::InImage(reinterpret_cast<void*>(v)) ? "* " : " ");
             }
             Report("fnbytes " + Arg(a, 2) + " base " + hostlog::Hex(eng::Base()) + ": " + line);
         }},
        {"glasslook", [](const Args& a, const std::string& c) {     // glasslook <lean 0|1> <lead 0|1>
             models::TuneGlassProbeLook(Arg(a, 1) != "0", Arg(a, 2) != "0");
             Report(c + " -> ok");
         }},
        {"glassrate", [](const Args& a, const std::string& c) {     // glassrate <seconds between captures> [face pixels]
             models::TuneGlassProbe(std::atof(Arg(a, 1).c_str()), std::atoi(Arg(a, 2).c_str()));
             Report(c + " -> ok");
         }},
        {"glassprobe", [](const Args& a, const std::string& c) {    // glassprobe on|off: allow live reflections (default on)
             models::SetGlassProbe(Arg(a, 1) == "on");
             Report(c + " -> ok");
         }},
        {"glassparent", [](const Args& a, const std::string& c) {   // glassparent <material path>|default: then re-wear the ball
             models::SetRefractingGlassParent(Arg(a, 1) == "default" ? "" : Arg(a, 1));
             Report(c + " -> ok");
         }},
        {"glasstex", [](const Args& a, const std::string& c) {    // glasstex <asset path> <parameter...>: live glass texture
             std::string name;
             for (size_t i = 2; i < a.size(); ++i) name += (name.empty() ? "" : " ") + a[i];
             Report(c + " -> " + std::to_string(models::TuneRefractingGlassTexture(name, Arg(a, 1))) + " material(s)");
         }},
        {"glassset", [](const Args& a, const std::string& c) {    // glassset <parameter> <value> [g b a]: live refracting glass
             // The parameter name can hold spaces ("[Glass] Refraction"): everything before the first number.
             std::string name;
             std::vector<float> values;
             for (size_t i = 1; i < a.size(); ++i) {
                 char* end = nullptr;
                 const float v = std::strtof(a[i].c_str(), &end);
                 if (end && *end == 0 && !a[i].empty()) values.push_back(v);
                 else name += (name.empty() ? "" : " ") + a[i];
             }
             Report(c + " -> " + std::to_string(models::TuneRefractingGlass(name, values)) + " material(s)");
         }},
        {"matparams", [](const Args& a, const std::string&) {    // matparams <material>: its parameter names and values
             eng::Obj m = cosmetics::LoadAsset(eng::Widen(Arg(a, 1)));
             if (!m) m = eng::FindObjectByName(Arg(a, 1));          // a material made at runtime, by its name
             if (!m) return Report("matparams: not loaded");
             // Entry sizes, measured: FScalarParameterValue 36, FVectorParameterValue 48, FTextureParameterValue 40.
             for (const auto& [list, entrySize] : {std::pair{"ScalarParameterValues", 36}, std::pair{"VectorParameterValues", 48},
                                                   std::pair{"TextureParameterValues", 40}}) {
                 struct { uint8_t* data; int32_t num, max; } arr{};
                 const eng::Prop prop = eng::FindProp(eng::ClassOf(m), list);
                 if (!prop || !eng::ReadBytes(m, list, &arr, sizeof arr)) continue;
                 const int stride = entrySize;
                 std::string line = std::string(list) + " (" + std::to_string(arr.num) + "):";
                 for (int i = 0; i < arr.num && stride; ++i) {
                     uint32_t ci = 0; int32_t num = 0;
                     std::memcpy(&ci, arr.data + i * stride, 4); std::memcpy(&num, arr.data + i * stride + 4, 4);
                     line += " " + eng::Name(ci, num) + "=" + Hex(arr.data + i * stride + 16, 16);
                 }
                 Report(line);
             }
         }},
        {"spawnfx", [](const Args& a, const std::string& c) {     // spawnfx <niagara system path> <height above the ball> [scale]
             eng::Obj pawn = eng::Call(game::PlayerController(), "K2_GetPawn").ReturnObj();
             eng::Obj system = cosmetics::LoadAsset(eng::Widen(Arg(a, 1)));
             if (!pawn || !system) return Report(c + " -> no pawn or system");
             struct V { double x, y, z; };
             V at = eng::Call(pawn, "K2_GetActorLocation").ReturnAs<V>();
             at.z += std::atof(Arg(a, 2).c_str());
             eng::Obj lib = eng::FindCdo("NiagaraFunctionLibrary");
             eng::Params p(eng::FunctionOn(lib, "SpawnSystemAtLocation"));
             const double k = a.size() > 3 ? std::atof(Arg(a, 3).c_str()) : 1;
             const V zero{0, 0, 0}, one{k, k, k};
             p.Set("WorldContextObject", pawn);
             p.Set("SystemTemplate", system);
             p.Set("Location", at);
             p.Set("Rotation", zero);
             p.Set("Scale", one);
             p.Set("bAutoDestroy", uint8_t{1});
             p.Set("bAutoActivate", uint8_t{1});
             eng::Invoke(lib, p);
             Report(c + (p.ReturnObj() ? " -> spawned" : " -> failed"));
         }},
        {"editmap", [](const Args&, const std::string& c) {    // editmap <full path of a .balledit>: straight into the editor
             // What the Create page's entry does (WBP_TrackLibraryEntry.LoadMapForEdit: SKGMLEStatics.LoadMapFromFile,
             // then the game instance's BeginLevelTransition(Map_LevelEditorMain, 2, the file's text, UserLevelName)),
             // from anywhere (the editor too), for any file: no trip through the main menu, no restart for new files.
             // The file's text, read by the game, is kept by its Params (a test slot's one-off, not freed).
             const std::string path = c.size() > 8 ? c.substr(8) : "";
             const size_t amp = path.find_last_of('&'), dot = path.rfind(".balledit");
             if (path.empty() || amp == std::string::npos || dot == std::string::npos || dot < amp)
                 return Report(c + " -> failed: give the full path of a Map_LevelEditorMain&<name>.balledit file");
             const std::wstring wpath = eng::Widen(path), wlevel = eng::Widen(path.substr(amp + 1, dot - amp - 1));
             const eng::FString fpath{wpath.c_str(), static_cast<int32_t>(wpath.size() + 1), static_cast<int32_t>(wpath.size() + 1)};
             const eng::FString flevel{wlevel.c_str(), static_cast<int32_t>(wlevel.size() + 1), static_cast<int32_t>(wlevel.size() + 1)};
             eng::Obj statics = eng::FindCdo("SKGMLEStatics");
             const auto instances = Instances("BP_BallgameGameInstance_C", "");
             if (!statics || instances.empty()) return Report(c + " -> failed: no SKGMLEStatics or game instance");
             static std::vector<eng::Params> kept;           // the loaded text stays owned by these buffers
             kept.emplace_back(eng::FunctionOn(statics, "LoadMapFromPath"));
             eng::Params& load = kept.back();
             load.SetArg(0, fpath);
             if (!eng::Invoke(statics, load) || !load.ReturnBool()) return Report(c + " -> failed: the game couldn't read the file");
             size_t textSize = 0;
             const uint8_t* text = load.Get("OutString", &textSize);
             const eng::Params name = eng::Call(eng::FindCdo("KismetStringLibrary"), "Conv_StringToName", eng::FString{L"Map_LevelEditorMain", 20, 20});
             size_t nameSize = 0;
             const uint8_t* fname = name.Return(&nameSize);
             if (!text || !fname) return Report(c + " -> failed: no text or level name");
             eng::Params go(eng::FunctionOn(instances.front(), "BeginLevelTransition"));
             go.SetArg(0, fname, nameSize);
             go.SetArg(1, uint8_t{2});                       // EGameModes 2: the editor (as LoadMapForEdit)
             go.SetArg(2, text, textSize);
             go.SetArg(3, flevel);
             go.SetArg(4, static_cast<eng::Obj>(nullptr));
             Report(c + (eng::Invoke(instances.front(), go) ? " -> ok" : " -> failed"));
         }},
        {"pose", [](const Args& a, const std::string& c) {       // pose <x> <y> <z> <pitch> <yaw> [roll]: the editor camera,
             // as two callx did (pawn K2_SetActorLocation with teleport, controller SetControlRotation), in one frame
             eng::Obj controller = game::PlayerController();
             eng::Obj pawn = controller ? eng::Call(controller, "K2_GetPawn").ReturnObj() : nullptr;
             if (!pawn || a.size() < 6) return Report(c + " -> failed: no pawn, or not pose x y z pitch yaw [roll]");
             const double at[3] = {std::atof(Arg(a, 1).c_str()), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str())};
             const double rot[3] = {std::atof(Arg(a, 4).c_str()), std::atof(Arg(a, 5).c_str()), std::atof(Arg(a, 6).c_str())};
             eng::Params move(eng::FunctionOn(pawn, "K2_SetActorLocation"));
             move.SetArg(0, at, sizeof at);
             move.SetArg(1, uint8_t{0});                     // no sweep
             move.SetArg(3, uint8_t{1});                     // teleport
             const bool moved = eng::Invoke(pawn, move);
             eng::Params turn(eng::FunctionOn(controller, "SetControlRotation"));
             turn.SetArg(0, rot, sizeof rot);                // FRotator: pitch, yaw, roll
             const bool turned = eng::Invoke(controller, turn);
             Report(c + (moved && turned ? " -> ok" : " -> failed"));
         }},
        {"hidepieces", [](const Args& a, const std::string& c) {  // hidepieces <material path>: Editor::HideByMaterial
             Report(c + " -> " + std::to_string(editor::HideByMaterial(-2, Arg(a, 1))) + " pieces, " +
                    std::to_string(editor::HiddenCount()) + " components hidden");
         }},
        {"showpieces", [](const Args&, const std::string& c) {    // showpieces: Editor::ShowAll for everyone
             Report(c + " -> " + std::to_string(editor::ShowAll(-1)) + " components shown");
         }},
        {"waitframes", [](const Args& a, const std::string& c) {  // waitframes <n>: replies once n more frames have run
             gFrameWaits.push_back({gHostFrames + std::max(1, std::atoi(Arg(a, 1).c_str())), c, Defer()});
         }},
        {"wait", [](const Args& a, const std::string& c) {        // wait <n>: the same (the agent pipe's short form)
             gFrameWaits.push_back({gHostFrames + std::max(1, std::atoi(Arg(a, 1).c_str())), c, Defer()});
         }},
        {"agentstate", [](const Args&, const std::string&) { Report("agentstate " + AgentState()); }},
        {"runtimes", [](const Args&, const std::string& c) { Report(c + " -> " + race::RunReport()); }},   // the game's own run times
        {"burn", [](const Args& a, const std::string& c) {        // burn <seconds> | burn reset: the ball's laser-death look (no death)
             eng::Obj ball = race::PlayedBallActor();
             eng::Obj look = ball ? eng::ReadObj(ball, "DeathPresentation") : nullptr;
             if (!look) return Report(c + " -> no ball");
             if (Arg(a, 1) == "reset") return Report(c + (eng::Call(look, "ResetDeathPresentation").Invoked() ? " -> ok" : " -> failed"));
             eng::Params p(eng::FunctionOn(look, "MulticastStartPresentation"));
             p.Set("DurationSeconds", static_cast<float>(std::atof(Arg(a, 1).c_str())));
             Report(c + (eng::Invoke(look, p) ? " -> ok, active " : " -> failed, active ") +
                    (eng::Call(look, "IsDeathPresentationActive").ReturnBool() ? "1" : "0"));
         }},
        {"jumpevent", [](const Args& a, const std::string& c) {   // jumpevent <n>: the ball's IA_Jump input event <n>, pressed
             Report(c + (JumpEvent(race::PlayedBallActor(), std::atoi(Arg(a, 1).c_str())) ? " -> ok" : " -> failed"));
         }},
        {"render", [](const Args& a, const std::string&) { StartRender(Arg(a, 1)); }},
        {"drive", [](const Args& a, const std::string& c) { StartDrive(a, c); }},
        {"tap", [](const Args& a, const std::string& c) { StartTap(a, c); }},
        {"gamekey", [](const Args& a, const std::string& c) {     // gamekey <key> [frames]: a game key pressed, headless too
             StartGameKey(Arg(a, 1), a.size() > 2 ? std::max(1, std::atoi(Arg(a, 2).c_str())) : 2, c);
         }},
        {"gamehold", [](const Args& a, const std::string& c) {    // gamehold <key> 1|0: held until let go
             StartGameKey(Arg(a, 1), Arg(a, 2) == "0" ? 0 : -1, c);
         }},
        {"gamekeys", [](const Args&, const std::string&) { Report("gamekeys " + GameKeys()); }},
        {"seq", [](const Args& a, const std::string& c) {          // seq [<frames between>] a || b || c
             std::string rest = c.size() > 4 ? c.substr(4) : "";
             int gap = 1;
             const std::string first = Arg(a, 1);
             if (!first.empty() && std::all_of(first.begin(), first.end(), [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)); }) &&
                 a.size() > 2 && Arg(a, 2) != "||") {
                 gap = std::atoi(first.c_str());
                 rest = rest.substr(first.size());
             }
             StartSequence(SplitSteps(rest), c, gap);
         }},
        {"repeat", [](const Args& a, const std::string& c) {      // repeat <n> <command>: on each of n frames
             const int n = std::atoi(Arg(a, 1).c_str());
             const size_t at = c.find(' ', c.find(' ') + 1);
             const std::string step = at == std::string::npos ? "" : c.substr(at + 1);
             StartSequence(n > 0 && !step.empty() ? std::vector<std::string>(static_cast<size_t>(n), step) : std::vector<std::string>{}, c);
         }},
        {"reloadmap", [](const Args&, const std::string& c) { StartReload(c); }},
        {"editorcam", [](const Args& a, const std::string& c) { EditorCamCommand(a, c); }},
        {"hover", [](const Args& a, const std::string& c) { Hover(a, c); }},
        {"openmap", [](const Args& a, const std::string& c) {     // openmap <file name fragment>: Create page entry -> editor
             gLastOpen = c;
             for (eng::Obj o : Instances("WBP_TrackLibraryEntry_C", "Transient")) {
                 const eng::Prop p = eng::FindProp(eng::ClassOf(o), "AssociatedPath");
                 if (!p || eng::ReadFString(o + p.offset).find(Arg(a, 1)) == std::string::npos) continue;
                 return Report(c + (eng::Call(o, "LoadMapForEdit").Invoked() ? " -> ok" : " -> failed"));
             }
             Report(c + " -> no such map on the Create page");
         }},
        {"sandbox", [](const Args&, const std::string&) { Report("sandbox: " + sandbox::Status()); }},
        {"lobby", [](const Args& a, const std::string& c) {   // lobby status | create <type> <max> | join <id> | leave | set <k> <v> | find [code] | results
             const std::string what = Arg(a, 1);
             if (what == "create") lobby::Create(std::atoi(Arg(a, 2).c_str()), std::atoi(Arg(a, 3).c_str()));
             else if (what == "join") lobby::Join(Arg(a, 2));
             else if (what == "leave") lobby::Leave();
             else if (what == "set") return Report(c + (lobby::SetData(Arg(a, 2), Arg(a, 3)) ? " -> ok" : " -> failed"));
             else if (what == "find") lobby::Find(Arg(a, 2));
             else if (what == "results") {
                 std::string out;
                 for (const auto& f : lobby::Results()) {
                     out += " [" + f.id + " " + std::to_string(f.members) + "/" + std::to_string(f.max) + (f.friends ? " friend" : "");
                     for (const auto& [k, v] : f.data) out += " " + k + "=" + v;
                     out += "]";
                 }
                 return Report("lobby results:" + out);
             }
             Report("lobby: " + lobby::Status() + " | create page: " + createpage::Status());
         }},
        {"together", [](const Args& a, const std::string& c) {   // together status | listen [0] | join <host:port> | leave
             const std::string what = Arg(a, 1);
             if (what == "listen") together::ListenNextEditor(Arg(a, 2) != "0");
             else if (what == "driver") together::SetSandboxDriver(Arg(a, 2) == "-" ? "" : Arg(a, 2));
             else if (what == "spawn") {     // spawn <class path> x y z: one piece, as Editor::SpawnPieces (the editor's paste)
                 editor::Spawn sp;
                 sp.classPath = Arg(a, 2);
                 sp.location = {std::atof(Arg(a, 3).c_str()), std::atof(Arg(a, 4).c_str()), std::atof(Arg(a, 5).c_str())};
                 const auto made = editor::SpawnPieces({sp}, false);
                 return Report(c + " -> " + std::to_string(made.size()) + " made" + (made.empty() ? "" : " id " + std::to_string(made[0])));
             }
             else if (what == "spawngrid") { // spawngrid <class path> <count> <spacing>: a big test map, as one paste
                 const int count = std::clamp(std::atoi(Arg(a, 3).c_str()), 1, 50000);
                 const double spacing = std::max(100.0, std::atof(Arg(a, 4).c_str()));
                 const int side = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(count))));
                 std::vector<editor::Spawn> list;
                 for (int k = 0; k < count; ++k) {
                     editor::Spawn sp;
                     sp.classPath = Arg(a, 2);
                     sp.location = {(k % side) * spacing, (k / side) * spacing, 500.0};
                     list.push_back(sp);
                 }
                 const ULONGLONG t0 = GetTickCount64();
                 const auto made = editor::SpawnPieces(list, false);
                 return Report(c + " -> " + std::to_string(made.size()) + " made in " + std::to_string(GetTickCount64() - t0) + " ms");
             }
             else if (what == "worldrpc") {  // worldrpc <time of day>: this player's handler's Server_SetWorldTimeOfDay
                 eng::Obj h = editor::OwnHandler();
                 const float tod = std::strtof(Arg(a, 2).c_str(), nullptr);
                 eng::Params p(h ? eng::FunctionOn(h, "Server_SetWorldTimeOfDay") : nullptr);
                 const bool sent = h && p.SetArg(0, &tod, sizeof tod) && eng::Invoke(h, p);
                 return Report(c + (sent ? " -> sent" : " -> failed"));
             }
             else if (what == "refreshes") { editor::SetRefreshBreakdown(Arg(a, 2) != "0"); return Report(c + " -> ok"); }
             else if (what == "slowreset") { together::ResetSlow(); return Report(c + " -> reset"); }
             else if (what == "uictx") {     // uictx <context>: the editor widget's Try Switch UIContext
                 const auto list = Instances("W_MapEditor_C", "Transient");
                 if (list.empty()) return Report(c + " -> no editor widget");
                 const uint8_t ctx = static_cast<uint8_t>(std::atoi(Arg(a, 2).c_str()));
                 eng::Params p(eng::FunctionOn(list.front(), "Try Switch UIContext"));
                 const bool sent = p.SetArg(0, &ctx, 1) && eng::Invoke(list.front(), p);
                 const uint8_t* ok = p.Get("bSuccess");
                 return Report(c + (sent ? " -> called, success " + std::to_string(ok ? *ok : 255) : " -> failed"));
             }
             else if (what == "nudge") {     // nudge <piece id> dx dy dz: selects it and moves the selection (the gizmo's path)
                 const ULONGLONG t0 = GetTickCount64();
                 editor::Select({std::atoi(Arg(a, 2).c_str())});
                 const ULONGLONG t1 = GetTickCount64();
                 const bool moved = editor::MoveSelection({std::atof(Arg(a, 3).c_str()), std::atof(Arg(a, 4).c_str()), std::atof(Arg(a, 5).c_str())});
                 const ULONGLONG t2 = GetTickCount64();
                 return Report(c + (moved ? " -> moved" : " -> failed") + " (select " + std::to_string(t1 - t0) + " ms, move " + std::to_string(t2 - t1) + " ms)");
             }
             else if (what == "delete") {    // delete <piece id>: selects it and deletes the selection (the Delete key's path)
                 editor::Select({std::atoi(Arg(a, 2).c_str())});
                 const bool ok = editor::CallHandlerBool("DeleteSelection", false);
                 return Report(c + (ok ? " -> deleted" : " -> failed"));
             }
             else if (what == "count") {     // count <class>: live objects of that class (and its subclasses), with a few names
                 eng::Obj cls = eng::FindClass(Arg(a, 2));
                 int n = 0;
                 std::string names;
                 if (cls) eng::ForEachObject([&](eng::Obj o) {
                     if (!eng::IsDefaultObject(o) && eng::IsA(o, cls)) {
                         if (++n <= 6) names += " " + eng::ObjName(o);
                     }
                     return true;
                 });
                 return Report(c + " -> " + (cls ? std::to_string(n) + names : "no class"));
             }
             else if (what == "light") {         // light <time of day> <brightness> <yaw>: the editor's own setters
                 eng::Obj h = editor::OwnHandler();
                 if (!h) return Report(c + " -> no handler");
                 const float tod = static_cast<float>(std::atof(Arg(a, 2).c_str())), bri = static_cast<float>(std::atof(Arg(a, 3).c_str())),
                             yaw = static_cast<float>(std::atof(Arg(a, 4).c_str()));
                 eng::Call(h, "SetWorldTimeOfDay", tod);
                 eng::Call(h, "SetWorldBrightness", bri);
                 eng::Call(h, "SetWorldDirectionalLightYaw", yaw);
                 return Report(c + " -> set");
             }
             else if (what == "lightstate") {    // the editor light's settings and yaw, and every sky light's intensity
                 std::string out;
                 eng::Obj lightCls = eng::FindClass("SKGMapEditorDirectionalLight"), skyCls = eng::FindClass("SkyLightComponent");
                 eng::ForEachObject([&](eng::Obj o) {
                     if (eng::IsDefaultObject(o)) return true;
                     if (lightCls && eng::IsA(o, lightCls)) {
                         float st[2] = {0, 0};
                         eng::ReadBytes(o, "DirectionalLightSettings", st, sizeof st);
                         struct { double p, y, r; } rot{};
                         const eng::Params rp = eng::Call(o, "K2_GetActorRotation");
                         if (const uint8_t* rr = rp.Return()) std::memcpy(&rot, rr, sizeof rot);
                         char buf[160];
                         std::snprintf(buf, sizeof buf, " light tod=%.2f bri=%.2f pitch=%.1f yaw=%.1f", st[0], st[1], rot.p, rot.y);
                         out += buf;
                     } else if (skyCls && eng::IsA(o, skyCls)) {
                         float intensity = 0;
                         eng::ReadBytes(o, "Intensity", &intensity, sizeof intensity);
                         char buf[64];
                         std::snprintf(buf, sizeof buf, " sky=%.2f", intensity);
                         out += buf;
                     }
                     return true;
                 });
                 return Report("lightstate:" + out);
             }
             else if (what == "describe") {      // describe <class> <function>: its parameters
                 eng::Obj fn = eng::FindFunction(eng::FindClass(Arg(a, 2)), Arg(a, 3));
                 return Report(c + " -> " + (fn ? eng::Describe(fn) : std::string("no such function")));
             }
             else if (what == "steamids") {      // each player's Steam id as the host reads it (their UniqueID)
                 return Report("steamids: " + together::SteamIdsStatus());
             }
             else if (what == "createtab") {     // createtab [n]: opens a plugin's Create page tab (as a click on its label)
                 createpage::OpenTab(a.size() > 2 ? std::atoi(Arg(a, 2).c_str()) : 0);
                 return Report(c + " -> " + createpage::Status());
             }
             else if (what == "undorva") return Report("undo rva " + hostlog::Hex(editor::UndoOriginalRva(false)) + " redo rva " + hostlog::Hex(editor::UndoOriginalRva(true)));
             else if (what == "at") {        // at <class> x y z: that class's actors within 5 units of the spot, hidden or shown
                 eng::Obj cls = eng::FindClass(Arg(a, 2));
                 const double x = std::atof(Arg(a, 3).c_str()), y = std::atof(Arg(a, 4).c_str()), z = std::atof(Arg(a, 5).c_str());
                 int shown = 0, hidden = 0;
                 if (cls) eng::ForEachObject([&](eng::Obj o) {
                     if (eng::IsDefaultObject(o) || !eng::IsA(o, cls)) return true;
                     struct { double x, y, z; } at{};
                     const eng::Params p = eng::Call(o, "K2_GetActorLocation");
                     if (const uint8_t* r = p.Return()) std::memcpy(&at, r, sizeof at);
                     if (std::fabs(at.x - x) > 5 || std::fabs(at.y - y) > 5 || std::fabs(at.z - z) > 5) return true;
                     (eng::Call(o, "IsHidden").ReturnBool() ? hidden : shown)++;
                     return true;
                 });
                 return Report(c + " -> shown " + std::to_string(shown) + " hidden " + std::to_string(hidden));
             }
             else if (what == "history") return Report("together history: " + together::HistoryStatus());
             else if (what == "watchgi") together::WatchGameInstance();
             else if (what == "suffix") together::SetReopenSuffix(Arg(a, 2) == "-" ? "" : Arg(a, 2));
             else if (what == "join") return Report(c + (together::Join(Arg(a, 2)) ? " -> ok" : " -> failed"));
             else if (what == "leave") return Report(c + (together::Leave() ? " -> ok" : " -> failed"));
             Report("together: " + together::Status() + " loopback=" + std::to_string(sandbox::LoopbackDatagrams()));
         }},
        {"sandboxtest", [](const Args&, const std::string&) { Report("sandbox test: " + sandbox::SelfTest()); }},
        {"campaigns", [](const Args&, const std::string& c) {      // campaigns [status] | tab | open <i> | pick <i> | back | show <id> | gametab <i> | hover [<card>]
             const size_t sp = c.find(' ');
             Report("campaigns: " + campaigns::Command(sp == std::string::npos ? std::string() : c.substr(sp + 1)));
         }},
        {"hubopen", [](const Args&, const std::string& c) {        // the play page, then its hub tab (WBP_0_Play tab 2)
             for (eng::Obj manager : Instances("WBP_MainMenu_UIManager_C", "Transient")) {
                 eng::Call(manager, "DoPlay");
                 eng::Obj play = eng::ReadObj(manager, "WBP_Play_1");
                 const int32_t hubTab = 2;          // SwitchToPageMatchingTabIndex: 2 shows Body_WS 1 (the hub)
                 if (!play || !eng::WriteBytes(play, "ActiveTabIndex", &hubTab, sizeof hubTab)) return Report(c + " -> no play page");
                 return Report(c + (eng::Call(play, "SwitchToPageMatchingTabIndex").Invoked() ? " -> ok" : " -> failed"));
             }
             Report(c + " -> no main menu");
         }},
        {"hubtag", [](const Args& a, const std::string& c) {      // hubtag <i>: picks the hub home's i-th filter tag, as
             // its button does (WBP_HubHomeFilterGroup: UIManager.AddOrRemoveTagFilter(false, false, tag))
             const auto groups = Instances("WBP_HubHomeFilterGroup_C", "Transient");
             const auto managers = Instances("WBP_MainMenu_UIManager_C", "Transient");
             if (groups.empty() || managers.empty()) return Report(c + " -> no hub filter group or menu");
             uint8_t array[16] = {};
             if (!eng::ReadBytes(groups.front(), "Tags", array, sizeof array)) return Report(c + " -> no tags");
             const uint8_t* data = nullptr;
             int32_t num = 0;
             std::memcpy(&data, array, sizeof data);
             std::memcpy(&num, array + 8, sizeof num);
             const int i = std::atoi(Arg(a, 1).c_str());
             if (!data || i < 0 || i >= num) return Report(c + " -> only " + std::to_string(num) + " tags");
             uint32_t name[2] = {};
             std::memcpy(name, data + i * 8, sizeof name);
             eng::Params p(eng::FunctionOn(managers.front(), "AddOrRemoveTagFilter"));
             p.SetArg(0, uint8_t{0});
             p.SetArg(1, uint8_t{0});
             p.SetArg(2, data + i * 8, 8);
             const bool ok = eng::Invoke(managers.front(), p);
             Report(c + " -> " + eng::Name(name[0], static_cast<int32_t>(name[1])) + (ok ? " picked" : " failed"));
         }},
        {"race", [](const Args&, const std::string&) {             // the race: run, track, practice, input
             const auto& t = race::CurrentTrack();
             double x = 0, y = 0;
             bool jump = false;
             race::Input(&x, &y, &jump);
             char buf[512];
             std::snprintf(buf, sizeof buf, "race: on track %d active %d complete %d run %d restarts %d practice %d paused %d | key %s | name %s | author %s | author time %.3f custom %d | input %.2f,%.2f jump %d",
                           race::OnTrack(), race::Active(), race::Complete(), race::RunId(), race::Restarts(), race::Practice(), race::Paused(),
                           t.key.c_str(), t.name.c_str(), t.author.c_str(), t.authorTime, t.custom, x, y, jump);
             Report(buf);
         }},
        {"drawcollide", [](const Args& a, const std::string& c) {   // drawcollide <0|1> [async]: every drawn model solid or not
             draw::SetCollideAsync(Arg(a, 2) == "async");
             std::string out;
             for (int id = 1; id < 100000 && out.size() < 2000; ++id)
                 for (int owner = 0; owner < static_cast<int>(plugins::List().size()); ++owner) {
                     if (!draw::ActorOf(owner, id)) continue;
                     std::string why;
                     const bool ok = draw::Collide(owner, id, Arg(a, 1) != "0", &why);
                     out += " model " + std::to_string(id) + (ok ? " ok" : " refused: " + why);
                 }
             Report(c + " ->" + (out.empty() ? " no models" : out));
         }},
        {"ballvel", [](const Args& a, const std::string& c) {   // ballvel <x> <y> <z>: the played ball's velocity (own maps)
             Report(c + (race::SetBallVelocity(std::atof(Arg(a, 1).c_str()), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str()))
                             ? " -> ok" : " -> refused"));
         }},
        {"collideinfo", [](const Args&, const std::string& c) { Report(c + " -> " + draw::CollideReport()); }},
        {"trace", [](const Args& a, const std::string& c) {     // trace <x> <y> [top] [bottom]: a straight line down
             eng::Obj controller = game::PlayerController();
             eng::Obj library = eng::FindCdo("KismetSystemLibrary");
             if (!controller || !library) return Report(c + " -> failed");
             const double x = std::atof(Arg(a, 1).c_str()), y = std::atof(Arg(a, 2).c_str());
             const double top = a.size() > 3 ? std::atof(Arg(a, 3).c_str()) : 200000, bottom = a.size() > 4 ? std::atof(Arg(a, 4).c_str()) : -200000;
             eng::Obj pawn = eng::Call(controller, "K2_GetPawn").ReturnObj();
             struct {
                 eng::Obj* data;
                 int32_t num, max;
             } actors{&pawn, pawn ? 1 : 0, pawn ? 1 : 0};
             const double start[3] = {x, y, top}, end[3] = {x, y, bottom};
             eng::Params trace(eng::FunctionOn(library, "LineTraceSingle"));
             trace.Set("WorldContextObject", controller);
             trace.Set("Start", start, sizeof start);
             trace.Set("End", end, sizeof end);
             trace.Set("TraceChannel", uint8_t{0});              // Visibility
             trace.Set("bTraceComplex", uint8_t{0});
             trace.Set("ActorsToIgnore", actors);
             trace.Set("bIgnoreSelf", uint8_t{1});
             if (!eng::Invoke(library, trace)) return Report(c + " -> failed");
             if (!trace.ReturnBool()) return Report(c + " -> no hit");
             size_t size = 0;
             const uint8_t* hit = trace.Get("OutHit", &size);
             eng::Obj statics = eng::FindCdo("GameplayStatics");
             eng::Params brk(eng::FunctionOn(statics, "BreakHitResult"));
             if (!hit || !brk.Set("Hit", hit, size) || !eng::Invoke(statics, brk)) return Report(c + " -> hit, unreadable");
             double at[3] = {0, 0, 0}, normal[3] = {0, 0, 0};
             if (const uint8_t* l = brk.Get("Location")) std::memcpy(at, l, sizeof at);
             if (const uint8_t* n = brk.Get("Normal")) std::memcpy(normal, n, sizeof normal);
             eng::Obj actor = brk.GetObj("HitActor");
             eng::Obj component = brk.GetObj("HitComponent");
             char buf[400];
             std::snprintf(buf, sizeof buf, " -> hit %.3f %.3f %.3f normal %.4f %.4f %.4f actor %s component %s", at[0], at[1], at[2], normal[0],
                           normal[1], normal[2], actor ? eng::ObjName(eng::ClassOf(actor)).c_str() : "none",
                           component ? eng::ObjName(eng::ClassOf(component)).c_str() : "none");
             Report(c + buf);
         }},
        {"ballsave", [](const Args&, const std::string&) {
             gSavedBall = race::SaveBall();
             std::string flat = gSavedBall;
             for (char& c : flat)
                 if (c == '\n') c = '|';
             Report("ballsave: " + flat);
         }},
        {"ballload", [](const Args& a, const std::string& c) { Report(c + (race::LoadBall(gSavedBall, Arg(a, 1) != "0") ? " -> ok" : " -> failed")); }},
        {"practice", [](const Args&, const std::string&) { race::StartPractice(); Report(std::string("practice ") + (race::Practice() ? "on" : "off")); }},
        {"pause", [](const Args& a, const std::string& c) { Report(c + (race::SetPaused(Arg(a, 1) == "1") ? " -> ok" : " -> failed")); }},
        {"hud", [](const Args&, const std::string&) {              // the HUD's elements
             for (const auto& el : hud::Elements())
                 Report("hud: " + el.key + " (" + el.className + ")" + (el.shown ? " shown" : el.parentShown ? " hidden for now" : " hidden") +
                        (el.label.empty() ? "" : " \"" + el.label + "\"") + " opacity " + std::to_string(el.opacity).substr(0, 4));
         }},
        {"widgetpath", [](const Args& a, const std::string&) {    // widgetpath <Class> <filter>: each instance's parents up its tree
             for (eng::Obj o : Instances(Arg(a, 1), Arg(a, 2))) {
                 std::string line = eng::ObjName(o);
                 eng::Obj x = o;
                 for (int i = 0; i < 30 && x; ++i) {
                     eng::Obj parent = eng::Call(x, "GetParent").ReturnObj();
                     if (!parent) {
                         parent = eng::OuterOf(eng::OuterOf(x));
                         line += " <tree of> ";
                     } else {
                         line += " < ";
                     }
                     x = parent;
                     if (x) line += eng::ObjName(x) + "(" + eng::ObjName(eng::ClassOf(x)) + ")";
                     if (x && !eng::FindFunction(eng::ClassOf(x), "GetParent")) break;
                 }
                 Report("widgetpath " + line);
             }
         }},
        {"hudset", [](const Args& a, const std::string& c) {       // hudset <key> <x> <y> <scale> <mode 0/1/2> | hudset <key> clear
             if (Arg(a, 2) == "clear") hud::ClearLayout(Arg(a, 1));
             else hud::SetLayout(Arg(a, 1), std::atof(Arg(a, 2).c_str()), std::atof(Arg(a, 3).c_str()), std::atof(Arg(a, 4).c_str()), std::atoi(Arg(a, 5).c_str()));
             Report(c + " -> ok");
         }},
        {"hudtint", [](const Args& a, const std::string& c) {      // hudtint <key> <part> <r> <g> <b> <a> | hudtint <key> <part> reset
             if (Arg(a, 3) == "reset") { hud::ResetPartColor(Arg(a, 1), Arg(a, 2)); return Report(c + " -> reset"); }
             Report(c + (hud::SetPartColor(Arg(a, 1), Arg(a, 2), static_cast<float>(std::atof(Arg(a, 3).c_str())), static_cast<float>(std::atof(Arg(a, 4).c_str())),
                                           static_cast<float>(std::atof(Arg(a, 5).c_str())), static_cast<float>(std::atof(Arg(a, 6).c_str()))) ? " -> ok" : " -> no such part"));
         }},
        {"strprop", [](const Args& a, const std::string&) {       // strprop <Class> <filter> <property>: an FString of each
             for (eng::Obj o : Instances(Arg(a, 1), Arg(a, 2))) {
                 const eng::Prop p = eng::FindProp(eng::ClassOf(o), Arg(a, 3));
                 Report(eng::PathOf(o) + " " + Arg(a, 3) + " = " + (p ? eng::ReadFString(o + p.offset) : std::string("(no property)")));
             }
         }},
        {"objprop", [](const Args& a, const std::string&) {       // objprop <Class> <filter> <property>: an object of each
             std::string prop = Arg(a, 3);                           // the rest of the line: a name may have spaces
             for (size_t i = 4; i < a.size(); ++i) prop += " " + Arg(a, i);
             for (eng::Obj o : Instances(Arg(a, 1), Arg(a, 2))) {
                 eng::Obj v = eng::ReadObj(o, prop);
                 Report(eng::ObjName(o) + " " + prop + " = " + (v ? eng::ObjName(eng::ClassOf(v)) + " " + eng::PathOf(v) : std::string("null")));
             }
         }},
        {"listprop", [](const Args& a, const std::string&) {      // listprop <Class> <filter> <property>: strings or floats
             for (eng::Obj o : Instances(Arg(a, 1), Arg(a, 2))) {
                 struct { uint8_t* data; int32_t num, max; } arr{};
                 if (!eng::ReadBytes(o, Arg(a, 3), &arr, sizeof arr) || !arr.data || arr.num <= 0 || arr.num > 64) {
                     Report(eng::ObjName(o) + " " + Arg(a, 3) + ": empty");
                     continue;
                 }
                 // An FString array starts with a character pointer (8-aligned, not tiny); anything else is read as floats,
                 // which never reads past the elements (4 bytes each at least).
                 uint64_t first = 0;
                 std::memcpy(&first, arr.data, 4);
                 std::string line = eng::ObjName(o) + " " + Arg(a, 3) + " (" + std::to_string(arr.num) + "):";
                 float f[64];
                 std::memcpy(f, arr.data, static_cast<size_t>(arr.num) * 4);
                 for (int i = 0; i < arr.num; ++i) line += " " + std::to_string(f[i]);
                 Report(line + " (as floats)");
                 if (arr.max >= arr.num && (reinterpret_cast<uintptr_t>(arr.data) % 8) == 0) {
                     uint64_t p0 = 0;
                     std::memcpy(&p0, arr.data, 8);
                     if (p0 > 0x100000 && p0 % 2 == 0 && p0 < 0x7fffffffffffull) {
                         std::string strings;
                         for (int i = 0; i < arr.num; ++i) strings += " [" + eng::ReadFString(arr.data + i * 16) + "]";
                         Report(eng::ObjName(o) + " as strings:" + strings);
                     }
                 }
             }
         }},
        {"racerun", [](const Args&, const std::string&) { Report(race::DescribeRun()); }},
        {"dumptypes", [](const Args&, const std::string&) {      // every type: types\\Ballest.usmap + types.txt
             Report(eng::DumpTypes(hostlog::DataDir() + L"\\types"));
         }},
        {"objbytes", [](const Args& a, const std::string&) {       // objbytes <object name> <bytes>: raw memory, 8 per group
             eng::Obj o = eng::FindObjectByName(Arg(a, 1));
             if (!o) return Report("objbytes: none named " + Arg(a, 1));
             const int bytes = std::min(std::max(std::atoi(Arg(a, 2).c_str()), 8), 0x100);
             std::string line = eng::ObjName(eng::ClassOf(o)) + " " + eng::PathOf(o) + ":";
             for (int off = 0; off < bytes; off += 8) {
                 uint64_t v = 0;
                 std::memcpy(&v, o + off, 8);
                 line += " +" + hostlog::Hex(off) + "=" + hostlog::Hex(v);
             }
             Report(line);
         }},
        {"membytes", [](const Args& a, const std::string&) {       // membytes <hex address> <bytes>: raw memory if readable
             const uintptr_t address = std::strtoull(Arg(a, 1).c_str(), nullptr, 16);
             const int bytes = std::min(std::max(std::atoi(Arg(a, 2).c_str()), 8), 0x200);
             uint8_t buf[0x200];
             if (!eng::ReadMemory(address, buf, static_cast<size_t>(bytes))) return Report("membytes: not readable");
             std::string line = "membytes " + Arg(a, 1) + ":";
             for (int off = 0; off < bytes; off += 8) {
                 uint64_t v = 0;
                 std::memcpy(&v, buf + off, 8);
                 line += " +" + hostlog::Hex(off) + "=" + hostlog::Hex(v);
             }
             Report(line);
         }},
        {"objarray", [](const Args& a, const std::string&) {     // objarray <Class> <filter> <property>: a TArray<UObject*>
             const auto list = Instances(Arg(a, 1), Arg(a, 2));
             if (list.empty()) return Report("objarray: no " + Arg(a, 1));
             int i = 0;
             for (eng::Obj o : eng::ReadObjArray(list.front(), Arg(a, 3)))
                 Report("  [" + std::to_string(i++) + "] " + (eng::IsLive(o) ? eng::PathOf(o) : std::string("?")));
         }},
        {"enable", [](const Args& a, const std::string& c) {       // enable <plugin id> 0|1: turn a plugin off or on
             Report(c + (plugins::SetEnabled(Arg(a, 1), Arg(a, 2) == "1") ? " -> ok" : " -> nothing to do"));
         }},
        {"ballstate", [](const Args&, const std::string&) {        // the racing balls: skin actor, sphere, mesh, material
             eng::Obj cls = eng::FindClass("BP_RollingBall_C");
             eng::ForEachObject([&](eng::Obj o) {
                 if (eng::ClassOf(o) != cls || eng::IsDefaultObject(o)) return true;
                 eng::Obj skin = eng::ReadObj(o, "CustomSkinChild"), sphere = eng::ReadObj(o, "Sphere");
                 bool hidden = false;
                 if (skin && eng::IsLive(skin)) eng::ReadBool(skin, "bHidden", &hidden);
                 struct V { double x, y, z; };
                 const V v = eng::Call(o, "GetVelocity").ReturnAs<V>();
                 bool actorHidden = false;
                 eng::ReadBool(o, "bHidden", &actorHidden);
                 Report("ball " + eng::ObjName(o) + (actorHidden ? " actor hidden" : " actor shown") + " speed " +
                        std::to_string(static_cast<int>(std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z))) +
                        " skin " + (skin && eng::IsLive(skin) ? eng::ObjName(skin) + (hidden ? " hidden" : " SHOWN") : std::string("none")) +
                        " sphere " + (eng::Call(sphere, "IsVisible").ReturnBool() ? "visible" : "hidden") + " mesh " +
                        eng::ObjName(eng::ReadObj(sphere, "StaticMesh")) + " material " +
                        eng::ObjName(eng::Call(sphere, "GetMaterial", int32_t{0}).ReturnObj()) + " parts " +
                        std::to_string(cosmetics::ModelActorsOn(o).size()));
                 return true;
             });
             eng::Obj menu = eng::FindClass("BP_MenuBall_C");          // and the menu balls' hats: mesh and size
             eng::ForEachObject([&](eng::Obj o) {
                 if (eng::ClassOf(o) != menu || eng::IsDefaultObject(o)) return true;
                 eng::Obj slot = eng::ReadObj(o, "AccessorySlot");
                 double scale[3] = {};
                 if (slot) eng::ReadBytes(slot, "RelativeScale3D", scale, sizeof scale);
                 Report("menu ball " + eng::ObjName(o) + " hat " + eng::ObjName(slot ? eng::ReadObj(slot, "StaticMesh") : nullptr) +
                        " scale " + std::to_string(scale[0]) + "," + std::to_string(scale[1]) + "," + std::to_string(scale[2]));
                 return true;
             });
         }},
        {"slomo", [](const Args& a, const std::string& c) {        // slomo <dilation>: game time runs this fast (1 = normal)
             const bool ok = eng::Call(eng::FindCdo("GameplayStatics"), "SetGlobalTimeDilation", game::PlayerController(),
                                       static_cast<float>(std::atof(Arg(a, 1).c_str()))).Invoked();
             Report(c + (ok ? " -> ok" : " -> failed"));
         }},
        {"skinmats", [](const Args&, const std::string&) {        // every ball skin: material, parent, texture params
             eng::Obj cls = eng::FindClass("PDA_BallSkin_C"), inst = eng::FindClass("MaterialInstance");
             eng::ForEachObject([&](eng::Obj o) {
                 if (eng::ClassOf(o) != cls || eng::IsDefaultObject(o)) return true;
                 eng::Obj m = eng::ReadObj(o, "SkinMaterial");
                 std::string line = eng::ObjName(o) + ": " + (m ? eng::PathOf(m) : "none");
                 if (m && eng::IsA(m, inst)) {
                     line += " parent " + eng::ObjName(eng::ReadObj(m, "Parent")) + " textures";
                     struct { uint8_t* data; int32_t num, max; } arr{};
                     if (eng::ReadBytes(m, "TextureParameterValues", &arr, sizeof arr))
                         for (int i = 0; i < arr.num && i < 12; ++i) {          // FTextureParameterValue: 40 bytes (measured)
                             uint32_t ci = 0; int32_t num = 0;
                             std::memcpy(&ci, arr.data + i * 40, 4); std::memcpy(&num, arr.data + i * 40 + 4, 4);
                             line += " [" + eng::Name(ci, num) + "]";
                         }
                 }
                 Report(line);
                 return true;
             });
         }},
        {"gc", [](const Args&, const std::string&) {
             eng::Call(eng::FindCdo("KismetSystemLibrary"), "CollectGarbage");
             Report("gc requested");
         }},
        {"replaycam", [](const Args& a, const std::string&) {
             replay::SetCameraDistance(std::atof(Arg(a, 1).c_str()));
             replay::SetSeeThrough(Arg(a, 2) == "1");
         }},
    };
    const Args words = Words(cmd);
    const auto it = words.empty() ? commands.end() : commands.find(words[0]);
    if (it == commands.end()) {
        hostlog::Warn("test: unknown command '" + cmd + "'");
        if (gCapture) gCapture->push_back("unknown command '" + cmd + "'");
    } else if (!ReadOnlyCommand(words[0]) && !MutationsAllowed()) {
        hostlog::Warn("test: refused '" + words[0] + "': it changes the game, which only a completely sandboxed test copy may do");
        if (gCapture) gCapture->push_back("refused '" + words[0] + "': it changes the game, which only a completely sandboxed test copy may do");
    } else {
        if (!ReadOnlyCommand(words[0])) race::TaintRun("test command " + words[0]);
        it->second(words, cmd);
    }
}

std::vector<std::string> gQueue;
unsigned gFrames = 0;

bool SandboxOn() {
#ifdef HOST_HAS_SANDBOX
    return sandbox::On();
#else
    return false;
#endif
}

void PollFile() {
    const std::wstring path = hostlog::DataDir() + L"\\test_command.txt";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char buf[512] = {};
    DWORD read = 0;
    ReadFile(f, buf, sizeof buf - 1, &read, nullptr);
    CloseHandle(f);
    DeleteFileW(path.c_str());
    std::string cmd(buf, read);
    while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' ')) cmd.pop_back();
    Run(cmd);
}

}  // namespace

void Frame() {
    ++gHostFrames;
    // Keys posted with "post": let go when their time is up (the game reads a press and a release, not a state).
    for (auto it = gPostedUps.begin(); it != gPostedUps.end();) {
        if (GetTickCount64() < it->second) {
            ++it;
            continue;
        }
        if (HWND w = static_cast<HWND>(game::WindowHandle())) {
            const LPARAM scan = static_cast<LPARAM>(MapVirtualKeyW(static_cast<UINT>(it->first), 0)) << 16;
            PostMessageW(w, WM_KEYUP, static_cast<WPARAM>(it->first), 1 | scan | (1LL << 30) | (1LL << 31));
        }
        it = gPostedUps.erase(it);
    }
    std::vector<std::string> queued;
    queued.swap(gQueue);            // a command that queues another runs it next frame
    for (const auto& cmd : queued) Run(cmd);
    for (auto it = gFrameWaits.begin(); it != gFrameWaits.end();) {
        if (gHostFrames < it->frame) {
            ++it;
            continue;
        }
        const FrameWait wait = *it;
        it = gFrameWaits.erase(it);
        Finish(wait.request, wait.command + " -> done");
    }
    gHostFramesForReply = gHostFrames;
    DriveFrame();
    GameKeyFrame();
    TapFrame();
    SequenceFrame();
    ReloadFrame();
    WatchRenders();
    // The agent pipe: started once the copy is a complete sandbox (it drives the game), then read every frame.
    if (!gPipeStarted && MutationsAllowed()) {
        gPipeStarted = true;
        const std::wstring name = L"\\\\.\\pipe\\ballest-test-" + std::to_wstring(GetCurrentProcessId());
        std::thread(ServePipe, name).detach();
        hostlog::Info("test: agent pipe ballest-test-" + std::to_string(GetCurrentProcessId()));
    }
    if (gPipeStarted) RunPipeRequests();
    // A sandboxed test copy reads its commands every frame (tools wait on the replies, not on fixed sleeps); any other
    // game every 30 frames, as before.
    if (++gFrames % (SandboxOn() ? 1 : 30) == 0) PollFile();
}

void Enqueue(const std::string& command) { gQueue.push_back(command); }

}  // namespace testchannel
