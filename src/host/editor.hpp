// The track editor (Map_LevelEditorMain), measured on this build:
//   * the editor pawn (P_LevelEditorPawn_C) holds the SKG level editor handler in its SKGMLEHandler property. The
//     handler's AllActors array lists every piece; GetSelection returns the selection; CopySelection + Paste(at the
//     copied location) duplicates; Deselect + GrabWithNotifications selects. The handler keeps its own copy of the
//     selection's transform (the gizmo pivot): after pieces are moved from outside, the selection is selected again
//     so that copy matches.
//   * a palette tile spawns its piece at pawn location + 150 x view direction + (0, 0, -300) (measured at two view
//     angles, exact); that is how placements are told apart from pastes and duplicates.
//   * the details panel is a W_Details_C whose WS_Details switcher shows its second child (a VerticalBox: the
//     transform header, W_Transform, the paint section) while something is selected. W_Transform holds W_Location,
//     W_Rotation and W_Scale, each with three ValidatedTextEntry boxes VTE_Axis1..3 around an EditableText.
//   * the piece budget (the header's bar) is the handler's AllocatedBudget; opening a saved map leaves it at 0, so the
//     host has the handler count it again (InitializeBudget) whenever it differs from the pieces' BudgetCost.
//   * nothing here changes the selection while the left button is down: that ends the drag the press began.
// Pieces are identified by their object-array slot; an id stops resolving when the piece is deleted.
// Game thread only.
#pragma once
#include <unordered_map>
#include <functional>
#include <vector>

#include "engine.hpp"

namespace editor {

struct Vec3 {
    double x = 0, y = 0, z = 0;
};
struct Rot {                            // FRotator's order in memory
    double pitch = 0, yaw = 0, roll = 0;
};

void Frame();                           // after game::Frame
void PiecesChanged();                   // something outside the host's own calls changed the pieces (a console command)
void BeforeHistoryWrite();              // before a console command writes the editor's history: a held plugin step closed
void AfterPlugins();                    // after plugins::Frame: a plugin's undo step left open is closed
void AfterCallback();                   // a plugin callback returned: an undo step it left open is closed
void CloseStepOf(int owner);            // a plugin stopped or unloaded: its open undo step is closed
bool Open();                            // the track editor is running

std::vector<int> Selection();
std::vector<int> Placed();              // pieces placed from the palette this frame
bool Location(int id, Vec3* out);
bool Rotation(int id, Rot* out);
bool SetLocation(int id, const Vec3& location);
bool CanRecolorMaterial(const std::string& original, const std::string& paletteMaterial);
bool RecolorPiece(int id, const std::string& original, const std::string& paletteMaterial);
bool SetRotation(int id, const Rot& rotation);
bool Scale(int id, Vec3* out);
// New pieces, made the way the editor pastes (one Server_SpawnActorPaste: one step of its undo history). Each class
// is a class path ("/Game/.../BP_Track_Short1.BP_Track_Short1_C"); a piece's transform is where it goes in the world.
// With `drop`, the pieces fall the last few metres into place one after another (moved directly, so the history and
// the saved map only ever see where they land). Returns the new pieces, or none if any class can't be loaded.
struct Spawn {
    std::string classPath;
    Vec3 location;
    Rot rotation;
    Vec3 scale{1, 1, 1};
};
// `remove`: pieces deleted in the same step of the history (ReplacePieces), before the new ones are made.
std::vector<int> SpawnPieces(const std::vector<Spawn>& pieces, bool drop, const std::vector<int>& remove = {});
std::vector<int> PlacePieces(const std::vector<Spawn>& pieces, const std::vector<std::string>& materials, const std::string& group = "");
// The editor's own undo and redo (its handler's, as Ctrl+Z and Ctrl+Y do); false outside the editor.
bool Undo();
bool BeginUndoStep(const std::string& description);
bool SetMaterial(int id, const std::string& materialPath, int slot);
std::string SelectionGroupName();
std::string MaterialName(int id, int slot);
std::string ItemName(int id);              // the piece's own name (0.4.3), or ""
std::string CurveData(int id);             // a Mesh Curve piece's SplineData JSON, or ""
std::string CurvePoints(int id);           // a Mesh Curve piece's points in the world (JSON), or ""
std::string Sockets(int id);               // a piece's named points (mesh sockets) in the world (JSON)
std::vector<std::string> PaletteMaterials();
std::string GreyTexture(const std::string& texturePath, bool bumps);
bool NameSelectionGroup(const std::string& name);
bool GroupSelection(const std::string& name);
void EndUndoStep();
bool StepOpen();
int HistoryMoves();
// While set, every undo and redo the editor runs (Ctrl+Z / Ctrl+Y, its buttons, a plugin) is first offered to it;
// when it returns true the editor's own step is skipped (Create Together sends a joiner's steps to the host).
uintptr_t UndoOriginalRva(bool redo);   // test: the game's own Undo / Redo entry, as an offset in the exe
eng::Obj OwnHandler();                  // the local player's editor handler (their pawn's), or null
void SetHistoryRedirect(std::function<bool(bool redo)> redirect);
// Editing together (a listen server or its client): pieces are then moved only through the editor's replicated path
// (Server_SetActorTransforms), and SpawnPieces never drops them in.
void SetNetworked(bool on);
// A client of a session: placing, duplicating and turning pieces from a plugin are refused (the host's paste answers
// later, and a chain of moves would read stale positions); `tell` hears what was refused.
void SetJoiner(bool on);
void SetJoinerRefused(std::function<void(const std::string&)> tell);
// Each piece's replicated state as a number, to tell which pieces a native change touched.
using PieceSnapshot = std::unordered_map<eng::Obj, uint64_t>;
PieceSnapshot SnapshotPieces();
// After every undo / redo the editor runs, with the pieces as they were before it (empty when not editing together).
void SetAfterHistoryStep(std::function<void(const PieceSnapshot&)> after);
void WakePieces(const PieceSnapshot* before = nullptr);   // replication woken: the changed pieces' (or every piece's)
std::string WakeStatus();
void SetRefreshBreakdown(bool on);          // test: log each held UI refresh (function, count, time)
bool Networked();          // undo and redo steps the editor has run, however they were started (counted from 0)
bool Redo();
Vec3 ViewForward();
// Where a piece's middle (its bounds' centre) is on screen, in the units of window offsets and the mouse position
// (the viewport's widget units, top left 0,0). False if it isn't in front of the camera.
bool ScreenPosition(int id, double* x, double* y);
// The editor's selection outline on a piece, as the game draws it for a selected one (read from BP_BaseItem: its Main
// mesh renders custom depth with stencil 1), without selecting it. Selecting or deselecting it resets it.
bool SetOutline(int id, bool on);

// Selects exactly these pieces (the editor's own selection, with its pivot and highlighting).
void Select(const std::vector<int>& ids);
// While held (calls nest), the UI's refreshes on the editor's change broadcasts are queued and each distinct one runs
// once when the last hold ends: a paste or selection of many pieces otherwise rebuilds the Details panel per piece.
void HoldRefreshes(bool on);
// Moves the selection and its pivot (the gizmo) by an offset, in one call. False with nothing selected.
bool MoveSelection(const Vec3& by);
// Copies the selection and pastes it in place; the copies are left selected (by the paste, measured) and returned.
std::vector<int> DuplicateSelection();
// Turns pieces about `center` by the given degrees around the world X, Y and Z axes (X first, then Y, then Z).
void RotatePieces(const std::vector<int>& ids, const Vec3& center, double degreesX, double degreesY, double degreesZ);

// Behaviour the host runs while a plugin has it switched on.
void SetWatchingClicks(bool on);   // test: off leaves every click on the world entirely to the game (no Click records)
void SetTabCycling(bool on);            // Tab / Shift+Tab move between the nine transform boxes
void SetRotateAroundCenter(bool on);    // rotating two or more pieces turns them about their centre
// How rotating two or more pieces works: as the editor does (about the last selected piece), about the selection's
// centre, or mirrored (each piece turns in place, the two sides of the centre opposite ways, as mirror images).
constexpr int kRotateDefault = 0, kRotateAroundCenter = 1, kRotateMirrored = 2;
void SetRotateMode(int mode);
int RotateMode();

// Clicks on the world (not on the UI), from the editor pawn's own click events, oldest first.
constexpr int kClickShift = 1, kClickCtrl = 2, kClickAlt = 4, kClickOnGizmo = 8;
struct Click {
    int piece = -1;                     // the piece under the cursor, or -1
    int modifiers = 0;                  // kClick* bits: the keys held, and whether the click was on the gizmo
    bool wasSelected = false;           // the piece was selected before the game handled the click
};
bool NextClick(Click* out);

std::vector<int> Pieces();              // every piece of the map
std::string PieceClass(int id);         // its class name ("BP_Ramp_Curve1_C"), or ""
// Pieces not drawn, their collision untouched (a component hidden in game gets no render proxy; its physics body
// stays). HideByMaterial hides every primitive component of a placed piece that uses the material (a material path,
// or any material instance whose parent chain reaches it) in any slot, in the editor, during its test run (the run
// plays on the editor's own piece actors) and in a race of a map as a workshop map (its pieces are actors of the race's
// own level, Map_TrackUGCPlayback), and returns how many pieces have such a component hidden. Pieces spawned
// later (another map, a paste) are drawn until it is called again. ShowAll shows what `owner` hid (-1: everyone's)
// and returns how many components; what a plugin hid is shown again when it stops.
int HideByMaterial(int owner, const std::string& materialPath);
int ShowAll(int owner);
int HiddenCount();                      // test: components hidden by HideByMaterial that still exist
std::string MapName();                  // the map open in the editor, or "" before it has a name
bool Typing();                          // a text box of the game has keyboard focus

// A dropdown button in the editor's toolbar, after the world/local toggle, of the toolbar's own kind. `icon` is a
// game texture path ("/Game/...") or a PNG file. Returns its number.
int AddToolbarChoice(int owner, const std::string& icon, const std::vector<std::string>& options, int selected);
int ToolbarChoiceSelected(int choice);
void SetToolbarChoiceSelected(int choice, int selected);
// A row of the editor's key list: a key image (game texture path or PNG file) and what the key does.
// A row of the editor's key list: a key image (game texture path or PNG file) and what the key does; with a second
// image the row reads "first + second" (a modifier and a key or mouse button).
void AddHotkey(int owner, const std::string& icon, const std::string& label, const std::string& secondIcon = "");
void RemoveOwner(int owner);            // a plugin's toolbar choices and key rows, and its budget limit
// The map's piece budget: its limit (the level editor's MaximumMapBudget, read from the game: 300) and what the map
// uses (its pieces' BudgetCost added up, -1 outside the editor). SetBudgetLimit changes the limit for the session, for
// the plugin that set it; 0 gives the game's own back, as does the plugin stopping. The game has had no budget since
// its 2026-10-06 update, so the limit no longer stops anything.
int BudgetLimit();
int BudgetUsed();
bool SetBudgetLimit(int owner, int limit);
void ForceRotateContext(bool on);       // test hook: treat rotations as user rotations without a mouse drag

eng::Obj DetailsContainer();            // where plugin sections are added in the details panel, or null
// A plugin's tab in the editor's left panel: a button of the game's kind after its four, showing a page of the panel
// (built in each editor as it opens). AddTab returns its number; TabPage is the page a docked window builds into (null
// outside the editor); TabOpen whether its page is showing; OpenTab shows it.
int AddTab(int owner, const std::string& icon);
eng::Obj TabPage(int tab);
bool TabOpen(int tab);
void OpenTab(int tab);
bool TabTapped(eng::Obj button);         // test: a tap on a game button, opening the plugin tab it is
std::string Status();                   // for the test channel
std::string PiecesStatus();             // test: every piece with its attach parent
bool CallHandler(const std::string& function);   // test: a handler function without parameters
bool CallHandlerBool(const std::string& function, bool value);   // test: one with a single bool parameter

}  // namespace editor
