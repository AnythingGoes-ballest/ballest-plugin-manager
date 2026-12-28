#include "editor.hpp"
#include "race.hpp"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <deque>
#include <functional>
#include <array>
#include <cctype>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "cosmetics.hpp"
#include "game.hpp"
#include "input.hpp"
#include "layout.hpp"
#include "log.hpp"
#include "plugins.hpp"
#include "widgets.hpp"

using eng::Obj;
namespace w = ui::widgets;

namespace editor {
namespace {

struct Quat {
    double x = 0, y = 0, z = 0, w = 1;
};

eng::Weak gHandler, gDetails;
std::function<bool(bool redo)> gHistoryRedirect;     // Create Together: a joiner's steps go to the host's history
std::function<void(const PieceSnapshot&)> gAfterHistoryStep;              // and after any step on the host: its pieces sent out again
std::function<void(const std::string&)> gJoinerRefused;
eng::Weak gLastHandler;                 // the editor's handler, kept through a test run (whose pawn is the ball)
std::set<int32_t> gKnown;               // AllActors slots seen last frame
std::map<int32_t, int> gFresh;          // new pieces still being watched: frames left to reach the spawn point
eng::Weak gKnownHandler;
std::vector<int> gPlaced;
int gStepDepth = 0;            // a plugin undo step: how deep, and whether it opened the history (see BeginUndoStep)
bool gStepOpened = false;
bool gStepPainted = false;              // the open step painted a piece (its entry comes a frame later)
uint64_t gStepEndAt = 0;                 // a painted step held open in the game's history until this frame
int gStepOwner = -1;           // the plugin whose step it is (plugins::Current() when it began)
// Pieces a plugin placed with PlacePieces that the handler doesn't list yet (it lists new pieces in AllActors only
// once their history step ends): Resolve takes them too, so a plugin can paint, move or group what it just placed.
struct JustPlaced {
    eng::Weak actor;
    ULONGLONG at;
};
std::vector<JustPlaced> gJustPlaced;
bool gTabCycling = false, gForceRotateContext = false;
int gRotateMode = kRotateDefault;
ULONGLONG gLastDetailsSearch = 0;
constexpr double kPlacementDistance = 150, kPlacementDrop = -300, kPlacementTolerance = 2;
constexpr int kTabKey = 0x09, kShiftKey = 0x10, kLeftMouse = 0x01;

// Rotating about the centre: the selection and its transforms when the rotation began.
struct Snapshot {
    std::vector<int> ids;
    std::vector<Vec3> locations;
    std::vector<Quat> rotations;
    Vec3 center;
    bool active = false, turned = false;
    Quat lastTurn{0, 0, 0, 1};          // the turn at the last frame of the drag
    int settleFrames = 0;               // after the release: frames left to keep the pieces about the centre
    bool reportedRelease = false;
};
Snapshot gRotation;
int gRotationFocusFrames = 0;           // a rotation box had focus this recently (typed rotations)
int gFocusTarget = -1, gFocusFrames = 0; // Tab: the transform box being given focus, and frames left to insist

// --- engine math: the engine's own functions, so conventions match exactly ----------------------------------------
Obj Math() { return eng::FindCdo("KismetMathLibrary"); }
Quat ToQuat(const Rot& r) { return eng::Call(Math(), "Conv_RotatorToQuaternion", r).ReturnAs<Quat>(); }
Rot ToRot(const Quat& q) { return eng::Call(Math(), "Quat_Rotator", q).ReturnAs<Rot>(); }
Quat Multiply(const Quat& a, const Quat& b) { return eng::Call(Math(), "Multiply_QuatQuat", a, b).ReturnAs<Quat>(); }
Quat Inverse(const Quat& q) { return eng::Call(Math(), "Quat_Inversed", q).ReturnAs<Quat>(); }
Vec3 RotateVector(const Quat& q, const Vec3& v) { return eng::Call(Math(), "Quat_RotateVector", q, v).ReturnAs<Vec3>(); }

// A turn of `degrees` about a unit axis, as FQuat(Axis, AngleRad) builds it.
Quat AxisAngle(double ax, double ay, double az, double degrees) {
    const double half = degrees * 3.14159265358979323846 / 360.0, s = std::sin(half);
    return {ax * s, ay * s, az * s, std::cos(half)};
}

// --- the editor ------------------------------------------------------------------------------------------------------
Obj Pawn() {
    Obj controller = game::PlayerController();
    Obj pawn = controller ? eng::Call(controller, "K2_GetPawn").ReturnObj() : nullptr;
    return pawn && eng::FindProp(eng::ClassOf(pawn), "SKGMLEHandler") ? pawn : nullptr;
}

Obj Handler() { return eng::Get(gHandler); }

std::vector<Obj> AllActors();
// While a plugin's code runs: the listed actors, as a set and by id, made once until the pieces change (ListedNow).
constexpr int kSetAfterLookups = 32;
struct ListedCache {
    std::vector<Obj> list;
    int lookups = 0;                    // since the list was made; the set is made at kSetAfterLookups
    std::unordered_set<Obj> actors;
    std::unordered_map<int, Obj> byId;      // made on first need: an id's listed actor (the first, as the list has it)
    bool byIdMade = false;
};
ListedCache* ListedNow();
int IdOf(Obj actor);
// --- piece ids ---------------------------------------------------------------------------------------------------
// A piece's id is the object index of the first actor the host saw for it. Since the game's 0.4.3 update a piece's
// actor doesn't last: a piece that is deselected goes dormant (its actor destroyed) and gets a new actor when it is
// next needed (measured: select two, then one, and the other's actor was gone; made again, it had a new index). So an
// id stays with the piece itself, the editor's item (SKGMLEItemRef: its Identity GUID), and is resolved to whatever
// actor the item has now, made again if it is dormant. Builds without items keep plain object indices.
namespace {
using ItemGuid = std::array<uint32_t, 4>;
struct PieceId {
    eng::Weak actor;            // its actor when last seen
    ItemGuid guid{};
    bool hasGuid = false;
};
std::unordered_map<int, PieceId> gPieceIds;          // id -> the piece
std::unordered_map<int, int> gIdOfIndex;             // an actor's object index -> its piece's id
std::map<ItemGuid, int> gIdOfGuid;                   // an item -> its piece's id
bool gForceMaterialize = false;         // a piece's id needs its dormant piece made an actor now
int gNextPieceId = 0x40000000;                       // ids not taken from an object index (that index was another's)
eng::Weak gIdsForHandler;                            // the editor the ids are for: a new one starts them again

Obj ItemLibrary(Obj* makeRef, Obj* resolve, Obj* materialize, Obj* isDormant) {
    Obj lib = eng::FindCdo("SKGMLEItemLibrary");
    static eng::Weak forLib;
    static Obj mk = nullptr, rs = nullptr, mt = nullptr, dm = nullptr;
    if (lib && eng::Get(forLib) != lib) {
        forLib = eng::MakeWeak(lib);
        mk = eng::FunctionOn(lib, "MakeItemRef");
        rs = eng::FunctionOn(lib, "ResolveItemActor");
        mt = eng::FunctionOn(lib, "MaterializeItem");
        dm = eng::FunctionOn(lib, "IsItemDormant");
    }
    *makeRef = mk, *resolve = rs, *materialize = mt, *isDormant = dm;
    return lib && mk && rs && mt && dm ? lib : nullptr;
}
// the editor item an actor is, if this build has items
bool GuidOf(Obj actor, ItemGuid* out) {
    Obj mk, rs, mt, dm;
    Obj lib = ItemLibrary(&mk, &rs, &mt, &dm);
    if (!lib || !actor) return false;
    eng::Params p(mk);
    if (!p.Set("Actor", &actor, sizeof actor) || !eng::Invoke(lib, p)) return false;
    size_t size = 0;
    const uint8_t* r = p.Return(&size);
    if (!r || size < sizeof(ItemGuid)) return false;
    std::memcpy(out->data(), r, sizeof(ItemGuid));
    return (*out)[0] | (*out)[1] | (*out)[2] | (*out)[3];
}
void IdsForThisEditor() {
    Obj handler = Handler();
    if (eng::Get(gIdsForHandler) == handler) return;
    gIdsForHandler = eng::MakeWeak(handler);
    gPieceIds.clear();
    gIdOfIndex.clear();
    gIdOfGuid.clear();
}
}  // namespace

int IdOf(Obj actor) {
    if (!actor) return -1;
    IdsForThisEditor();
    const eng::Weak weak = eng::MakeWeak(actor);
    if (auto known = gIdOfIndex.find(weak.index); known != gIdOfIndex.end()) {
        auto piece = gPieceIds.find(known->second);
        if (piece != gPieceIds.end() && eng::Get(piece->second.actor) == actor) return known->second;
    }
    PieceId piece;
    piece.actor = weak;
    piece.hasGuid = GuidOf(actor, &piece.guid);
    int id = -1;
    if (piece.hasGuid)
        if (auto byGuid = gIdOfGuid.find(piece.guid); byGuid != gIdOfGuid.end()) id = byGuid->second;   // a new actor for a piece seen before
    if (id < 0) id = gPieceIds.count(weak.index) ? gNextPieceId++ : weak.index;
    gPieceIds[id] = piece;
    gIdOfIndex[weak.index] = id;
    if (piece.hasGuid) gIdOfGuid[piece.guid] = id;
    return id;
}

Obj Resolve(int id) {
    static eng::Weak actorClass;
    if (!eng::Get(actorClass)) actorClass = eng::MakeWeak(eng::FindClass("Actor"));
    if (!Handler() || race::EditorTesting()) return nullptr;            // the editor, not a run
    IdsForThisEditor();
    Obj o = nullptr;
    if (auto known = gPieceIds.find(id); known != gPieceIds.end()) {
        o = eng::Get(known->second.actor);
    } else {
        o = id >= 0 && id < 0x40000000 && id < eng::NumObjects() ? eng::ObjectAt(id) : nullptr;
        if (o && !eng::IsA(o, eng::Get(actorClass))) return nullptr;    // not an actor: no piece's id
        if (o && IdOf(o) != id) o = nullptr;                            // that object is another piece's now
    }
    // While a plugin's code runs, the list is looked at through a set made once until the pieces change: a selection
    // of thousands of pieces looked each one up in the whole list (several seconds on a 9,000-piece map, #58).
    ListedCache* cache = ListedNow();
    const bool bySet = cache && cache->lookups >= kSetAfterLookups;
    const std::vector<Obj> own = cache ? std::vector<Obj>{} : AllActors();
    const std::vector<Obj>& listed = cache ? cache->list : own;
    const bool isListed = o && (bySet ? cache->actors.contains(o) : std::find(listed.begin(), listed.end(), o) != listed.end());
    if (o && eng::IsA(o, eng::Get(actorClass)) && isListed)
        return o;                                                       // a placed piece, nothing else
    // Its actor is gone or no longer the piece's (the piece went dormant and has another now): the piece's listed
    // actor, found by its item (IdOf keeps it). Looked for before the pieces placed a moment ago, as a placed piece
    // that went dormant since is one of those (measured: its old actor stays, at the origin).
    auto known = gPieceIds.find(id);
    const bool byItem = known != gPieceIds.end() && known->second.hasGuid;
    if (byItem && bySet) {
        if (!cache->byIdMade) {
            for (Obj a : cache->list) cache->byId.emplace(IdOf(a), a);
            cache->byIdMade = true;
        }
        if (auto f = cache->byId.find(id); f != cache->byId.end() && eng::IsLive(f->second) && IdOf(f->second) == id) return f->second;
    } else if (byItem) {
        for (Obj a : listed)
            if (IdOf(a) == id) return a;
    }
    for (const JustPlaced& p : gJustPlaced)                             // or one a plugin placed a moment ago
        if (o && eng::Get(p.actor) == o) return o;
    if (!byItem) return nullptr;
    // dormant: its actor made the way the list makes dormant pieces' (the game's own item refs; one made by hand
    // came at the origin, measured). A piece that wasn't found (deleted) isn't looked for again for a moment: a plugin
    // asking about it every frame would make the whole list each time.
    static std::map<int, ULONGLONG> missed;
    const ULONGLONG now = GetTickCount64();
    if (auto m = missed.find(id); m != missed.end() && now - m->second < 250) return nullptr;
    gForceMaterialize = true;
    PiecesChanged();
    for (Obj a : AllActors())
        if (IdOf(a) == id) {
            missed.erase(id);
            return a;
        }
    std::erase_if(missed, [now](const auto& m) { return now - m.second >= 250; });
    missed[id] = now;
    return nullptr;
}

// The editor, open and not in a test run: what a plugin's edits need.
bool Editing() { return Handler() && !race::EditorTesting(); }


// A TArray<AActor*> returned by value: { data, num, max }.
std::vector<Obj> ObjArray(const uint8_t* tarray) {
    std::vector<Obj> out;
    if (!tarray) return out;
    Obj* data = nullptr;
    int32_t num = 0;
    std::memcpy(&data, tarray, sizeof data);
    std::memcpy(&num, tarray + 8, sizeof num);
    for (int32_t i = 0; data && i < num && i < 100000; ++i) out.push_back(data[i]);
    return out;
}

// The pieces, as actors. Since the game's 0.4.3 update (2026-12) the editor keeps most pieces "dormant": drawn from
// instanced meshes, with no actor until the editor materializes them (measured on the test map: 21 items, 5 actors),
// and the handler's AllActors is a cache it fills only when asked (GetAllActors with bReCache; measured: empty after
// loading a map, until asked). So the cache is made again once a frame when anything reads it, and while a plugin's
// code is running every dormant item is first materialized (SKGMLEItemLibrary MaterializeItem), so a plugin sees every
// piece as before the update. Without a plugin asking, the game's dormant pieces are left as they are.
void MaterializeDormantItems();
uint64_t gFrameNo = 0;                  // editor::Frame calls, for once-a-frame work
bool gPiecesStale = false;              // the host changed the pieces this frame: the list is made again when read
uint64_t gListVersion = 0;              // one more each time the pieces may have changed (ListedNow's cache)
uint64_t gRecachedAt = ~0ull;
bool gMaterializedThisFrame = false;
bool ListWouldChange() {
    return gRecachedAt != gFrameNo || gPiecesStale || gForceMaterialize || (!gMaterializedThisFrame && plugins::Current() >= 0);
}
std::vector<Obj> AllActors() {
    Obj handler = Handler();
    if (!handler) return {};
    const uint64_t frame = gFrameNo;
    if (gRecachedAt != frame || gPiecesStale) {
        gRecachedAt = frame;
        gPiecesStale = false;
        gMaterializedThisFrame = false;
        ++gListVersion;
        eng::Call(handler, "GetAllActors", uint8_t{1}, uint8_t{1});
    }
    if ((!gMaterializedThisFrame && plugins::Current() >= 0) || gForceMaterialize) {
        gMaterializedThisFrame = true;
        gForceMaterialize = false;
        ++gListVersion;
        MaterializeDormantItems();
    }
    return eng::ReadObjArray(handler, "AllActors");
}

// Only while a plugin's code runs: then nothing but the host's own calls (which mark the list stale) and a console
// command (PiecesChanged) changes the pieces. Outside it the game's own input and network steps can, so it isn't used.
ListedCache* ListedNow() {
    static ListedCache cache;
    static uint64_t version = ~0ull;
    static eng::Weak handler;
    if (plugins::Current() < 0 || !Handler()) return nullptr;
    if (version != gListVersion || ListWouldChange() || eng::Get(handler) != Handler()) {
        cache.list = AllActors();
        cache.actors.clear();
        cache.byId.clear();
        cache.lookups = 0;
        cache.byIdMade = false;
        version = gListVersion;
        handler = eng::MakeWeak(Handler());
    }
    // The set costs more to make than a few searches of the list (measured: about 4 ms with 6,700 pieces).
    if (++cache.lookups == kSetAfterLookups) cache.actors.insert(cache.list.begin(), cache.list.end());
    return &cache;
}

// Every dormant item made an actor (the editor's own MaterializeItem), then the handler's list made again. Nothing
// happens in a game without the item library (before 0.4.3).
void MaterializeDormantItems() {
    Obj lib = eng::FindCdo("SKGMLEItemLibrary");
    Obj context = game::PlayerController();
    Obj handler = Handler();
    if (!lib || !context || !handler) return;
    static eng::Weak forLib;
    static Obj getAll = nullptr, isDormant = nullptr, materialize = nullptr;
    static int itemSize = 0;
    if (eng::Get(forLib) != lib) {
        forLib = eng::MakeWeak(lib);
        getAll = eng::FunctionOn(lib, "GetAllItems");
        isDormant = eng::FunctionOn(lib, "IsItemDormant");
        materialize = eng::FunctionOn(lib, "MaterializeItem");
        const eng::Prop ret = getAll ? eng::InnerOf(eng::FindProp(getAll, "ReturnValue")) : eng::Prop{};
        itemSize = ret ? ret.size : 0;
        if (!getAll || !isDormant || !materialize || itemSize <= 0 || itemSize > 0x100)
            hostlog::Warn("editor: SKGMLEItemLibrary is not as measured; dormant pieces aren't listed");
    }
    if (!getAll || !isDormant || !materialize || itemSize <= 0 || itemSize > 0x100) return;
    eng::Params all(getAll);
    if (!all.Set("WorldContext", &context, sizeof context) || !eng::Invoke(lib, all)) return;
    size_t size = 0;
    const uint8_t* r = all.Return(&size);
    struct Array {
        uint8_t* data;
        int32_t num, max;
    } list{};
    if (!r || size != sizeof list) return;
    std::memcpy(&list, r, sizeof list);
    std::vector<uint8_t> items;                                         // copied: the calls below may change the list
    if (list.data && list.num > 0 && list.num < 200000)
        items.assign(list.data, list.data + static_cast<size_t>(list.num) * static_cast<size_t>(itemSize));
    int made = 0;
    for (size_t k = 0; k + static_cast<size_t>(itemSize) <= items.size(); k += static_cast<size_t>(itemSize)) {
        eng::Params dormant(isDormant);
        if (!dormant.Set("WorldContext", &context, sizeof context) || !dormant.Set("Item", items.data() + k, static_cast<size_t>(itemSize)) ||
            !eng::Invoke(lib, dormant) || !dormant.ReturnBool())
            continue;
        eng::Params m(materialize);
        if (m.Set("WorldContext", &context, sizeof context) && m.Set("Item", items.data() + k, static_cast<size_t>(itemSize)) &&
            eng::Invoke(lib, m) && m.ReturnObj()) {
            ++made;
        }
    }
    if (made > 0) {
        static int told = 0;
        if (told++ < 5) hostlog::Info("editor: " + std::to_string(made) + " dormant piece(s) made actors for a plugin");
        eng::Call(handler, "GetAllActors", uint8_t{1}, uint8_t{1});
    }
}

bool Near(const Vec3& a, const Vec3& b, double tolerance) {
    return std::fabs(a.x - b.x) <= tolerance && std::fabs(a.y - b.y) <= tolerance && std::fabs(a.z - b.z) <= tolerance;
}

// Palette placements. A tile click (W_MapItem's blueprint, read from the asset) spawns its piece with the level editor
// handler's SpawnActor and then PlacePrePlacedActor moves it (measured: about 600 units ahead of the spawn point), so
// the pieces come from SpawnActor's return value, watched below (SpawnHooked). Without that hook, new entries of
// AllActors near the spawn point are taken, as before (this misses pieces the placing moved).
std::vector<Obj> gSpawned;              // this frame's SpawnActor results, fresh pointers
bool gPlacingForPlugin = false;         // PlacePieces' own SpawnActor calls: not palette placements
void SpawnWatched();
bool SpawnHookInstalled();

void HistoryWatched();

// Diagnostics: when the engine's object table has grown by 100,000 since the last report (at most once a minute), the
// ten classes with the most objects held, in the log. A player's game held 718,000 objects after placing ~100 pieces
// (2026-10-25) while no test copy could make it grow: this names what does.
void ReportObjectGrowth() {
    static int reported = 0;
    static double lastAt = -1e9;
    const int size = eng::NumObjects();
    if (reported == 0) reported = size;
    const double now = game::Seconds();
    if (size - reported < 100000 || now - lastAt < 60) return;
    reported = size;
    lastAt = now;
    std::unordered_map<Obj, int> byClass;
    int held = 0;
    for (int i = 0; i < size; ++i)
        if (Obj o = eng::ObjectAt(i)) {
            ++held;
            ++byClass[eng::ClassOf(o)];
        }
    std::vector<std::pair<int, Obj>> top;
    for (const auto& [cls, n] : byClass) top.push_back({n, cls});
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string line = "objects: " + std::to_string(held) + " held in a table of " + std::to_string(size) + "; most:";
    for (size_t k = 0; k < top.size() && k < 10; ++k)
        line += " " + eng::ObjName(top[k].second) + " " + std::to_string(top[k].first) + (k + 1 < 10 ? "," : "");
    hostlog::Info(line);
}

void FindPlacements() {
    ReportObjectGrowth();
    gPlaced.clear();
    SpawnWatched();
    HistoryWatched();
    if (SpawnHookInstalled()) {
        for (Obj a : gSpawned)
            if (a && eng::IsLive(a)) {
                gPlaced.push_back(IdOf(a));
                hostlog::Info("editor: placed " + eng::ObjName(a));
            }
        gSpawned.clear();
        return;
    }
    const auto actors = AllActors();
    std::set<int32_t> now;
    for (Obj a : actors) now.insert(IdOf(a));
    if (eng::Get(gKnownHandler) != Handler()) {
        gFresh.clear();
    } else {
        for (int32_t id : now)
            if (!gKnown.count(id)) gFresh[id] = 10;
        Obj pawn = Pawn();
        const Vec3 pawnLocation = eng::Call(pawn, "K2_GetActorLocation").ReturnAs<Vec3>();
        const Vec3 f = ViewForward();
        const Vec3 spawn{pawnLocation.x + kPlacementDistance * f.x, pawnLocation.y + kPlacementDistance * f.y,
                         pawnLocation.z + kPlacementDistance * f.z + kPlacementDrop};
        // With location snapping on, the placed piece lands on the grid (measured: a checkpoint at -3400,-1840,8810
        // with a 10 unit grid), up to half a grid step from the spawn point on each axis.
        double tolerance = kPlacementTolerance;
        struct { float location; bool enabled; } snapping{};
        const eng::Params config = eng::Call(Handler(), "GetSnappingConfiguration");
        size_t configSize = 0;
        if (const uint8_t* r = config.Return(&configSize); r && configSize >= 5) {
            std::memcpy(&snapping.location, r, 4);
            snapping.enabled = r[4] != 0;
            if (snapping.enabled && snapping.location > 0 && snapping.location < 100000) tolerance += snapping.location / 2;
        }
        for (auto it = gFresh.begin(); it != gFresh.end();) {
            Vec3 at;
            if (Location(it->first, &at) && Near(at, spawn, tolerance)) {
                gPlaced.push_back(it->first);
                hostlog::Info("editor: placed " + eng::ObjName(Resolve(it->first)));
                it = gFresh.erase(it);
            } else if (--it->second <= 0 || !now.count(it->first)) {
                it = gFresh.erase(it);
            } else {
                ++it;
            }
        }
    }
    gKnown = now;
    gKnownHandler = gHandler;
}

Obj TransformWidget() { return eng::ReadObj(eng::Get(gDetails), "W_Transform"); }

// The nine EditableTexts of the transform section, location X..Z, rotation X..Z, scale X..Z.
std::vector<Obj> TransformBoxes() {
    std::vector<Obj> out;
    Obj transform = TransformWidget(), textClass = eng::FindClass("EditableText");
    for (const char* property : {"W_Location", "W_Rotation", "W_Scale"}) {
        Obj row = eng::ReadObj(transform, property);
        for (const char* axis : {"VTE_Axis1", "VTE_Axis2", "VTE_Axis3"}) out.push_back(w::FindFirst(eng::ReadObj(row, axis), textClass));
    }
    return out;
}

// Leaving a box commits it, and the editor then refreshes the transform section, which drops keyboard focus; so the
// next box is given focus again for a few frames until it keeps it.
void CycleTransformBoxes() {
    if (!gTabCycling || !eng::Get(gDetails)) return;
    const auto boxes = TransformBoxes();
    if (gFocusFrames > 0) {
        --gFocusFrames;
        Obj target = gFocusTarget >= 0 && gFocusTarget < static_cast<int>(boxes.size()) ? boxes[static_cast<size_t>(gFocusTarget)] : nullptr;
        if (target && !eng::Call(target, "HasKeyboardFocus").ReturnBool()) eng::Call(target, "SetKeyboardFocus");
    }
    if (!input::Pressed(kTabKey)) return;
    for (size_t i = 0; i < boxes.size(); ++i) {
        if (!boxes[i] || !eng::Call(boxes[i], "HasKeyboardFocus").ReturnBool()) continue;
        // The next box the editor lets you type in: it disables boxes that do not apply (scale for pieces that cannot
        // be scaled, for example).
        const size_t count = boxes.size(), step = input::Down(kShiftKey) ? count - 1 : 1;
        size_t next = (i + step) % count;
        while (next != i && !(boxes[next] && eng::Call(boxes[next], "GetIsEnabled").ReturnBool() && eng::Call(boxes[next], "IsVisible").ReturnBool()))
            next = (next + step) % count;
        gFocusTarget = static_cast<int>(next);
        gFocusFrames = 5;
        if (boxes[next]) eng::Call(boxes[next], "SetKeyboardFocus");
        hostlog::Info("editor: Tab from transform box " + std::to_string(i) + " to " + std::to_string(next));
        return;
    }
}

bool RotationBoxFocused() {
    const auto boxes = TransformBoxes();
    for (size_t i = 3; i < 6 && i < boxes.size(); ++i)
        if (boxes[i] && eng::Call(boxes[i], "HasKeyboardFocus").ReturnBool()) return true;
    return false;
}

// Mirrored: which way each piece turns. The pieces are split by a plane through the selection's centre that holds the
// turn's axis and lies across the direction the pieces are spread in (the main axis of their offsets, seen along the
// turn's axis). The side of the piece the editor turns with the gizmo (the last selected) turns with the drag, the
// other side turns the opposite way, so the two sides turn as mirror images; pieces on the plane keep their rotation.
// The turn is read from that piece each frame, so it always gets the drag's own turn.
std::vector<int> MirrorSides(const Quat& turn) {
    const size_t n = gRotation.ids.size();
    std::vector<int> sides(n, 1);
    const double axisLength = std::sqrt(turn.x * turn.x + turn.y * turn.y + turn.z * turn.z);
    if (axisLength < 1e-12 || n == 0) return sides;
    const Vec3 a{turn.x / axisLength, turn.y / axisLength, turn.z / axisLength};
    std::vector<Vec3> flat(n);
    double longest = 0;
    Vec3 spread{0, 0, 0};
    for (size_t i = 0; i < n; ++i) {
        const Vec3& l = gRotation.locations[i];
        const Vec3 d{l.x - gRotation.center.x, l.y - gRotation.center.y, l.z - gRotation.center.z};
        const double along = d.x * a.x + d.y * a.y + d.z * a.z;
        flat[i] = {d.x - along * a.x, d.y - along * a.y, d.z - along * a.z};
        const double length = std::sqrt(flat[i].x * flat[i].x + flat[i].y * flat[i].y + flat[i].z * flat[i].z);
        if (length > longest) longest = length, spread = flat[i];
    }
    if (longest < 1e-6) return sides;
    for (int iteration = 0; iteration < 32; ++iteration) {     // main axis: power iteration on sum(p p^T)
        Vec3 next{0, 0, 0};
        for (const Vec3& p : flat) {
            const double dot = p.x * spread.x + p.y * spread.y + p.z * spread.z;
            next.x += p.x * dot, next.y += p.y * dot, next.z += p.z * dot;
        }
        const double length = std::sqrt(next.x * next.x + next.y * next.y + next.z * next.z);
        if (length < 1e-12) break;
        spread = {next.x / length, next.y / length, next.z / length};
    }
    const size_t pivot = n - 1;
    auto side = [&](size_t i) {
        const double s = flat[i].x * spread.x + flat[i].y * spread.y + flat[i].z * spread.z;
        return std::fabs(s) < longest * 1e-3 ? 0 : (s > 0 ? 1 : -1);
    };
    const int pivotSide = side(pivot) == 0 ? 1 : side(pivot);
    for (size_t i = 0; i < n; ++i) sides[i] = i == pivot ? 1 : side(i) * pivotSide;
    return sides;
}

// The snapshot's pieces placed for `turn` by the rotate mode: about the selection's centre, or turned in place as
// mirror images. Returns how far the first piece was from that place.
double PlaceAboutCenter(const Quat& turn) {
    double moved = 0;
    const bool mirrored = gRotateMode == kRotateMirrored;
    const std::vector<int> sides = mirrored ? MirrorSides(turn) : std::vector<int>{};
    const Quat back = mirrored ? Inverse(turn) : turn;
    for (size_t i = 0; i < gRotation.ids.size(); ++i) {
        const Vec3& from = gRotation.locations[i];
        if (mirrored) {
            SetLocation(gRotation.ids[i], from);
            const Quat own = sides[i] > 0 ? turn : sides[i] < 0 ? back : Quat{0, 0, 0, 1};
            SetRotation(gRotation.ids[i], ToRot(Multiply(own, gRotation.rotations[i])));
            continue;
        }
        const Vec3 offset = RotateVector(turn, {from.x - gRotation.center.x, from.y - gRotation.center.y, from.z - gRotation.center.z});
        const Vec3 place{gRotation.center.x + offset.x, gRotation.center.y + offset.y, gRotation.center.z + offset.z};
        if (i == 0) {
            Vec3 now;
            if (Location(gRotation.ids[i], &now)) moved = std::sqrt((now.x - place.x) * (now.x - place.x) + (now.y - place.y) * (now.y - place.y) + (now.z - place.z) * (now.z - place.z));
        }
        SetLocation(gRotation.ids[i], place);
        SetRotation(gRotation.ids[i], ToRot(Multiply(turn, gRotation.rotations[i])));
    }
    return moved;
}

// While the player rotates two or more pieces, the editor turns them about the last selected one. From the moment a
// rotation starts, each frame's turn (read from the first piece's rotation) is re-applied about the centre instead.
// When the mouse is let go the editor applies its own result (the turn about its pivot) once more, so for a few
// frames after the release the pieces are put back about the centre with the drag's last turn, then selected again
// so the editor's pivot follows.
void RotateAboutCenter() {
    if (gRotation.settleFrames > 0) {
        const double moved = PlaceAboutCenter(gRotation.lastTurn);
        if (moved > 0.01 && !gRotation.reportedRelease) {
            hostlog::Info("editor: after the release the editor moved the pieces " + std::to_string(moved) + " units; put back about the centre");
            gRotation.reportedRelease = true;
        }
        if (--gRotation.settleFrames == 0) {
            Select(gRotation.ids);
            gRotation.active = false;
        }
        return;
    }
    if (gRotateMode == kRotateDefault || Networked()) {     // editing together: the editor's own rotation (one change per
        gRotation.active = false;                          // release, not two moves per piece every frame over the network)
        return;
    }
    if (gRotationFocusFrames > 0) --gRotationFocusFrames;
    if (RotationBoxFocused()) gRotationFocusFrames = 3;
    const bool rotating = input::Down(kLeftMouse) || gRotationFocusFrames > 0 || gForceRotateContext;
    const auto ids = Selection();
    if (!rotating || ids.size() < 2) {
        if (gRotation.active && gRotation.turned) {
            gRotation.settleFrames = 10;
            gRotation.reportedRelease = false;
            PlaceAboutCenter(gRotation.lastTurn);
            return;
        }
        gRotation.active = false;
        return;
    }
    if (!gRotation.active || gRotation.ids != ids) {
        gRotation = Snapshot{};
        gRotation.ids = ids;
        for (int id : ids) {
            Vec3 l;
            Rot r;
            Location(id, &l);
            Rotation(id, &r);
            gRotation.locations.push_back(l);
            gRotation.rotations.push_back(ToQuat(r));
            gRotation.center.x += l.x / static_cast<double>(ids.size());
            gRotation.center.y += l.y / static_cast<double>(ids.size());
            gRotation.center.z += l.z / static_cast<double>(ids.size());
        }
        gRotation.active = true;
        return;
    }
    Rot now;
    const size_t reference = ids.size() - 1;
    if (!Rotation(ids[reference], &now)) return;
    const Quat turn = Multiply(ToQuat(now), Inverse(gRotation.rotations[reference]));
    if (std::fabs(std::fabs(turn.w) - 1.0) < 1e-9) return;           // not turned (a move, or nothing)
    gRotation.turned = true;
    gRotation.lastTurn = turn;
    PlaceAboutCenter(turn);
}

}  // namespace

namespace {
void WatchClicks();          // clicks, toolbar choices and key rows: further down
void WatchSaving();
void KeepToolbarChoices();
void KeepHotkeys();
void KeepTabs();
void KeepRestores();
void MoveDrops();          // pieces from SpawnPieces falling into place: further down
void BeginSpawnBatch();    // SpawnPieces' UI refreshes held to the end: further down
void EndSpawnBatch();
}  // namespace
void FlushHeldStep();

// A step a plugin left open is closed as soon as the callback that opened it returns (AfterCallback), so another plugin's
// edits never join it, and again after the plugins' code in each host frame (AfterPlugins), before the game's next tick,
// so the player's own edits (and a Create Together joiner's) never join it.
void CloseOpenStep(const char* why) {
    if (gStepDepth == 0) return;
    static int told = 0;
    if (told++ < 5) hostlog::Warn(std::string("editor: a plugin's undo step was still open ") + why + "; closed");
    gStepDepth = 1;
    gStepOwner = -1;
    EndUndoStep();
}
void AfterPlugins() {
    CloseOpenStep("after its code ran");
    ++gListVersion;                     // the game's own steps come before the plugins run again
    const ULONGLONG now = GetTickCount64();
    std::erase_if(gJustPlaced, [&](const JustPlaced& p) { return !eng::Get(p.actor) || now - p.at > 5000; });
}
void AfterCallback() { CloseOpenStep("after the callback that began it returned"); }
void CloseStepOf(int owner) {
    if (gStepDepth > 0 && gStepOwner == owner) CloseOpenStep("when the plugin stopped");
}

void PiecesChanged() {
    gPiecesStale = true;
    ++gListVersion;
}
void BeforeHistoryWrite() { if (gStepDepth == 0) FlushHeldStep(); }

void FlushHeldStep();
void Frame() {
    ++gFrameNo;
    if (gStepEndAt && gFrameNo >= gStepEndAt) FlushHeldStep();

    CloseOpenStep("at the next frame");
    Obj pawn = Pawn();
    gHandler = eng::MakeWeak(pawn ? eng::ReadObj(pawn, "SKGMLEHandler") : nullptr);
    if (Handler()) gLastHandler = gHandler;
    if (!Handler()) {
        gPlaced.clear();
        gKnown.clear();
        gRotation.active = false;
        return;
    }
    if (!eng::Get(gDetails) && GetTickCount64() - gLastDetailsSearch > 1000) {
        gLastDetailsSearch = GetTickCount64();
        Obj cls = eng::FindClass("W_Details_C"), found = nullptr;
        eng::ForEachObject([&](Obj o) {
            if (eng::ClassOf(o) == cls && !eng::IsDefaultObject(o)) found = o;
            return found == nullptr;
        });
        gDetails = eng::MakeWeak(found);
    }
    FindPlacements();
    MoveDrops();
    CycleTransformBoxes();
    RotateAboutCenter();
    WatchClicks();
    WatchSaving();
    KeepToolbarChoices();
    KeepHotkeys();
    KeepTabs();
    KeepRestores();
}

bool Open() { return Handler() != nullptr; }

std::vector<int> Selection() {
    std::vector<int> ids;
    if (!Handler()) return ids;
    const eng::Params p = eng::Call(Handler(), "GetSelection");
    for (Obj a : ObjArray(p.Return())) ids.push_back(IdOf(a));
    return ids;
}

std::vector<int> Placed() { return gPlaced; }

bool Location(int id, Vec3* out) {
    Obj a = Resolve(id);
    if (a) *out = eng::Call(a, "K2_GetActorLocation").ReturnAs<Vec3>();
    return a != nullptr;
}

bool Rotation(int id, Rot* out) {
    Obj a = Resolve(id);
    if (a) *out = eng::Call(a, "K2_GetActorRotation").ReturnAs<Rot>();
    return a != nullptr;
}

// While editing together (a listen server or its client), pieces are only ever moved the editor's own way:
// Server_SetActorTransforms on the player's handler, which runs on the host and replicates to everyone (an actor moved
// directly would move on this machine only). Plugin moves and placements then reach every player.
bool gNetworked = false;
void SetNetworked(bool on) { gNetworked = on; }
bool Networked() { return gNetworked; }
bool SetTransformThroughEditor(Obj actor, const Vec3& at, const Rot& turn, const Vec3* withScale = nullptr) {
    if (gStepDepth == 0) FlushHeldStep();   // (a painted step still held: closed before this writes the history)
    Obj handler = Handler();
    if (!handler || !actor) return false;
    struct ItemTransform {                                          // FSKGMLEItemTransform (0x70 bytes): actor, transform at 0x10
        Obj actor;
        uint8_t pad[8];
        uint8_t transform[96];
    };
    static_assert(sizeof(ItemTransform) == 0x70, "FSKGMLEItemTransform is 0x70 bytes");
    const Vec3 scale = withScale ? *withScale : eng::Call(actor, "GetActorScale3D").ReturnAs<Vec3>();
    ItemTransform item{};
    item.actor = actor;
    const eng::Params made = eng::Call(eng::FindCdo("KismetMathLibrary"), "MakeTransform", at, turn, scale);
    if (const uint8_t* r = made.Return()) std::memcpy(item.transform, r, sizeof item.transform);
    else return false;
    struct {
        ItemTransform* data;
        int32_t num, max;
    } list{&item, 1, 1};
    eng::Params set(eng::FunctionOn(handler, "Server_SetActorTransforms"));
    return set.Set("ActorTransforms", &list, sizeof list) && eng::Invoke(handler, set);
}

// While editing together a move reaches this machine's copy of the piece only once the host has made it, so a rotation
// set right after a location (or the other way round) takes the other half from what was just asked for, not from the
// piece (which would still have the old one and put it back).
struct Asked {
    Vec3 location;
    Rot rotation;
    bool hasLocation = false, hasRotation = false;
    ULONGLONG at = 0;
};
std::map<Obj, Asked> gAsked;
Asked& AskedFor(Obj a) {
    const ULONGLONG now = GetTickCount64();
    for (auto it = gAsked.begin(); it != gAsked.end();) it = now - it->second.at > 1500 ? gAsked.erase(it) : std::next(it);
    Asked& asked = gAsked[a];
    asked.at = now;
    return asked;
}
// A move inside a plugin's undo step, recorded the way the editor records an edit: a snapshot of the piece before
// (BeginPropertyEdit) and after (CommitPropertyEdit). Server_SetActorTransforms alone moves it but isn't undone
// (measured: an undone "add floor" left the moved floors where they went).
bool MoveRecorded(Obj a, const Vec3& at, const Rot& turn, const Vec3* scale = nullptr) {
    Obj handler = Handler();
    if (gStepDepth == 0 || !handler) return SetTransformThroughEditor(a, at, turn, scale);
    static eng::Params text = eng::MakeText("Move pieces");
    size_t size = 0;
    const uint8_t* description = text.Return(&size);
    eng::Params begin(eng::FunctionOn(handler, "BeginPropertyEdit"));
    const bool began = description && begin.Set("Target", &a, sizeof a) && begin.Set("Description", description, size) &&
                       eng::Invoke(handler, begin);
    const bool moved = SetTransformThroughEditor(a, at, turn, scale);
    if (began) eng::Call(handler, "CommitPropertyEdit", a);
    return moved;
}
bool SetLocation(int id, const Vec3& location) {
    Obj a = Resolve(id);
    if (a && (gNetworked || gStepDepth > 0)) {
        Asked& asked = AskedFor(a);
        asked.location = location;
        asked.hasLocation = true;
        return MoveRecorded(a, location, asked.hasRotation ? asked.rotation : eng::Call(a, "K2_GetActorRotation").ReturnAs<Rot>());
    }
    return a && eng::Call(a, "K2_SetActorLocation", location, uint8_t{0}).Invoked();
}

static Obj CompatiblePaletteMaterial(const std::string& original, const std::string& paletteMaterial) {
    constexpr char palette[] = "/Game/Art/Materials/Environment/Materials/Instances_2/MI_Env_";
    if (!original.starts_with("/Game/Art/") || original.size() > 200 ||
        !paletteMaterial.starts_with(palette) || paletteMaterial.size() > 160) return nullptr;
    Obj source = cosmetics::LoadAsset(eng::Widen(original));
    Obj material = cosmetics::LoadAsset(eng::Widen(paletteMaterial));
    if (!eng::IsA(source, eng::FindClass("MaterialInterface")) ||
        !eng::IsA(material, eng::FindClass("MaterialInstanceConstant"))) return nullptr;
    const auto sourcePhysics = eng::Call(source, "GetPhysicalMaterial");
    const auto targetPhysics = eng::Call(material, "GetPhysicalMaterial");
    const auto sourceMask = eng::Call(source, "GetPhysicalMaterialMask");
    const auto targetMask = eng::Call(material, "GetPhysicalMaterialMask");
    if (!sourcePhysics.Invoked() || !targetPhysics.Invoked() || !sourceMask.Invoked() || !targetMask.Invoked() ||
        sourcePhysics.ReturnObj() != targetPhysics.ReturnObj() || sourceMask.ReturnObj() || targetMask.ReturnObj())
        return nullptr;
    return material;
}

bool CanRecolorMaterial(const std::string& original, const std::string& paletteMaterial) {
    return CompatiblePaletteMaterial(original, paletteMaterial) != nullptr;
}

bool RecolorPiece(int id, const std::string& original, const std::string& paletteMaterial) {
    if (gStepDepth == 0) FlushHeldStep();   // (a painted step still held: closed before this writes the history)
    Obj actor = Resolve(id);
    if (!actor || gNetworked) return false;
    Obj material = CompatiblePaletteMaterial(original, paletteMaterial);
    if (!material) return false;

    Obj statics = eng::FindCdo("SKGMLEStatics");
    const wchar_t tag[] = L"SKGMapEditor";
    const uint64_t name = eng::Call(eng::FindCdo("KismetStringLibrary"), "Conv_StringToName",
                                   eng::FString{tag, 13, 13}).ReturnAs<uint64_t>();
    if (!name || !statics) return false;
    Obj mesh = eng::Call(statics, "FindPreferredMeshComponent", actor, name).ReturnObj();
    if (!mesh || !eng::Call(mesh, "ComponentHasTag", name).ReturnBool()) return false;
    const int count = eng::Call(mesh, "GetNumMaterials").ReturnAs<int32_t>();
    if (count < 1 || count > 64) return false;

    // SKGMLEMeshComponent and SKGMLEMaterial are the editor's visual material data.
    // Only include the matching slots; leave surface assignments and all other slots alone.
    struct Material { Obj asset; int32_t index; };
    std::vector<Material> slots;
    for (int32_t i = 0; i < count; ++i) {
        Obj current = eng::Call(mesh, "GetMaterial", i).ReturnObj();
        if (current && eng::PathOf(current) == original) slots.push_back({material, i});
    }
    if (slots.empty()) return false;
    const int32_t n = static_cast<int32_t>(slots.size());
    struct MeshMaterial {
        Obj mesh;
        uint64_t tag;
        Material* materials;
        int32_t count, capacity;
        eng::FString meshPath{};
        uint8_t materialPaths[16]{};
    } data{mesh, name, slots.data(), n, n};
    static_assert(sizeof(Material) == 16 && sizeof(MeshMaterial) == 64);
    if (!eng::Call(statics, "ApplyMaterial", data).Invoked()) return false;
    for (const Material& slot : slots)
        if (eng::Call(mesh, "GetMaterial", slot.index).ReturnObj() != material) return false;
    return true;
}

bool SetRotation(int id, const Rot& rotation) {
    Obj a = Resolve(id);
    if (a && (gNetworked || gStepDepth > 0)) {
        Asked& asked = AskedFor(a);
        asked.rotation = rotation;
        asked.hasRotation = true;
        return MoveRecorded(a, asked.hasLocation ? asked.location : eng::Call(a, "K2_GetActorLocation").ReturnAs<Vec3>(), rotation);
    }
    return a && eng::Call(a, "K2_SetActorRotation", rotation, uint8_t{0}).Invoked();
}

bool Undo() {
    FlushHeldStep();
    const bool ok = Handler() && eng::Call(Handler(), "Undo").Invoked();
    gPiecesStale = true;
    ++gListVersion;
    return ok;
}

// A plugin change as ONE step of the editor's undo history: everything recorded between BeginUndoStep and
// EndUndoStep (pieces spawned, prefabs, deletes, moves made with SetLocation / SetRotation / RotatePieces) is one
// Ctrl+Z. The editor's own operations open their step with BeginHistoryIfNone, so they fold into the open one.
// Nested calls share the outermost step. The step is the plugin's that began it: another plugin can neither join nor
// end it. A step still open once the plugins' code has run for the frame is closed then (AfterPlugins), and when its
// plugin is stopped or unloaded. Not in a test run (there is no editing then).

bool RefusedForJoiner(const char* what);
bool StepOpen() { return gStepDepth > 0; }
void FlushHeldStep();
bool BeginUndoStep(const std::string& description) {
    if (RefusedForJoiner("an undo step from a plugin")) return false;
    if (gStepDepth == 0) FlushHeldStep();
    Obj handler = Handler();
    if (!handler || race::EditorTesting()) return false;
    if (gStepDepth > 0) {
        if (gStepOwner != plugins::Current()) return false;     // another plugin's step
        ++gStepDepth;
        return true;
    }
    const eng::Params text = eng::MakeText(description.empty() ? "Plugin change" : description);
    size_t textSize = 0;
    const uint8_t* bytes = text.Return(&textSize);
    eng::Params begin(eng::FunctionOn(handler, "BeginHistoryIfNone"));
    if (!bytes || !begin.Set("Description", bytes, textSize) || !eng::Invoke(handler, begin)) return false;
    gStepOpened = begin.ReturnBool();
    gStepDepth = 1;
    gStepOwner = plugins::Current();
    return true;
}
void EndUndoStep() {
    if (gStepDepth == 0 || (gStepOwner >= 0 && gStepOwner != plugins::Current())) return;
    if (--gStepDepth > 0) return;
    gStepOwner = -1;
    gPiecesStale = true;
    ++gListVersion;
    if (gStepOpened && gStepPainted && Handler()) {
        // The game records a paint (Server_ApplyMaterial) one frame later, not inside the open step (measured on
        // 0.4.3: the step closed, then the paint's own entry a frame after, so one Ctrl+Z took back only the paint).
        // So a step that painted stays open in the game's history for two more frames, until that entry has joined it;
        // anything else that writes the history first (another step, an undo or redo, the player's Ctrl+Z / Ctrl+Y,
        // a paste, a paint outside a step) closes it then.
        gStepEndAt = gFrameNo + 2;
    } else if (gStepOpened && Handler()) {
        eng::Call(Handler(), "EndHistoryIfOpened", uint8_t{1});
    }
    gStepOpened = false;
    gStepPainted = false;
}
void FlushHeldStep() {
    if (!gStepEndAt) return;
    gStepEndAt = 0;
    if (Obj handler = Handler()) eng::Call(handler, "EndHistoryIfOpened", uint8_t{1});
    gPiecesStale = true;
    ++gListVersion;
}
eng::Obj OwnHandler() { return Handler(); }
uintptr_t UndoOriginalRva(bool redo);
void SetHistoryRedirect(std::function<bool(bool redo)> redirect) { gHistoryRedirect = std::move(redirect); }
void SetAfterHistoryStep(std::function<void(const PieceSnapshot&)> after) { gAfterHistoryStep = std::move(after); }
void SetJoinerRefused(std::function<void(const std::string&)> tell) { gJoinerRefused = std::move(tell); }
// A piece's replicated state as one number: the bytes of its own replicated properties (CPF_Net: hidden, materials,
// ...) and its root component's (position, rotation, scale), and of each replicated array's first elements.
namespace {
struct NetLayout {
    std::vector<std::pair<int32_t, int32_t>> plain;     // offset, bytes
    std::vector<int32_t> arrays;                        // offsets of TArrays (data, count)
};
constexpr uint64_t kPropertyFlagNet = 0x20;             // CPF_Net
const NetLayout& NetLayoutOf(Obj cls) {
    static std::unordered_map<Obj, NetLayout> cache;
    if (auto it = cache.find(cls); it != cache.end()) return it->second;
    NetLayout l;
    for (Obj s = cls; s; s = eng::SuperOf(s))
        for (uint8_t* f = *reinterpret_cast<uint8_t**>(s + layout::kUStructFirstPropertyOffset); f;
             f = *reinterpret_cast<uint8_t**>(f + layout::kFFieldNextFieldOffset)) {
            uint64_t flags = 0;
            int32_t offset = 0, size = 0, dim = 1;
            std::memcpy(&flags, f + layout::kFPropertyFlagsOffset, sizeof flags);
            if (!(flags & kPropertyFlagNet)) continue;
            std::memcpy(&offset, f + layout::kFPropertyValueLocationOffset, sizeof offset);
            std::memcpy(&size, f + layout::kFPropertyValueSizeOffset, sizeof size);
            std::memcpy(&dim, f + layout::kFPropertyArrayDimOffset, sizeof dim);
            if (offset < 0 || size <= 0 || dim <= 0 || size * dim > 4096) continue;
            if (eng::KindOf(eng::Prop{f, offset, size}) == "ArrayProperty") l.arrays.push_back(offset);
            else l.plain.push_back({offset, size * dim});
        }
    return cache.emplace(cls, std::move(l)).first->second;
}
void Mix(uint64_t& h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
}
void MixObject(uint64_t& h, Obj o) {
    if (!o) return;
    const NetLayout& l = NetLayoutOf(eng::ClassOf(o));
    for (const auto& [offset, bytes] : l.plain) Mix(h, o + offset, static_cast<size_t>(bytes));
    for (int32_t offset : l.arrays) {
        const uint8_t* data = nullptr;
        int32_t count = 0;
        std::memcpy(&data, o + offset, sizeof data);
        std::memcpy(&count, o + offset + 8, sizeof count);
        Mix(h, reinterpret_cast<const uint8_t*>(&count), sizeof count);
        // count bytes are always there (an element is at least a byte): the first of them, enough to see a change
        if (data && count > 0) Mix(h, data, static_cast<size_t>(std::min(count, 512)));
    }
}
uint64_t NetFingerprint(Obj actor) {
    uint64_t h = 1469598103934665603ull;
    MixObject(h, actor);
    MixObject(h, eng::ReadObj(actor, "RootComponent"));
    return h;
}
int gWoken = 0, gWakeSteps = 0;
}  // namespace

PieceSnapshot SnapshotPieces() {
    PieceSnapshot out;
    for (Obj a : AllActors())
        if (a) out[a] = NetFingerprint(a);
    return out;
}

// The pieces an undo or redo changed natively have their replication woken (AActor.FlushNetDormancy): a dormant piece
// wouldn't send the change to the other players. Only those: waking a dormant piece reopens its channel and sends all
// of it again, so waking every piece sent the whole map to everyone on every step. Without a snapshot, every piece.
void WakePieces(const PieceSnapshot* before) {
    // the handler's list first made again: a piece another player's step brought back isn't in it yet
    if (Obj h = Handler()) eng::Call(h, "GetAllActors", uint8_t{1}, uint8_t{1});
    ++gListVersion;
    ++gWakeSteps;
    for (Obj a : AllActors()) {
        if (!a) continue;
        if (before) {
            const auto it = before->find(a);
            if (it != before->end() && it->second == NetFingerprint(a)) continue;
        }
        eng::Call(a, "FlushNetDormancy");
        ++gWoken;
    }
}
bool gRefreshBreakdown = false;           // test: each held refresh logged (EndSpawnBatch)
void SetRefreshBreakdown(bool on) { gRefreshBreakdown = on; }
std::string WakeStatus() { return "woken=" + std::to_string(gWoken) + "/" + std::to_string(gWakeSteps) + "steps"; }
bool Redo() {
    FlushHeldStep();
    const bool ok = Handler() && eng::Call(Handler(), "Redo").Invoked();
    gPiecesStale = true;
    ++gListVersion;
    return ok;
}

bool Scale(int id, Vec3* out) {
    Obj a = Resolve(id);
    if (a) *out = eng::Call(a, "GetActorScale3D").ReturnAs<Vec3>();
    return a != nullptr;
}

namespace {
struct Drop {
    eng::Weak actor;
    Vec3 to;
    double start;
    bool hidden;                // not shown until its fall starts (a wave: each appears as it begins to fall)
};
std::vector<Drop> gDrops;
// each piece falls kDropHeight in kDropTime, kDropStagger after the one before (less for a long line: the whole wave
// takes kDropWave at most)
constexpr double kDropHeight = 600, kDropTime = 0.35, kDropStagger = 0.08, kDropWave = 1.5;

struct TransformBytes {
    uint8_t bytes[96];
};

TransformBytes MakeTransform(const Vec3& at, const Rot& turn, const Vec3& scale) {
    TransformBytes t{};
    const eng::Params made = eng::Call(Math(), "MakeTransform", at, turn, scale);
    if (const uint8_t* r = made.Return()) std::memcpy(t.bytes, r, sizeof t.bytes);
    return t;
}

// A piece class by its path: only a class the editor places, a subclass of BP_BaseItem_C (the palette's pieces), never
// any other asset or actor class (it is handed to SpawnActor as a class: anything else would be read as one). Null if
// it isn't one.
Obj PieceClass(const std::string& path) {
    static std::map<std::string, eng::Weak> classes;
    static eng::Weak classClass, baseItem;
    if (path.empty() || path.size() > 300) return nullptr;
    if (auto it = classes.find(path); it != classes.end())
        if (Obj cached = eng::Get(it->second)) return cached;
    if (!eng::Get(classClass)) classClass = eng::MakeWeak(eng::FindClass("Class"));
    if (!eng::Get(baseItem)) baseItem = eng::MakeWeak(eng::FindClass("BP_BaseItem_C"));
    Obj base = eng::Get(baseItem);
    const size_t dot = path.rfind('.');
    Obj cls = eng::FindClass(dot == std::string::npos ? path : path.substr(dot + 1));
    if (!cls) cls = cosmetics::LoadAsset(eng::Widen(path));
    if (!cls || !base || !eng::IsA(cls, eng::Get(classClass))) return nullptr;
    bool piece = false;
    for (Obj s = cls; s && !piece; s = eng::SuperOf(s)) piece = s == base;
    if (!piece) return nullptr;
    classes[path] = eng::MakeWeak(cls);
    return cls;
}

void MoveDrops() {
    const double now = game::Seconds();
    for (auto it = gDrops.begin(); it != gDrops.end();) {
        Obj a = eng::Get(it->actor);
        const double t = (now - it->start) / kDropTime;
        if (!a) {
            it = gDrops.erase(it);
            continue;
        }
        if (t < 0) {
            ++it;
            continue;
        }
        if (it->hidden) {
            eng::Call(a, "SetActorHiddenInGame", uint8_t{0});
            it->hidden = false;
        }
        const double k = t >= 1 ? 0 : (1 - t) * (1 - t);           // eases in: falls faster as it lands
        const Vec3 at{it->to.x, it->to.y, it->to.z + kDropHeight * k};
        eng::Call(a, "K2_SetActorLocation", at, uint8_t{0});
        if (t >= 1)
            it = gDrops.erase(it);
        else
            ++it;
    }
}
}  // namespace

// The editor's material library (PDA_MaterialCategories: the asset, loaded with the editor's pieces, or through a piece
// that holds it), or null.
Obj MaterialLibrary() {
    static eng::Weak library;
    Obj lib = eng::Get(library);
    if (lib) return lib;
    if (Obj cls = eng::FindClass("PDA_MaterialCategories_C"))
        eng::ForEachObject([&](Obj o) {
            if (eng::ClassOf(o) != cls || eng::IsDefaultObject(o)) return true;
            lib = o;
            return false;
        });
    if (!lib)
        for (Obj piece : AllActors())
            if (eng::FindProp(eng::ClassOf(piece), "PDA_MaterialLibrary"))
                if ((lib = eng::ReadObj(piece, "PDA_MaterialLibrary"))) break;
    library = eng::MakeWeak(lib);
    return lib;
}

// A material of the editor's library by its path ("/Game/.../MI_Env_Red_Smooth.MI_Env_Red_Smooth"): only what a
// player can apply by hand in the Details panel, and only a material. Null for anything else.
Obj LibraryMaterial(const std::string& path) {
    static eng::Weak forLibrary;
    static std::map<std::string, eng::Weak> known;          // the library's materials by path
    Obj lib = MaterialLibrary();
    if (!lib || path.empty() || path.size() > 300) return nullptr;
    auto find = [&]() -> Obj {
        auto it = known.find(path);
        return it == known.end() ? nullptr : eng::Get(it->second);
    };
    if (eng::Get(forLibrary) == lib)
        if (Obj m = find()) return m;
    known.clear();
    forLibrary = eng::MakeWeak(lib);
    Obj materialClass = eng::FindClass("MaterialInterface");
    for (Obj category : eng::ReadObjArray(lib, "BallestMaterialCategories")) {
        if (!category) continue;
        eng::ForEachMapEntry(category, "ColorMaterialMap", 1, 8, [&](const uint8_t*, const uint8_t* value) {
            Obj m = nullptr;
            std::memcpy(&m, value, sizeof m);
            if (m && eng::IsA(m, materialClass)) known[eng::PathOf(m)] = eng::MakeWeak(m);
        });
    }
    return find();
}

// SKGMLEMeshComponent (GetMeshComponentData's elements), read from reflection: its size, where its Materials array
// and MaterialAssetPaths array are, and SKGMLEMaterial's size and fields. All -1 if this game build doesn't have them.
struct MeshDataLayout {
    int size = -1, materials = -1, paths = -1;
    int materialSize = -1, materialObject = -1, materialIndex = -1;
    bool Ok() const { return size > 0 && size <= 0x200 && materials >= 0 && paths >= 0 && materialSize > 0 && materialObject >= 0 && materialIndex >= 0; }
};
const MeshDataLayout& MeshLayout() {
    static MeshDataLayout l;
    static bool read = false;
    if (read) return l;
    Obj fn = eng::FunctionOn(eng::FindCdo("SKGMLEStatics"), "GetMeshComponentData");
    if (!fn) return l;
    read = true;
    const eng::Prop element = eng::InnerOf(eng::FindProp(fn, "ReturnValue"));
    Obj mesh = element ? eng::StructOf(element) : nullptr;
    if (!mesh) return l;
    const eng::Prop materials = eng::FindProp(mesh, "Materials"), paths = eng::FindProp(mesh, "MaterialAssetPaths");
    const eng::Prop material = materials ? eng::InnerOf(materials) : eng::Prop{};
    Obj materialStruct = material ? eng::StructOf(material) : nullptr;
    const eng::Prop object = materialStruct ? eng::FindProp(materialStruct, "Material") : eng::Prop{};
    const eng::Prop index = materialStruct ? eng::FindProp(materialStruct, "MaterialIndex") : eng::Prop{};
    if (!materials || !paths || !material || !object || !index || object.size != 8 || index.size != 4) return l;
    l = {element.size, materials.offset, paths.offset, material.size, object.offset, index.offset};
    return l;
}

// A piece's material, the way the Details panel sets it: the game's own description of the piece's meshes
// (SKGMLEStatics GetMeshComponentData) with one slot's material swapped, handed to the handler's Server_ApplyMaterial
// (recorded in the editor's history, so inside an undo step it is part of that step). Only a material of the editor's
// library (LibraryMaterial); not while editing together (as RecolorPiece) or in a test run.
bool SetMaterialOn(Obj actor, Obj material, int slot);
bool SetMaterial(int id, const std::string& materialPath, int slot) {
    if (RefusedForJoiner("setting a material from a plugin") || gNetworked) return false;
    Obj material = LibraryMaterial(materialPath);
    if (!material) {
        hostlog::Warn("editor: SetMaterial: not a material of the editor's library: " + materialPath.substr(0, 200));
        return false;
    }
    return SetMaterialOn(Resolve(id), material, slot);
}
bool SetMaterialOn(Obj actor, Obj material, int slot) {
    Obj handler = Handler();
    const MeshDataLayout& layout = MeshLayout();
    if (!Editing() || !actor || !material || slot < 0 || slot > 63) return false;
    if (!layout.Ok()) {
        static int told = 0;
        if (told++ < 1) hostlog::Warn("editor: SetMaterial: this game build's SKGMLEMeshComponent isn't as expected");
        return false;
    }
    struct Array {
        uint8_t* data;
        int32_t num, max;
    };
    Obj statics = eng::FindCdo("SKGMLEStatics");
    const eng::Params meshes = eng::Call(statics, "GetMeshComponentData", actor);
    size_t size = 0;
    const uint8_t* r = meshes.Return(&size);
    Array list{};
    if (r && size == sizeof list) std::memcpy(&list, r, sizeof list);
    std::vector<uint8_t> component(static_cast<size_t>(layout.size), 0);
    if (list.num >= 1 && list.data) {
        std::memcpy(component.data(), list.data, component.size());     // the first mesh (a primitive has one)
    } else {
        // no description from the game: the piece's preferred mesh, by hand
        const uint64_t none = 0;                                        // FName None
        Obj mesh = eng::Call(statics, "FindPreferredMeshComponent", actor, none).ReturnObj();
        std::memcpy(component.data(), &mesh, sizeof mesh);
    }
    Obj meshComponent = nullptr;
    std::memcpy(&meshComponent, component.data(), sizeof meshComponent);
    if (!meshComponent) {
        hostlog::Warn("editor: SetMaterial: the piece has no mesh to paint");
        return false;
    }
    // its materials (SKGMLEMaterial: the material and its slot), the slot's swapped or added
    const size_t stride = static_cast<size_t>(layout.materialSize);
    Array old{};
    std::memcpy(&old, component.data() + layout.materials, sizeof old);
    const int32_t count = old.data ? std::clamp(old.num, 0, 64) : 0;
    std::vector<uint8_t> materials(stride * static_cast<size_t>(count));
    if (count > 0) std::memcpy(materials.data(), old.data, materials.size());
    bool found = false;
    for (int32_t i = 0; i < count; ++i) {
        uint8_t* m = materials.data() + stride * static_cast<size_t>(i);
        int32_t index = 0;
        std::memcpy(&index, m + layout.materialIndex, sizeof index);
        if (index == slot) std::memcpy(m + layout.materialObject, &material, sizeof material), found = true;
    }
    if (!found) {
        materials.resize(materials.size() + stride, 0);
        uint8_t* m = materials.data() + materials.size() - stride;
        const int32_t index = slot;
        std::memcpy(m + layout.materialObject, &material, sizeof material);
        std::memcpy(m + layout.materialIndex, &index, sizeof index);
    }
    const int32_t materialCount = static_cast<int32_t>(materials.size() / stride);
    Array newMaterials{materials.data(), materialCount, materialCount};
    std::memcpy(component.data() + layout.materials, &newMaterials, sizeof newMaterials);
    // and its saved material paths, the slot's the material's own path
    Array oldPaths{};
    std::memcpy(&oldPaths, component.data() + layout.paths, sizeof oldPaths);
    std::vector<std::wstring> texts;
    for (int32_t i = 0; oldPaths.data && i < oldPaths.num && i < 64; ++i)
        texts.push_back(eng::Widen(eng::ReadFString(oldPaths.data + i * sizeof(eng::FString))));
    if (static_cast<int>(texts.size()) <= slot) texts.resize(static_cast<size_t>(slot) + 1);
    texts[static_cast<size_t>(slot)] = eng::Widen(eng::PathOf(material));
    std::vector<eng::FString> paths;
    for (const std::wstring& t : texts) {
        const int32_t n = static_cast<int32_t>(t.size()) + 1;
        paths.push_back({t.c_str(), n, n});
    }
    Array newPaths{reinterpret_cast<uint8_t*>(paths.data()), static_cast<int32_t>(paths.size()), static_cast<int32_t>(paths.size())};
    std::memcpy(component.data() + layout.paths, &newPaths, sizeof newPaths);
    // A piece paints itself from a material category and colour (BP_BaseItem ActiveBallestMaterials /
    // ActiveMaterialColors), over any material set on its mesh, unless that slot's category is none: as a prefab
    // item with "paint": {"categories": [null], "colors": [1]}.
    if (Obj setActive = eng::FunctionOn(actor, "SetActiveBallestMaterial")) {
        eng::Params p(setActive);
        Obj noCategory = nullptr;
        if (p.SetArg(0, int32_t{slot}) && p.SetArg(1, uint8_t{1}) && p.SetArg(2, noCategory)) eng::Invoke(actor, p);
    }
    if (gStepDepth > 0) gStepPainted = true;
    else FlushHeldStep();
    eng::Params apply(eng::FunctionOn(handler, "Server_ApplyMaterial"));
    const bool applied = apply.Set("MaterialData", component.data(), component.size()) && eng::Invoke(handler, apply);
    // and the piece keeps it: its own material data (BP_BaseItem's "Map Editor Item Material", which it re-applies
    // and which is saved), handed over the way loading a map does (OnMaterialLoaded: SKGMLEItemMaterialData, the
    // actor then its meshes)
    if (Obj loaded = eng::FunctionOn(actor, "OnMaterialLoaded")) {
        struct {
            Obj actor;
            Array meshes;
        } item{actor, {component.data(), 1, 1}};
        static_assert(sizeof item == 24, "SKGMLEItemMaterialData is 24 bytes");
        eng::Params p(loaded);
        if (p.SetArg(0, &item, sizeof item)) eng::Invoke(actor, p);
    }
    // checked: the mesh shows the material now, or it is set on the mesh directly (shown and saved, though not in
    // the undo history)
    if (eng::Call(meshComponent, "GetMaterial", int32_t{slot}).ReturnObj() == material) return true;
    static int told = 0;
    if (told++ < 3)
        hostlog::Warn("editor: SetMaterial: Server_ApplyMaterial " + std::string(applied ? "ran" : "was refused") +
                      " but the mesh didn't change (game description: " + std::to_string(list.num) +
                      " mesh(es)); setting it on the mesh directly");
    return eng::Call(meshComponent, "SetMaterial", int32_t{slot}, material).Invoked();
}

// The material a piece shows in a slot (its preferred mesh's), by the material's object name ("MI_Env_Red_Smooth"),
// or "" if the piece or slot has none. Reading only: nothing is selected.
// --- the game's 0.4.3 editor features, read only: item names, Mesh Curve pieces and named points -----------------

namespace {
std::string JsonNum(double v) {
    if (!std::isfinite(v)) return "0";
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    std::string t = b;
    while (!t.empty() && t.back() == '0') t.pop_back();
    if (!t.empty() && t.back() == '.') t.pop_back();
    return t == "-0" ? "0" : t;
}
std::string JsonVec(const Vec3& v) { return "[" + JsonNum(v.x) + "," + JsonNum(v.y) + "," + JsonNum(v.z) + "]"; }
std::string JsonRot(const Rot& r) { return "[" + JsonNum(r.pitch) + "," + JsonNum(r.yaw) + "," + JsonNum(r.roll) + "]"; }
std::string JsonText(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += static_cast<char>(c);
        else if (c < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            o += b;
        } else o += static_cast<char>(c);
    }
    return o + "\"";
}
// A component's sockets in the world: name, location and rotation (GetAllSocketNames, GetSocketTransform in world
// space, broken with BreakTransform).
void SocketsOf(Obj component, std::vector<std::string>& out) {
    eng::Params names(eng::FunctionOn(component, "GetAllSocketNames"));
    if (!eng::Invoke(component, names)) return;
    size_t size = 0;
    const uint8_t* r = names.Return(&size);
    struct {
        uint64_t* data;
        int32_t num, max;
    } list{};
    if (!r || size != sizeof list) return;
    std::memcpy(&list, r, sizeof list);
    std::vector<uint64_t> all(list.data, list.data + (list.data && list.num > 0 && list.num < 256 ? list.num : 0));
    Obj math = Math();
    for (uint64_t name : all) {
        eng::Params t(eng::FunctionOn(component, "GetSocketTransform"));
        if (!t.SetArg(0, &name, sizeof name) || !t.SetArg(1, uint8_t{0}) || !eng::Invoke(component, t)) continue;   // RTS_World
        size_t tsize = 0;
        const uint8_t* transform = t.Return(&tsize);
        eng::Params b(eng::FunctionOn(math, "BreakTransform"));
        if (!transform || !b.SetArg(0, transform, tsize) || !eng::Invoke(math, b)) continue;
        Vec3 at{};
        Rot turn{};
        size_t n = 0;
        if (const uint8_t* l = b.Get("Location", &n); l && n == sizeof at) std::memcpy(&at, l, sizeof at);
        if (const uint8_t* q = b.Get("Rotation", &n); q && n == sizeof turn) std::memcpy(&turn, q, sizeof turn);
        uint32_t index = static_cast<uint32_t>(name);
        int32_t number = static_cast<int32_t>(name >> 32);
        out.push_back("{\"name\":" + JsonText(eng::Name(index, number)) + ",\"location\":" + JsonVec(at) + ",\"rotation\":" + JsonRot(turn) + "}");
    }
}
std::vector<Obj> ComponentsOf(Obj actor, const char* className) {
    std::vector<Obj> out;
    Obj cls = eng::FindClass(className);
    if (!actor || !cls) return out;
    eng::Params p(eng::FunctionOn(actor, "K2_GetComponentsByClass"));
    if (!p.Set("ComponentClass", cls) || !eng::Invoke(actor, p)) return out;
    struct {
        Obj* data;
        int32_t num, max;
    } array{};
    size_t size = 0;
    if (const uint8_t* r = p.Return(&size); r && size == sizeof array) std::memcpy(&array, r, sizeof array);
    for (int32_t i = 0; array.data && i < array.num && i < 256; ++i) out.push_back(array.data[i]);
    return out;
}
}  // namespace

// The piece's own name, as the editor shows and saves it (the handler's GetItemName; 0.4.3), or "".
std::string ItemName(int id) {
    Obj actor = Resolve(id);
    Obj handler = Handler();
    if (!actor || !handler || !eng::FunctionOn(handler, "GetItemName")) return "";
    const eng::Params r = eng::Call(handler, "GetItemName", actor);
    const uint8_t* text = r.Return();
    return text ? eng::ReadFString(text) : "";
}

// A Mesh Curve piece's own definition (BP_Spline_C's SplineData: the JSON the editor saves with the map), or "" for any
// other piece.
std::string CurveData(int id) {
    Obj actor = Resolve(id);
    if (!actor) return "";
    const eng::Prop data = eng::FindProp(eng::ClassOf(actor), "SplineData");
    if (!data || data.size != sizeof(eng::FString)) return "";
    return eng::ReadFString(reinterpret_cast<const uint8_t*>(actor) + data.offset);
}

// A Mesh Curve piece's points in the world, from the curve it is built along (BallestSplineComponent's Curve, a
// SplineComponent): {"closed":bool,"points":[{"location","rotation","arrive","leave"}]}, or "" for any other piece.
std::string CurvePoints(int id) {
    Obj actor = Resolve(id);
    if (!actor || !eng::FindProp(eng::ClassOf(actor), "Spline")) return "";
    Obj spline = eng::ReadObj(actor, "Spline");
    Obj curve = spline && eng::FindProp(eng::ClassOf(spline), "Curve") ? eng::ReadObj(spline, "Curve") : nullptr;
    if (!curve || !eng::IsA(curve, eng::FindClass("SplineComponent"))) return "";
    const int n = eng::Call(curve, "GetNumberOfSplinePoints").ReturnAs<int32_t>();
    const bool closed = eng::Call(curve, "IsClosedLoop").ReturnBool();
    std::string out = "{\"closed\":" + std::string(closed ? "true" : "false") + ",\"points\":[";
    // The curve isn't attached to the piece (its World space is its own local one, measured: a piece placed turned and
    // away from the origin gave back its data's points unchanged), so its points are put in the world by the piece's
    // transform.
    const Vec3 origin = eng::Call(actor, "K2_GetActorLocation").ReturnAs<Vec3>();
    const Quat facing = ToQuat(eng::Call(actor, "K2_GetActorRotation").ReturnAs<Rot>());
    const Vec3 scale = eng::Call(actor, "GetActorScale3D").ReturnAs<Vec3>();
    auto toWorld = [&](const Vec3& v, bool point) {
        const Vec3 r = RotateVector(facing, {v.x * scale.x, v.y * scale.y, v.z * scale.z});
        return point ? Vec3{origin.x + r.x, origin.y + r.y, origin.z + r.z} : r;
    };
    for (int32_t i = 0; i < n && i < 1000; ++i) {
        const uint8_t local = 0;                                    // ESplineCoordinateSpace::Local
        const Vec3 at = toWorld(eng::Call(curve, "GetLocationAtSplinePoint", i, local).ReturnAs<Vec3>(), true);
        const Rot turn = ToRot(Multiply(facing, ToQuat(eng::Call(curve, "GetRotationAtSplinePoint", i, local).ReturnAs<Rot>())));
        const Vec3 arrive = toWorld(eng::Call(curve, "GetArriveTangentAtSplinePoint", i, local).ReturnAs<Vec3>(), false);
        const Vec3 leave = toWorld(eng::Call(curve, "GetLeaveTangentAtSplinePoint", i, local).ReturnAs<Vec3>(), false);
        out += std::string(i ? "," : "") + "{\"location\":" + JsonVec(at) + ",\"rotation\":" + JsonRot(turn) +
               ",\"arrive\":" + JsonVec(arrive) + ",\"leave\":" + JsonVec(leave) + "}";
    }
    return out + "]}";
}

// A piece's named points in the world: its meshes' sockets (a tube's Entrance and Exit, the points the editor's named
// pivots come from), each {"name","location","rotation"}; "[]" when it has none, "" when it isn't a piece.
std::string Sockets(int id) {
    Obj actor = Resolve(id);
    if (!actor) return "";
    std::vector<std::string> list;
    for (Obj c : ComponentsOf(actor, "StaticMeshComponent")) {
        SocketsOf(c, list);
        if (list.size() >= 256) break;
    }
    std::string out = "[";
    for (size_t k = 0; k < list.size(); ++k) out += (k ? "," : "") + list[k];
    return out + "]";
}

std::string MaterialName(int id, int slot) {
    Obj actor = Resolve(id);
    if (!actor || slot < 0) return "";
    const uint64_t none = 0;                                        // FName None: the preferred mesh
    Obj mesh = eng::Call(eng::FindCdo("SKGMLEStatics"), "FindPreferredMeshComponent", actor, none).ReturnObj();
    if (!mesh) return "";
    Obj material = eng::Call(mesh, "GetMaterial", int32_t{slot}).ReturnObj();
    return material ? eng::ObjName(material) : "";
}

// A texture a material draws with (its own texture parameters, else its parent's, else the textures it lists for
// streaming): the one to show as its look. Normal maps (bump directions, blue-purple) only when it has nothing else:
// a tiled material's grid is in its normal map; such a path comes as "bump:<path>". "" if it draws with no texture
// at all (a plain colour).
std::map<Obj, std::string> gBumpTextures;     // each material's normal map, as SurfaceTexture found it ("" if none)

// An array property's elements, from reflection: their size and the offsets of two of their fields (-1 if missing).
struct ElementLayout {
    int stride = -1, first = -1, second = -1;
};
ElementLayout ElementsOf(Obj cls, const char* array, const std::vector<const char*>& first, const std::vector<const char*>& second) {
    ElementLayout l;
    const eng::Prop list = eng::FindProp(cls, array);
    const eng::Prop element = list ? eng::InnerOf(list) : eng::Prop{};
    Obj structure = element ? eng::StructOf(element) : nullptr;
    if (!structure) return l;
    l.stride = element.size;
    l.first = eng::NestedOffset(structure, first);
    l.second = eng::NestedOffset(structure, second);
    return l;
}

std::string SurfaceTexture(Obj material) {
    static std::map<Obj, std::string> known;
    if (auto it = known.find(material); it != known.end()) return it->second;
    Obj textureClass = eng::FindClass("Texture");
    Obj systemLib = eng::FindCdo("KismetSystemLibrary");
    auto pathOf = [&](Obj o) {
        const eng::Params p = eng::Call(systemLib, "GetPathName", o);
        const uint8_t* r = p.Return();
        return r ? eng::ReadFString(r) : std::string();
    };
    auto isNormal = [](const std::string& name) {
        std::string lower = name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return lower.find("normal") != std::string::npos || lower.rfind("_n") == lower.size() - 2;
    };
    struct Array {
        uint8_t* data;
        int32_t num, max;
    };
    std::string found, bumps;      // bumps: a normal map, shown only when there is nothing else (the tiles' grid is one)
    bool usesTextures = false;      // it names any texture at all (a plain colour names none)
    Obj top = nullptr;              // its last parent (the base material)
    for (Obj m = material; m && found.empty(); m = eng::FindProp(eng::ClassOf(m), "Parent") ? eng::ReadObj(m, "Parent") : nullptr) {
        // TextureParameterValue (from reflection): ParameterInfo.Name and the texture, ParameterValue
        const ElementLayout tp = ElementsOf(eng::ClassOf(m), "TextureParameterValues", {"ParameterInfo", "Name"}, {"ParameterValue"});
        const bool params = tp.stride > 0 && tp.first >= 0 && tp.second >= 0;
        top = m;
        Array list{};
        if (params && eng::ReadBytes(m, "TextureParameterValues", &list, sizeof list) && list.data && list.num > 0) usesTextures = true;
        if (params && eng::ReadBytes(m, "TextureParameterValues", &list, sizeof list) && list.data)
            for (int32_t i = 0; i < list.num && i < 64 && found.empty(); ++i) {
                const uint8_t* item = list.data + static_cast<size_t>(i) * static_cast<size_t>(tp.stride);
                uint32_t nameIndex = 0;
                int32_t nameNumber = 0;
                std::memcpy(&nameIndex, item + tp.first, 4);
                std::memcpy(&nameNumber, item + tp.first + 4, 4);
                Obj texture = nullptr;
                std::memcpy(&texture, item + tp.second, sizeof texture);
                if (!texture || !eng::IsA(texture, textureClass)) continue;
                const std::string param = eng::Name(nameIndex, nameNumber), tex = eng::ObjName(texture);
                if (!isNormal(param) && !isNormal(tex))
                    found = pathOf(texture);
                else if (bumps.empty())
                    bumps = pathOf(texture);
            }
        // MaterialTextureInfo (from reflection): the texture's name, TextureName
        const ElementLayout ts = ElementsOf(eng::ClassOf(m), "TextureStreamingData", {"TextureName"}, {"TextureName"});
        Array streamed{};
        if (found.empty() && ts.stride > 0 && ts.first >= 0 &&
            eng::ReadBytes(m, "TextureStreamingData", &streamed, sizeof streamed) && streamed.data && (usesTextures = true))
            for (int32_t i = 0; i < streamed.num && i < 64 && found.empty(); ++i) {
                const uint8_t* item = streamed.data + static_cast<size_t>(i) * static_cast<size_t>(ts.stride);
                uint32_t nameIndex = 0;
                int32_t nameNumber = 0;
                std::memcpy(&nameIndex, item + ts.first, 4);
                std::memcpy(&nameNumber, item + ts.first + 4, 4);
                std::string name = eng::Name(nameIndex, nameNumber);
                const size_t slash = name.find_last_of("/.");
                if (slash != std::string::npos) name = name.substr(slash + 1);
                if (name.empty() || name == "None") continue;
                Obj texture = eng::FindObjectByName(name);
                if (!texture || !eng::IsA(texture, textureClass)) continue;     // (a short name: anything could have it)
                if (!isNormal(name))
                    found = pathOf(texture);
                else if (bumps.empty())
                    bumps = pathOf(texture);
            }
    }
    // the base material's own default textures (what its instances draw with unless they name another), for a
    // material that draws with textures at all: a tiled one's surface, whose own texture is only its bumps
    if (found.empty() && usesTextures && top && eng::FindProp(eng::ClassOf(top), "ReferencedDefaultTextures"))
        for (Obj texture : eng::ReadObjArray(top, "ReferencedDefaultTextures"))
            if (texture && eng::IsA(texture, textureClass) && !isNormal(eng::ObjName(texture))) {
                found = pathOf(texture);
                break;
            }
    gBumpTextures[material] = bumps;
    if (found.empty() && !bumps.empty()) found = "bump:" + bumps;    // marked: a plugin may prefer a real surface
    known[material] = found;
    return found;
}

// The editor's material library, as its Details panel offers it: each category (PDA_MaterialCategory: its name, and
// for each of its colours a material and the colour the panel shows for it), one line per material:
// "category|material path|r|g|b|preview|surface|bumps" (the panel's colour, linear 0 to 1; preview: its preview
// picture, surface: a texture the material draws with, see SurfaceTexture, bumps: its normal map; any may be empty),
// categories and colours in the library's order.
std::vector<std::string> PaletteMaterials() {
    std::vector<std::string> lines;
    Obj lib = MaterialLibrary();
    if (!lib) return lines;
    Obj textLib = eng::FindCdo("KismetTextLibrary"), systemLib = eng::FindCdo("KismetSystemLibrary");
    for (Obj category : eng::ReadObjArray(lib, "BallestMaterialCategories")) {
        if (!category) continue;
        struct TextBytes {
            uint8_t bytes[16];
        } name{};
        std::string title = eng::ObjName(category);
        if (eng::ReadBytes(category, "MaterialName", name.bytes, sizeof name.bytes)) {
            const eng::Params text = eng::Call(textLib, "Conv_TextToString", name);
            if (const uint8_t* r = text.Return()) {
                const std::string read = eng::ReadFString(r);
                if (!read.empty()) title = read;
            }
        }
        std::map<int, Obj> materials;
        std::map<int, std::array<float, 4>> colours;
        eng::ForEachMapEntry(category, "ColorMaterialMap", 1, 8, [&](const uint8_t* key, const uint8_t* value) {
            Obj m = nullptr;
            std::memcpy(&m, value, sizeof m);
            materials[*key] = m;
        });
        eng::ForEachMapEntry(category, "ColorColorMap", 1, 4, [&](const uint8_t* key, const uint8_t* value) {
            std::array<float, 4> c{};
            std::memcpy(c.data(), value, sizeof(float) * 4);
            colours[*key] = c;
        });
        // each colour's preview picture (a soft reference: its path, loaded when shown)
        std::map<int, std::string> previews;
        Obj toString = eng::FunctionOn(systemLib, "Conv_SoftObjectReferenceToString");
        int32_t softSize = 0;
        if (toString) {
            eng::Params probe(toString);
            softSize = probe.SizeOf("SoftObjectReference");
        }
        int entries = 0, converted = 0, read = 0;
        eng::ForEachMapEntry(category, "ColorPreviewTextureMap", 1, 8, [&](const uint8_t* key, const uint8_t* value) {
            ++entries;
            std::string path;
            if (toString && softSize > 0) {
                eng::Params conv(toString);
                if (conv.SetArg(0, value, static_cast<size_t>(softSize)) && eng::Invoke(systemLib, conv))
                    if (const uint8_t* r = conv.Return()) path = eng::ReadFString(r);
                if (!path.empty()) ++converted;
            }
            // else straight from the soft reference: a weak pointer (8 bytes), then the asset's path as two names,
            // its package and the asset ("/Game/X/T_Y" "T_Y" -> "/Game/X/T_Y.T_Y")
            if (path.empty()) {
                uint32_t pkgIndex = 0, assetIndex = 0;
                int32_t pkgNumber = 0, assetNumber = 0;
                std::memcpy(&pkgIndex, value + 8, 4);
                std::memcpy(&pkgNumber, value + 12, 4);
                std::memcpy(&assetIndex, value + 16, 4);
                std::memcpy(&assetNumber, value + 20, 4);
                const std::string package = eng::Name(pkgIndex, pkgNumber), asset = eng::Name(assetIndex, assetNumber);
                if (package.rfind("/", 0) == 0 && !asset.empty() && asset != "None") {
                    path = package + "." + asset;
                    ++read;
                }
            }
            if (!path.empty()) previews[*key] = path;
        });
        static int told = 0;
        if (told++ < 2)
            hostlog::Info("editor: material library category '" + title + "': " + std::to_string(entries) + " preview(s), " +
                          std::to_string(converted) + " converted, " + std::to_string(read) + " read from the reference" +
                          (previews.empty() ? "" : " (" + previews.begin()->second + ")") + "; soft reference " +
                          std::to_string(softSize) + " bytes");
        for (const auto& [colour, material] : materials) {
            if (!material) continue;
            const std::string materialPath = eng::PathOf(material);     // as SetMaterial takes it (LibraryMaterial)
            if (materialPath.empty()) continue;
            const std::array<float, 4> c = colours.count(colour) ? colours[colour] : std::array<float, 4>{0.5f, 0.5f, 0.5f, 1};
            char rgb[64];
            std::snprintf(rgb, sizeof rgb, "|%.3f|%.3f|%.3f", c[0], c[1], c[2]);
            const std::string preview = previews.count(colour) ? previews[colour] : "";
            const std::string surface = SurfaceTexture(material);
            lines.push_back(title + "|" + materialPath + rgb + "|" + preview + "|" + surface + "|" + gBumpTextures[material]);
        }
    }
    return lines;
}

// A texture as a grey picture: drawn into a small render target with a canvas, its pixels read back, each made grey
// (its brightness; or, for a normal map, how far the surface tilts there, grooves dark), and saved as a BMP in the
// host's data folder (cache\grey_<texture>.bmp). Its path, or "" if it couldn't be made. A UI picture can only be
// multiplied by a colour, so a texture with colour of its own (a normal map's red and green) can't be tinted true:
// this grey version can, keeping its pattern. Each new one waits for the GPU (ReadRenderTarget), so a session makes
// kMaxGreyTextures at most (failures aren't counted); asking again for one already made costs nothing.
constexpr int kMaxGreyTextures = 128;
std::string GreyTexture(const std::string& texturePath, bool bumps) {
    static std::map<std::string, std::string> made;
    if (texturePath.empty() || texturePath.size() > 300) return "";
    const std::string key = texturePath + (bumps ? "#bumps" : "");
    if (auto it = made.find(key); it != made.end()) return it->second;
    if (static_cast<int>(made.size()) >= kMaxGreyTextures) {
        static int told = 0;
        if (told++ < 1) hostlog::Warn("editor: GreyTexture: " + std::to_string(kMaxGreyTextures) + " made this session; no more");
        return "";
    }
    // Only pictures made are kept (and counted): a path that failed (not loaded yet, not a texture, no world) is tried
    // again when asked again.
    Obj texture = cosmetics::LoadAsset(eng::Widen(texturePath));
    Obj world = game::PlayerController();
    Obj lib = eng::FindCdo("KismetRenderingLibrary");
    if (!texture || !eng::IsA(texture, eng::FindClass("Texture")) || !world || !lib) return "";
    constexpr int kSize = 64;
    struct LinearColor {
        float r, g, b, a;
    };
    eng::Params create(eng::FunctionOn(lib, "CreateRenderTarget2D"));
    const LinearColor black{0, 0, 0, 1};
    create.Set("WorldContextObject", world);
    create.Set("Width", int32_t{kSize});
    create.Set("Height", int32_t{kSize});
    create.Set("Format", uint8_t{2});                               // RTF_RGBA8: linear, as a normal map is
    create.Set("ClearColor", black);
    create.Set("bAutoGenerateMipMaps", uint8_t{0});
    create.Set("bSupportUAVs", uint8_t{0});
    if (!eng::Invoke(lib, create)) return "";
    Obj target = create.ReturnObj();
    if (!target) return "";
    struct Release {                                                // the render target let go however this ends
        Obj lib, target;
        ~Release() { eng::Call(lib, "ReleaseRenderTarget2D", target); }
    } release{lib, target};
    eng::Params begin(eng::FunctionOn(lib, "BeginDrawCanvasToRenderTarget"));
    begin.Set("WorldContextObject", world);
    begin.Set("TextureRenderTarget", target);
    if (!eng::Invoke(lib, begin)) return "";
    Obj canvas = begin.GetObj("Canvas");
    size_t contextSize = 0;
    const uint8_t* contextBytes = begin.Get("Context", &contextSize);
    const std::vector<uint8_t> context(contextBytes, contextBytes ? contextBytes + contextSize : contextBytes);
    if (canvas) {
        eng::Params draw(eng::FunctionOn(canvas, "K2_DrawTexture"));
        const w::Vec2 zero{0, 0}, size{kSize, kSize}, one{1, 1};
        const LinearColor white{1, 1, 1, 1};
        draw.Set("RenderTexture", texture);
        draw.Set("ScreenPosition", zero);
        draw.Set("ScreenSize", size);
        draw.Set("CoordinatePosition", zero);
        draw.Set("CoordinateSize", one);
        draw.Set("RenderColor", white);
        draw.Set("BlendMode", uint8_t{0});                          // opaque
        draw.Set("Rotation", 0.0f);
        draw.Set("PivotPoint", zero);
        eng::Invoke(canvas, draw);
    }
    eng::Params end(eng::FunctionOn(lib, "EndDrawCanvasToRenderTarget"));
    end.Set("WorldContextObject", world);
    if (!context.empty()) end.Set("Context", context.data(), context.size());
    eng::Invoke(lib, end);
    eng::Params read(eng::FunctionOn(lib, "ReadRenderTarget"));      // (it waits for the drawing to be done)
    read.Set("WorldContextObject", world);
    read.Set("TextureRenderTarget", target);
    read.Set("bNormalize", uint8_t{0});
    if (!eng::Invoke(lib, read) || !read.ReturnBool()) return "";
    struct Array {
        uint8_t* data;
        int32_t num, max;
    } samples{};
    size_t arraySize = 0;
    const uint8_t* arrayBytes = read.Get("OutSamples", &arraySize);
    if (!arrayBytes || arraySize != sizeof samples) return "";
    std::memcpy(&samples, arrayBytes, sizeof samples);
    if (!samples.data || samples.num < kSize * kSize) return "";
    // grey, row by row (FColor: blue, green, red, alpha)
    std::vector<uint8_t> grey(static_cast<size_t>(kSize) * kSize);
    for (int i = 0; i < kSize * kSize; ++i) {
        const uint8_t* c = samples.data + static_cast<size_t>(i) * 4;
        const float r = c[2] / 255.0f, g = c[1] / 255.0f, b = c[0] / 255.0f;
        float v;
        if (bumps) {
            const float nx = r * 2 - 1, ny = g * 2 - 1;             // the surface's tilt, x and y
            const float tilt = std::min(1.0f, std::sqrt(nx * nx + ny * ny) * 1.6f);
            v = 0.35f + 0.65f * (1 - tilt);                         // flat light, grooves dark
        } else {
            v = 0.3f * r + 0.59f * g + 0.11f * b;
        }
        grey[static_cast<size_t>(i)] = static_cast<uint8_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f));
    }
    // a 24-bit BMP (rows bottom up, each padded to 4 bytes): the game reads it as a picture file
    // named by the texture and a hash of its whole path (two textures may share a short name)
    std::string name = eng::ObjName(texture).substr(0, 64);
    for (char& ch : name)
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '-') ch = '_';
    uint32_t hash = 2166136261u;                                    // FNV-1a
    for (char ch : eng::PathOf(texture)) hash = (hash ^ static_cast<uint8_t>(ch)) * 16777619u;
    char hashText[16];
    std::snprintf(hashText, sizeof hashText, "_%08x", hash);
    name += hashText;
    const std::wstring folder = hostlog::DataDir() + L"\\cache";
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring file = folder + L"\\grey_" + eng::Widen(name) + (bumps ? L"_bumps" : L"") + L".bmp";
    const uint32_t rowBytes = kSize * 3, imageBytes = rowBytes * kSize, fileBytes = 54 + imageBytes;
    std::vector<uint8_t> bmp(fileBytes, 0);
    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(bmp.data() + at, &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { std::memcpy(bmp.data() + at, &v, 2); };
    bmp[0] = 'B';
    bmp[1] = 'M';
    put32(2, fileBytes);
    put32(10, 54);
    put32(14, 40);
    put32(18, kSize);
    put32(22, kSize);
    put16(26, 1);
    put16(28, 24);
    put32(34, imageBytes);
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            const uint8_t v = grey[static_cast<size_t>(kSize - 1 - y) * kSize + x];
            uint8_t* px = bmp.data() + 54 + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 3;
            px[0] = px[1] = px[2] = v;
        }
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    DWORD written = 0;
    const bool ok = WriteFile(h, bmp.data(), fileBytes, &written, nullptr) && written == fileBytes;
    CloseHandle(h);
    if (!ok) return "";
    made[key] = eng::Narrow(file.c_str(), static_cast<int>(file.size()));
    return made[key];
}

// Groups, the editor's own (saved with the map: a name and its pieces). The game keeps them in native code with no
// reflected way to list them, so they are reached through the selection, as the editor's group buttons do.
// The selection's group name: "" when the selection is no named group.
std::string SelectionGroupName() {
    Obj handler = Handler();
    if (!Editing() || Selection().empty()) return "";
    const eng::Params r = eng::Call(handler, "GetSelectionGroupName");
    const uint8_t* text = r.Return();
    return text ? eng::ReadFString(text) : "";
}
// Names the selected group (RenameSelectionGroup; the editor refuses when the selection isn't one group). The editor
// takes 1 to 64 letters A-Z and digits 0-9 (measured: anything else is refused with "Use 1 to 64 letters A-Z or digits
// 0-9 for the group name."), so other names are refused here too.
constexpr size_t kMaxGroupName = 64;
bool ValidGroupName(const std::string& name) {
    if (name.empty() || name.size() > kMaxGroupName) return false;
    for (char c : name)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
    return true;
}
bool NameSelectionGroup(const std::string& name) {
    if (gStepDepth == 0) FlushHeldStep();   // (a painted step still held: closed before this writes the history)
    if (RefusedForJoiner("naming a group from a plugin")) return false;
    Obj handler = Handler();
    if (!Editing() || !ValidGroupName(name)) return false;
    const bool can = eng::Call(handler, "CanRenameSelectionGroup").ReturnBool();
    const std::wstring wide = eng::Widen(name);
    const eng::FString text{wide.c_str(), static_cast<int32_t>(wide.size()) + 1, static_cast<int32_t>(wide.size()) + 1};
    eng::Params rename(eng::FunctionOn(handler, "RenameSelectionGroup"));
    const bool ran = rename.Set("Name", &text, sizeof text) && eng::Invoke(handler, rename);
    const bool named = ran && rename.ReturnBool();
    static int told = 0;
    if (!named && told++ < 5) {
        // the editor's own reason (its Error text)
        std::string why;
        size_t errorSize = 0;
        const uint8_t* error = ran ? rename.Get("Error", &errorSize) : nullptr;
        eng::Params conv(eng::FunctionOn(eng::FindCdo("KismetTextLibrary"), "Conv_TextToString"));
        if (error && conv.SetArg(0, error, errorSize) && eng::Invoke(eng::FindCdo("KismetTextLibrary"), conv))
            if (const uint8_t* r = conv.Return()) why = eng::ReadFString(r);
        hostlog::Warn("editor: naming the group '" + name + "' failed: CanRenameSelectionGroup " + (can ? "yes" : "no") +
                      ", RenameSelectionGroup " + (ran ? "ran, refused: '" + why + "'" : "didn't run") +
                      "; the selection's group is '" + SelectionGroupName() + "' (" + std::to_string(Selection().size()) + " selected)");
    }
    return named;
}
// Groups the selected pieces (the editor's Group button) and names the new group.
bool GroupSelection(const std::string& name) {
    if (gStepDepth == 0) FlushHeldStep();   // (a painted step still held: closed before this writes the history)
    if (RefusedForJoiner("grouping from a plugin")) return false;
    if (gNetworked) return false;           // groups are off for everyone while editing together (Together's hook)
    Obj handler = Handler();
    if (!Editing() || Selection().empty() || (!name.empty() && !ValidGroupName(name))) return false;
    HoldRefreshes(true);
    const size_t before = Selection().size();
    const bool grouped = eng::Call(handler, "GroupSelection").Invoked();
    HoldRefreshes(false);
    static int told = 0;
    if (told++ < 3)
        hostlog::Info("editor: GroupSelection " + std::string(grouped ? "ran" : "didn't run") + " on " + std::to_string(before) +
                      " piece(s); now " + std::to_string(Selection().size()) + " selected, group name '" + SelectionGroupName() +
                      "', can rename " + (eng::Call(handler, "CanRenameSelectionGroup").ReturnBool() ? "yes" : "no"));
    return grouped && (name.empty() || NameSelectionGroup(name));
}

// Pieces placed the way the palette places one (the handler's SpawnActor, not pre-placed: recorded in the editor's
// history), each at its whole transform, with a material of the editor's library when one is given, and as one named
// group when `group` isn't empty. All of it one undo step (the plugin's own step when one is open). Unlike SpawnPieces
// this doesn't paste. kMaxPlacedPerCall pieces a call at most; a piece whose class isn't a piece, whose material isn't
// the library's or whose transform isn't finite isn't placed (-1 in its place).
constexpr size_t kMaxPlacedPerCall = 500;
std::vector<int> PlacePieces(const std::vector<Spawn>& pieces, const std::vector<std::string>& materials, const std::string& group) {
    std::vector<int> made;
    std::vector<Obj> actors;
    std::vector<Obj> paints;
    if (RefusedForJoiner("placing pieces from a plugin")) return made;
    Obj handler = Handler();
    if (!Editing() || pieces.empty() || (!group.empty() && !ValidGroupName(group))) return made;
    if (pieces.size() > kMaxPlacedPerCall) {
        hostlog::Warn("editor: PlacePieces: " + std::to_string(pieces.size()) + " pieces in one call; " +
                      std::to_string(kMaxPlacedPerCall) + " at most");
        return made;
    }
    auto finite = [](const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    auto finiteRot = [](const Rot& r) { return std::isfinite(r.pitch) && std::isfinite(r.yaw) && std::isfinite(r.roll); };
    const std::vector<int> selected = Selection();          // the player's selection, put back after grouping
    const bool ownStep = BeginUndoStep("Place pieces");    // one step (folds into the plugin's own when one is open)
    HoldRefreshes(true);
    gPlacingForPlugin = true;
    for (size_t k = 0; k < pieces.size(); ++k) {
        const Spawn& piece = pieces[k];
        Obj cls = PieceClass(piece.classPath);
        const std::string& paint = k < materials.size() ? materials[k] : std::string();
        Obj material = paint.empty() ? nullptr : LibraryMaterial(paint);
        const bool shaped = finite(piece.location) && finiteRot(piece.rotation) && finite(piece.scale) &&
                            std::abs(piece.location.x) < 1e7 && std::abs(piece.location.y) < 1e7 && std::abs(piece.location.z) < 1e7 &&
                            std::abs(piece.scale.x) < 1e4 && std::abs(piece.scale.y) < 1e4 && std::abs(piece.scale.z) < 1e4;
        if (!cls || (!paint.empty() && !material) || !shaped) {
            static int told = 0;
            if (told++ < 5)
                hostlog::Warn("editor: PlacePieces: " + std::string(!cls ? "not a piece class: " + piece.classPath.substr(0, 200)
                                                                    : !shaped ? "a transform that isn't finite"
                                                                              : "not a material of the editor's library: " + paint.substr(0, 200)));
            made.push_back(-1);
            continue;
        }
        const TransformBytes t = MakeTransform(piece.location, piece.rotation, piece.scale);
        eng::Params spawn(eng::FunctionOn(handler, "SpawnActor"));
        Obj actor = nullptr;
        if (spawn.SetArg(0, cls) && spawn.SetArg(1, t.bytes, sizeof t.bytes) && spawn.SetArg(2, uint8_t{0}) &&
            eng::Invoke(handler, spawn))
            actor = spawn.ReturnObj();
        if (!actor) {
            made.push_back(-1);
            continue;
        }
        // the spawn's own transform, when it isn't the one asked for (a paste leaves scale 1, measured): set the
        // recorded way, inside the step, so redo puts the piece where it was placed
        const Vec3 at = eng::Call(actor, "K2_GetActorLocation").ReturnAs<Vec3>();
        const Vec3 scale = eng::Call(actor, "GetActorScale3D").ReturnAs<Vec3>();
        const Rot turn = eng::Call(actor, "K2_GetActorRotation").ReturnAs<Rot>();
        const Quat want = ToQuat(piece.rotation), got = ToQuat(turn);
        const double dot = std::abs(want.x * got.x + want.y * got.y + want.z * got.z + want.w * got.w);
        if (!Near(at, piece.location, 0.01) || !Near(scale, piece.scale, 0.0001) || dot < 0.9999999)
            MoveRecorded(actor, piece.location, piece.rotation, &piece.scale);
        const int id = IdOf(actor);
        gKnown.insert(id);                                          // not a placement from the palette
        gFresh.erase(id);
        gJustPlaced.push_back({eng::MakeWeak(actor), GetTickCount64()});
        made.push_back(id);
        actors.push_back(actor);
        paints.push_back(material);
    }
    gPlacingForPlugin = false;
    gPiecesStale = true;
    ++gListVersion;
    HoldRefreshes(false);
    if (!gNetworked)                                                // (SetMaterial isn't offered while editing together)
        for (size_t k = 0; k < actors.size(); ++k)
            if (paints[k] && eng::IsLive(actors[k])) SetMaterialOn(actors[k], paints[k], 0);
    // one of the editor's groups, when named: the new pieces grabbed by their actors, grouped and named, then the
    // player's own selection back
    if (!group.empty() && !actors.empty()) {
        HoldRefreshes(true);
        eng::Call(handler, "Deselect");
        bool append = false;
        for (Obj a : actors)
            if (eng::IsLive(a)) {
                eng::Call(handler, "GrabWithNotifications", a, static_cast<uint8_t>(append), uint8_t{0});
                append = true;
            }
        HoldRefreshes(false);
        GroupSelection(group);
        if (selected.empty())
            eng::Call(handler, "Deselect");
        else
            Select(selected);
    }
    if (ownStep) EndUndoStep();
    return made;
}

bool gJoiner = false;
void SetJoiner(bool on) { gJoiner = on; }
bool RefusedForJoiner(const char* what) {
    if (!gJoiner) return false;
    static ULONGLONG said = 0;
    if (GetTickCount64() - said > 3000) {
        said = GetTickCount64();
        hostlog::Info(std::string("editor: ") + what + " is the host's while editing together");
        if (gJoinerRefused) gJoinerRefused(std::string(what) + " works for the host only while editing together");
    }
    return true;
}

// The handler's CopiedActors (what the editor's Ctrl+C copied and its Paste pastes), checked against the measured
// layout: FSKGMLECopiedActors, its list at 0 and CopiedTransform at 0x10 (read from reflection). The game's 0.4.3
// update made the property 0xa0 bytes (0x80 before; the named fields are where they were, measured). Null (and
// logged) when it isn't as measured.
uint8_t* CopiedSlot(Obj handler, int* size) {
    static eng::Prop copiedProp;
    if (handler && !copiedProp) copiedProp = eng::FindProp(eng::ClassOf(handler), "CopiedActors");
    static int listAt = -2, transformAt = -2;
    if (listAt == -2 && copiedProp) {
        Obj copied = eng::StructOf(copiedProp);
        listAt = copied ? eng::NestedOffset(copied, {"CopiedActors"}) : -1;
        transformAt = copied ? eng::NestedOffset(copied, {"CopiedTransform"}) : -1;
    }
    if (!handler || !copiedProp || copiedProp.size < 0x80 || copiedProp.size > 0x400 || listAt != 0 || transformAt != 0x10) {
        hostlog::Warn("editor: the handler's CopiedActors is not as measured");
        return nullptr;
    }
    *size = copiedProp.size;
    return reinterpret_cast<uint8_t*>(handler) + copiedProp.offset;
}

std::vector<int> SpawnPieces(const std::vector<Spawn>& pieces, bool drop, const std::vector<int>& remove) {
    if (gNetworked) drop = false;       // the drop moves pieces directly: on this machine only, while editing together
    // a joiner's paste goes to the host and comes back later: the pieces it makes can't be given their transforms here
    if (RefusedForJoiner("placing pieces from a plugin")) return {};
    std::vector<int> made;
    Obj handler = Handler();
    if (!handler || (pieces.empty() && remove.empty())) return made;
    // FSKGMLECopiedActor (measured layout in the types dump): class at 0, relative transform at 0x10, world scale at
    // 0x70, the copied actor at 0x88; 0x90 bytes each.
    struct CopiedActor {
        Obj actorClass;
        uint8_t pad0[8];
        TransformBytes relative;
        Vec3 worldScale;
        Obj actor;
    };
    static_assert(sizeof(CopiedActor) == 0x90, "FSKGMLECopiedActor is 0x90 bytes");
    std::vector<CopiedActor> list(pieces.size());
    for (size_t k = 0; k < pieces.size(); ++k) {
        Obj cls = PieceClass(pieces[k].classPath);
        if (!cls) {
            hostlog::Warn("editor: no piece class " + pieces[k].classPath);
            return made;
        }
        std::memset(&list[k], 0, sizeof list[k]);
        list[k].actorClass = cls;
        // the paste applies the inverse of each relative transform (measured: pieces came out mirrored through
        // the copied origin, turned the other way), so it is given the inverse of where the piece goes
        const TransformBytes world = MakeTransform(pieces[k].location, pieces[k].rotation, pieces[k].scale);
        const eng::Params inverted = eng::Call(Math(), "InvertTransform", world);
        if (const uint8_t* r = inverted.Return()) std::memcpy(list[k].relative.bytes, r, sizeof list[k].relative.bytes);
        list[k].worldScale = pieces[k].scale;
    }
    struct {
        CopiedActor* data;                                          // FSKGMLECopiedActors: the TArray, then
        int32_t num, max;                                           // CopiedTransform at 0x10; 0x80 bytes
        TransformBytes copiedFrom;                                  // in all (measured: the handler's property)
        uint8_t tail[16];
    } copiedActors{};
    static_assert(sizeof copiedActors == 0x80, "FSKGMLECopiedActors is 0x80 bytes");
    copiedActors.data = list.data();
    copiedActors.num = copiedActors.max = static_cast<int32_t>(list.size());
    copiedActors.copiedFrom = MakeTransform({0, 0, 0}, {0, 0, 0}, {1, 1, 1});
    std::set<int32_t> before;
    for (Obj a : AllActors()) before.insert(IdOf(a));
    // Every object of the pasted classes before the paste: the new pieces are the ones that come after it (the handler's
    // AllActors lists them only once the history step ends since the game's 2026-10-31 update, measured).
    std::set<Obj> classes;
    for (const auto& c : list) classes.insert(c.actorClass);
    auto ofClasses = [&]() {
        std::set<int32_t> ids;
        eng::ForEachObject([&](Obj o) {
            if (classes.count(eng::ClassOf(o)) && !eng::IsDefaultObject(o)) ids.insert(eng::MakeWeak(o).index);   // (object indices)
            return true;
        });
        return ids;
    };
    const std::set<int32_t> classBefore = ofClasses();
    // The editor's own Paste (which records the step in its undo history, then spawns through
    // Server_SpawnActorPaste) pastes the handler's CopiedActors: this list goes there for the one call, and what was
    // there (the player's own copy, in the engine's memory) is put back straight after, so the editor never keeps it.
    // The rest of the property past the named fields, the game's own, is left empty for the paste.
    int copiedSize = 0;
    uint8_t* slot = CopiedSlot(handler, &copiedSize);
    if (!slot || copiedSize < static_cast<int>(sizeof copiedActors)) return made;
    std::vector<uint8_t> saved(slot, slot + copiedSize);
    std::vector<uint8_t> ours(static_cast<size_t>(copiedSize), 0);
    std::memcpy(ours.data(), &copiedActors, sizeof copiedActors);
    std::memcpy(slot, ours.data(), ours.size());
    const eng::FString none{L"", 1, 1};
    // one step of the editor's undo history, as its own paste makes (a bare Paste records nothing undoable: measured)
    const eng::Params description = eng::MakeText("Draw track");
    size_t textSize = 0;
    const uint8_t* text = description.Return(&textSize);
    const double started = game::Seconds();
    const int objectsBefore = eng::NumObjects();
    BeginSpawnBatch();
    if (gStepDepth == 0) FlushHeldStep();
    eng::Params begin(eng::FunctionOn(handler, "BeginHistory"));
    // (inside a plugin undo step: part of that step, no step of its own)
    const bool opened = gStepDepth == 0 && text && begin.Set("Description", text, textSize) && eng::Invoke(handler, begin);
    // pieces replaced: deleted the way the editor's Delete key does (Server_Delete), inside the same step
    if (!remove.empty()) {
        std::vector<Obj> gone;
        for (int id : remove)
            if (Obj a = Resolve(id)) gone.push_back(a);
        struct {
            Obj* data;
            int32_t num, max;
        } actors{gone.data(), static_cast<int32_t>(gone.size()), static_cast<int32_t>(gone.size())};
        eng::Params del(eng::FunctionOn(handler, "Server_Delete"));
        if (!gone.empty() && (!del.Set("Actors", &actors, sizeof actors) || !del.Set("bDeleteOnlyOwned", uint8_t{0}) ||
                              !eng::Invoke(handler, del)))
            hostlog::Warn("editor: the pieces to replace could not be deleted");
    }
    const bool pasted = pieces.empty() || eng::Call(handler, "Paste", uint8_t{1}, uint8_t{0}, none).Invoked();
    gPiecesStale = true;
    ++gListVersion;
    std::memcpy(slot, saved.data(), saved.size());
    // The paste leaves the new pieces selected, and the editor then builds its Details panel for all of them (every
    // material editor of every piece: a player's game made ~125,000 widgets for a 9-piece line, the lag after
    // placing). They are let go here, still held, so the Details panel is built once, for nothing selected.
    if (pasted) eng::Call(handler, "ReleaseAndDeselectAll");
    // the held refreshes run now: the editor pawn's own (one of them) is what lists the pasted pieces in the handler's
    // AllActors (measured: holding it past here, the pieces weren't listed until the end and kept scale 1)
    EndSpawnBatch();
    if (!pasted) {
        if (opened) eng::Call(handler, "EndHistory");
    gPiecesStale = true;
    ++gListVersion;
        hostlog::Warn("editor: the paste call failed");
        return made;
    }
    // The paste leaves every piece at scale 1 (measured: the copied scale isn't used), so each new piece is given its
    // whole transform the way the editor's own gizmo does (Server_SetActorTransforms), in the same step of the history.
    AllActors();                                                    // the pasted pieces made actors if they came dormant
    std::vector<Obj> fresh;
    for (int32_t id : ofClasses())
        if (!classBefore.count(id))
            if (Obj a = eng::ObjectAt(id); a && eng::IsLive(a)) fresh.push_back(a);
    struct ItemTransform {                                          // FSKGMLEItemTransform: the actor, then its
        Obj actor;                                                  // transform at 0x10; 0x70 bytes
        uint8_t pad[8];
        TransformBytes transform;
    };
    static_assert(sizeof(ItemTransform) == 0x70, "FSKGMLEItemTransform is 0x70 bytes");
    std::vector<ItemTransform> items;
    std::vector<size_t> itemPiece;                                  // for each item, the piece of `pieces` it is
    std::vector<bool> used(pieces.size(), false);
    for (Obj a : fresh) {
        // the piece it is: the same class, nearest where it was meant to go
        const Vec3 at = eng::Call(a, "K2_GetActorLocation").ReturnAs<Vec3>();
        size_t best = pieces.size();
        double bestD = 1e30;
        for (size_t k = 0; k < pieces.size(); ++k) {
            if (used[k] || eng::ClassOf(a) != list[k].actorClass) continue;
            const double dx = at.x - pieces[k].location.x, dy = at.y - pieces[k].location.y, dz = at.z - pieces[k].location.z;
            if (dx * dx + dy * dy + dz * dz < bestD) {
                bestD = dx * dx + dy * dy + dz * dz;
                best = k;
            }
        }
        if (best == pieces.size()) continue;
        used[best] = true;
        ItemTransform item{};
        item.actor = a;
        item.transform = MakeTransform(pieces[best].location, pieces[best].rotation, pieces[best].scale);
        items.push_back(item);
        itemPiece.push_back(best);
    }
    if (items.size() < pieces.size()) {
        std::string seen;
        for (Obj a : fresh) seen += " " + eng::ObjName(eng::ClassOf(a));
        hostlog::Warn("editor: SpawnPieces matched " + std::to_string(items.size()) + " of " + std::to_string(pieces.size()) +
                      " pieces; new actors listed:" + (seen.empty() ? std::string(" none") : seen) + "; asked for " +
                      (pieces.empty() ? std::string("-") : eng::ObjName(list[0].actorClass)));
    }
    if (!items.empty()) {
        struct {
            ItemTransform* data;
            int32_t num, max;
        } transforms{items.data(), static_cast<int32_t>(items.size()), static_cast<int32_t>(items.size())};
        eng::Params set(eng::FunctionOn(handler, "Server_SetActorTransforms"));
        if (!set.Set("ActorTransforms", &transforms, sizeof transforms) || !eng::Invoke(handler, set))
            hostlog::Warn("editor: the pieces' scale could not be set");
    }
    if (opened) eng::Call(handler, "EndHistory");
    gPiecesStale = true;
    ++gListVersion;
    const double now = game::Seconds();
    char took[160];
    std::snprintf(took, sizeof took, "editor: SpawnPieces placed %zu pieces in %.0f ms (objects %d -> %d)", items.size(),
                  (now - started) * 1000.0, objectsBefore, eng::NumObjects());
    hostlog::Info(took);
    for (Obj a : AllActors()) {
        if (before.count(IdOf(a))) continue;
        const int id = IdOf(a);
        made.push_back(id);
        gKnown.insert(id);                                          // not placements from the palette
        gFresh.erase(id);
    }
    // inside a plugin's undo step the handler lists them only once the step ends: the pieces matched above, which
    // Resolve takes until then
    if (gStepDepth > 0)
        for (const ItemTransform& item : items) {
            const int id = IdOf(item.actor);
            if (std::find(made.begin(), made.end(), id) != made.end()) continue;
            made.push_back(id);
            gKnown.insert(id);
            gFresh.erase(id);
            gJustPlaced.push_back({eng::MakeWeak(item.actor), GetTickCount64()});
        }
    // The ids in the order the pieces were asked for (the handler lists new actors in its own order): each matched
    // piece by the place it was given, any not matched after them.
    {
        std::map<int, size_t> order;
        for (size_t k = 0; k < items.size(); ++k) order[IdOf(items[k].actor)] = itemPiece[k];
        std::stable_sort(made.begin(), made.end(), [&](int x, int y) {
            const auto ox = order.find(x), oy = order.find(y);
            return (ox == order.end() ? pieces.size() : ox->second) < (oy == order.end() ? pieces.size() : oy->second);
        });
    }
    // in the order asked for: each new actor appears and starts to fall a little after the one before, in a wave along
    // the line
    if (drop) {
        const double stagger = made.size() > 1 ? std::min(kDropStagger, kDropWave / static_cast<double>(made.size() - 1)) : 0;
        for (size_t k = 0; k < made.size(); ++k)
            if (Obj a = Resolve(made[k])) {
                const Vec3 to = eng::Call(a, "K2_GetActorLocation").ReturnAs<Vec3>();
                const bool later = k > 0;
                gDrops.push_back({eng::MakeWeak(a), to, now + stagger * static_cast<double>(k), later});
                eng::Call(a, "K2_SetActorLocation", Vec3{to.x, to.y, to.z + kDropHeight}, uint8_t{0});
                if (later) eng::Call(a, "SetActorHiddenInGame", uint8_t{1});
            }
    }
    return made;
}

bool ScreenPosition(int id, double* x, double* y) {
    Obj a = Resolve(id);
    Obj controller = game::PlayerController();
    if (!a || !controller) return false;
    eng::Params bounds(eng::FunctionOn(a, "GetActorBounds"));
    bounds.Set("bOnlyCollidingComponents", uint8_t{0});
    bounds.Set("bIncludeFromChildActors", uint8_t{0});
    eng::Invoke(a, bounds);
    const uint8_t* origin = bounds.Get("Origin");
    if (!origin) return false;
    Vec3 centre{};
    std::memcpy(&centre, origin, sizeof centre);
    Obj layout = eng::FindCdo("WidgetLayoutLibrary");
    eng::Params p(eng::FunctionOn(layout, "ProjectWorldLocationToWidgetPosition"));
    p.Set("PlayerController", controller);
    p.Set("WorldLocation", centre);
    p.Set("bPlayerViewportRelative", uint8_t{0});
    if (!eng::Invoke(layout, p) || !p.ReturnBool()) return false;
    struct Vec2d {
        double x, y;
    } screen{};
    const uint8_t* s = p.Get("ScreenPosition");
    if (!s) return false;
    std::memcpy(&screen, s, sizeof screen);
    *x = screen.x;
    *y = screen.y;
    return true;
}

bool SetOutline(int id, bool on) {
    Obj a = Resolve(id);
    Obj mesh = a ? eng::ReadObj(a, "Main") : nullptr;
    if (!mesh) mesh = a ? eng::ReadObj(a, "RootComponent") : nullptr;
    if (!mesh || !eng::FindFunction(eng::ClassOf(mesh), "SetRenderCustomDepth")) return false;
    eng::Call(mesh, "SetRenderCustomDepth", static_cast<uint8_t>(on));
    eng::Call(mesh, "SetCustomDepthStencilValue", int32_t{on ? 1 : 0});
    return true;
}

Vec3 ViewForward() {
    Obj controller = game::PlayerController();
    const Rot r = controller ? eng::Call(controller, "GetControlRotation").ReturnAs<Rot>() : Rot{};
    return eng::Call(Math(), "GetForwardVector", r).ReturnAs<Vec3>();
}

void Select(const std::vector<int>& ids) {
    if (!Handler()) return;
    // already exactly those: nothing to do (on a big map the game's Deselect and grab cost ~200 ms; a placed piece was
    // selected by the game and then again by a plugin re-selecting it)
    {
        std::vector<int> now = Selection(), wanted;
        for (int id : ids)
            if (Resolve(id)) wanted.push_back(id);
        std::sort(now.begin(), now.end());
        std::sort(wanted.begin(), wanted.end());
        wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
        if (!wanted.empty() && now == wanted) return;
    }
    // each grab refreshes the UI for the whole selection: held, so it runs once (a 102-piece prefab re-selected one
    // grab at a time built ~1M widget objects; the game crashed at its UObject limit on the next click, 2026-10-30)
    HoldRefreshes(true);
    eng::Call(Handler(), "Deselect");
    bool append = false;
    for (int id : ids)
        if (Obj a = Resolve(id)) {
            eng::Call(Handler(), "GrabWithNotifications", a, static_cast<uint8_t>(append), uint8_t{0});
            append = true;
        }
    HoldRefreshes(false);
}

bool MoveSelection(const Vec3& by) {
    if (gStepDepth == 0) FlushHeldStep();   // (a painted step still held: closed before this writes the history)
    Obj handler = Handler();
    if (!handler || Selection().empty()) return false;
    // the selection and its pivot (the gizmo) moved together in one call, as typing a location in the Details panel
    // does: re-grabbing every piece to move the pivot cost ~350 ms for 102 pieces
    eng::Params get(eng::FunctionOn(handler, "GetSelectionTransform"));
    if (!eng::Invoke(handler, get) || !get.ReturnBool()) return false;
    const uint8_t* t = get.Get("OutTransform");
    const int at = eng::NestedOffset(eng::StructOf(eng::FindProp(get.Fn(), "OutTransform")), {"Translation"});
    if (!t || at < 0) return false;
    TransformBytes moved;
    std::memcpy(moved.bytes, t, sizeof moved.bytes);
    Vec3 pivot;
    std::memcpy(&pivot, moved.bytes + at, sizeof pivot);
    pivot = {pivot.x + by.x, pivot.y + by.y, pivot.z + by.z};
    std::memcpy(moved.bytes + at, &pivot, sizeof pivot);
    // Since the game's 0.4.3 update SetSelectionAtTransform records nothing in the undo history by itself, even
    // inside an open step (measured: no transaction; the next Ctrl+Z took back the step before it). The editor records
    // a change to the selection as a property edit (Begin/CommitPropertyEditForSelection), as for a single piece
    // (MoveRecorded), so the move is made inside one: one step of the history.
    static eng::Params text = eng::MakeText("Move selection");
    size_t textSize = 0;
    const uint8_t* description = text.Return(&textSize);
    eng::Params begin(eng::FunctionOn(handler, "BeginPropertyEditForSelection"));
    const bool began = description && begin.Set("Description", description, textSize) && eng::Invoke(handler, begin);
    HoldRefreshes(true);
    eng::Params set(eng::FunctionOn(handler, "SetSelectionAtTransform"));
    const bool ok = set.Set("Transform", moved.bytes, sizeof moved.bytes) && set.Set("bMoveSelectionToCenter", uint8_t{0}) &&
                    eng::Invoke(handler, set);
    HoldRefreshes(false);
    if (began) eng::Call(handler, "CommitPropertyEditForSelection");
    gPiecesStale = true;
    ++gListVersion;
    return ok;
}

void HoldRefreshes(bool on) {
    if (on)
        BeginSpawnBatch();
    else
        EndSpawnBatch();
}

std::vector<int> DuplicateSelection() {
    if (gStepDepth == 0) FlushHeldStep();   // (a painted step still held: closed before this writes the history)
    if (RefusedForJoiner("duplicating from a plugin")) return {};
    std::vector<int> copies;
    if (!Handler() || Selection().empty()) return copies;
    Obj handler = Handler();
    int copiedSize = 0;
    uint8_t* slot = CopiedSlot(handler, &copiedSize);
    if (!slot) return copies;
    std::set<int32_t> before;
    for (Obj a : AllActors()) before.insert(IdOf(a));
    // The editor copies into the same place as the player's Ctrl+C (the handler's CopiedActors), so the player's copy
    // is set aside first and put back after the paste, as SpawnPieces does: the slot is emptied (an empty list, which
    // the editor's copy fills with a list of its own), and the player's list, never touched by the game meanwhile, is
    // put back over it. The engine has no free a plugin host can call, so the editor's own short list of the copied
    // pieces is left behind in its memory (0x90 bytes a piece).
    std::vector<uint8_t> saved(slot, slot + copiedSize);
    std::memset(slot, 0, static_cast<size_t>(copiedSize));
    eng::Call(handler, "CopySelection");
    const eng::FString none{L"", 1, 1};
    // one step of the editor's undo history, as SpawnPieces makes (a bare Paste records nothing undoable: measured);
    // inside a plugin undo step it is part of that step
    static const eng::Params description = eng::MakeText("Duplicate");
    size_t textSize = 0;
    const uint8_t* text = description.Return(&textSize);
    eng::Params begin(eng::FunctionOn(handler, "BeginHistory"));
    const bool opened = gStepDepth == 0 && text && begin.Set("Description", text, textSize) && eng::Invoke(handler, begin);
    eng::Call(handler, "Paste", uint8_t{1}, uint8_t{1}, none);          // at the copied location, with properties
    if (opened) eng::Call(handler, "EndHistory");
    std::memcpy(slot, saved.data(), saved.size());
    gPiecesStale = true;
    ++gListVersion;
    for (Obj a : AllActors())                                           // the paste leaves the copies selected
        if (!before.count(IdOf(a))) copies.push_back(IdOf(a));
    for (int id : copies) {                                             // not placements
        gKnown.insert(id);
        gFresh.erase(id);
    }
    return copies;
}

void RotatePieces(const std::vector<int>& ids, const Vec3& center, double degreesX, double degreesY, double degreesZ) {
    if (RefusedForJoiner("turning pieces from a plugin")) return;
    const Quat turn = Multiply(AxisAngle(0, 0, 1, degreesZ), Multiply(AxisAngle(0, 1, 0, degreesY), AxisAngle(1, 0, 0, degreesX)));
    for (int id : ids) {
        Vec3 l;
        Rot r;
        if (!Location(id, &l) || !Rotation(id, &r)) continue;
        const Vec3 offset = RotateVector(turn, {l.x - center.x, l.y - center.y, l.z - center.z});
        SetLocation(id, {center.x + offset.x, center.y + offset.y, center.z + offset.z});
        SetRotation(id, ToRot(Multiply(turn, ToQuat(r))));
    }
}

void SetTabCycling(bool on) { gTabCycling = on; }
void SetRotateAroundCenter(bool on) { gRotateMode = on ? kRotateAroundCenter : kRotateDefault; }
void SetRotateMode(int mode) {
    if (mode >= kRotateDefault && mode <= kRotateMirrored) gRotateMode = mode;
}
int RotateMode() { return gRotateMode; }
void ForceRotateContext(bool on) { gForceRotateContext = on; }

eng::Obj DetailsContainer() {
    Obj switcher = eng::ReadObj(eng::Get(gDetails), "WS_Details");
    const auto slots = switcher ? eng::ReadObjArray(switcher, "Slots") : std::vector<Obj>{};
    return slots.size() > 1 ? eng::ReadObj(slots[1], "Content") : nullptr;
}

// --- clicks ----------------------------------------------------------------------------------------------------------
// The editor pawn's blueprint (P_LevelEditorPawn, read from the cooked asset) handles a click on the world in four
// input events, one per modifier, and each press ends in the level editor handler's FindAndGrab, which traces under the
// cursor: plain click FindAndGrab(false) (replaces the selection), Shift and Ctrl FindAndGrab(true) (adds; neither
// removes), Alt HandleAltPrimaryPress (duplicate-drag). These only run for clicks the UI did not take. Each is watched
// by swapping its UFunction's entry (all four are blueprint functions sharing the interpreter's entry): the piece
// under the cursor and whether it was selected are read before the game's own handling runs.
namespace {

using NativeFunction = void (*)(Obj context, uint8_t* frame, void* result);

// The pawn's left-click events, one per modifier. Their names end in the blueprint compiler's numbers, which change
// when the game is rebuilt (2026-10-06: plain 15 -> 19, Shift 13 -> 17, Ctrl 7 -> 11, Alt 10 -> 14), so each is found by
// its name with any number (PressEvent). The Ctrl+Shift one is new in that update (optional).
struct ClickEvent {
    const char* prefix;
    int modifiers;
    bool required;
};
const ClickEvent kClickEvents[] = {
    {"InpActEvt_LeftMouseButton_K2Node_InputKeyEvent_", 0, true},
    {"InpActEvt_Shift_LeftMouseButton_K2Node_InputKeyEvent_", kClickShift, true},
    {"InpActEvt_Ctrl_LeftMouseButton_K2Node_InputKeyEvent_", kClickCtrl, true},
    {"InpActEvt_Alt_LeftMouseButton_K2Node_InputKeyEvent_", kClickAlt, true},
    {"InpActEvt_Ctrl+Shift_LeftMouseButton_K2Node_InputKeyEvent_", kClickCtrl | kClickShift, false},
};
constexpr int kClickEventCount = static_cast<int>(sizeof kClickEvents / sizeof kClickEvents[0]);
Obj gClickFunctions[kClickEventCount] = {};
NativeFunction gClickOriginal = nullptr;
bool gClickHookFailed = false;
bool gWatchingClicks = true;            // off (test switch): every click is left entirely to the game
std::deque<std::pair<uint64_t, Click>> gClicks;    // the last clicks, numbered; each plugin reads them from its own place
uint64_t gClickCount = 0;
std::map<int, uint64_t> gClicksRead;                 // per plugin: the number of the last click it was given
constexpr size_t kMaxClicks = 16;
constexpr int kControlKey = 0x11, kAltKey = 0x12;

// --- SpawnPieces' UI refreshes, held to the end -----------------------------------------------------------------------
// The editor's paste grabs the pasted pieces one at a time and broadcasts the handler's OnChangeDelegate after each.
// Its UI listeners rebuild on every one: W_Outliner re-syncs every row and the editor pawn's OnChange rebuilds the
// Details panel for the whole selection (measured 2026-10-15: a 100-piece paste made ~800k UI objects, freed only by
// the next garbage collection; quick ones in a row crashed the game at its UObject limit, and a 94-piece Draw Track
// line did on 2026-10-24). While SpawnPieces runs, the UI widgets' (and the pawn's) handlers on the handler's change
// delegates are queued instead, once per widget, function and parameters, and each runs once at the end. Placed pieces
// listening to the same delegates get every call. The player's own pastes are left as the game makes them (the handlers
// are swapped for one that passes every call straight on outside SpawnPieces). From the fast-paste work of 2026-10-15
// (pm-fastpaste), there switched on for every paste and selection; here only for SpawnPieces.
int gBatchDepth = 0;
struct DeferredChange {
    eng::Weak widget;
    Obj function = nullptr;
    std::vector<uint8_t> params;        // the call's parameter block (an action, a count or nothing)
};
std::vector<DeferredChange> gDeferred;
int gDeferredCalls = 0;
NativeFunction gWidgetScriptEntry = nullptr;      // the interpreter's entry, which the widgets' handlers had
std::map<Obj, int32_t> gWidgetHandlers;           // UFunctions with WidgetChangeHooked as their entry: parameter bytes
std::set<Obj> gNativeListenersSeen;

void WidgetChangeHooked(Obj context, uint8_t* frame, void* result) {
    if (gBatchDepth <= 0 || !frame) return gWidgetScriptEntry(context, frame, result);
    Obj node = nullptr;
    uint8_t* locals = nullptr;
    std::memcpy(&node, frame + layout::kFFrameFunctionOffset, sizeof node);
    std::memcpy(&locals, frame + layout::kFFrameParametersOffset, sizeof locals);
    const auto handler = gWidgetHandlers.find(node);
    if (!node || handler == gWidgetHandlers.end() || (handler->second > 0 && !locals))
        return gWidgetScriptEntry(context, frame, result);
    std::vector<uint8_t> params(locals, locals + handler->second);
    ++gDeferredCalls;
    for (const auto& d : gDeferred)
        if (d.function == node && d.params == params && eng::Get(d.widget) == context) return;
    gDeferred.push_back({eng::MakeWeak(context), node, std::move(params)});
}

// The UI widgets (and the editor pawn) bound to one of the handler's delegates, from its invocation list
// (FScriptDelegate: weak object index + serial, function name): their handlers get WidgetChangeHooked as their entry.
void WatchWidgetHandlers(const char* delegate) {
    if (!gClickOriginal) return;   // the interpreter's entry, measured on the pawn's click events
    static eng::Weak userWidget;
    if (!eng::Get(userWidget)) userWidget = eng::MakeWeak(eng::FindClass("UserWidget"));
    const eng::Prop list = eng::FindProp(eng::ClassOf(Handler()), delegate);
    if (!list || !eng::Get(userWidget)) return;
    uint8_t* entries = nullptr;
    int32_t count = 0;
    std::memcpy(&entries, Handler() + list.offset, sizeof entries);
    std::memcpy(&count, Handler() + list.offset + 8, sizeof count);
    for (int32_t i = 0; entries && i < count && i < 4096; ++i) {
        const uint8_t* d = entries + i * 16;
        int32_t index = 0;
        uint32_t name = 0;
        int32_t number = 0;
        std::memcpy(&index, d, sizeof index);
        std::memcpy(&name, d + 8, sizeof name);
        std::memcpy(&number, d + 12, sizeof number);
        Obj widget = eng::ObjectAt(index);
        if (!widget || (!eng::IsA(widget, eng::Get(userWidget)) && widget != Pawn())) continue;
        Obj fn = eng::FindFunction(eng::ClassOf(widget), eng::Name(name, number));
        if (!fn || gWidgetHandlers.count(fn) || gNativeListenersSeen.count(fn)) continue;
        NativeFunction entry = nullptr;
        std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
        const NativeFunction hooked = &WidgetChangeHooked;
        int32_t bytes = 0;
        bool plain = true;                       // inputs only: a queued call has nothing to hand back
        for (const auto& param : eng::ParamsOf(fn)) {
            static const std::set<std::string> kPlainKinds = {"ByteProperty", "EnumProperty", "IntProperty", "BoolProperty",
                                                              "FloatProperty", "DoubleProperty"};
            bytes = std::max(bytes, param.offset + param.size);
            plain &= !param.isOut && !param.isReturn && kPlainKinds.count(eng::KindOf(eng::FindProp(fn, param.name)));
        }
        if (!plain || bytes > 64) continue;
        if (entry == hooked) {
            gWidgetHandlers[fn] = bytes;
            continue;
        }
        // a native listener (W_Details' EditorChanged, the game module's C++) has an entry of its own: left alone
        if (entry != gClickOriginal) {
            if (gNativeListenersSeen.insert(fn).second) hostlog::Info("editor: " + eng::PathOf(fn) + " is native; not held");
            continue;
        }
        gWidgetScriptEntry = entry;
        gWidgetHandlers[fn] = bytes;
        std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
        hostlog::Info(std::string("editor: SpawnPieces holds ") + delegate + " in " + eng::PathOf(fn));
    }
}

const char* const kHeldDelegates[] = {"OnChangeDelegate", "OnHistoryChangedDelegate", "OnHistoryChangedMinMaxDelegate",
                                      "OnValidateableDelegate", "OnAllocatedBudgetChangedDelegate"};


void BeginSpawnBatch() {
    if (Handler())
        for (const char* delegate : kHeldDelegates) WatchWidgetHandlers(delegate);
    ++gBatchDepth;
}

void EndSpawnBatch() {
    if (--gBatchDepth > 0) return;
    gBatchDepth = 0;
    auto queued = std::move(gDeferred);
    gDeferred.clear();
    const int calls = gDeferredCalls;
    gDeferredCalls = 0;
    std::vector<std::pair<double, std::string>> slow;
    for (const auto& d : queued) {
        Obj widget = eng::Get(d.widget);
        if (!widget) continue;
        eng::Params p(d.function);
        for (const auto& param : eng::ParamsOf(d.function))
            if (param.offset + param.size <= static_cast<int32_t>(d.params.size()))
                p.Set(param.name.c_str(), d.params.data() + param.offset, static_cast<size_t>(param.size));
        const double t = game::Seconds();
        eng::Invoke(widget, p);
        slow.push_back({(game::Seconds() - t) * 1000, eng::PathOf(d.function)});
    }
    if (gRefreshBreakdown) {                // test: each held refresh's function, how often, and its time
        std::map<std::string, std::pair<int, double>> by;
        for (const auto& [ms, name] : slow) {
            auto& e = by[name];
            ++e.first;
            e.second += ms;
        }
        for (const auto& [name, e] : by)
            hostlog::Info("editor: refresh " + name + " x" + std::to_string(e.first) + " " + std::to_string(static_cast<int>(e.second)) + " ms");
    }
    std::sort(slow.begin(), slow.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    for (size_t i = 0; i < slow.size() && i < 6 && slow[i].first >= 10; ++i)
        hostlog::Info("editor: held refresh " + std::to_string(static_cast<int>(slow[i].first)) + " ms: " + slow[i].second);
    if (calls > 0)
        hostlog::Info("editor: SpawnPieces' " + std::to_string(calls) + " UI refreshes ran as " + std::to_string(queued.size()));
}

// The editor's save path (W_MapEditor's save button -> W_SaveLoad.ManuallySaveNoCallback -> if the file exists, an
// "Overwrite Save?" popup answered through UserAccepted_Event / UserDeclined_Event; read from the blueprints), logged
// with whether a map file was written, since the game writes no log of its own. Only the steps the game enters through
// ProcessEvent (delegates) pass through a function's entry; a blueprint calling a blueprint function does not.
struct SaveStep {
    const char* className;
    const char* function;
    const char* label;
    bool checkFile;
};
const SaveStep kSaveSteps[] = {
    {"W_MapEditor_C", "BndEvt__W_MapEditor_WBP_SaveButton_K2Node_ComponentBoundEvent_11_ButtonPressed__DelegateSignature", "save button pressed", true},
    {"W_SaveLoad_C", "UserAccepted_Event", "overwrite accepted", true},
    {"W_SaveLoad_C", "UserDeclined_Event", "overwrite declined", false},
};
constexpr int kSaveStepCount = static_cast<int>(sizeof kSaveSteps / sizeof kSaveSteps[0]);
Obj gSaveFunctions[kSaveStepCount] = {};

// The map file written in the last few seconds, or "".
std::string JustWrittenMap() {
    const std::wstring dir = hostlog::DataDir() + L"\\..\\UserSavedMaps\\";
    WIN32_FIND_DATAW found;
    HANDLE h = FindFirstFileW((dir + L"*.balledit").c_str(), &found);
    if (h == INVALID_HANDLE_VALUE) return "";
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const ULONGLONG nowTicks = (static_cast<ULONGLONG>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    std::string newest;
    do {
        const ULONGLONG written = (static_cast<ULONGLONG>(found.ftLastWriteTime.dwHighDateTime) << 32) | found.ftLastWriteTime.dwLowDateTime;
        if (nowTicks - written < 3ull * 10000000) newest = eng::Narrow(found.cFileName, static_cast<int>(wcslen(found.cFileName)));
    } while (FindNextFileW(h, &found));
    FindClose(h);
    return newest;
}

// The piece under the cursor, from the handler's own MouseTrace (an FHitResult, taken apart with BreakHitResult), without
// touching the selection: the game's pick (FindAndGrab) selects what it finds, and a selection changed while the
// button is down ends the drag the press began. A hit on a part of a piece is taken back to the piece (its attach
// parents and owner). -1 if nothing that is a piece is there.
int PieceUnderCursor() {
    Obj handler = Handler();
    if (!handler) return -1;
    const eng::Params trace = eng::Call(handler, "MouseTrace", 1.0e6f, uint8_t{0});
    size_t size = 0;
    const uint8_t* hit = trace.Return(&size);
    if (!hit) return -1;
    Obj statics = eng::FindCdo("GameplayStatics");
    eng::Params brk(eng::FunctionOn(statics, "BreakHitResult"));
    if (!brk.Set("Hit", hit, size) || !eng::Invoke(statics, brk)) return -1;
    Obj actor = brk.GetObj("HitActor");
    const auto pieces = AllActors();
    for (int depth = 0; actor && depth < 8; ++depth) {
        if (std::find(pieces.begin(), pieces.end(), actor) != pieces.end()) return IdOf(actor);
        Obj parent = eng::Call(actor, "GetAttachParentActor").ReturnObj();
        actor = parent ? parent : eng::Call(actor, "GetOwner").ReturnObj();
    }
    return -1;
}

const char* ClickName(int modifiers) {
    return (modifiers & kClickAlt) ? "alt" : (modifiers & kClickShift) ? "shift" : (modifiers & kClickCtrl) ? "ctrl" : "plain";
}

void ClickHooked(Obj context, uint8_t* frame, void* result) {
    Obj node = nullptr;
    if (frame) std::memcpy(&node, frame + layout::kFFrameFunctionOffset, sizeof node);
    for (int i = 0; i < kSaveStepCount; ++i)
        if (node && node == gSaveFunctions[i]) {
            hostlog::Info(std::string("editor: ") + kSaveSteps[i].label);
            gClickOriginal(context, frame, result);
            if (kSaveSteps[i].checkFile) {
                const std::string written = JustWrittenMap();
                hostlog::Info(written.empty() ? "editor: no map file written (yet)" : "editor: wrote " + written);
            }
            return;
        }
    int event = -1;
    for (int i = 0; i < kClickEventCount; ++i)
        if (node && node == gClickFunctions[i]) event = i;
    if (event < 0 || !Handler() || !gWatchingClicks) return gClickOriginal(context, frame, result);
    Click c;
    c.modifiers = kClickEvents[event].modifiers | (input::Down(kShiftKey) ? kClickShift : 0) |
                  (input::Down(kControlKey) ? kClickCtrl : 0) | (input::Down(kAltKey) ? kClickAlt : 0);
    const bool gizmoBefore = eng::Call(Handler(), "IsHoveringGizmo").ReturnBool();
    const auto before = Selection();
    std::set<int> existed;
    for (Obj a : AllActors()) existed.insert(IdOf(a));
    gClickOriginal(context, frame, result);
    const auto after = Selection();
    const bool gizmoAfter = eng::Call(Handler(), "IsHoveringGizmo").ReturnBool();
    if (gizmoBefore || gizmoAfter) c.modifiers |= kClickOnGizmo;
    // Alt on the gizmo is the game's duplicate-drag (HandleAltPrimaryPress): the copies it made are selected and being
    // dragged. That is a drag, not a pick of one of them.
    bool duplicated = false;
    for (int id : after) duplicated |= !existed.count(id);
    if (duplicated) c.modifiers |= kClickOnGizmo;
    // The piece clicked: the one the game's handling added to the selection. A plain click leaves the clicked piece as
    // the whole selection. Otherwise (Alt, or Shift/Ctrl on a piece that was selected already) the piece under the
    // cursor is found with the handler's trace. Nothing here changes the selection: any change while the button is
    // down re-binds the gizmo and ends the drag the press began (reported after the 2026-09-25 update: pieces could not
    // be moved; and on 2026-09-29: pieces stuck and the gizmo gone after grouping).
    if (!duplicated)
        for (int id : after)
            if (std::find(before.begin(), before.end(), id) == before.end()) c.piece = id;
    const bool plain = !(c.modifiers & (kClickShift | kClickCtrl | kClickAlt));
    // A plain press on empty space deselects everything; one that left a selection of several as it was landed on
    // the gizmo (measured after the 2026-09-25 update, when IsHoveringGizmo answered no even during a drag).
    if (c.piece < 0 && plain && after.size() > 1 && std::is_permutation(after.begin(), after.end(), before.begin(), before.end()))
        c.modifiers |= kClickOnGizmo;
    if (c.piece < 0 && plain && after.size() == 1) c.piece = after[0];
    else if (c.piece < 0 && !plain && !(c.modifiers & kClickOnGizmo)) c.piece = PieceUnderCursor();
    c.wasSelected = c.piece >= 0 && std::find(before.begin(), before.end(), c.piece) != before.end();
    hostlog::Info(std::string("editor: ") + ClickName(c.modifiers) + " click on " + (c.piece >= 0 ? eng::ObjName(Resolve(c.piece)) : std::string("nothing")) +
                  (c.wasSelected ? " (selected)" : "") + ((c.modifiers & kClickOnGizmo) ? " on the gizmo" : "") + "; the game left " +
                  std::to_string(after.size()) + " selected (gizmo hovered before " + (gizmoBefore ? "yes" : "no") + ", after " +
                  (gizmoAfter ? "yes" : "no") + ")");
    if (gClicks.size() >= kMaxClicks) gClicks.pop_front();
    gClicks.push_back({++gClickCount, c});
}

// The handler's SpawnActor is native (the SKG plugin's C++), with an entry of its own; its return value is the piece.
NativeFunction gSpawnOriginal = nullptr;
bool gSpawnHookFailed = false;

void SpawnHooked(Obj context, uint8_t* frame, void* result) {
    gSpawnOriginal(context, frame, result);
    Obj spawned = nullptr;
    if (result) std::memcpy(&spawned, result, sizeof spawned);
    if (spawned && !gPlacingForPlugin && gSpawned.size() < 64) gSpawned.push_back(spawned);
}

bool SpawnHookInstalled() { return gSpawnOriginal != nullptr; }

void SpawnWatched() {
    if (gSpawnOriginal || gSpawnHookFailed || !Handler()) return;
    Obj fn = eng::FindFunction(eng::ClassOf(Handler()), "SpawnActor");
    NativeFunction entry = nullptr;
    if (fn) std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
    const NativeFunction hooked = &SpawnHooked;
    if (!fn || !entry || !eng::InImage(reinterpret_cast<void*>(entry)) || entry == gClickOriginal) {
        gSpawnHookFailed = true;
        hostlog::Warn("editor: the handler's SpawnActor is not as measured; placements are found by position");
        return;
    }
    if (entry == hooked) return;
    gSpawnOriginal = entry;
    std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
    hostlog::Info("editor: watching palette placements");
}

// The handler's Undo and Redo (native, each its own entry), counted whichever way they run (the editor's Ctrl+Z, its
// toolbar, a plugin): a plugin can tell whether the editor took a step back without guessing at timing.
NativeFunction gUndoOriginal = nullptr, gRedoOriginal = nullptr;
int gHistoryMoves = 0;
bool gHistoryHookFailed = false;

// A native call skipped from its entry: what its own entry does for a function without parameters (P_FINISH, read from
// the game's execUndo: FFrame::Code at +0x20 moves past the call's end marker when there is bytecode). Without it, a
// call made from a blueprint (the pawn's Ctrl+Z) would leave the blueprint's bytecode pointer on that marker.
void FinishSkippedCall(uint8_t* frame) {
    if (!frame) return;
    uint8_t* code = nullptr;
    std::memcpy(&code, frame + 0x20, sizeof code);
    if (code) {
        ++code;
        std::memcpy(frame + 0x20, &code, sizeof code);
    }
}
void UndoHooked(Obj context, uint8_t* frame, void* result) {
    ++gHistoryMoves;
    FlushHeldStep();
    if (gHistoryRedirect && gHistoryRedirect(false)) return FinishSkippedCall(frame);
    const PieceSnapshot before = gAfterHistoryStep && gNetworked && !gJoiner ? SnapshotPieces() : PieceSnapshot{};
    gUndoOriginal(context, frame, result);
    ++gListVersion;
    if (gAfterHistoryStep) gAfterHistoryStep(before);
}
void RedoHooked(Obj context, uint8_t* frame, void* result) {
    ++gHistoryMoves;
    FlushHeldStep();
    if (gHistoryRedirect && gHistoryRedirect(true)) return FinishSkippedCall(frame);
    const PieceSnapshot before = gAfterHistoryStep && gNetworked && !gJoiner ? SnapshotPieces() : PieceSnapshot{};
    gRedoOriginal(context, frame, result);
    ++gListVersion;
    if (gAfterHistoryStep) gAfterHistoryStep(before);
}

}  // namespace
uintptr_t UndoOriginalRva(bool redo) {
    const NativeFunction f = redo ? gRedoOriginal : gUndoOriginal;
    return f ? reinterpret_cast<uintptr_t>(f) - eng::Base() : 0;
}
namespace {
void HistoryWatched() {
    if ((gUndoOriginal && gRedoOriginal) || gHistoryHookFailed || !Handler()) return;
    Obj cls = eng::ClassOf(Handler());
    for (int i = 0; i < 2; ++i) {
        NativeFunction& original = i == 0 ? gUndoOriginal : gRedoOriginal;
        const NativeFunction hooked = i == 0 ? &UndoHooked : &RedoHooked;
        Obj fn = eng::FindFunction(cls, i == 0 ? "Undo" : "Redo");
        NativeFunction entry = nullptr;
        if (fn) std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
        if (entry == hooked) continue;
        if (!fn || !entry || !eng::InImage(reinterpret_cast<void*>(entry)) || entry == gClickOriginal) {
            gHistoryHookFailed = true;
            hostlog::Warn("editor: the handler's Undo / Redo are not as measured; their steps aren't counted");
            return;
        }
        original = entry;
        std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
    }
    hostlog::Info("editor: counting undo and redo steps");
}

// A key binding's press event among the class's functions named prefix + a number. Each binding compiles to a pair
// (pressed, released) numbered in order, and the plain click has one more event of its own besides (number 0). The
// press is the lower of the highest pair: measured, 2026-09-29 build {0, 15, 16} -> 15, and on every modifier since.
Obj PressEvent(Obj cls, const char* prefix) {
    std::vector<int> numbers;
    const std::string start(prefix);
    for (const auto& name : eng::FunctionNames(cls)) {
        if (name.rfind(start, 0) != 0 || name.size() == start.size()) continue;
        const std::string tail = name.substr(start.size());
        if (tail.find_first_not_of("0123456789") == std::string::npos) numbers.push_back(std::atoi(tail.c_str()));
    }
    std::sort(numbers.begin(), numbers.end());
    if (numbers.empty()) return nullptr;
    const int number = numbers.size() >= 2 ? numbers[numbers.size() - 2] : numbers.back();
    return eng::FindFunction(cls, (start + std::to_string(number)).c_str());
}

// Installed on the pawn class's functions whenever the editor's pawn class is (re)loaded.
void WatchClicks() {
    if (gClickHookFailed) return;
    Obj pawn = Pawn();
    if (!pawn) return;
    Obj cls = eng::ClassOf(pawn);
    Obj fns[kClickEventCount];
    std::string found;
    for (int i = 0; i < kClickEventCount; ++i) {
        fns[i] = PressEvent(cls, kClickEvents[i].prefix);
        if (!fns[i] && kClickEvents[i].required) {
            gClickHookFailed = true;
            hostlog::Warn(std::string("editor: the pawn has no ") + kClickEvents[i].prefix + "<n>; clicks are not watched");
            return;
        }
        if (fns[i]) found += (found.empty() ? "" : ", ") + eng::ObjName(fns[i]);
    }
    if (std::equal(fns, fns + kClickEventCount, gClickFunctions)) return;
    NativeFunction entries[kClickEventCount] = {};
    for (int i = 0; i < kClickEventCount; ++i)
        if (fns[i]) std::memcpy(&entries[i], fns[i] + layout::kUFunctionNativeFunctionOffset, sizeof entries[i]);
    const NativeFunction hooked = &ClickHooked;
    for (int i = 0; i < kClickEventCount; ++i) {
        if (!fns[i] || entries[i] == hooked) continue;  // missing (optional), or already ours (the same class seen again)
        if (!eng::InImage(reinterpret_cast<void*>(entries[i])) || (gClickOriginal && entries[i] != gClickOriginal) ||
            (!gClickOriginal && i > 0 && entries[i] != entries[0])) {
            gClickHookFailed = true;
            hostlog::Warn("editor: the pawn's click events are not blueprint functions as measured; clicks are not watched");
            return;
        }
        gClickOriginal = entries[i];
    }
    for (int i = 0; i < kClickEventCount; ++i) {
        if (fns[i]) std::memcpy(fns[i] + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
        gClickFunctions[i] = fns[i];
    }
    hostlog::Info("editor: watching clicks on pieces (" + found + ")");
}

void WatchSaving() {
    if (!gClickOriginal) return;
    const NativeFunction hooked = &ClickHooked;
    for (int i = 0; i < kSaveStepCount; ++i) {
        Obj fn = eng::FindFunction(eng::FindClass(kSaveSteps[i].className), kSaveSteps[i].function);
        if (!fn || fn == gSaveFunctions[i]) continue;
        NativeFunction entry = nullptr;
        std::memcpy(&entry, fn + layout::kUFunctionNativeFunctionOffset, sizeof entry);
        if (entry == hooked) {
            gSaveFunctions[i] = fn;
            continue;
        }
        if (entry != gClickOriginal) continue;          // not the blueprint entry the click events use: left alone
        std::memcpy(fn + layout::kUFunctionNativeFunctionOffset, &hooked, sizeof hooked);
        gSaveFunctions[i] = fn;
    }
}

// --- editor UI: panels without an insert -------------------------------------------------------------------------------
struct SlotLayout {
    uint8_t size[8]{}, padding[16]{};
    uint8_t alignX = 0, alignY = 0;
};

SlotLayout LayoutOf(Obj widget) {
    SlotLayout l;
    Obj slot = eng::ReadObj(widget, "Slot");
    eng::ReadBytes(slot, "Size", l.size, sizeof l.size);
    eng::ReadBytes(slot, "Padding", l.padding, sizeof l.padding);
    eng::ReadBytes(slot, "HorizontalAlignment", &l.alignX, 1);
    eng::ReadBytes(slot, "VerticalAlignment", &l.alignY, 1);
    return l;
}

void ApplyLayout(Obj slot, const SlotLayout& l) {
    if (!slot) return;
    eng::Params size(eng::FunctionOn(slot, "SetSize")), padding(eng::FunctionOn(slot, "SetPadding"));
    size.SetArg(0, l.size, sizeof l.size);
    padding.SetArg(0, l.padding, sizeof l.padding);
    eng::Invoke(slot, size);
    eng::Invoke(slot, padding);
    eng::Call(slot, "SetHorizontalAlignment", l.alignX);
    eng::Call(slot, "SetVerticalAlignment", l.alignY);
}

// A toolbar button taken out and added back is rebuilt, and its blueprint's Construct refills its dropdown and selects
// the first value, which the toolbar applies (the snapping sizes, the camera speed), and draws it unhighlighted. So
// the value it showed is selected again (the toolbar applies that too) and its highlight redrawn, for a few frames in
// case the rebuild comes a frame late.
struct Restore {
    eng::Weak widget;
    std::string option;
    bool active = false;
    int frames = 0;
};
std::vector<Restore> gRestores;

Obj ComboOf(Obj toolbarButton) { return eng::ReadObj(eng::ReadObj(toolbarButton, "WBP_TransformDropdown"), "ComboBox"); }

std::string SelectedOption(Obj combo) {
    const eng::Params p = eng::Call(combo, "GetSelectedOption");
    const uint8_t* r = p.Return();
    return r ? eng::ReadFString(r) : "";
}

void Remember(Obj widget) {
    static Obj buttonClass = nullptr;
    if (!buttonClass) buttonClass = eng::FindClass("WBP_TransformSettings_C");
    if (!widget || eng::ClassOf(widget) != buttonClass) return;
    Restore r;
    r.widget = eng::MakeWeak(widget);
    if (Obj combo = ComboOf(widget)) r.option = SelectedOption(combo);
    eng::ReadBool(widget, "Active", &r.active);
    r.frames = 30;
    gRestores.push_back(r);
}

void KeepRestores() {
    for (auto it = gRestores.begin(); it != gRestores.end();) {
        Obj w = eng::Get(it->widget);
        if (!w || --it->frames < 0) {
            it = gRestores.erase(it);
            continue;
        }
        Obj combo = ComboOf(w);
        if (combo && !it->option.empty() && SelectedOption(combo) != it->option) {
            const std::wstring wide = eng::Widen(it->option);
            const eng::FString option{wide.c_str(), static_cast<int32_t>(wide.size() + 1), static_cast<int32_t>(wide.size() + 1)};
            eng::Call(combo, "SetSelectedOption", option);
            hostlog::Info("editor: " + eng::ObjName(w) + " set back to " + it->option);
        }
        eng::Call(w, "SetIsActive", static_cast<uint8_t>(it->active ? 1 : 0));
        ++it;
    }
}

// Puts `child` into `panel` (a horizontal or vertical box) right after `after`, laid out like `after`. Boxes have no
// insert at runtime, so the children after it are taken out and added back with their own slot settings (and toolbar
// buttons with what they showed, above).
bool InsertAfter(Obj panel, Obj after, Obj child) {
    const int32_t n = eng::Call(panel, "GetChildrenCount").ReturnAs<int32_t>(-1);
    const int32_t at = eng::Call(panel, "GetChildIndex", after).ReturnAs<int32_t>(-1);
    if (n < 0 || at < 0) return false;
    std::vector<std::pair<Obj, SlotLayout>> moved;
    for (int32_t i = at + 1; i < n; ++i) {
        Obj c = eng::Call(panel, "GetChildAt", i).ReturnObj();
        if (c) moved.push_back({c, LayoutOf(c)});
    }
    for (auto& [c, layout] : moved) {
        Remember(c);
        eng::Call(panel, "RemoveChild", c);
    }
    ApplyLayout(ui::widgets::AddChild(panel, child), LayoutOf(after));
    for (auto& [c, layout] : moved) ApplyLayout(ui::widgets::AddChild(panel, c), layout);
    return true;
}

Obj Live(const char* className) {
    Obj cls = eng::FindClass(className), found = nullptr;
    if (!cls) return nullptr;
    eng::ForEachObject([&](Obj o) {
        if (eng::ClassOf(o) == cls && !eng::IsDefaultObject(o) && eng::PathOf(o).find("/Engine/Transient") == 0) found = o;
        return found == nullptr;
    });
    return found;
}

Obj NewUserWidget(const char* className) {
    Obj controller = game::PlayerController(), cls = eng::FindClass(className);
    if (!controller || !cls) return nullptr;
    return eng::Call(eng::FindCdo("WidgetBlueprintLibrary"), "Create", controller, cls, controller).ReturnObj();
}

// A texture: a game asset ("/Game/...") or a PNG file (kept for the session, one per file).
Obj IconTexture(const std::string& icon) {
    static std::map<std::string, eng::Weak> loaded;
    if (Obj t = eng::Get(loaded[icon])) return t;
    Obj t = nullptr;
    if (!icon.empty() && icon[0] == '/') {
        t = cosmetics::LoadAsset(eng::Widen(icon));
    } else if (!icon.empty()) {
        const std::wstring wide = eng::Widen(icon);
        const eng::FString file{wide.c_str(), static_cast<int32_t>(wide.size() + 1), static_cast<int32_t>(wide.size() + 1)};
        t = eng::Call(eng::FindCdo("KismetRenderingLibrary"), "ImportFileAsTexture2D", game::PlayerController(), file).ReturnObj();
        if (t) cosmetics::KeepAlive(t);
    }
    loaded[icon] = eng::MakeWeak(t);
    return t;
}

void SetComboOptions(Obj combo, const std::vector<std::string>& options, int selected) {
    eng::Call(combo, "ClearOptions");
    for (const auto& option : options) {
        const std::wstring wide = eng::Widen(option);
        const eng::FString s{wide.c_str(), static_cast<int32_t>(wide.size() + 1), static_cast<int32_t>(wide.size() + 1)};
        eng::Call(combo, "AddOption", s);
    }
    eng::Call(combo, "SetSelectedIndex", static_cast<int32_t>(selected));
}

// --- toolbar choices ---------------------------------------------------------------------------------------------------
// A button of the editor's own toolbar kind (WBP_TransformSettings, read from its blueprint): with EPlacement 4 it is
// an icon with a dropdown on its right, as the snapping buttons are; its ComboBoxString is filled with the choices.
// Placed after the world/local toggle (the globe).
struct ToolbarChoice {
    int owner = -1;
    std::string icon;
    std::vector<std::string> options;
    int selected = 0;
    eng::Weak widget, combo;
    int shownSelected = -1;
    bool removed = false;
};
std::vector<ToolbarChoice> gChoices;
constexpr uint8_t kPlacementWithDropdown = 4;           // EEditorQuickButtonType: the snapping buttons' kind

void KeepToolbarChoices() {
    Obj snapping = nullptr;
    for (auto& c : gChoices) {
        if (c.removed) continue;
        Obj widget = eng::Get(c.widget);
        if (!widget) {
            if (!snapping) snapping = Live("W_Snapping_C");
            Obj globe = eng::ReadObj(snapping, "WBP_RelativeOrWorldToggle");
            Obj row = eng::ReadObj(eng::ReadObj(globe, "Slot"), "Parent");
            if (!row) continue;
            widget = NewUserWidget("WBP_TransformSettings_C");
            if (!widget) continue;
            if (Obj icon = IconTexture(c.icon)) eng::WriteBytes(widget, "DisplayIcon", &icon, sizeof icon);
            eng::WriteBytes(widget, "EPlacement", &kPlacementWithDropdown, 1);
            if (!InsertAfter(row, globe, widget)) continue;
            c.widget = eng::MakeWeak(widget);
            c.combo = {};
            c.shownSelected = -1;
            hostlog::Info("editor: toolbar choice added after the world/local toggle");
        }
        Obj combo = eng::Get(c.combo);
        if (!combo) {
            combo = eng::ReadObj(eng::ReadObj(widget, "WBP_TransformDropdown"), "ComboBox");
            if (!combo) continue;
            SetComboOptions(combo, c.options, c.selected);
            eng::Call(combo, "InvalidateLayoutAndVolatility");     // its size was worked out while it was empty
            eng::Call(widget, "InvalidateLayoutAndVolatility");
            c.combo = eng::MakeWeak(combo);
            c.shownSelected = c.selected;
            continue;
        }
        const int now = eng::Call(combo, "GetSelectedIndex").ReturnAs<int32_t>(-1);
        if (c.shownSelected != c.selected) {            // the plugin changed it
            eng::Call(combo, "SetSelectedIndex", static_cast<int32_t>(c.selected));
            c.shownSelected = c.selected;
        } else if (now >= 0 && now != c.selected) {     // the player did
            c.selected = c.shownSelected = now;
        }
    }
}

// --- hotkey legend -----------------------------------------------------------------------------------------------------
// The editor's key list (WBP_KeyKey) is a column of WBP_KeyRow widgets; a row shows PrimaryIcon and DesiredText, and a
// second icon only when bHasModifier (from its blueprint). Plugin rows go after the game's single-key rows (the last
// is T, test track), in the order they were added.
struct Hotkey {
    int owner = -1;
    std::string icon, label, secondIcon;        // with a second icon: "icon + second icon"
    eng::Weak row;
    bool removed = false;
};
std::vector<Hotkey> gHotkeys;

// The key list's column of rows sits in an overlay with nothing limiting its height (WBP_KeyKey's tree), so extra rows
// would make the panel taller, up into the toolbar. Before the first plugin row goes in, the column is moved into a
// ScrollBox inside a SizeBox that is at most as tall as the column was, in the column's place in the overlay.
bool KeepListSize(Obj column) {
    Obj holder = eng::ReadObj(eng::ReadObj(column, "Slot"), "Parent");
    static Obj scrollClass = nullptr;
    if (!scrollClass) scrollClass = eng::FindClass("ScrollBox");
    if (!holder) return false;
    if (eng::ClassOf(holder) == scrollClass) return true;          // done already
    struct { double x, y; } size{};
    size = eng::Call(column, "GetDesiredSize").ReturnAs<decltype(size)>();
    if (size.y < 50) return false;                                  // not laid out yet (hidden): later
    Obj oldSlot = eng::ReadObj(column, "Slot");
    uint8_t padding[16]{}, alignX = 0, alignY = 0;
    eng::ReadBytes(oldSlot, "Padding", padding, sizeof padding);
    eng::ReadBytes(oldSlot, "HorizontalAlignment", &alignX, 1);
    eng::ReadBytes(oldSlot, "VerticalAlignment", &alignY, 1);
    Obj tree = eng::OuterOf(column);
    Obj box = ui::widgets::Spawn("SizeBox", tree), scroll = ui::widgets::Spawn("ScrollBox", tree);
    if (!box || !scroll) return false;
    eng::Call(box, "SetMaxDesiredHeight", static_cast<float>(size.y));
    eng::Call(holder, "RemoveChild", column);
    ui::widgets::AddChild(box, scroll);
    ui::widgets::AddChild(scroll, column);
    Obj slot = ui::widgets::AddChild(holder, box);
    eng::Params setPadding(eng::FunctionOn(slot, "SetPadding"));
    setPadding.SetArg(0, padding, sizeof padding);
    eng::Invoke(slot, setPadding);
    eng::Call(slot, "SetHorizontalAlignment", alignX);
    eng::Call(slot, "SetVerticalAlignment", alignY);
    hostlog::Info("editor: the key list scrolls past " + std::to_string(static_cast<int>(size.y)) + " px, its height before");
    return true;
}

// Since the game's 0.4.3 update the key list (WBP_KeyKey, now a BallestTrackEditorShortcutGuide) builds its rows
// natively, in groups: its Rows VerticalBox holds one Border a group, each a HorizontalBox of an accent bar and a
// VerticalBox of rows; a row is a HorizontalBox of the keys (SizeBox > ScaleBox > HorizontalBox of Images, "+"
// TextBlocks between them) and the action's TextBlock (measured with uitree). The game builds them again when the
// editing context changes. Plugin rows are one group of their own at the end, made in the look of the game's first
// group (its brushes, fonts and paddings copied), and put back whenever the game's rebuild drops it.
eng::Weak gHotkeyGroup;
size_t gHotkeyGroupRows = 0;

Obj ChildAt(Obj panel, int i) { return panel ? eng::Call(panel, "GetChildAt", int32_t{i}).ReturnObj() : nullptr; }
int ChildCount(Obj panel) { return panel ? eng::Call(panel, "GetChildrenCount").ReturnAs<int32_t>(0) : 0; }
void CopySlotPadding(Obj from, Obj to) {
    Obj a = from ? eng::ReadObj(from, "Slot") : nullptr, b = to ? eng::ReadObj(to, "Slot") : nullptr;
    w::Margin padding{};
    if (a && b && eng::ReadBytes(a, "Padding", &padding, sizeof padding)) eng::Call(b, "SetPadding", padding);
    uint8_t align = 0;
    if (a && b && eng::ReadBytes(a, "VerticalAlignment", &align, 1)) eng::Call(b, "SetVerticalAlignment", align);
}
// a property's bytes handed to a setter that takes it by value (Border.SetBrush, Image.SetBrush, ...)
void CopyByValue(Obj from, const char* property, Obj to, const char* setter) {
    const eng::Prop p = from ? eng::FindProp(eng::ClassOf(from), property) : eng::Prop{};
    if (!p || p.size <= 0 || p.size > 0x200 || !to) return;
    eng::Params call(eng::FunctionOn(to, setter));
    if (call.SetArg(0, reinterpret_cast<const uint8_t*>(from) + p.offset, static_cast<size_t>(p.size))) eng::Invoke(to, call);
}

bool KeepNativeHotkeys(Obj legend) {
    Obj rows = eng::FindProp(eng::ClassOf(legend), "Rows") ? eng::ReadObj(legend, "Rows") : nullptr;
    if (!rows) return false;
    size_t live = 0;
    for (const auto& h : gHotkeys) live += h.removed ? 0 : 1;
    Obj group = eng::Get(gHotkeyGroup);
    const bool placed = group && eng::Call(group, "GetParent").ReturnObj() == rows;
    if (placed && live == gHotkeyGroupRows) return true;
    if (group) eng::Call(group, "RemoveFromParent");
    gHotkeyGroup = {};
    gHotkeyGroupRows = 0;
    if (live == 0) return true;
    // the game's first group, row and parts, as the pattern
    Obj theirGroup = ChildAt(rows, 0);
    Obj theirInner = theirGroup ? eng::Call(theirGroup, "GetContent").ReturnObj() : nullptr;   // HorizontalBox
    Obj theirAccent = ChildAt(theirInner, 0), theirList = ChildAt(theirInner, 1);
    Obj theirRow = ChildAt(theirList, 0), theirKeys = ChildAt(theirRow, 0), theirLabel = ChildAt(theirRow, 1);
    Obj theirScale = theirKeys ? eng::Call(theirKeys, "GetContent").ReturnObj() : nullptr;
    Obj theirIcons = theirScale ? eng::Call(theirScale, "GetContent").ReturnObj() : nullptr;
    Obj theirIcon = ChildAt(theirIcons, 0);
    static Obj textClass = nullptr, imageClass = nullptr;
    if (!textClass) textClass = eng::FindClass("TextBlock"), imageClass = eng::FindClass("Image");
    if (!theirGroup || !theirList || !theirRow || !theirKeys || !theirLabel || !theirIcons || !theirIcon ||
        !eng::IsA(theirLabel, textClass) || !eng::IsA(theirIcon, imageClass))
        return false;                                   // not laid out as measured (or not built yet): later
    Obj tree = eng::OuterOf(rows);
    Obj border = w::Spawn("Border", tree), inner = w::Spawn("HorizontalBox", tree), list = w::Spawn("VerticalBox", tree);
    if (!border || !inner || !list) return false;
    CopyByValue(theirGroup, "Background", border, "SetBrush");
    CopyByValue(theirGroup, "BrushColor", border, "SetBrushColor");          // (the tint isn't in the brush)
    CopyByValue(theirGroup, "ContentColorAndOpacity", border, "SetContentColorAndOpacity");
    w::Margin pad{};
    if (eng::ReadBytes(theirGroup, "Padding", &pad, sizeof pad)) eng::Call(border, "SetPadding", pad);
    eng::Call(border, "SetContent", inner);
    if (Obj accent = theirAccent ? w::Spawn("SizeBox", tree) : nullptr) {        // the coloured bar on the left
        for (const char* f : {"WidthOverride", "HeightOverride"}) {
            float v = 0;
            bool on = false;
            if (eng::ReadBytes(theirAccent, f, &v, sizeof v)) eng::WriteBytes(accent, f, &v, sizeof v);
            if (eng::ReadBool(theirAccent, (std::string("bOverride_") + f).c_str(), &on)) eng::WriteBool(accent, (std::string("bOverride_") + f).c_str(), on);
        }
        Obj theirBar = eng::Call(theirAccent, "GetContent").ReturnObj();
        if (Obj bar = theirBar ? w::Spawn("Border", tree) : nullptr) {
            CopyByValue(theirBar, "Background", bar, "SetBrush");
            CopyByValue(theirBar, "BrushColor", bar, "SetBrushColor");
            eng::Call(accent, "SetContent", bar);
        }
        w::AddChild(inner, accent);
        CopySlotPadding(theirAccent, accent);
    }
    w::AddChild(inner, list);
    CopySlotPadding(theirList, list);
    for (auto& h : gHotkeys) {
        if (h.removed) continue;
        Obj row = w::Spawn("HorizontalBox", tree), keys = w::Spawn("SizeBox", tree), scale = w::Spawn("ScaleBox", tree),
            icons = w::Spawn("HorizontalBox", tree), label = w::Spawn("TextBlock", tree);
        if (!row || !keys || !scale || !icons || !label) return false;
        for (const char* f : {"WidthOverride", "HeightOverride"}) {
            float v = 0;
            bool on = false;
            if (eng::ReadBytes(theirKeys, f, &v, sizeof v)) eng::WriteBytes(keys, f, &v, sizeof v);
            if (eng::ReadBool(theirKeys, (std::string("bOverride_") + f).c_str(), &on)) eng::WriteBool(keys, (std::string("bOverride_") + f).c_str(), on);
        }
        uint8_t stretch = 0;
        if (eng::ReadBytes(theirScale, "Stretch", &stretch, 1)) eng::Call(scale, "SetStretch", stretch);
        eng::Call(keys, "SetContent", scale);
        eng::Call(scale, "SetContent", icons);
        std::vector<std::string> keyIcons = {h.icon};
        if (!h.secondIcon.empty()) keyIcons.push_back(h.secondIcon);
        for (size_t k = 0; k < keyIcons.size(); ++k) {
            if (k > 0) {                                    // "+" between keys, as the game's rows
                if (Obj plus = w::Spawn("TextBlock", tree)) {
                    w::CopyFont(theirLabel, plus, 1.0f);
                    CopyByValue(theirLabel, "ColorAndOpacity", plus, "SetColorAndOpacity");
                    w::SetText(plus, "+");
                    w::AddChild(icons, plus);
                }
            }
            Obj image = w::Spawn("Image", tree);
            if (!image) continue;
            CopyByValue(theirIcon, "Brush", image, "SetBrush");
            if (Obj tex = IconTexture(keyIcons[k])) eng::Call(image, "SetBrushResourceObject", tex);
            CopyByValue(theirIcon, "ColorAndOpacity", image, "SetColorAndOpacity");
            w::AddChild(icons, image);
            CopySlotPadding(theirIcon, image);
        }
        w::CopyFont(theirLabel, label, 1.0f);
        CopyByValue(theirLabel, "ColorAndOpacity", label, "SetColorAndOpacity");
        w::SetText(label, h.label);
        w::AddChild(row, keys);
        CopySlotPadding(theirKeys, keys);
        w::AddChild(row, label);
        CopySlotPadding(theirLabel, label);
        w::AddChild(list, row);
        CopySlotPadding(theirRow, row);
        w::SetVisibility(row, 3);                           // HitTestInvisible, as theirs
        h.row = eng::MakeWeak(row);
        hostlog::Info("editor: hotkey row '" + h.label + "' added to the key list");
    }
    w::SetVisibility(border, 3);
    w::AddChild(rows, border);
    CopySlotPadding(theirGroup, border);
    gHotkeyGroup = eng::MakeWeak(border);
    gHotkeyGroupRows = live;
    return true;
}

void KeepHotkeys() {
    Obj legend = nullptr, anchor = nullptr, column = nullptr;
    for (auto& h : gHotkeys) {
        if (h.removed || eng::Get(h.row)) {
            if (!h.removed) anchor = eng::Get(h.row);   // the next one goes after this
            continue;
        }
        if (!legend) {
            legend = Live("WBP_KeyKey_C");
            if (!legend) return;
            if (eng::FindProp(eng::ClassOf(legend), "Rows")) {      // the game's native key list (0.4.3)
                KeepNativeHotkeys(legend);
                return;
            }
            Obj keyClass = eng::FindClass("WBP_KeyRow_C");
            eng::ForEachObject([&](Obj o) {             // the game's T row
                if (eng::ClassOf(o) != keyClass || eng::OuterOf(eng::OuterOf(o)) != legend) return true;
                Obj icon = eng::ReadObj(o, "PrimaryIcon");
                if (icon && eng::ObjName(icon) == "keyboard_t" && !anchor) anchor = o;
                return true;
            });
        }
        if (!anchor) return;
        if (!column) column = eng::ReadObj(eng::ReadObj(anchor, "Slot"), "Parent");
        if (!column || !KeepListSize(column)) return;
        Obj row = NewUserWidget("WBP_KeyRow_C");
        if (!row || !column) return;
        if (Obj icon = IconTexture(h.icon)) eng::WriteBytes(row, "PrimaryIcon", &icon, sizeof icon);
        eng::WriteBool(row, "bHasModifier", !h.secondIcon.empty());
        if (Obj second = h.secondIcon.empty() ? nullptr : IconTexture(h.secondIcon)) eng::WriteBytes(row, "OptionalIcon", &second, sizeof second);
        // The text's one reference moves into the row's DesiredText (read by the row's PreConstruct).
        const eng::Params text = eng::MakeText(h.label);
        size_t size = 0;
        const uint8_t* ftext = text.Return(&size);
        if (ftext && size == 16) eng::WriteBytes(row, "DesiredText", ftext, size);
        if (!InsertAfter(column, anchor, row)) return;
        if (Obj actionText = eng::ReadObj(row, "ActionText")) ui::widgets::SetText(actionText, h.label);
        h.row = eng::MakeWeak(row);
        anchor = row;
        hostlog::Info("editor: hotkey row '" + h.label + "' added to the key list");
    }
}

// --- plugin tabs -----------------------------------------------------------------------------------------------------
// The editor's left panel (W_MapEditor_C, measured 2026-10-30): four tab buttons, WBP_SimpleIconButton_C named
// WBP_ContentBrowserButton, WBP_ObjectDetailsButton, WBP_WorldSettingsButton and WBP_OutlinerButton, side by side in
// one HorizontalBox, over WS_Tabs, a WidgetSwitcher of their four pages (W_Categories, W_Details, W_WorldSettings,
// W_Outliner). A plugin's tab is a button of the same kind after theirs and a page added to WS_Tabs; its button shows
// its page, theirs show the game's. Built again in each new editor (the handler changes when the editor reopens).
struct Tab {
    int owner = -1;
    std::string icon;
    eng::Weak editor, button, page;
    Obj handlerSeen = nullptr;
    bool wasPressed = false, shownOpen = false, openRequested = false, removed = false;
};
std::vector<Tab> gTabs;
const char* const kGameTabButtons[] = {"WBP_ContentBrowserButton", "WBP_ObjectDetailsButton", "WBP_WorldSettingsButton",
                                       "WBP_OutlinerButton", "WBP_TubeSplineButton", "WBP_CameraPathsButton"};   // (the last two: 0.4.3)

// A game button released while the mouse is still on it: a click (polled, as the leaderboard's tab is).
bool TabReleased(Obj button, bool* wasPressed) {
    Obj hit = button ? eng::ReadObj(button, "HitBox") : nullptr;
    if (!hit) return false;
    const bool pressed = eng::Call(hit, "IsPressed").ReturnBool();
    const bool clicked = *wasPressed && !pressed && eng::Call(hit, "IsHovered").ReturnBool();
    *wasPressed = pressed;
    return clicked;
}

struct SlateChildSize {
    float value;
    uint8_t rule;
};

bool BuildTab(Tab& t, Obj ed) {
    Obj switcher = eng::ReadObj(ed, "WS_Tabs"), theirs = eng::ReadObj(ed, "WBP_OutlinerButton");
    Obj tree = eng::ReadObj(ed, "WidgetTree");
    // The row of tab buttons: since the game's 0.4.3 update each button sits in a cell of its own (a VerticalBox
    // "Dock...CaptionCell", the button over its caption) in that row (measured), before it straight in the row. So the
    // row is the first HorizontalBox above the button, and the button's cell is what its slot looks are copied from.
    static Obj hboxClass = nullptr;
    if (!hboxClass) hboxClass = eng::FindClass("HorizontalBox");
    Obj cell = theirs, row = theirs ? eng::Call(theirs, "GetParent").ReturnObj() : nullptr;
    for (int up = 0; row && !eng::IsA(row, hboxClass) && up < 3; ++up) {
        cell = row;
        row = eng::Call(row, "GetParent").ReturnObj();
    }
    if (!switcher || !row || !eng::IsA(row, hboxClass) || !tree) return false;
    Obj button = NewUserWidget("WBP_SimpleIconButton_C");
    if (!button) return false;
    // looks as the outliner's button does (copied before it's built: its PreConstruct reads them)
    const struct {
        const char* name;
        size_t size;
    } looks[] = {{"In User Specified Scale", 4}, {"bShowBackground", 1}, {"bOnWhite", 1}, {"InactiveBG", 16}, {"InactiveFG", 16},
                 {"BrandColor", 20},          {"LightGrey", 20},      {"GreyText", 20}};
    for (const auto& look : looks) {
        uint8_t bytes[32];
        if (eng::ReadBytes(theirs, look.name, bytes, look.size)) eng::WriteBytes(button, look.name, bytes, look.size);
    }
    Obj icon = IconTexture(t.icon);
    if (icon) eng::WriteBytes(button, "DesiredIcon", &icon, sizeof icon);
    Obj slot = eng::Call(row, "AddChildToHorizontalBox", button).ReturnObj();
    if (!slot) return false;
    if (Obj theirSlot = eng::ReadObj(cell, "Slot")) {
        w::Margin padding{};
        SlateChildSize size{};
        uint8_t h = 0, v = 0;
        if (eng::ReadBytes(theirSlot, "Padding", &padding, sizeof padding)) eng::Call(slot, "SetPadding", padding);
        if (eng::ReadBytes(theirSlot, "Size", &size, sizeof size)) eng::Call(slot, "SetSize", size);
        if (eng::ReadBytes(theirSlot, "HorizontalAlignment", &h, 1)) eng::Call(slot, "SetHorizontalAlignment", h);
        if (eng::ReadBytes(theirSlot, "VerticalAlignment", &v, 1)) eng::Call(slot, "SetVerticalAlignment", v);
    }
    if (icon) eng::Call(button, "UpdateIcon", icon);
    eng::Call(button, "SetIsActive", uint8_t{0});
    Obj page = w::Spawn("VerticalBox", tree);
    if (!page || !w::AddChild(switcher, page)) {
        eng::Call(button, "RemoveFromParent");
        return false;
    }
    t.editor = eng::MakeWeak(ed);
    t.button = eng::MakeWeak(button);
    t.page = eng::MakeWeak(page);
    t.handlerSeen = Handler();
    t.wasPressed = t.shownOpen = false;
    hostlog::Info("editor: plugin tab added to the left panel (page " +
                  std::to_string(eng::Call(switcher, "GetChildIndex", page).ReturnAs<int32_t>(-1)) + ")");
    return true;
}

void KeepTabs() {
    Obj ed = nullptr;
    bool looked = false;
    for (auto& t : gTabs) {
        if (t.removed) continue;
        Obj page = eng::Get(t.page), button = eng::Get(t.button);
        if (!page || !button || !eng::Get(t.editor) || t.handlerSeen != Handler()) {
            if (Obj old = eng::Get(t.button)) eng::Call(old, "RemoveFromParent");
            if (Obj old = eng::Get(t.page)) eng::Call(old, "RemoveFromParent");
            t.button = t.page = t.editor = {};
            if (!looked) {
                ed = Live("W_MapEditor_C");
                looked = true;
            }
            if (!ed || !BuildTab(t, ed)) continue;
            page = eng::Get(t.page);
            button = eng::Get(t.button);
        }
        Obj switcher = eng::ReadObj(eng::Get(t.editor), "WS_Tabs");
        if (!switcher) continue;
        const int32_t index = eng::Call(switcher, "GetChildIndex", page).ReturnAs<int32_t>(-1);
        if (index < 0) continue;
        if (TabReleased(button, &t.wasPressed) || t.openRequested) {
            t.openRequested = false;
            eng::Call(switcher, "SetActiveWidgetIndex", index);
            for (const char* name : kGameTabButtons)
                if (Obj theirs = eng::ReadObj(eng::Get(t.editor), name)) eng::Call(theirs, "SetIsActive", uint8_t{0});
        }
        const bool open = eng::Call(switcher, "GetActiveWidgetIndex").ReturnAs<int32_t>(-1) == index;
        if (open != t.shownOpen) {
            eng::Call(button, "SetIsActive", static_cast<uint8_t>(open));
            t.shownOpen = open;
        }
    }
}

}  // namespace

int AddTab(int owner, const std::string& icon) {
    Tab t;
    t.owner = owner;
    t.icon = icon;
    gTabs.push_back(t);
    return static_cast<int>(gTabs.size()) - 1;
}

eng::Obj TabPage(int tab) {
    if (tab < 0 || tab >= static_cast<int>(gTabs.size()) || gTabs[static_cast<size_t>(tab)].removed) return nullptr;
    const Tab& t = gTabs[static_cast<size_t>(tab)];
    return t.handlerSeen == Handler() ? eng::Get(t.page) : nullptr;
}

bool TabOpen(int tab) {
    return tab >= 0 && tab < static_cast<int>(gTabs.size()) && !gTabs[static_cast<size_t>(tab)].removed &&
           gTabs[static_cast<size_t>(tab)].shownOpen && Open();
}

void OpenTab(int tab) {
    if (tab >= 0 && tab < static_cast<int>(gTabs.size())) gTabs[static_cast<size_t>(tab)].openRequested = true;
}

bool TabTapped(eng::Obj button) {
    for (auto& t : gTabs)
        if (!t.removed && button && eng::Get(t.button) == button) {
            t.openRequested = true;
            return true;
        }
    return false;
}


// Each plugin gets every click once, from where it last read (a click before it first asked counts too, as long as it is
// among the last kMaxClicks).
bool NextClick(Click* out) {
    uint64_t& read = gClicksRead[plugins::Current()];
    for (const auto& [n, c] : gClicks)
        if (n > read) {
            read = n;
            *out = c;
            return true;
        }
    return false;
}

// --- pieces not drawn --------------------------------------------------------------------------------------------------
namespace {
struct HiddenPart {
    eng::Weak component;
    int owner;
};
std::vector<HiddenPart> gHiddenParts;

// The pieces of the map: the editor's, or during a test run the same editor's (its handler stays alive under the
// ball's run, and the run plays on those very actors: see HideByMaterial). With no editor at all, a map raced as a
// workshop map (Map_TrackUGCPlayback, also a local map opened by Tracks::OpenLocal): there the map's pieces are
// spawned as actors of the race's own level, BP_BaseItem_C and its subclasses (MP_Cone_C, ..., measured), with no
// editor handler listing them, so they are every such actor in the player's level.
std::vector<Obj> PieceActors() {
    Obj controller = game::PlayerController();
    Obj level = controller ? eng::OuterOf(controller) : nullptr;
    Obj h = Handler();
    // The last editor's handler only while it is in this level (handler -> pawn -> level): not one left from an
    // editor closed before this map opened.
    if (!h) h = eng::Get(gLastHandler);
    if (h && level && eng::OuterOf(eng::OuterOf(h)) != level) h = nullptr;
    // In the editor (not its test run) through AllActors, as every other editor function: since the game's 0.4.3
    // update most pieces are dormant (no actor, so nothing here to hide) until materialized, which it does while a
    // plugin's code runs. During a test run the handler's list is read as it is, the run's world left alone.
    if (h && h == Handler() && Editing()) return AllActors();
    if (h) return eng::ReadObjArray(h, "AllActors");
    std::vector<Obj> out;
    if (!level || eng::ObjName(eng::OuterOf(level)) != "Map_TrackUGCPlayback") return out;
    // In a race only on the player's own never-published map: a live workshop map's pieces stay drawn.
    if (std::string why; !race::OwnUnpublishedMapHere(&why)) {
        static std::string refusedFor;
        if (why != refusedFor) {
            refusedFor = why;
            hostlog::Warn("editor: HideByMaterial refused in this race: " + why + " (only on the player's own never-published maps)");
        }
        return out;
    }
    static eng::Weak baseClass;
    if (!eng::Get(baseClass)) baseClass = eng::MakeWeak(eng::FindClass("BP_BaseItem_C"));
    Obj base = eng::Get(baseClass);
    if (!base) return out;
    std::unordered_map<Obj, bool> isPiece;      // by class
    eng::ForEachObject([&](Obj o) {
        if (eng::OuterOf(o) != level) return true;
        Obj cls = eng::ClassOf(o);
        auto it = isPiece.find(cls);
        if (it == isPiece.end()) it = isPiece.emplace(cls, eng::IsA(o, base)).first;
        if (it->second && !eng::IsDefaultObject(o)) out.push_back(o);
        return true;
    });
    return out;
}

// "/Game/A/B/M_X" or "/Game/A/B/M_X.M_X": the object path PathOf gives ("/Game/A/B/M_X.M_X").
std::string FullObjectPath(const std::string& path) {
    if (path.find('.') != std::string::npos) return path;
    const size_t slash = path.find_last_of('/');
    return path + "." + path.substr(slash == std::string::npos ? 0 : slash + 1);
}
}  // namespace

int HideByMaterial(int owner, const std::string& materialPath) {
    if (materialPath.empty()) return 0;
    const std::string want = FullObjectPath(materialPath);
    const auto actors = PieceActors();
    if (actors.empty()) return 0;
    const ULONGLONG t0 = GetTickCount64();
    std::unordered_set<Obj> pieces(actors.begin(), actors.end());
    // Every primitive component of a piece, found in one pass over the object array (a component's outer is its
    // actor) instead of one K2_GetComponentsByClass call per piece.
    static eng::Weak primitiveClass;
    if (!eng::Get(primitiveClass)) primitiveClass = eng::MakeWeak(eng::FindClass("PrimitiveComponent"));
    Obj primitive = eng::Get(primitiveClass);
    if (!primitive) return 0;
    std::unordered_map<Obj, bool> isPrimitive;      // by class
    std::vector<Obj> components;
    eng::ForEachObject([&](Obj o) {
        if (!pieces.count(eng::OuterOf(o))) return true;
        Obj cls = eng::ClassOf(o);
        auto it = isPrimitive.find(cls);
        if (it == isPrimitive.end()) it = isPrimitive.emplace(cls, eng::IsA(o, primitive)).first;
        if (it->second && !eng::IsDefaultObject(o)) components.push_back(o);
        return true;
    });
    // A material matches if it, or a material instance's parent (and its parent, ...), is the one asked for.
    std::unordered_map<Obj, bool> matches;
    auto matching = [&](Obj m) {
        if (!m) return false;
        auto it = matches.find(m);
        if (it != matches.end()) return it->second;
        bool found = false;
        int depth = 0;
        for (Obj cur = m; cur && !found && depth < 16; ++depth) {
            found = eng::PathOf(cur) == want;
            cur = eng::FindProp(eng::ClassOf(cur), "Parent") ? eng::ReadObj(cur, "Parent") : nullptr;
        }
        return matches[m] = found;
    };
    std::erase_if(gHiddenParts, [](const HiddenPart& h) { return !eng::Get(h.component); });
    std::unordered_set<Obj> hiddenSet;
    for (const auto& h : gHiddenParts) hiddenSet.insert(eng::Get(h.component));
    if (components.empty()) return 0;
    Obj fnCount = eng::FunctionOn(components.front(), "GetNumMaterials");
    Obj fnMaterial = eng::FunctionOn(components.front(), "GetMaterial");
    Obj fnHide = eng::FunctionOn(components.front(), "SetHiddenInGame");
    if (!fnCount || !fnMaterial || !fnHide) return 0;
    eng::Params count(fnCount), material(fnMaterial), hide(fnHide);     // one buffer each, reused for every call
    hide.SetArg(0, uint8_t{1});         // hidden in game
    hide.SetArg(1, uint8_t{0});         // not propagated: each component is judged by its own materials
    std::unordered_set<Obj> hiddenPieces;
    int newlyHidden = 0;
    for (Obj c : components) {
        if (hiddenSet.count(c)) {
            hiddenPieces.insert(eng::OuterOf(c));
            continue;
        }
        if (!eng::Invoke(c, count)) continue;
        const int32_t n = count.ReturnAs<int32_t>();
        bool hit = false;
        for (int32_t i = 0; i < n && i < 64 && !hit; ++i) {
            material.SetArg(0, i);
            if (eng::Invoke(c, material)) hit = matching(material.ReturnObj());
        }
        if (!hit) continue;
        bool already = false;           // hidden by the game itself: left alone, and not shown again by ShowAll
        eng::ReadBool(c, "bHiddenInGame", &already);
        if (!already) {
            eng::Invoke(c, hide);
            gHiddenParts.push_back({eng::MakeWeak(c), owner});
            hiddenSet.insert(c);
            ++newlyHidden;
        }
        hiddenPieces.insert(eng::OuterOf(c));
    }
    hostlog::Info("editor: hid " + std::to_string(newlyHidden) + " components (" + std::to_string(hiddenPieces.size()) + " of " +
                  std::to_string(actors.size()) + " pieces, " + std::to_string(components.size()) + " components looked at) using " + want +
                  " in " + std::to_string(GetTickCount64() - t0) + " ms" + (Handler() ? "" : eng::Get(gLastHandler) ? " (not in the editor: a test run)" : " (a race of the map)"));
    return static_cast<int>(hiddenPieces.size());
}

int ShowAll(int owner) {
    int shown = 0;
    for (auto it = gHiddenParts.begin(); it != gHiddenParts.end();) {
        if (owner >= 0 && it->owner != owner) {
            ++it;
            continue;
        }
        if (Obj c = eng::Get(it->component)) {
            eng::Call(c, "SetHiddenInGame", uint8_t{0}, uint8_t{0});
            ++shown;
        }
        it = gHiddenParts.erase(it);
    }
    if (shown) hostlog::Info("editor: showed " + std::to_string(shown) + " hidden components again");
    return shown;
}

int HiddenCount() {
    int n = 0;
    for (const auto& h : gHiddenParts) n += eng::Get(h.component) != nullptr;
    return n;
}

std::vector<int> Pieces() {
    std::vector<int> ids;
    for (Obj a : AllActors()) ids.push_back(IdOf(a));
    return ids;
}

std::string PieceClass(int id) {
    Obj a = Resolve(id);
    return a ? eng::ObjName(eng::ClassOf(a)) : "";
}

// The name of the map open in the editor: the game instance's CurrentUGCLevelName (the name in the editor's header).
std::string MapName() {
    Obj controller = game::PlayerController();
    Obj instance = controller ? eng::Call(eng::FindCdo("GameplayStatics"), "GetGameInstance", controller).ReturnObj() : nullptr;
    const eng::Prop p = instance ? eng::FindProp(eng::ClassOf(instance), "CurrentUGCLevelName") : eng::Prop{};
    return p && eng::KindOf(p) == "StrProperty" ? eng::ReadFString(instance + p.offset) : "";
}

// A text box of the game has keyboard focus (the map name, a transform box, a search): keys are being typed.
// Whether one of the game's text boxes has the keyboard. Finding them means going through every object (measured:
// scanning all ~80,000 four times on each call cost a plugin that asks every frame 8-19 ms a frame), so the boxes are
// found once and then again at most every 2 seconds (or in a new map), and each call only asks those; the answer is
// kept for 4 ms (the rest of the frame).
bool Typing() {
    static std::vector<eng::Weak> boxes;
    static double scanned = -100, askedAt = -1;
    static int scannedGeneration = -1;
    static bool typing = false;
    const double now = game::Seconds();
    if (now - askedAt < 0.004) return typing;       // asked again within the frame
    askedAt = now;
    if (now - scanned > 2 || scannedGeneration != game::Generation()) {
        scanned = now;
        scannedGeneration = game::Generation();
        boxes.clear();
        Obj classes[4] = {eng::FindClass("EditableText"), eng::FindClass("EditableTextBox"), eng::FindClass("MultiLineEditableText"),
                          eng::FindClass("MultiLineEditableTextBox")};
        eng::ForEachObject([&](Obj o) {
            Obj cls = eng::ClassOf(o);
            for (Obj c : classes)
                if (c && cls == c && !eng::IsDefaultObject(o)) {
                    boxes.push_back(eng::MakeWeak(o));
                    break;
                }
            return true;
        });
    }
    typing = false;
    for (const auto& weak : boxes)
        if (Obj box = eng::Get(weak))
            if (eng::Call(box, "HasKeyboardFocus").ReturnBool()) {
                typing = true;
                break;
            }
    return typing;
}

int AddToolbarChoice(int owner, const std::string& icon, const std::vector<std::string>& options, int selected) {
    ToolbarChoice c;
    c.owner = owner;
    c.icon = icon;
    c.options = options;
    c.selected = selected >= 0 && selected < static_cast<int>(options.size()) ? selected : 0;
    gChoices.push_back(c);
    return static_cast<int>(gChoices.size() - 1);
}

// A plugin reads and sets only its own choices.
int ToolbarChoiceSelected(int choice) {
    return choice >= 0 && choice < static_cast<int>(gChoices.size()) && !gChoices[choice].removed &&
                   gChoices[choice].owner == plugins::Current()
               ? gChoices[choice].selected
               : -1;
}

void SetToolbarChoiceSelected(int choice, int selected) {
    if (choice < 0 || choice >= static_cast<int>(gChoices.size()) || gChoices[choice].removed ||
        gChoices[choice].owner != plugins::Current())
        return;
    ToolbarChoice& c = gChoices[choice];
    if (selected >= 0 && selected < static_cast<int>(c.options.size())) c.selected = selected;
}

void AddHotkey(int owner, const std::string& icon, const std::string& label, const std::string& secondIcon) {
    Hotkey h;
    h.owner = owner;
    h.icon = icon;
    h.secondIcon = secondIcon;
    h.label = label;
    gHotkeys.push_back(h);
}

// --- the budget's limit ---------------------------------------------------------------------------------------------------
// The level editor read its limit from its developer settings (USKGMLEDeveloperSettings, whose default object holds
// the project's values: MaximumMapBudget 300, read in game), so the limit is changed there; the game's own is kept to
// give back. Since the game's 2026-10-06 update the editor has no piece budget, so the limit no longer stops anything.
int gGameBudgetLimit = -1, gBudgetOwner = -1;

Obj BudgetSettings() { return eng::FindCdo("SKGMLEDeveloperSettings"); }

int BudgetLimit() {
    int32_t limit = -1;
    Obj settings = BudgetSettings();
    return settings && eng::ReadBytes(settings, "MaximumMapBudget", &limit, sizeof limit) ? limit : -1;
}

// The pieces' BudgetCost added up (1 each, checkpoints 0). The game counted it as AllocatedBudget until its 2026-10-06
// update removed the budget; that now stays 0 (measured), so it is counted here.
int BudgetUsed() {
    if (!Handler()) return -1;
    int sum = 0;
    for (Obj a : AllActors()) {
        int32_t cost = 0;
        if (a && eng::FindProp(eng::ClassOf(a), "BudgetCost") && eng::ReadBytes(a, "BudgetCost", &cost, sizeof cost)) sum += cost;
    }
    return sum;
}

bool SetBudgetLimit(int owner, int limit) {
    Obj settings = BudgetSettings();
    if (!settings) return false;
    if (gGameBudgetLimit < 0) gGameBudgetLimit = BudgetLimit();
    if (gGameBudgetLimit < 0) return false;
    const int32_t value = limit > 0 ? limit : gGameBudgetLimit;
    if (!eng::WriteBytes(settings, "MaximumMapBudget", &value, sizeof value)) return false;
    gBudgetOwner = limit > 0 ? owner : -1;
    hostlog::Info("editor: piece budget limit " + std::to_string(value) + (limit > 0 ? "" : " (the game's own)"));
    return true;
}

void RemoveOwner(int owner) {
    gClicksRead.erase(owner);
    if (owner == gBudgetOwner) SetBudgetLimit(owner, 0);
    ShowAll(owner);
    for (auto& c : gChoices)
        if (c.owner == owner && !c.removed) {
            if (Obj w = eng::Get(c.widget)) eng::Call(w, "RemoveFromParent");
            c.removed = true;
        }
    for (auto& h : gHotkeys)
        if (h.owner == owner && !h.removed) {
            if (Obj r = eng::Get(h.row)) eng::Call(r, "RemoveFromParent");
            h.removed = true;
        }
    for (auto& t : gTabs)
        if (t.owner == owner && !t.removed) {
            for (eng::Weak* weak : {&t.button, &t.page})
                if (Obj o = eng::Get(*weak)) eng::Call(o, "RemoveFromParent");
            t.removed = true;
        }
}

std::string PiecesStatus() {
    std::string s;
    for (Obj a : AllActors()) {
        Vec3 l = eng::Call(a, "K2_GetActorLocation").ReturnAs<Vec3>();
        Obj parent = eng::Call(a, "GetAttachParentActor").ReturnObj();
        char buf[200];
        std::snprintf(buf, sizeof buf, " [%d %s at %.1f,%.1f,%.1f parent %s]", IdOf(a), eng::ObjName(a).c_str(), l.x, l.y, l.z,
                      parent ? (std::to_string(IdOf(parent)) + " " + eng::ObjName(parent)).c_str() : "none");
        s += buf;
    }
    return "pieces:" + s;
}

bool CallHandlerBool(const std::string& function, bool value) {
    Obj handler = Handler();
    if (!handler || !eng::FindFunction(eng::ClassOf(handler), function)) return false;
    eng::Params p(eng::FunctionOn(handler, function.c_str()));
    p.SetArg(0, static_cast<uint8_t>(value ? 1 : 0));
    return eng::Invoke(handler, p);
}

bool CallHandler(const std::string& function) { return Handler() && eng::Call(Handler(), function.c_str()).Invoked(); }

std::string Status() {
    std::string s = std::string("editor=") + (Open() ? "open" : "closed");
    if (!Open()) return s;
    const auto ids = Selection();
    s += " pieces=" + std::to_string(AllActors().size()) + " selected=" + std::to_string(ids.size());
    {
        const Vec3 cam = eng::Call(Pawn(), "K2_GetActorLocation").ReturnAs<Vec3>(), f = ViewForward();
        char where[160];
        std::snprintf(where, sizeof where, " camera=%.1f,%.1f,%.1f forward=%.3f,%.3f,%.3f spawn=%.1f,%.1f,%.1f", cam.x, cam.y, cam.z, f.x, f.y, f.z,
                      cam.x + kPlacementDistance * f.x, cam.y + kPlacementDistance * f.y, cam.z + kPlacementDistance * f.z + kPlacementDrop);
        s += where;
        eng::Params p(eng::FunctionOn(Handler(), "GetSelectionTransform"));   // the editor's own pivot (the gizmo)
        eng::Invoke(Handler(), p);
        const uint8_t* t = p.Get("OutTransform");
        const int at = eng::NestedOffset(eng::FindClass("SKGMLEHandlerComponent") ? eng::StructOf(eng::FindProp(p.Fn(), "OutTransform")) : nullptr, {"Translation"});
        if (t && at >= 0 && p.ReturnBool()) {
            Vec3 pivot;
            std::memcpy(&pivot, t + at, sizeof pivot);
            char buf[96];
            std::snprintf(buf, sizeof buf, " pivot=%.1f,%.1f,%.1f", pivot.x, pivot.y, pivot.z);
            s += buf;
        }
    }
    const auto boxes = TransformBoxes();
    for (size_t i = 0; i < boxes.size(); ++i)
        if (boxes[i] && eng::Call(boxes[i], "HasKeyboardFocus").ReturnBool()) s += " focus=box" + std::to_string(i);
    for (int id : ids) {
        Vec3 l;
        Rot r;
        Location(id, &l);
        Rotation(id, &r);
        char buf[160];
        std::snprintf(buf, sizeof buf, " [%d %s at %.3f,%.3f,%.3f rot %.3f,%.3f,%.3f]", id, eng::ObjName(Resolve(id)).c_str(), l.x, l.y, l.z,
                      r.pitch, r.yaw, r.roll);
        s += buf;
    }
    return s;
}

void SetWatchingClicks(bool on) { gWatchingClicks = on; }
int HistoryMoves() { return gHistoryMoves; }

}  // namespace editor
