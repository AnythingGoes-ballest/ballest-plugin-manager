// The race HUD as elements a plugin can lay out: moved, resized, turned off or forced on, and kept that way while the
// game rebuilds or animates its widgets. Measured on the game (WBP_RaceUIManager and WBP_PlayerUI, read from their
// blueprints):
//   * WBP_RaceUIManager (the controller's CachedRaceUIManager) holds the race's own panels (header, medal row,
//     leaderboard in Menus_Root, countdown, ...) and WBP_PlayerUI, which holds the HUD proper (timer group, speed,
//     split, checkpoint counter, input display, ...).
//   * an element is a widget of those trees that is placed on a canvas, is a user widget (WBP_...), or is a panel the
//     designer named; its key is "RaceUI/<name>" or "PlayerUI/<name>". Menus, modals, towers and the first-time tips
//     (Menus_Root and names with Modal, Tower or FTU) are not elements, except the few HUD panels that live inside
//     them (header, medal row, countdown and leaderboard, taken from the race UI's variables). Plugin windows on
//     screen are elements too ("Window/<plugin>/<n>").
//   * moving uses the widget's slot (canvas position, or padding in a box or overlay), since the game's own
//     animations use the render transform (the speed display on a jump) and would undo a move made there; size uses
//     the render scale; off is render opacity 0 (the game still shows and hides it as it likes); on forces a widget
//     the game hides to be visible.
// Game thread only.
#pragma once
#include <string>
#include <vector>

namespace hud {

void Frame();                                   // after race::Frame

struct Element {
    std::string key, name, className, label;    // label: plugin windows' plugin name, else ""
    bool shown = false;                         // visible, with everything it sits in
    bool parentShown = false;                   // what it sits in is visible (it may be hidden for now, e.g. a split)
    float opacity = 1;                          // its render opacity (a layout's "off" is 0)
};
std::vector<Element> Elements();                // the race HUD on screen now; empty off track

constexpr int kNormal = 0, kOff = 1, kOn = 2;
// A layout for an element, kept (and applied again whenever the game resets it) until cleared; x and y add to where
// the game puts it, in pixels. `owner` is the plugin that set it last (-1: the test channel): RemoveOwner clears it,
// as it does that plugin's tints, blink and editing.
void SetLayout(const std::string& key, double x, double y, double scale, int mode, int owner = -1);
void ClearLayout(const std::string& key);       // back to the game's own
void SetEditing(bool on, int owner = -1);       // while on, elements laid out as off show faintly instead of not at all
void SetBlink(const std::string& key, int owner = -1);     // that element blinks (and shows even if the game hides it); "" none
// A named part of an element (a variable of its widget blueprint, e.g. the input display's "Key_Jump"), tinted;
// ResetPartColor gives it back its own colour.
bool SetPartColor(const std::string& key, const std::string& part, float r, float g, float b, float a, int owner = -1);
void ResetPartColor(const std::string& key, const std::string& part);

// The game's whole race UI (WBP_RaceUIManager: the HUD, the header, leaderboard and the race's menus) hidden while any
// plugin asks, for a view of the track with nothing over it: render opacity 0 and no clicks (so its buttons, such as
// "play", can't be pressed unseen). Re-applied while it lasts; put back when the last plugin lets go or stops.
void HideGame(int owner, bool hidden);
// Hides the track editor's own screens around a test run (header, menus, footer), keeping its race clock.
void HideEditor(int owner, bool hidden);
// The player's own ball and what's attached to it hidden (true) or given back (false), while any plugin wants it hidden.
void HideBall(int owner, bool hidden);
void FreezeBall(int owner, bool frozen);         // the player's ball: no input, no physics (given back as it was)
// The player's camera rolled by the sum of what plugins asked, in degrees (0: as the game has it); only the 3D view.
void RollCamera(int owner, double degrees);
// The player's steering mirrored left/right while any plugin asks: x of every move the ball gets is negated.
void MirrorSteering(int owner, bool mirrored);
void RemoveOwner(int owner);

}  // namespace hud
