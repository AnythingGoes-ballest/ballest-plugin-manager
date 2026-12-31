#include "race.hpp"
#if __has_include("sandbox.hpp")
#include "sandbox.hpp"
#define HOST_HAS_SANDBOX 1
#endif

#include <windows.h>

#include <algorithm>
#include <array>
#include <set>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

#include "editor.hpp"
#include "engine.hpp"
#include "game.hpp"
#include "layout.hpp"
#include "localrecords.hpp"
#include "log.hpp"
#include "steam.hpp"
#include "tracks.hpp"
#include "widgets.hpp"

using eng::Obj;
namespace w = ui::widgets;

namespace race {
namespace {

bool gOnTrack = false, gActive = false, gComplete = false;
int gRestarts = 0, gRunId = -1;
eng::Weak gBall;                // the ball whose run was read last
int32_t gLastRun = -1;          // that ball's last raced run id (kept between runs, on the results screen)

struct Vec3 {
    double x = 0, y = 0, z = 0;
};
struct Rot {
    double pitch = 0, yaw = 0, roll = 0;
};
constexpr uint64_t kNoBone = 0;             // FName None, for the physics functions' BoneName

// --- the run, as the game keeps it ------------------------------------------------------------------------------------
// Since the game's 2026-10-31 update the race is native: the player state (BallestRacePlayerState) keeps the run in
// RaceRunState (BallestRaceRunState: phase, attempt serial, start and finish times, faults, checkpoint splits, score
// eligibility). The controller's Blueprint race fields (bRaceActive, bRaceComplete, ActualRaceFaults, its timer
// timelines) and the ball's RaceId are gone. Members are found by name in the game's own types.
enum Phase : uint8_t { kIdle = 0, kCountdown = 1, kRunning = 2, kFinished = 3, kCancelled = 4 };
struct RunState {
    bool ok = false;
    uint8_t phase = kIdle;
    int64_t attempt = 0;
    double raceStart = 0, finishTime = 0, completed = 0;
    int nextGoal = 0, faults = 0, required = 0, splits = 0;
    bool scoreEligible = false;
    uint8_t* state = nullptr;           // the struct itself, in the player state
};
struct RunOffsets {
    Obj structure = nullptr;
    int phase = -1, attempt = -1, raceStart = -1, finishTime = -1, completed = -1, nextGoal = -1, faults = -1,
        required = -1, splits = -1, scoreEligible = -1;
};
RunOffsets gRunAt;

RunState ReadRun(Obj controller) {
    RunState r;
    if (!controller) return r;
    // Read through the game's own BallestCourseModeLibrary.GetParticipantRaceRun: it finds the run wherever it is kept
    // (measured: an editor test run's player state is not a BallestRacePlayerState, yet its timer runs). The player
    // state's own copy, when it is a race one, is what practice writes to.
    static Obj lib = nullptr;
    if (!lib) lib = eng::FindCdo("BallestCourseModeLibrary");
    Obj fn = lib ? eng::FunctionOn(lib, "GetParticipantRaceRun") : nullptr;
    Obj structure = fn ? eng::StructOf(eng::FindProp(fn, "RunState")) : nullptr;
    if (!structure) return r;
    eng::Params call(fn);
    call.Set("Controller", controller);
    if (!eng::Invoke(lib, call) || !call.ReturnBool()) return r;
    size_t size = 0;
    const uint8_t* read = call.Get("RunState", &size);
    if (!read) return r;
    Obj ps = eng::ReadObj(controller, "PlayerState");
    static Obj psClass = nullptr;
    if (!psClass) psClass = eng::FindClass("BallestRacePlayerState");
    const eng::Prop runProp = ps && psClass && eng::IsA(ps, psClass) ? eng::FindProp(eng::ClassOf(ps), "RaceRunState") : eng::Prop{};
    if (gRunAt.structure != structure) {
        auto at = [&](const char* name) { const eng::Prop p = eng::FindProp(structure, name); return p ? p.offset : -1; };
        gRunAt = {structure, at("Phase"), at("AttemptSerial"), at("RaceStartTime"), at("FinishTime"),
                  at("CompletedElapsedSeconds"), at("NextGoalIndex"), at("FaultCount"), at("RequiredCheckpointCount"),
                  at("CheckpointSplits"), at("bScoreEligible")};
    }
    const RunOffsets& o = gRunAt;
    if (o.phase < 0 || o.attempt < 0 || o.raceStart < 0 || o.finishTime < 0 || o.completed < 0 || o.nextGoal < 0 ||
        o.faults < 0 || o.required < 0 || o.splits < 0 || o.scoreEligible < 0)
        return r;
    const uint8_t* s = read;
    r.state = runProp && eng::StructOf(runProp) == structure ? ps + runProp.offset : nullptr;
    r.phase = s[o.phase];
    std::memcpy(&r.attempt, s + o.attempt, 8);
    std::memcpy(&r.raceStart, s + o.raceStart, 8);
    std::memcpy(&r.finishTime, s + o.finishTime, 8);
    std::memcpy(&r.completed, s + o.completed, 8);
    std::memcpy(&r.nextGoal, s + o.nextGoal, 4);
    std::memcpy(&r.faults, s + o.faults, 4);
    std::memcpy(&r.required, s + o.required, 4);
    std::memcpy(&r.splits, s + o.splits + 8, 4);            // the array's Num
    r.scoreEligible = s[o.scoreEligible] != 0;
    r.ok = true;
    return r;
}

// A racing ball: the game's native BallestBallPawn (BP_RollingBall_C and the editor's test ball).
bool IsBall(Obj o) {
    static Obj cls = nullptr;
    if (!cls) cls = eng::FindClass("BallestBallPawn");
    return o && cls && eng::IsA(o, cls);
}

Obj Ball() {
    Obj controller = game::PlayerController();
    Obj pawn = controller ? eng::Call(controller, "K2_GetPawn").ReturnObj() : nullptr;
    return IsBall(pawn) ? pawn : nullptr;
}

// The ball being played: the controlled pawn when it's a ball, else the view target when that is one (in the track
// editor's test runs the camera follows the ball).
Obj PlayedBall() {
    if (Obj b = Ball()) return b;
    Obj controller = game::PlayerController();
    Obj target = controller ? eng::Call(controller, "GetViewTarget").ReturnObj() : nullptr;
    return IsBall(target) ? target : nullptr;
}

Obj Library(const char* name) { return eng::FindCdo(name); }

// An FText property as a string.
std::string TextProperty(Obj o, const char* name) {
    const eng::Prop p = o ? eng::FindProp(eng::ClassOf(o), name) : eng::Prop{};
    if (!p || eng::KindOf(p) != "TextProperty") return "";
    Obj lib = Library("KismetTextLibrary");
    eng::Params convert(eng::FunctionOn(lib, "Conv_TextToString"));
    convert.SetArg(0, o + p.offset, static_cast<size_t>(p.size));
    const uint8_t* s = eng::Invoke(lib, convert) ? convert.Return() : nullptr;
    return s ? eng::ReadFString(s) : "";
}

// "7.035", "1:05.123" -> seconds; 0 if it isn't a time.
double ParseTime(const std::string& text) {
    double minutes = 0, seconds = 0;
    const size_t colon = text.find(':');
    char* end = nullptr;
    if (colon != std::string::npos) {
        minutes = std::strtod(text.substr(0, colon).c_str(), &end);
        seconds = std::strtod(text.c_str() + colon + 1, &end);
    } else {
        seconds = std::strtod(text.c_str(), &end);
    }
    const double t = minutes * 60 + seconds;
    return t > 0 && t < 360000 ? t : 0;
}

// --- the track --------------------------------------------------------------------------------------------------------
Track gTrack;
bool gTrackDone = false;
double gNextTrackRead = 0;
int gTaintedRun = -2;                   // the run the host touched (-1: before a run started, on this map)
int gTaintedGeneration = -1;
std::string gTaintWhy;
// Pushes by plugins (AddBallVelocity) in the run, kept apart from the taint above so a plugin's own mechanic doesn't
// spoil the plugin's own records (RunTaintedForPlugin); same carry-over rule as gTaintedRun.
int gPushedRun = -2;
int gPushedGeneration = -1;
std::set<int> gPushers;
// A race a plugin started on a map with a leaderboard (StartUnranked): every attempt on that map counts for no
// leaderboard, restarts included, until a race runs on a later map (not when the map is left: an upload may still be on
// its way then). Kept apart from gTaintedRun, which the first attempt after Play clears.
bool gUnranked = false;
int gUnrankedGeneration = -1;
int gTrackGeneration = -1;
// The game leaves bRaceComplete set when a race is restarted after its finish (the restart key, ManuallyRestartBall,
// a leaderboard row's ghost: measured on a local map, the next run reads active and complete with its own new run id,
// until the map is loaded again), so a finish counts only for the run that crossed the line: the run raced last when
// the game took its finish snapshot (localrecords' hook). Without the hook the flag is taken as it is.
int gLiveRunId = -1;            // the run id last raced (the last pawn with an id)
int gFinishedRunId = -1;        // that run's id when the game took a finish
bool gFinishesWatched = false;

}  // namespace

// The race UI (WBP_RaceUIManager_C). The controller's cached reference to it (DONOTACCESS_UseGetter_
// CachedRaceUIManager) is gone since the game's 2026-10-31 update: the last one found is kept while it lives.
Obj RaceUi() {
    static eng::Weak last;
    if (Obj ui = eng::Get(last); ui && eng::IsLive(ui)) return ui;
    static Obj cls = nullptr;
    if (!cls) cls = eng::FindClass("WBP_RaceUIManager_C");
    Obj found = nullptr;
    eng::ForEachObject([&](Obj o) {
        if (eng::ClassOf(o) == cls && !eng::IsDefaultObject(o)) found = o;
        return found == nullptr;
    });
    if (found) last = eng::MakeWeak(found);
    return found;
}

namespace {

// The workshop item the game itself is racing (2026-11-02): the game instance's leaderboard identity for the map
// (CurrentPermanentUGCLeaderboardIdentity) and, in a daily, the challenge it looked up (LastDailyChallengeResult). The
// daily launches its map under a bare level name (measured: the 2026-11-02 daily "Spillway" read as custom:local:Spillway,
// so the upload guard took it for a never-published map of the player's own and refused every finish after the
// first). Members by name in the game's own types.
struct GameIdentity {
    std::string linkedLevel;            // the identity's LinkedLevelName
    long long ugcId = 0;                // its PublishedFileId
    bool inDaily = false;               // bInDailyChallenge
    std::string dailyLevel;             // the daily's LevelDisplayName
    long long dailyId = 0;              // the daily's PublishedFileId (a string in the game's struct)
};
GameIdentity ReadGameIdentity(Obj instance) {
    GameIdentity g;
    if (!instance) return g;
    Obj cls = eng::ClassOf(instance);
    if (const eng::Prop p = eng::FindProp(cls, "CurrentPermanentUGCLeaderboardIdentity"))
        if (Obj st = eng::StructOf(p)) {
            const eng::Prop name = eng::FindProp(st, "LinkedLevelName"), id = eng::FindProp(st, "PublishedFileId");
            if (name) g.linkedLevel = eng::ReadFString(instance + p.offset + name.offset);
            if (id && id.size == 8) std::memcpy(&g.ugcId, instance + p.offset + id.offset, 8);
        }
    eng::ReadBool(instance, "bInDailyChallenge", &g.inDaily);
    if (const eng::Prop p = eng::FindProp(cls, "LastDailyChallengeResult"))
        if (Obj st = eng::StructOf(p)) {
            const eng::Prop name = eng::FindProp(st, "LevelDisplayName"), id = eng::FindProp(st, "PublishedFileId");
            if (name) g.dailyLevel = eng::ReadFString(instance + p.offset + name.offset);
            if (id) g.dailyId = std::atoll(eng::ReadFString(instance + p.offset + id.offset).c_str());
        }
    return g;
}

// The workshop item behind a map read without its workshop folder: the game's own identity for it, only when that
// identity names this map (a stale identity from the last workshop map must never give a map of the player's own a
// leaderboard), else 0.
long long GameWorkshopId(const GameIdentity& g, const std::string& file, const std::string& title) {
    auto names = [&](const std::string& level) { return !level.empty() && (level == file || level == title); };
    if (g.inDaily && g.dailyId > 0 && names(g.dailyLevel)) return g.dailyId;
    if (g.ugcId > 0 && names(g.linkedLevel)) return g.ugcId;
    return 0;
}

void ReadTrack() {
    Obj controller = game::PlayerController();
    if (!controller) return;
    Obj world = eng::OuterOf(eng::OuterOf(controller));                  // controller -> level -> world
    const std::string worldName = eng::ObjName(world);
    Track t = gTrack;
    t.custom = worldName == "Map_TrackUGCPlayback";
    Obj ui = RaceUi();
    if (Obj header = eng::ReadObj(ui, "WBP_Header")) {
        const std::string title = w::ReadText(eng::ReadObj(header, "Title"));
        // "AuthorText" since the game's 2026-11-02 update, "authorText" before
        Obj authorBox = eng::FindProp(eng::ClassOf(header), "AuthorText") ? eng::ReadObj(header, "AuthorText") : eng::ReadObj(header, "authorText");
        const std::string author = w::ReadText(authorBox);
        if (!title.empty()) t.name = title;
        t.author = author == "playername" ? "" : author;
    }
    if (t.name.empty()) t.name = TextProperty(controller, "NameOfMap");
    double rowTime = 0;
    if (Obj goals = eng::ReadObj(ui, "WBP_IngameGoalsGroup"))
        rowTime = ParseTime(w::ReadText(eng::ReadObj(eng::ReadObj(goals, "WBP_AuthorGoal"), "UserGoal_Numeric")));
    // only the goals row counts (the controller's AuthorTime was a default, 17.243, and the 2026-11-02 update removed it)
    t.authorTime = rowTime;
    if (t.custom) {
        Obj instance = eng::Call(Library("GameplayStatics"), "GetGameInstance", controller).ReturnObj();
        const eng::Prop p = instance ? eng::FindProp(eng::ClassOf(instance), "TargetLevelName") : eng::Prop{};
        std::string path = p ? eng::ReadFString(instance + p.offset) : "";
        for (char& c : path)
            if (c == '\\') c = '/';
        const size_t slash = path.rfind('/');
        std::string file = slash == std::string::npos ? path : path.substr(slash + 1), id = "local";
        if (slash != std::string::npos) {
            const size_t parent = path.rfind('/', slash - 1);
            const std::string folder = path.substr(parent == std::string::npos ? 0 : parent + 1, slash - (parent == std::string::npos ? 0 : parent + 1));
            if (!folder.empty() && folder.find_first_not_of("0123456789") == std::string::npos) id = folder;
        }
        if (const size_t amp = file.find('&'); amp != std::string::npos) file = file.substr(amp + 1);
        if (const size_t dot = file.rfind('.'); dot != std::string::npos) file = file.substr(0, dot);
        if (id == "local") {
            // Not in a workshop folder: the game may still be racing a workshop item (a daily). Its own identity says
            // which; the key and file are then the item's, as when it is raced from its workshop folder.
            const GameIdentity g = ReadGameIdentity(instance);
            const std::string launched = path;
            if (const long long item = GameWorkshopId(g, file, t.name)) {
                id = std::to_string(item);
                std::string folder = steam::ItemFolder(static_cast<uint64_t>(item));
                for (char& c : folder)
                    if (c == '\\') c = '/';
                WIN32_FIND_DATAW found;
                HANDLE h = folder.empty() ? INVALID_HANDLE_VALUE
                                          : FindFirstFileW(eng::Widen(folder + "/Map_LevelEditorMain&*.ballmap").c_str(), &found);
                if (h != INVALID_HANDLE_VALUE) {
                    const std::string name = eng::Narrow(found.cFileName, static_cast<int>(wcslen(found.cFileName)));
                    FindClose(h);
                    path = folder + "/" + name;
                    file = name.substr(name.find('&') + 1);
                    file = file.substr(0, file.rfind('.'));
                }
                if (gTrack.file != path)
                    hostlog::Info("race: the game launched \"" + launched + "\" as workshop item " + id + " (its own identity)");
            }
        }
        t.key = file.empty() ? "" : "custom:" + id + ":" + file;
        t.file = path;
        // The picture the game keeps beside the map ("<track>_<author>.jpg", measured in workshop folders; a local map
        // has one once it has been published).
        t.image = "";
        if (slash != std::string::npos && !file.empty()) {
            const std::string jpg = path.substr(0, slash + 1) + file + ".jpg";
            if (GetFileAttributesW(eng::Widen(jpg).c_str()) != INVALID_FILE_ATTRIBUTES) t.image = jpg;
        }
    } else {
        t.key = "map:" + worldName;
    }
    const bool changed = t.key != gTrack.key || t.name != gTrack.name || t.author != gTrack.author || t.authorTime != gTrack.authorTime;
    gTrack = t;
    // Read until the race has started: before that, the race UI can still show placeholders.
    gTrackDone = gActive && !t.key.empty() && !t.name.empty() && t.authorTime > 0;
    if (changed || gTrackDone) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "%.3f (medal row %.3f)%s", t.authorTime, rowTime, gTrackDone ? "" : ", still reading");
        hostlog::Info("race: track " + t.key + " \"" + t.name + "\" by \"" + t.author + "\", author time " + buf);
    }
}

// --- the ball's state ---------------------------------------------------------------------------------------------------
std::vector<Obj> Components(Obj actor, const char* className) {
    std::vector<Obj> out;
    Obj cls = eng::FindClass(className);
    if (!cls) return out;
    eng::Params p(eng::FunctionOn(actor, "K2_GetComponentsByClass"));
    p.Set("ComponentClass", cls);
    eng::Invoke(actor, p);
    struct {
        Obj* data;
        int32_t num, max;
    } array{};
    size_t size = 0;
    if (const uint8_t* r = p.Return(&size); r && size == sizeof array) std::memcpy(&array, r, sizeof array);
    for (int32_t i = 0; array.data && i < array.num && i < 64; ++i) out.push_back(array.data[i]);
    return out;
}

// Spring arms whose lag was switched off by a load, to switch back on a few frames later (the camera snaps first).
struct LagRestore {
    eng::Weak arm;
    bool lag, rotationLag;
};
std::vector<LagRestore> gLagRestores;
double gLagRestoreAt = 0;

// --- practice ------------------------------------------------------------------------------------------------------------
struct Hidden {
    eng::Weak object;
    int kind;                       // 0 widget (visibility byte), 1 actor (hidden in game), 2 trigger (collision off)
    uint8_t saved;                  // what it was: the widget's visibility, or the trigger's ECollisionEnabled
};
bool gPractice = false;
int gPracticeRun = -1, gPracticeGeneration = -1;
eng::Weak gPracticeBall;
std::vector<Hidden> gHidden;
double gNextPracticeApply = 0;

bool AlreadyHidden(Obj o, int kind) {
    for (const auto& h : gHidden)
        if (h.kind == kind && eng::Get(h.object) == o) return true;
    return false;
}

bool ApplyPractice() {
    Obj controller = game::PlayerController();
    if (!controller) return false;
    int triggers = 0, liveTriggers = 0;
    // The run kept off the scores: since the game's 2026-10-31 update the race timer is native (the controller's timer
    // timelines and times are gone), and the run's own state says whether it may score (RaceRunState.bScoreEligible,
    // copied into the finish snapshot). It's set off here, again on every apply, and read back below.
    RunState run = ReadRun(controller);
    if (run.ok && run.scoreEligible && run.state && gRunAt.scoreEligible >= 0) {
        run.state[gRunAt.scoreEligible] = 0;
        run = ReadRun(controller);
    }
    const bool offScores = run.ok && !run.scoreEligible;
    // Checkpoints and the finish (both BP_Checkpoint_C), the leaderboard, personal standing and ghosts.
    // A checkpoint's triggers are its query-only components (GoalHitbox1 and 2, with the begin-overlap handler; its
    // sprites are too, with none): only they lose their collision. The goal ring (Main, query and physics) stays solid.
    Obj checkpoint = eng::FindClass("BP_Checkpoint_C"), primitiveClass = eng::FindClass("PrimitiveComponent");
    Obj actorClass = eng::FindClass("Actor"), widgetClass = eng::FindClass("Widget");
    std::vector<Obj> hideClasses;
    for (const char* name : {"WBP_Leaderboard_C", "WBP_PersonalStanding_C", "BallestGhostRenderHost", "BallestGhostLabelCanvas"})
        if (Obj c = eng::FindClass(name)) hideClasses.push_back(c);
    constexpr uint8_t kNoCollision = 0, kQueryOnly = 1;
    eng::ForEachObject([&](Obj o) {
        if (eng::IsDefaultObject(o)) return true;
        if (checkpoint && primitiveClass && eng::IsA(o, primitiveClass) && eng::ClassOf(eng::OuterOf(o)) == checkpoint) {
            if (!AlreadyHidden(o, 2) && eng::Call(o, "GetCollisionEnabled").ReturnAs<uint8_t>(kNoCollision) == kQueryOnly) {
                eng::Call(o, "SetCollisionEnabled", kNoCollision);
                gHidden.push_back({eng::MakeWeak(o), 2, kQueryOnly});
            }
            if (AlreadyHidden(o, 2)) {
                ++triggers;
                if (eng::Call(o, "GetCollisionEnabled").ReturnAs<uint8_t>(kQueryOnly) != kNoCollision) ++liveTriggers;
            }
            return true;
        }
        for (Obj c : hideClasses)
            if (eng::IsA(o, c)) {
                if (eng::IsA(o, actorClass) && !AlreadyHidden(o, 1)) {
                    bool hidden = false;
                    eng::ReadBool(o, "bHidden", &hidden);
                    if (!hidden) {
                        eng::Call(o, "SetActorHiddenInGame", uint8_t{1});
                        gHidden.push_back({eng::MakeWeak(o), 1, 0});
                    }
                } else if (eng::IsA(o, widgetClass) && !AlreadyHidden(o, 0)) {
                    const uint8_t visibility = eng::Call(o, "GetVisibility").ReturnAs<uint8_t>(w::kCollapsed);
                    if (visibility != w::kCollapsed) {
                        w::SetVisibility(o, w::kCollapsed);
                        gHidden.push_back({eng::MakeWeak(o), 0, visibility});
                    }
                }
                break;
            }
        return true;
    });
    // Verified, or practice isn't on: the run off the scores, and checkpoint triggers found, all off.
    return offScores && triggers > 0 && liveTriggers == 0;
}

void ReleasePractice(const std::string& why) {
    for (const auto& h : gHidden) {
        Obj o = eng::Get(h.object);
        if (!o) continue;
        if (h.kind == 0) w::SetVisibility(o, h.saved);
        else if (h.kind == 1) eng::Call(o, "SetActorHiddenInGame", uint8_t{0});
        else eng::Call(o, "SetCollisionEnabled", h.saved);
    }
    gHidden.clear();
    gPractice = false;
    hostlog::Info("race: practice off (" + why + ")");
}

// --- checkpoint respawns and falls ----------------------------------------------------------------------------------
// Read from the game's Blueprints (BP_MyPlayerController, MP_ActualCheckpoint_Strip, BP_KillZone):
//   * a respawn at a checkpoint (R once a checkpoint is cleared, or a fall after one) runs the controller's
//     EventResetBall with bRespawnOnly, the one caller of IncrementPlayerFaults: the run's FaultCount goes up by one
//     (the controller's ActualRaceFaults before the game's 2026-10-31 update). Before the first checkpoint both go
//     back to the start instead, and the faults don't move.
//   * a fall is the kill zone calling the native BallestRestartBlueprintLibrary.BeginKillzoneRestart, which respawns
//     the ball a moment later (its delay is 1 s). That function's entry is wrapped (as the cosmetics wrap theirs) to
//     tell falls from R. Since the game's 2026-11-02 update the kill zone no longer reaches it through that entry
//     (measured: a drop into the editor's kill slab counted as R), so the game's restart coordinator is read too: each
//     restart is a request with a new Generation and a Reason (Killzone, ManualCheckpointRespawn, ...), in
//     BallestRestartRaceCoordinatorComponent.GetRestartDebugState.
//   * the checkpoint a respawn goes to is the one whose bCurrent is on: a strip (or disc) the ball touches moves the
//     level's player start to its arrow and turns itself current and every other one off. Strips start out current
//     before any is touched (measured), so it has to be activated (bActivated) as well.
int gRespawns = 0, gFalls = 0;
eng::Weak gFaultsController;
double gLastFaults = 0;
double gFallAt = -100;                      // game::Seconds() of the last fall
bool gFallRespawnOpen = false;              // that fall's respawn and restart not yet seen (a fall before the first
bool gFallRestartOpen = false;              // checkpoint moves both the faults and the restart counter, measured)
constexpr double kFallToRespawn = 4;        // seconds: the game's delay is 1 s

using NativeFunction = void (*)(Obj context, uint8_t* frame, void* result);
NativeFunction gKillzoneOriginal = nullptr;

void CountFall() {
    if (game::Seconds() - gFallAt < 0.5) return;    // the same fall, seen by both the hook and the coordinator
    ++gFalls;
    gFallAt = game::Seconds();
    gFallRespawnOpen = gFallRestartOpen = true;
}

// Runs inside the game's own call: counts, then lets the game go on as usual.
void HookedKillzone(Obj context, uint8_t* frame, void* result) {
    CountFall();
    gKillzoneOriginal(context, frame, result);
}

// The restart the game's coordinator is running for this controller: a new request (Generation) whose Reason is
// Killzone is a fall. EBallestRestartOperationState Idle = 0; EBallestRestartReason Killzone = 1.
int gRestartGeneration = -1;
void WatchRestartRequests(Obj controller) {
    static Obj lib = nullptr;
    if (!lib) lib = eng::FindCdo("BallestRestartBlueprintLibrary");
    Obj find = lib ? eng::FunctionOn(lib, "GetRestartRaceCoordinator") : nullptr;
    if (!controller || !find) return;
    eng::Params where(find);
    where.Set("WorldContextObject", controller);
    if (!eng::Invoke(lib, where)) return;
    Obj coordinator = where.ReturnObj();
    Obj fn = coordinator ? eng::FunctionOn(coordinator, "GetRestartDebugState") : nullptr;
    Obj structure = fn ? eng::StructOf(eng::FindProp(fn, "DebugState")) : nullptr;
    if (!structure) return;
    static Obj measured = nullptr;
    static int stateAt = -1, generationAt = -1, reasonAt = -1;
    if (measured != structure) {
        measured = structure;
        auto at = [&](const char* name) { const eng::Prop p = eng::FindProp(structure, name); return p ? p.offset : -1; };
        stateAt = at("State"), generationAt = at("Generation"), reasonAt = at("Reason");
    }
    if (stateAt < 0 || generationAt < 0 || reasonAt < 0) return;
    eng::Params call(fn);
    call.Set("PlayerController", controller);
    if (!eng::Invoke(coordinator, call) || !call.ReturnBool()) return;
    const uint8_t* d = call.Get("DebugState", nullptr);
    if (!d) return;
    int generation = 0;
    std::memcpy(&generation, d + generationAt, 4);
    if (d[stateAt] == 0 || generation == gRestartGeneration) return;
    gRestartGeneration = generation;
    hostlog::Info("race: restart request " + std::to_string(generation) + ", reason " + std::to_string(d[reasonAt]));
    if (d[reasonAt] == 1) CountFall();
}

void WatchKillzone() {
    static bool done = false;
    if (done) return;
    Obj fn = eng::FindFunction(eng::FindClass("BallestRestartBlueprintLibrary"), "BeginKillzoneRestart");
    if (!fn) return;                        // not loaded yet: tried again next frame
    done = true;
    NativeFunction entry = nullptr;
    std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
    if (!entry || !eng::InImage(reinterpret_cast<void*>(entry))) {
        hostlog::Warn("race: BeginKillzoneRestart is not as measured; falls are not counted");
        return;
    }
    gKillzoneOriginal = entry;
    NativeFunction hooked = &HookedKillzone;
    std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
    hostlog::Info("race: counting falls");
}

void CountRespawns(Obj controller, const RunState& run) {
    if (!run.ok) return;
    const double faults = run.faults;           // the run's FaultCount (was the controller's ActualRaceFaults)
    // Only during a race: loading a map moves the faults too (measured on Chaos2), without any respawn.
    if (eng::Get(gFaultsController) == controller && faults > gLastFaults && gActive) {
        const int added = static_cast<int>(std::lround(faults - gLastFaults));
        const bool fall = gFallRespawnOpen && game::Seconds() - gFallAt < kFallToRespawn;
        if (fall) gFallRespawnOpen = false; // this respawn was the fall's
        else gRespawns += added;
        hostlog::Info(std::string("race: respawned at a checkpoint (") + (fall ? "fall" : "R") + ", " +
                      std::to_string(gRespawns) + " R and " + std::to_string(gFalls) + " falls this session)");
    }
    gFaultsController = eng::MakeWeak(controller);
    gLastFaults = faults;                   // a new controller, or a new run's reset: a new baseline
}

// Continuous respawn uses the game's reflected Blueprint entry points measured on the 2026-11-02 build and checked
// unchanged on the 2026-11-12 build (R/checkpoint respawn and the kill zone were exercised there):
//   * IA_RestartLevel and ManuallyRestartBall restart from the course start;
//   * IA_RestartCheckpoint respawns at the current checkpoint (or the start before one);
//   * BP_KillZone.ReceiveActorBeginOverlap begins the delayed kill-zone restart.
// The option stops only those calls for the local player while its exact map/run is active, then moves the same ball
// itself. No executable code is patched: these UFunctions normally point at Unreal's shared Blueprint interpreter;
// their reflected native-entry pointer is replaced only after checking that it still points at that interpreter.
struct ContinuousRespawnState {
    std::set<int> owners;
    int generation = -1;
    std::string track;
    eng::Weak ball;
    std::array<uint8_t, 96> start{};            // FTransform: rotation, translation, scale (three FVector4d)
    bool haveStart = false, physicalStartSaved = false;
    int pending = 0;                            // 1 checkpoint/R, 2 full restart, 3 kill zone
    double last = -100;
};
ContinuousRespawnState gContinuousRespawn;

struct RespawnHook {
    const char* cls;
    const char* name;
    int kind;
    Obj fn = nullptr;
    NativeFunction original = nullptr;
    int otherAt = -1;
};
RespawnHook gRespawnHooks[] = {
    {"BP_MyPlayerController_C", "InpActEvt_IA_RestartLevel_K2Node_EnhancedInputActionEvent_9", 2},
    {"BP_MyPlayerController_C", "InpActEvt_IA_RestartCheckpoint_K2Node_EnhancedInputActionEvent_14", 1},
    {"BP_MyPlayerController_C", "InpActEvt_IA_RestartCheckpoint_K2Node_EnhancedInputActionEvent_15", 1},
    {"BP_MyPlayerController_C", "ManuallyRestartBall", 2},
    {"BP_KillZone_C", "ReceiveActorBeginOverlap", 3},
};
NativeFunction gRespawnInterpreter = nullptr;

bool ContinuousRespawnActive() {
    return !gContinuousRespawn.owners.empty() && gContinuousRespawn.generation == game::Generation() &&
           gContinuousRespawn.track == gTrack.key && gActive && !gComplete && eng::Get(gContinuousRespawn.ball);
}

void HookedContinuousRespawn(Obj context, uint8_t* frame, void* result) {
    Obj node = nullptr;
    uint8_t* params = nullptr;
    if (frame) {
        std::memcpy(&node, frame + layout::kFFrameFunctionOffset, sizeof node);
        std::memcpy(&params, frame + layout::kFFrameParametersOffset, sizeof params);
    }
    for (auto& hook : gRespawnHooks) {
        if (hook.fn != node) continue;
        bool ours = ContinuousRespawnActive();
        if (ours && hook.kind == 3) {
            Obj other = nullptr;
            if (!params || hook.otherAt < 0) ours = false;
            else std::memcpy(&other, params + hook.otherAt, sizeof other);
            ours = ours && other == eng::Get(gContinuousRespawn.ball);
        } else if (ours) {
            ours = context == game::PlayerController();
        }
        if (ours) {
            if (!gContinuousRespawn.pending) gContinuousRespawn.pending = hook.kind;
            return;
        }
        if (hook.original) hook.original(context, frame, result);
        return;
    }
    if (gRespawnInterpreter) gRespawnInterpreter(context, frame, result);
}

bool InstallContinuousRespawnHooks() {
    bool full = false, checkpoint = false, kill = false;
    for (auto& hook : gRespawnHooks) {
        if (hook.fn) {
            full |= hook.kind == 2;
            checkpoint |= hook.kind == 1;
            kill |= hook.kind == 3;
            continue;
        }
        Obj fn = eng::FindFunction(eng::FindClass(hook.cls), hook.name);
        if (!fn) continue;
        NativeFunction entry = nullptr;
        std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
        Obj reference = eng::FindFunction(eng::FindClass(hook.cls), hook.kind == 3 ? "PlayWaterDeathSplash" : "ToggleMouseCursor");
        NativeFunction interpreter = nullptr;
        if (reference) std::memcpy(&interpreter, reference + layout::kUFunctionNativeFunctionOffset, sizeof interpreter);
        if (!entry || entry != interpreter || !eng::InImage(reinterpret_cast<void*>(entry))) continue;
        if (hook.kind == 3)
            for (const auto& p : eng::ParamsOf(fn))
                if (p.name == "OtherActor" && p.size == 8) hook.otherAt = p.offset;
        if (hook.kind == 3 && hook.otherAt < 0) continue;
        hook.fn = fn;
        hook.original = entry;
        gRespawnInterpreter = entry;
        const NativeFunction replacement = HookedContinuousRespawn;
        std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &replacement, sizeof replacement);
        full |= hook.kind == 2;
        checkpoint |= hook.kind == 1;
        kill |= hook.kind == 3;
        hostlog::Info(std::string("race: continuous respawn watches ") + hook.name);
    }
    return full && checkpoint && kill;
}

bool ReadRespawnTransform(std::array<uint8_t, 96>* transform) {
    Obj controller = game::PlayerController();
    Obj library = eng::FindCdo("BallestCourseModeLibrary");
    if (!controller || !library) return false;
    eng::Params get(eng::FunctionOn(library, "GetCourseRespawnTransform"));
    if (!get.Fn()) return false;
    get.SetArg(0, controller);
    if (!eng::Invoke(library, get) || !get.ReturnBool()) return false;
    size_t size = 0;
    const uint8_t* value = get.Get("OutTransform", &size);
    if (!value || size != transform->size()) return false;
    std::memcpy(transform->data(), value, size);
    return true;
}

void ContinuousRespawnFrame() {
    auto& state = gContinuousRespawn;
    if (state.owners.empty()) return;
    if (state.generation != game::Generation() || state.track != gTrack.key) {
        state = {};
        hostlog::Info("race: continuous respawn off (map changed)");
        return;
    }
    if (!gActive || gComplete) {
        state.pending = 0;
        return;
    }
    Obj ball = PlayedBall();
    if (!ball) return;
    if (eng::Get(state.ball) != ball) state.ball = eng::MakeWeak(ball);
    if (!state.physicalStartSaved && CurrentCheckpoint() < 0) {
        std::array<uint8_t, 96> start{};
        if (ReadRespawnTransform(&start)) {
            state.start = start;
            state.haveStart = state.physicalStartSaved = true;
        }
    }
    const int kind = state.pending;
    state.pending = 0;
    if (!kind || !state.haveStart || game::Seconds() - state.last < 0.2) return;

    std::array<uint8_t, 96> transform = state.start;
    if (kind != 2) ReadRespawnTransform(&transform);
    struct MovementInterface {
        Obj object;
        void* implementation;
    } movement{};
    if (eng::ReadBytes(ball, "BallestMovementInterface", &movement, sizeof movement) && movement.object &&
        eng::FindFunction(eng::ClassOf(movement.object), "ResetBallMovementState"))
        eng::Call(movement.object, "ResetBallMovementState", uint8_t{1});
    eng::Params move(eng::FunctionOn(ball, "K2_SetActorTransform"));
    move.Set("NewTransform", transform.data(), transform.size());
    move.Set("bSweep", uint8_t{0});
    move.Set("bTeleport", uint8_t{1});
    if (!eng::Invoke(ball, move) || !move.ReturnBool()) {
        hostlog::Warn("race: continuous respawn transform was refused");
        return;
    }
    if (Obj root = eng::Call(ball, "K2_GetRootComponent").ReturnObj()) {
        eng::Call(root, "SetPhysicsLinearVelocity", Vec3{}, uint8_t{0}, kNoBone);
        eng::Call(root, "SetPhysicsAngularVelocityInRadians", Vec3{}, uint8_t{0}, kNoBone);
    }
    if (kind == 1 && CurrentCheckpoint() >= 0) ++gRespawns;
    if (kind == 3) ++gFalls;
    TaintRun("a plugin respawned the ball without restarting the clock");
    state.last = game::Seconds();
    hostlog::Info("race: continuous respawn, event " + std::to_string(kind) + ", same attempt " +
                  std::to_string(gRunId) + " at " + std::to_string(RaceElapsed()) + " s");
}

struct CheckpointActor {
    eng::Weak actor;
    Vec3 at;
};
std::vector<CheckpointActor> gCheckpoints;
int gCheckpointGeneration = -1;
double gNextCheckpointScan = 0;

// Every checkpoint of the map on screen (BP_ActualCheckpointBase_C: strips and discs), in order of position so the
// order is the same every time the map is played. Scanned again every few seconds while on a track (the editor can
// add and remove them) and whenever one has gone.
void ScanCheckpoints(Obj controller) {
    bool gone = false;
    for (const auto& c : gCheckpoints) gone |= !eng::Get(c.actor);
    if (gCheckpointGeneration == game::Generation() && !gone && game::Seconds() < gNextCheckpointScan) return;
    gCheckpointGeneration = game::Generation();
    gNextCheckpointScan = game::Seconds() + 5;
    gCheckpoints.clear();
    static Obj cls = nullptr;
    if (!cls) cls = eng::FindClass("BP_ActualCheckpointBase_C");
    if (!cls) return;
    Obj level = eng::OuterOf(controller);
    eng::ForEachObject([&](Obj o) {
        if (eng::IsA(o, cls) && !eng::IsDefaultObject(o) && eng::OuterOf(o) == level)
            gCheckpoints.push_back({eng::MakeWeak(o), eng::Call(o, "K2_GetActorLocation").ReturnAs<Vec3>()});
        return true;
    });
    std::sort(gCheckpoints.begin(), gCheckpoints.end(), [](const CheckpointActor& a, const CheckpointActor& b) {
        if (a.at.x != b.at.x) return a.at.x < b.at.x;
        if (a.at.y != b.at.y) return a.at.y < b.at.y;
        return a.at.z < b.at.z;
    });
}

}  // namespace

// --- bounces ---------------------------------------------------------------------------------------------------------
// The ball's radius (its Sphere: 50 x 0.95, read from BP_RollingBall's component template).
constexpr double kBallRadius = 47.5;
// Measured with the ball thrown at the ground and walls (host log "race: hit", S2 Sampler, 2026-09-30): the ball's hit
// event comes about 250 times a second while it rests or rolls, at impulses of 200-420; rolling over bumps 2500-2800;
// settling after a teleport 10000; landings 52000 (a gentle throw), 74000-109000, 158000 and 216000 (hard); a fast
// wall hit 185000. Each landing's rebounds follow at about a third of it (21000, 6200). So a bounce is a hit of at least
// 20000, no sooner than 0.12 s after the last, and its strength runs from 0 there to 1 at 250000, by the logarithm (so
// soft, medium and hard landings spread over 0..1: 52000 0.38, 74000 0.52, 109000 0.67, 158000 0.82, 216000 0.94).
constexpr double kBounceFloor = 20000, kBounceFull = 250000, kBounceGap = 0.12;

struct RawHit {
    eng::Weak ball;
    double impulse[3] = {0, 0, 0};
    double when = 0;
};
std::vector<RawHit> gRawHits;                       // seen inside the game's call, resolved in Frame
std::vector<Bounce> gBounces;
int gBounceSerial = 0;
NativeFunction gCollisionOriginal = nullptr;
Obj gCollisionFunction = nullptr;
int gImpulseOffset = -1;

void HookedCollision(Obj context, uint8_t* frame, void* result) {
    Obj node = nullptr, self = nullptr;
    uint8_t* params = nullptr;
    if (frame) {
        std::memcpy(&node, frame + layout::kFFrameFunctionOffset, sizeof node);
        std::memcpy(&self, frame + layout::kFFrameObjectOffset, sizeof self);
        std::memcpy(&params, frame + layout::kFFrameParametersOffset, sizeof params);
    }
    if (node == gCollisionFunction && self == context && params && gRawHits.size() < 32) {
        RawHit hit;
        hit.ball = eng::MakeWeak(context);
        std::memcpy(hit.impulse, params + gImpulseOffset, sizeof hit.impulse);
        hit.when = game::Seconds();
        gRawHits.push_back(hit);
    }
    gCollisionOriginal(context, frame, result);
}

void WatchCollisions() {
    static bool done = false;
    if (done) return;
    Obj ballClass = eng::FindClass("BP_RollingBall_C");
    Obj fn = eng::FindFunction(ballClass, "BndEvt__BP_RollingBall_Sphere_K2Node_ComponentBoundEvent_1_ComponentHitSignature__DelegateSignature");
    Obj other = eng::FindFunction(ballClass, "ReceiveHit");
    if (!fn || !other) return;                      // no track loaded yet: tried again next frame
    done = true;
    NativeFunction entry = nullptr, otherEntry = nullptr;
    std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
    std::memcpy(&otherEntry, other + layout::kUFunctionNativeFunctionOffset, sizeof otherEntry);
    for (const auto& param : eng::ParamsOf(fn))
        if (param.name == "NormalImpulse") gImpulseOffset = param.offset;
    // Both are Blueprint functions of the ball, entering the same interpreter entry in the game exe.
    if (!entry || entry != otherEntry || !eng::InImage(reinterpret_cast<void*>(entry)) || gImpulseOffset < 0) {
        hostlog::Warn("race: the ball's hit event is not as measured; bounces are not seen");
        return;
    }
    gCollisionFunction = fn;
    gCollisionOriginal = entry;
    NativeFunction hooked = &HookedCollision;
    std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
    hostlog::Info("race: watching bounces");
}

void ResolveBounces() {
    for (const RawHit& hit : gRawHits) {
        Obj ball = eng::Get(hit.ball);
        if (!ball) continue;
        struct V {
            double x, y, z;
        };
        const V at = eng::Call(ball, "K2_GetActorLocation").ReturnAs<V>();
        const double size = std::sqrt(hit.impulse[0] * hit.impulse[0] + hit.impulse[1] * hit.impulse[1] + hit.impulse[2] * hit.impulse[2]);
        static double last = -100;
        if (size < kBounceFloor || hit.when - last < kBounceGap) continue;
        last = hit.when;
        Bounce b;
        b.impulse = size;
        b.ground = hit.impulse[2] / size > 0.5;
        b.nx = hit.impulse[0] / size, b.ny = hit.impulse[1] / size, b.nz = hit.impulse[2] / size;
        b.x = at.x - b.nx * kBallRadius, b.y = at.y - b.ny * kBallRadius, b.z = at.z - b.nz * kBallRadius;
        b.strength = std::clamp(std::log(size / kBounceFloor) / std::log(kBounceFull / kBounceFloor), 0.0, 1.0);
        b.serial = ++gBounceSerial;
        if (gBounces.size() >= 64) gBounces.erase(gBounces.begin());
        gBounces.push_back(b);
        char line[160];
        std::snprintf(line, sizeof line, "race: bounce %s impulse %.0f strength %.2f", b.ground ? "ground" : "wall", size, b.strength);
        hostlog::Info(line);
    }
    gRawHits.clear();
}

// Forced free camera: the controller's Start_FreeCam / End_FreeCam (BP_FreeCam_C, the T inspect mode). While held,
// the host re-enters it if the player leaves it or the map changes. Only a free camera the host started is ended: one
// the player opened with T is theirs.
std::set<int> gFreeCamOwners;
bool gFreeCamOurs = false;
eng::Weak gFreeCamFrom;                 // the ball it was started from
double gNextFreeCamTry = 0;

bool InFreeCam(Obj controller) {
    Obj pawn = controller ? eng::Call(controller, "K2_GetPawn").ReturnObj() : nullptr;
    Obj cls = eng::FindClass("BP_FreeCam_C");
    return pawn && cls && eng::IsA(pawn, cls);
}

void ForcedFreeCamFrame(Obj controller) {
    if (gFreeCamOwners.empty() || game::Seconds() < gNextFreeCamTry || InFreeCam(controller)) return;
    gNextFreeCamTry = game::Seconds() + 0.25;
    Obj ball = eng::Call(controller, "K2_GetPawn").ReturnObj();
    eng::Call(controller, "Start_FreeCam");
    if (!InFreeCam(controller)) return;
    gFreeCamFrom = eng::MakeWeak(ball);
    gFreeCamOurs = true;
    hostlog::Info("race: forced free camera on");
}

bool ForceFreeCam(int owner, bool on) {
    if (on) {
        gFreeCamOwners.insert(owner);
        return true;
    }
    if (!gFreeCamOwners.erase(owner) || !gFreeCamOwners.empty()) return true;
    Obj controller = game::PlayerController();
    if (gFreeCamOurs && InFreeCam(controller)) {
        eng::Call(controller, "End_FreeCam");
        // On the pre-race screen the game's own call does nothing (measured; its T key is off there too). The camera
        // itself stays: the game makes one for the map and uses it again.
        Obj ball = eng::Get(gFreeCamFrom);
        if (RunPhase() == kIdle && ball && InFreeCam(controller)) eng::Call(controller, "Possess", ball);
        hostlog::Info("race: forced free camera off");
    }
    gFreeCamOurs = false;
    return true;
}

// The pre-race menu hidden while a plugin holds the start, on every map until it lets go. Looked at each frame: the
// game shows the menu itself, on each new map and when a race is left for its pre-race screen.
std::set<int> gStartHolds;
eng::Weak gHeldMenu;
uint8_t gHeldVisibility = 0;
constexpr uint8_t kCollapsed = 1;       // ESlateVisibility

void HoldStartFrame() {
    if (gStartHolds.empty() || RunPhase() != kIdle || editor::Open()) return;
    Obj ui = RaceUi();
    Obj menu = ui ? eng::ReadObj(ui, "WBP_PreTrack_0") : nullptr;
    uint8_t visibility = kCollapsed;
    if (!menu || !eng::ReadBytes(menu, "Visibility", &visibility, 1) || visibility == kCollapsed) return;
    gHeldMenu = eng::MakeWeak(menu);
    gHeldVisibility = visibility;
    w::SetVisibility(menu, kCollapsed);
    hostlog::Info("race: start held, pre-race menu hidden");
}

bool HoldStart(int owner, bool hold) {
    if (hold) {
        if (!gOnTrack || editor::Open()) return false;
        gStartHolds.insert(owner);
        HoldStartFrame();
        return true;
    }
    if (!gStartHolds.erase(owner) || !gStartHolds.empty()) return true;
    Obj menu = eng::Get(gHeldMenu);
    if (menu && RunPhase() == kIdle) w::SetVisibility(menu, gHeldVisibility);
    gHeldMenu = {};
    return true;
}

void Frame() {
    WatchCollisions();
    ResolveBounces();
    WatchKillzone();
    Obj controller = game::PlayerController();
    WatchRestartRequests(controller);
    const RunState run = ReadRun(controller);
    // On a track: the race controller (BP_MyPlayerController_C, the editor's too; the main menu has its own)
    static Obj raceController = nullptr;
    if (!raceController) raceController = eng::FindClass("BP_MyPlayerController_C");
    gOnTrack = controller && raceController && eng::IsA(controller, raceController);
    gActive = gComplete = false;
    if (gTrackGeneration != game::Generation()) {
        gTrackGeneration = game::Generation();
        if (!gContinuousRespawn.owners.empty()) {
            gContinuousRespawn = {};
            hostlog::Info("race: continuous respawn off (map changed)");
        }
        if (!gFinishesWatched) gFinishesWatched = localrecords::WatchFinishes(nullptr);
        gLiveRunId = gFinishedRunId = -1;
        gTrack = Track{};
        gTrackDone = false;
        gNextTrackRead = 0;
        gLagRestores.clear();
    }
    if (gPractice && gPracticeGeneration != game::Generation()) {
        gHidden.clear();                                        // gone with the old map: never touched
        gPractice = false;
        hostlog::Info("race: practice off (new map)");
    }
    if (!gOnTrack) {
        gRunId = -1;
        gCheckpoints.clear();
        gFreeCamOurs = false;
        return;
    }
    ForcedFreeCamFrame(controller);
    HoldStartFrame();
    ScanCheckpoints(controller);
    // Measured on stasis (2026-10-31): Idle with attempt 0 before Play, Running with attempt 1 after it, a restart
    // (ManuallyRestartBall) the next attempt, still Running.
    gActive = run.phase == kRunning;
    if (gUnranked && gActive && gUnrankedGeneration != game::Generation()) {
        gUnranked = false;
        hostlog::Info("race: ranked again (another map)");
    }
    CountRespawns(controller, run);
    gComplete = run.phase == kFinished;
    if (!gTrackDone && game::Seconds() >= gNextTrackRead) {
        gNextTrackRead = game::Seconds() + 1;
        ReadTrack();
    }
    ContinuousRespawnFrame();

    Obj pawn = eng::Call(controller, "K2_GetPawn").ReturnObj();
    // The run id: the run's attempt serial (the ball's RaceId before the update), only while a ball is played
    const int32_t runId = IsBall(pawn) ? static_cast<int32_t>(run.attempt & 0x7fffffff) : -1;
    gRunId = runId;
    // Complete only once the run raced last is the one the game took a finish for: a run after the finish isn't, nor
    // is it while its ball is gone for a moment (a fall's respawn takes the pawn away too, measured).
    if (runId >= 0) gLiveRunId = runId;
    // The run's own phase names the attempt that finished (measured on stasis 2026-11-02: Finished with the attempt
    // raced last, the pawn gone); the finish-snapshot hook alone never sees the game's native call any more (it read
    // -1 at every finish, so every finished run was kept as unfinished and Grind Stats counted no finishes).
    if (gComplete && run.attempt == gLiveRunId) gFinishedRunId = gLiveRunId;
    if (gComplete && gLiveRunId != gFinishedRunId) gComplete = false;
    // The touched run's mark: carried into the run that starts after a touch made before it, cleared when a later run
    // starts (not when this one ends: the upload comes after the end).
    if (gTaintedRun == -1 && runId >= 0) gTaintedRun = runId;
    else if (gTaintedRun >= 0 && runId >= 0 && runId != gTaintedRun) gTaintedRun = -2;
    if (gPushedRun == -1 && runId >= 0) gPushedRun = runId;
    else if (gPushedRun >= 0 && runId >= 0 && runId != gPushedRun) {
        gPushedRun = -2;
        gPushers.clear();
    }
#ifdef HOST_HAS_SANDBOX
    // A sandboxed test copy races live only on the user's own test map, the workshop map "stasis" (project rule, after
    // a teleported finish reached the real leaderboard from a test copy): on any other live track every run is practice
    // (timer stopped, finish off), also before the track has been read. Test runs in the editor (the user's own
    // unreleased maps, the rule's other half) keep their timer and checkpoints.
    static const char kTestMap[] = "custom:3805348161:";
    if (sandbox::On() && gActive && runId >= 0 && !gPractice && gTrack.key.rfind(kTestMap, 0) != 0 &&
        !(gTrack.key.rfind("map:", 0) == 0 && gTrack.key.find("LevelEditor") != std::string::npos) &&
        gTrack.key.rfind("custom:local:", 0) != 0) {     // the user's own unpublished maps (not live) keep their timer
        hostlog::Info("sandbox: not the test map (" + (gTrack.key.empty() ? std::string("not read yet") : gTrack.key) +
                      "): this run is practice");
        StartPractice();
    }
#endif
    if (gPractice) {
        if (pawn != eng::Get(gPracticeBall)) ReleasePractice("a new ball");
        else if (runId != gPracticeRun) ReleasePractice("a new run");
        else if (game::Seconds() >= gNextPracticeApply) {
            gNextPracticeApply = game::Seconds() + 0.5;
            ApplyPractice();
        }
    }
    if (!gLagRestores.empty() && game::Seconds() >= gLagRestoreAt) {
        for (const auto& r : gLagRestores)
            if (Obj arm = eng::Get(r.arm)) {
                eng::WriteBool(arm, "bEnableCameraLag", r.lag);
                eng::WriteBool(arm, "bEnableCameraRotationLag", r.rotationLag);
            }
        gLagRestores.clear();
    }

    // A restart is a new run on the same ball. Since the game's 2026-10-06 update a restart (measured in a run; the
    // results screen restarts with the same action) keeps the ball and gives it a new RaceId, but no longer raises its
    // RestartCounterThisSession (measured on stasis: run 93 -> 26, counter stays 1). Only runs that were raced count:
    // before the first Play the ball reads run 0 with no race active (measured), and the first raced run on a new ball
    // (a new map) is not a restart either.
    if (!IsBall(pawn)) return;
    if (eng::Get(gBall) != pawn) {
        gBall = eng::MakeWeak(pawn);
        gLastRun = -1;
    }
    if (!gActive || runId < 0 || runId == gLastRun) return;
    if (gLastRun >= 0) {
        // A fall before the first checkpoint goes back to the start (measured on Chaos2, before the update, as a
        // restart); it's a fall, not a restart.
        if (gFallRestartOpen && game::Seconds() - gFallAt < kFallToRespawn) {
            gFallRestartOpen = false;
            hostlog::Info("race: back to the start after a fall (not counted as a restart)");
        } else {
            ++gRestarts;
            hostlog::Info("race restarted from the beginning (" + std::to_string(gRestarts) + " this session)");
        }
    }
    gLastRun = runId;
}

bool OnTrack() { return gOnTrack; }
bool Active() { return gActive; }

void TaintRun(const std::string& why) {
    if (!gOnTrack) return;
    if (gTaintedRun != gRunId || gTaintWhy != why) hostlog::Info("race: this run won't go to a leaderboard (" + why + ")");
    gTaintedRun = gRunId;
    gTaintedGeneration = game::Generation();
    gTaintWhy = why;
}

namespace {
// The checks both questions share: practice, the host's own touches, time dilation.
bool TaintedCommon(std::string* why) {
    if (gPractice) {
        *why = "practice";
        return true;
    }
    // Touched in this run (or before it started, on this map). It lasts past the finish (measured: the run id reads
    // -1 once a run is complete, which is when the game uploads) until another run starts.
    if (gTaintedGeneration == game::Generation() && gTaintedRun != -2) {
        *why = gTaintWhy;
        return true;
    }
    if (Obj controller = game::PlayerController()) {
        const float dilation = eng::Call(Library("GameplayStatics"), "GetGlobalTimeDilation", controller).ReturnAs<float>(1.0f);
        if (std::fabs(dilation - 1.0f) > 0.0001f) {
            *why = "game time not at normal speed";
            return true;
        }
    }
    return false;
}
bool PushedThisRun() { return gPushedGeneration == game::Generation() && gPushedRun != -2 && !gPushers.empty(); }
}  // namespace

namespace {
// The map raced is a file in the player's own maps folder (what Tracks::OpenLocal launches). A track read as local
// without such a file isn't one: the game launched a workshop item under a bare name (the 2026-11-02 daily).
bool OwnLocalMapFile(const std::string& path) {
    auto full = [](const std::string& p) {
        wchar_t buf[MAX_PATH * 2];
        const DWORD n = GetFullPathNameW(eng::Widen(p).c_str(), MAX_PATH * 2, buf, nullptr);
        std::wstring w = n > 0 && n < MAX_PATH * 2 ? std::wstring(buf, n) : std::wstring();
        for (wchar_t& c : w) c = c == L'/' ? L'\\' : static_cast<wchar_t>(towlower(c));
        return w;
    };
    const std::string folder = tracks::LocalMapsFolder();
    if (path.empty() || folder.empty()) return false;
    std::wstring file = full(path), dir = full(folder);
    if (dir.empty() || file.size() <= dir.size()) return false;
    if (dir.back() != L'\\') dir += L'\\';
    const DWORD attributes = GetFileAttributesW(eng::Widen(path).c_str());
    return file.compare(0, dir.size(), dir) == 0 && attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}
}  // namespace

bool RunTainted(std::string* why) {
    if (gUnranked) {
        *why = "an unranked race, started by a plugin";
        return true;
    }
    // A map file of the player's own raced as a workshop map (Tracks::OpenLocal): it was never published, so it has
    // no leaderboard of its own, and its score must not reach one under some other name. Only a real file in the
    // player's maps folder: the key alone said "local" for the 2026-11-02 daily too, and every finish after the first
    // was refused.
    if (gTrack.key.rfind("custom:local:", 0) == 0 && OwnLocalMapFile(gTrack.file)) {
        *why = "a local map, never published";
        return true;
    }
    if (TaintedCommon(why)) return true;
    if (PushedThisRun()) {
        *why = "the ball was pushed by a plugin";
        return true;
    }
    return false;
}

bool RunTaintedForPlugin(int owner, std::string* why) {
    if (TaintedCommon(why)) return true;
    if (PushedThisRun() && std::any_of(gPushers.begin(), gPushers.end(), [&](int p) { return p != owner; })) {
        *why = "the ball was pushed by another plugin";
        return true;
    }
    return false;
}

int Restarts() { return gRestarts; }
int Respawns() { return gRespawns; }
int Falls() { return gFalls; }
int CheckpointCount() { return gOnTrack ? static_cast<int>(gCheckpoints.size()) : 0; }

bool CheckpointPosition(int index, double* x, double* y, double* z) {
    if (index < 0 || index >= CheckpointCount()) return false;
    *x = gCheckpoints[index].at.x;
    *y = gCheckpoints[index].at.y;
    *z = gCheckpoints[index].at.z;
    return true;
}

int CurrentCheckpoint() {
    for (int i = 0; i < CheckpointCount(); ++i) {
        bool current = false, activated = false;         // strips start out current (measured): only touched ones count
        if (Obj o = eng::Get(gCheckpoints[i].actor))
            if (eng::ReadBool(o, "bCurrent", &current) && current && eng::ReadBool(o, "bActivated", &activated) && activated)
                return i;
    }
    return -1;
}

bool CheckpointTrigger(int index, double* x, double* y, double* z) {
    Obj o = index >= 0 && index < CheckpointCount() ? eng::Get(gCheckpoints[index].actor) : nullptr;
    Obj aura = o ? eng::ReadObj(o, "PreCheckpointAura1") : nullptr;     // what the ball touches (MP_ActualCheckpoint_Strip)
    if (!aura) return false;
    const Vec3 at = eng::Call(aura, "K2_GetComponentLocation").ReturnAs<Vec3>();
    *x = at.x;
    *y = at.y;
    *z = at.z;
    return true;
}

bool MoveBall(double x, double y, double z) {
    TaintRun("the ball was moved by the host");
    Obj ball = PlayedBall();
    if (!ball) return false;
    eng::Params p(eng::FunctionOn(ball, "K2_SetActorLocation"));
    p.Set("NewLocation", Vec3{x, y, z});
    p.Set("bSweep", uint8_t{0});
    p.Set("bTeleport", uint8_t{1});
    return eng::Invoke(ball, p);
}

Obj PlayedBallActor() { return PlayedBall(); }
std::string RunReport() {
    const RunState r = ReadRun(game::PlayerController());
    if (!r.ok) return "no run";
    char buf[200];
    std::snprintf(buf, sizeof buf, "phase %d attempt %lld start %.6f finish %.6f elapsed %.6f", r.phase, static_cast<long long>(r.attempt),
                  r.raceStart, r.finishTime, r.completed);
    return buf;
}

bool BallPosition(double* x, double* y, double* z) {
    Obj ball = PlayedBall();
    if (!ball) return false;
    const Vec3 at = eng::Call(ball, "K2_GetActorLocation").ReturnAs<Vec3>();
    *x = at.x;
    *y = at.y;
    *z = at.z;
    return true;
}

bool BallVelocity(double* x, double* y, double* z) {
    Obj ball = PlayedBall();
    Obj root = ball ? eng::Call(ball, "K2_GetRootComponent").ReturnObj() : nullptr;
    if (!root) return false;
    const Vec3 v = eng::Call(root, "GetPhysicsLinearVelocity", kNoBone).ReturnAs<Vec3>();
    *x = v.x;
    *y = v.y;
    *z = v.z;
    return true;
}

namespace {
// Whether the ball may be pushed here: the player's own map that was never published (no leaderboard of its own,
// nobody else's records), raced from its file or test-played in the editor. Decided once per track (file reads).
bool LocalUnpublishedMap(std::string* why) {
    static std::string decidedFor;
    static bool allowed = false;
    static std::string reason;
    const bool testing = EditorTesting();
    const std::string& key = gTrack.key;
    std::string editorMap;
    if (testing) editorMap = editor::MapName();
    const std::string subject = testing ? "editor:" + editorMap : key;
    if (subject != decidedFor) {
        decidedFor = subject;
        allowed = false;
        if (testing) {
            const long long id = tracks::EditorMapPublishedId(editorMap);
            allowed = id == -1 || id == 0;
            reason = id > 0 ? "the editor's map '" + editorMap + "' has been published"
                            : "the editor's map '" + editorMap + "' has no saved file of the player's own";
        } else if (key.rfind("custom:local:", 0) == 0) {
            const long long id = gTrack.file.empty() ? -2 : tracks::PublishedIdOfFile(gTrack.file);
            allowed = id == -1 || id == 0;
            reason = id > 0 ? "this map has been published" : "this map's file can't be read";
        } else {
            reason = key.empty() ? "no track" : "not the player's own unpublished map (" + key + ")";
        }
    }
    *why = reason;
    return allowed;
}
}  // namespace

bool OwnUnpublishedMapHere(std::string* why) {
    if (editor::Open() && !EditorTesting()) {
        static std::string decidedFor = "";
        static bool allowed = false;
        static std::string reason;
        const std::string name = editor::MapName();
        if (name != decidedFor) {
            decidedFor = name;
            const long long id = name.empty() ? -2 : tracks::EditorMapPublishedId(name);
            allowed = id == -1 || id == 0;
            reason = id > 0 ? "the editor's map '" + name + "' has been published"
                            : "the editor's map '" + name + "' has no saved file of the player's own";
        }
        *why = reason;
        return allowed;
    }
    return LocalUnpublishedMap(why);
}

namespace {
// The game's own start request, as its Play button makes it, for the run waiting on the pre-race screen.
bool RequestStart(Obj controller, const RunState& run) {
    const eng::Prop revisionAt = eng::FindProp(gRunAt.structure, "CourseRevision");
    int64_t revision = 0;
    if (!revisionAt || revisionAt.size != sizeof revision) return false;
    std::memcpy(&revision, run.state + revisionAt.offset, sizeof revision);
    Obj playerState = eng::ReadObj(controller, "PlayerState");
    Obj requests = playerState ? eng::Call(playerState, "GetRaceRequests").ReturnObj() : nullptr;
    return requests && eng::Call(requests, "RequestStart", run.attempt, revision).ReturnBool();
}
}  // namespace

bool StartLocal() {
    std::string why;
    if (!gOnTrack || editor::Open() || !LocalUnpublishedMap(&why)) return false;
    Obj controller = game::PlayerController();
    const RunState run = ReadRun(controller);
    if (!run.ok || !run.state) return false;
    if (run.phase == kCountdown || run.phase == kRunning) return true;
    if (run.phase != kIdle || !RequestStart(controller, run)) return false;
    hostlog::Info("race: local unpublished attempt start requested");
    return true;
}

bool Unranked() { return gOnTrack && gUnranked && gUnrankedGeneration == game::Generation(); }

bool StartUnranked() {
    if (!gOnTrack || editor::Open()) return false;
    Obj controller = game::PlayerController();
    const RunState run = ReadRun(controller);
    if (!run.ok || !run.state) return false;
    // A race the player started stays what it is: never turned unranked under them.
    if (run.phase == kCountdown || run.phase == kRunning) return Unranked();
    if (run.phase != kIdle) return false;
    const char* refused = nullptr;
    if (ReadGameIdentity(eng::Call(Library("GameplayStatics"), "GetGameInstance", controller).ReturnObj()).inDaily)
        refused = "a daily challenge";
    else if (!sandbox::UploadsGuarded())
        refused = "the upload guard isn't in place, so the race could reach a leaderboard";
    if (refused) {
        hostlog::Warn(std::string("race: StartUnranked refused: ") + refused);
        return false;
    }
    // Marked before the request, so no attempt ever runs unmarked.
    const bool before = gUnranked;
    const int generationBefore = gUnrankedGeneration;
    gUnranked = true;
    gUnrankedGeneration = game::Generation();
    if (!RequestStart(controller, run)) {
        gUnranked = before;
        gUnrankedGeneration = generationBefore;
        return false;
    }
    hostlog::Info("race: unranked race start requested: no attempt on this map goes to a leaderboard until it's opened again");
    return true;
}

int RunPhase() {
    if (!gOnTrack) return -1;
    const RunState run = ReadRun(game::PlayerController());
    return run.ok ? static_cast<int>(run.phase) : -1;
}

bool CountingDown() { return RunPhase() == kCountdown; }

bool Restart() {
    std::string why;
    if (!gOnTrack || editor::Open() || !LocalUnpublishedMap(&why)) return false;
    return eng::Call(game::PlayerController(), "ManuallyRestartBall").Invoked();
}

bool ContinuousRespawn(int owner, bool enabled) {
    auto& state = gContinuousRespawn;
    if (!enabled) {
        state.owners.erase(owner);
        if (state.owners.empty()) state = {};
        return true;
    }
    std::string why;
    if (!gOnTrack || gTrack.key.rfind("custom:local:", 0) != 0 || !LocalUnpublishedMap(&why)) {
        hostlog::Warn("race: ContinuousRespawn refused: " + (why.empty() ? std::string("not a local unpublished race") : why));
        return false;
    }
    if (!InstallContinuousRespawnHooks()) {
        hostlog::Warn("race: ContinuousRespawn refused: the game's restart events aren't as measured");
        return false;
    }
    if (!state.owners.empty() && state.generation == game::Generation() && state.track == gTrack.key) {
        state.owners.insert(owner);
        return true;
    }
    if (state.generation != game::Generation() || state.track != gTrack.key) state = {};
    std::array<uint8_t, 96> start{};
    if (!ReadRespawnTransform(&start)) {
        hostlog::Warn("race: ContinuousRespawn refused: the course start isn't available");
        return false;
    }
    state.generation = game::Generation();
    state.track = gTrack.key;
    state.ball = eng::MakeWeak(PlayedBall());
    state.start = start;
    state.haveStart = true;
    state.physicalStartSaved = gActive && CurrentCheckpoint() < 0;
    state.owners.insert(owner);
    hostlog::Info("race: continuous respawn on for plugin " + std::to_string(owner));
    return true;
}

void RemoveOwner(int owner) {
    gContinuousRespawn.owners.erase(owner);
    if (gContinuousRespawn.owners.empty()) gContinuousRespawn = {};
    HoldStart(owner, false);
    ForceFreeCam(owner, false);
}

bool SetBallVelocity(double x, double y, double z) {
    std::string why;
    Obj ball = PlayedBall();
    Obj root = ball ? eng::Call(ball, "K2_GetRootComponent").ReturnObj() : nullptr;
    if (!root || !LocalUnpublishedMap(&why)) return false;
    TaintRun("the ball was pushed by the host");
    eng::Call(root, "SetPhysicsLinearVelocity", Vec3{x, y, z}, uint8_t{0}, kNoBone);
    eng::Call(root, "SetPhysicsAngularVelocityInDegrees", Vec3{0, 0, 0}, uint8_t{0}, kNoBone);
    return true;
}

bool AddBallVelocity(double x, double y, double z, int owner) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return false;
    Obj ball = PlayedBall();
    if (!ball) return false;
    std::string why;
    static std::string refusedFor;
    if (!LocalUnpublishedMap(&why)) {
        const std::string subject = gTrack.key + "|" + why;
        if (subject != refusedFor) {
            refusedFor = subject;
            hostlog::Warn("race: AddBallVelocity refused: " + why);
        }
        return false;
    }
    refusedFor.clear();
    Obj root = eng::Call(ball, "K2_GetRootComponent").ReturnObj();
    if (!root) return false;
    if (gActive && gOnTrack) {
        if (!(gPushedRun == gRunId && gPushedGeneration == game::Generation() && gPushers.count(owner)))
            hostlog::Info("race: the ball was pushed by plugin " + std::to_string(owner) + " (its own mechanic: kept off Steam, fine for its own records)");
        if (gPushedRun != gRunId || gPushedGeneration != game::Generation()) gPushers.clear();
        gPushedRun = gRunId;
        gPushedGeneration = game::Generation();
        gPushers.insert(owner);
    }
    eng::Call(root, "SetPhysicsLinearVelocity", Vec3{x, y, z}, uint8_t{1}, kNoBone);    // bAddToCurrent
    return true;
}

bool EditorTesting() {
    // The track editor's map with the camera on a ball: a test run (while editing it's on P_LevelEditorPawn_C, and the
    // editor's ball sits unused, measured).
    static bool was = false;
    // (the editor's own world, "map:...LevelEditor...": a workshop track's key is "custom:...", whatever it's called)
    const std::string& key = CurrentTrack().key;
    const bool now = key.rfind("map:", 0) == 0 && key.find("LevelEditor") != std::string::npos && PlayedBall() != nullptr;
    if (now != was) {
        was = now;
        hostlog::Info(std::string("race: editor test run ") + (now ? "started" : "ended"));
    }
    return now;
}
int RunId() { return gRunId; }
void NoteFinish() { gFinishedRunId = gLiveRunId; }
bool Complete() { return gComplete; }
const Track& CurrentTrack() { return gTrack; }

bool BounceAfter(int after, Bounce* out) {
    for (const Bounce& b : gBounces)
        if (b.serial > after) {
            *out = b;
            return true;
        }
    return false;
}

int LatestBounce() { return gBounceSerial; }

bool Input(double* x, double* y, bool* jump) {
    Obj ball = Ball();
    struct {
        double x, y;
    } axes{};
    *x = *y = 0;
    *jump = false;
    if (!ball || !eng::ReadBytes(ball, "InputAxes", &axes, sizeof axes)) return false;
    *x = axes.x;
    *y = axes.y;
    // Jump held: the jump action's value as the ball's input has it (the ball's InputJump flag is gone since the game's
    // 2026-10-31 update). FInputActionValue: its value (a vector, x for a button) first.
    static eng::Weak jumpAction;
    static double nextLookup = 0;
    Obj action = eng::Get(jumpAction);
    if (!action && game::Seconds() >= nextLookup) {
        nextLookup = game::Seconds() + 5;
        if ((action = eng::FindObjectByName("IA_Jump"))) jumpAction = eng::MakeWeak(action);
    }
    if (action) {
        const eng::Params value = eng::Call(Library("EnhancedInputLibrary"), "GetBoundActionValue", ball, action);
        size_t size = 0;
        const uint8_t* v = value.Return(&size);
        double held = 0;
        if (v && size >= sizeof held) std::memcpy(&held, v, sizeof held);
        *jump = held > 0.5;
    }
    return true;
}

bool SetPaused(bool paused) {
    if (paused && gActive && !gPractice && !EditorTesting()) {
        hostlog::Warn("race: not pausing a run that counts");
        return false;
    }
    Obj controller = game::PlayerController();
    return controller && eng::Call(Library("GameplayStatics"), "SetGamePaused", controller, static_cast<uint8_t>(paused ? 1 : 0)).ReturnBool();
}

bool Paused() {
    Obj controller = game::PlayerController();
    return controller && eng::Call(Library("GameplayStatics"), "IsGamePaused", controller).ReturnBool();
}

std::string SaveBall() {
    Obj ball = Ball(), controller = game::PlayerController();
    if (!ball || !controller) return "";
    Obj root = eng::Call(ball, "K2_GetRootComponent").ReturnObj();
    const Vec3 at = eng::Call(ball, "K2_GetActorLocation").ReturnAs<Vec3>();
    const Rot turn = eng::Call(ball, "K2_GetActorRotation").ReturnAs<Rot>();
    const Vec3 linear = eng::Call(root, "GetPhysicsLinearVelocity", kNoBone).ReturnAs<Vec3>();
    const Vec3 angular = eng::Call(root, "GetPhysicsAngularVelocityInDegrees", kNoBone).ReturnAs<Vec3>();
    const Rot control = eng::Call(controller, "GetControlRotation").ReturnAs<Rot>();
    std::ostringstream s;
    s.precision(17);
    s << "L " << at.x << ' ' << at.y << ' ' << at.z << '\n'
      << "R " << turn.pitch << ' ' << turn.yaw << ' ' << turn.roll << '\n'
      << "V " << linear.x << ' ' << linear.y << ' ' << linear.z << '\n'
      << "A " << angular.x << ' ' << angular.y << ' ' << angular.z << '\n'
      << "C " << control.pitch << ' ' << control.yaw << ' ' << control.roll << '\n';
    for (Obj arm : Components(ball, "SpringArmComponent")) {
        float length = 0;
        eng::ReadBytes(arm, "TargetArmLength", &length, sizeof length);
        const Rot r = eng::Call(arm, "K2_GetComponentRotation").ReturnAs<Rot>();
        s << "S " << eng::ObjName(arm) << ' ' << length << ' ' << r.pitch << ' ' << r.yaw << ' ' << r.roll << '\n';
    }
    for (Obj camera : Components(ball, "CameraComponent")) {
        Vec3 l;
        Rot r;
        eng::ReadBytes(camera, "RelativeLocation", &l, sizeof l);
        eng::ReadBytes(camera, "RelativeRotation", &r, sizeof r);
        s << "K " << eng::ObjName(camera) << ' ' << l.x << ' ' << l.y << ' ' << l.z << ' ' << r.pitch << ' ' << r.yaw << ' ' << r.roll << '\n';
    }
    return s.str();
}

bool LoadBall(const std::string& state, bool momentum) {
    Obj ball = Ball(), controller = game::PlayerController();
    if (!ball || !controller || state.empty()) return false;
    Vec3 at, linear, angular;
    Rot turn, control;
    struct Arm {
        std::string name;
        float length;
        Rot r;
    };
    struct Camera {
        std::string name;
        Vec3 l;
        Rot r;
    };
    std::vector<Arm> arms;
    std::vector<Camera> cameras;
    bool hasL = false, hasR = false, bad = false;
    std::istringstream in(state);
    for (std::string line; std::getline(in, line);) {
        std::istringstream f(line);
        std::string tag;
        f >> tag;
        if (tag == "L") hasL = static_cast<bool>(f >> at.x >> at.y >> at.z);
        else if (tag == "R") hasR = static_cast<bool>(f >> turn.pitch >> turn.yaw >> turn.roll);
        else if (tag == "V") f >> linear.x >> linear.y >> linear.z;
        else if (tag == "A") f >> angular.x >> angular.y >> angular.z;
        else if (tag == "C") f >> control.pitch >> control.yaw >> control.roll;
        else if (tag == "S") {
            Arm a;
            f >> a.name >> a.length >> a.r.pitch >> a.r.yaw >> a.r.roll;
            arms.push_back(a);
        } else if (tag == "K") {
            Camera c;
            f >> c.name >> c.l.x >> c.l.y >> c.l.z >> c.r.pitch >> c.r.yaw >> c.r.roll;
            cameras.push_back(c);
        }
    }
    // A state from Race::SaveBall: a place and a turn, every number finite (else nothing moves)
    for (double v : {at.x, at.y, at.z, turn.pitch, turn.yaw, turn.roll, linear.x, linear.y, linear.z, angular.x, angular.y, angular.z,
                     control.pitch, control.yaw, control.roll})
        bad = bad || !std::isfinite(v);
    if (!hasL || !hasR || bad) {
        hostlog::Warn("race: LoadBall: not a saved ball state (it needs finite L and R lines, as SaveBall writes)");
        return false;
    }
    StartPractice();
    if (!gPractice || !ApplyPractice()) return false;          // never move a ball whose run could still finish
    const auto armComponents = Components(ball, "SpringArmComponent");
    gLagRestores.clear();
    for (Obj arm : armComponents) {                             // the camera jumps with the ball instead of trailing it
        bool lag = false, rotationLag = false;
        eng::ReadBool(arm, "bEnableCameraLag", &lag);
        eng::ReadBool(arm, "bEnableCameraRotationLag", &rotationLag);
        gLagRestores.push_back({eng::MakeWeak(arm), lag, rotationLag});
        eng::WriteBool(arm, "bEnableCameraLag", false);
        eng::WriteBool(arm, "bEnableCameraRotationLag", false);
    }
    gLagRestoreAt = game::Seconds() + 0.1;
    {
        eng::Params p(eng::FunctionOn(ball, "K2_SetActorLocationAndRotation"));
        p.Set("NewLocation", at);
        p.Set("NewRotation", turn);
        p.Set("bTeleport", uint8_t{1});
        eng::Invoke(ball, p);
    }
    Obj root = eng::Call(ball, "K2_GetRootComponent").ReturnObj();
    const Vec3 zero{};
    eng::Call(root, "SetPhysicsLinearVelocity", momentum ? linear : zero, uint8_t{0}, kNoBone);
    eng::Call(root, "SetPhysicsAngularVelocityInDegrees", momentum ? angular : zero, uint8_t{0}, kNoBone);
    eng::Call(controller, "SetControlRotation", control);
    for (Obj arm : armComponents)
        for (const auto& a : arms)
            if (a.name == eng::ObjName(arm)) {
                eng::WriteBytes(arm, "TargetArmLength", &a.length, sizeof a.length);
                eng::Params p(eng::FunctionOn(arm, "K2_SetWorldRotation"));
                p.Set("NewRotation", a.r);
                p.Set("bTeleport", uint8_t{1});
                eng::Invoke(arm, p);
            }
    for (Obj camera : Components(ball, "CameraComponent"))
        for (const auto& c : cameras)
            if (c.name == eng::ObjName(camera)) {
                eng::Params p(eng::FunctionOn(camera, "K2_SetRelativeLocationAndRotation"));
                p.Set("NewLocation", c.l);
                p.Set("NewRotation", c.r);
                p.Set("bTeleport", uint8_t{1});
                eng::Invoke(camera, p);
            }
    hostlog::Info(std::string("race: ball loaded") + (momentum ? "" : " (momentum off)"));
    return true;
}

void StartPractice() {
    if (gPractice) return;
    Obj ball = Ball();
    if (!ball || gRunId < 0) return;
    gPractice = true;
    gPracticeRun = gRunId;
    gPracticeBall = eng::MakeWeak(ball);
    gPracticeGeneration = game::Generation();
    if (!ApplyPractice()) {             // fails closed: if the game changed and practice can't be verified, no practice
        ReleasePractice("practice could not be verified (run still scores, or checkpoints not found)");
        hostlog::Warn("race: practice could not be verified; not turned on");
        return;
    }
    gNextPracticeApply = game::Seconds() + 0.5;
    hostlog::Info("race: practice on (the run can't score, checkpoints and finish off, leaderboard and ghosts hidden)");
}

bool Practice() { return gPractice; }

Obj RacingBall() { return Ball(); }

double RaceElapsed() {
    Obj controller = game::PlayerController();
    if (!gOnTrack || !controller || !ReadRun(controller).ok) return -1;
    return eng::Call(Library("BallestCourseModeLibrary"), "GetParticipantRaceElapsed", controller).ReturnAs<double>(-1);
}

std::string DescribeRun() {
    Obj controller = game::PlayerController();
    const RunState r = ReadRun(controller);
    Obj pawn = controller ? eng::Call(controller, "K2_GetPawn").ReturnObj() : nullptr;
    Obj gs = Library("GameplayStatics");
    const double gameT = controller ? eng::Call(gs, "GetTimeSeconds", controller).ReturnAs<double>(-1) : -1;
    const double realT = controller ? eng::Call(gs, "GetRealTimeSeconds", controller).ReturnAs<double>(-1) : -1;
    const double audioT = controller ? eng::Call(gs, "GetAudioTimeSeconds", controller).ReturnAs<double>(-1) : -1;
    char buf[520];
    std::snprintf(buf, sizeof buf,
                  "race elapsed %.3f | clocks game %.3f real %.3f audio %.3f | run: %s phase %d attempt %lld start %.3f finish %.3f completed %.3f next goal %d faults %d required %d "
                  "splits %d eligible %d writable %d | controller %s pawn %s | host: on track %d active %d complete %d run %d",
                  RaceElapsed(), gameT, realT, audioT, r.ok ? "read" : "NOT READ", r.phase, static_cast<long long>(r.attempt), r.raceStart, r.finishTime,
                  r.completed, r.nextGoal, r.faults, r.required, r.splits, r.scoreEligible ? 1 : 0, r.state ? 1 : 0,
                  controller ? eng::ObjName(eng::ClassOf(controller)).c_str() : "none",
                  pawn ? eng::ObjName(eng::ClassOf(pawn)).c_str() : "none", gOnTrack, gActive, gComplete, gRunId);
    Obj instance = controller ? eng::Call(gs, "GetGameInstance", controller).ReturnObj() : nullptr;
    const GameIdentity g = ReadGameIdentity(instance);
    const eng::Prop target = instance ? eng::FindProp(eng::ClassOf(instance), "TargetLevelName") : eng::Prop{};
    std::string why;
    const bool tainted = RunTainted(&why);
    return std::string(buf) + " | upload guard " + (tainted ? "refuses (" + why + ")" : std::string("lets it through")) + " | finishes watched " + std::to_string(gFinishesWatched) + " live run " + std::to_string(gLiveRunId) +
           " finished run " + std::to_string(gFinishedRunId) + " | track " + gTrack.key + " target \"" +
           (target ? eng::ReadFString(instance + target.offset) : std::string()) + "\" identity \"" + g.linkedLevel + "\" " +
           std::to_string(g.ugcId) + " daily " + std::to_string(g.inDaily) + " \"" + g.dailyLevel + "\" " + std::to_string(g.dailyId);
}

}  // namespace race
