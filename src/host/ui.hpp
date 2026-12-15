// Retained-mode UI for plugins. Plugins describe what they want (footer buttons, panels, windows of widgets) and
// keep those descriptions; the host builds them out of the game's own UMG widgets, keeps them in sync every
// frame, and rebuilds them whenever the game destroys them (menu rebuilt, map loaded). Plugin handles point at
// these descriptions, so they stay valid however often the game widgets behind them are replaced.
//
// Implementation: footer.cpp (the main menu / race footer), windows.cpp (windows anywhere on screen), both built
// from widgets.hpp. Game objects are only ever held as eng::Weak.
//
// The descriptions are the seam between plugins and the screen. A screen is whatever shows them: once a frame it
// draws footer::Buttons() and windows::All() as they are, and writes what the player did back into the same structs,
// where the API reads it: a button's clickPending (and hovered), a slider's value and dragging, a dropdown's selected
// and changedPending, a check box's checked and changedPending, a text input's typed, focused, submitted and
// submitPending (clearing the box when clearOnSubmit) and clearedPending; it shows a text input's pendingValue when
// valuePending is set. The game's screen is footer::Frame and windows::Frame (UMG, through reflection); the
// preview (tools/preview) is a second one that draws them in a browser, without the game. The eng::Weak members and
// the shown* bookkeeping belong to the game's screen.
#pragma once
#include <memory>
#include <string>

#include "manager.hpp"
#include <vector>

#include "engine.hpp"

namespace ui {

struct Color {
    float r, g, b, a;
};

// --- footer: entries in the game's own footer bar, and a panel above it --------------------------------------------
struct FooterButton {
    int owner = -1;
    std::string label;
    bool clickPending = false;          // set on click, cleared when the plugin reads it
    bool hovered = false;
    // live widgets and what they last showed
    eng::Weak button, text;
    std::string shownLabel;
    bool wasPressed = false, shownHover = false;
    Color normalColor{0.6f, 0.6f, 0.6f, 1};
    // What it opens is open (set by its owner each frame: the plugin manager's own while its window is): its words a
    // dimmer white than hovered, so the hover still shows (Lvcid).
    bool active = false, shownActive = false;
    // The hover's pop (a test, Lvcid 2026-10-10, after the game's own discord button): its words rise a little and
    // grow a touch while hovered; 0..1 along its way, and what was last shown.
    double pop = 0, shownPop = -1;
    manager::HoverEase popEase;         // the pop (the window's top bar hover)
    double unhoveredAt = -100;              // when the pointer last left it (a flickering hover doesn't sound again)
};

struct Panel {
    int owner = -1;
    std::string title;
    std::vector<std::string> lines;
    std::vector<std::unique_ptr<FooterButton>> buttons;     // a row under the title
    bool visible = false;
    // live widgets and what they last showed (rebuilt only when the title, lines or buttons actually change). The
    // panel is an on-screen widget of its own (host) in front of everything, not part of the game's menu.
    eng::Weak host, border, box;
    bool shownVisible = false, shownOnce = false;
    std::string shownTitle;
    std::vector<std::string> shownLines;
    size_t shownButtons = 0;
};

FooterButton* AddFooterButton(int owner, const std::string& label);
// An entry in the main menu's own list (under "play"), in the game's menu button: menubutton.cpp.
FooterButton* AddMenuButton(int owner, const std::string& label);
Panel* CreatePanel(int owner);
FooterButton* AddPanelButton(Panel* panel, const std::string& label);

// Everything a plugin made (footer entries, panels, windows) is taken off screen and forgotten. Only for a plugin
// whose script is gone (removed), since its handles are freed.
void RemoveOwner(int owner);
void HideOwner(int owner);              // a stopped plugin: its windows and panels are hidden, not freed

// --- windows: rows of widgets anywhere on screen, in any map --------------------------------------------------------
// A window's main area holds one or more views (groups of rows); one view is shown at a time. A plugin can clear a
// view and fill it again (a list that changes). Cleared widgets are retired, not freed: the plugin may still hold
// handles to them, and those stay valid but show nothing.
enum class Kind { Text, Button, IconButton, Slider, Dropdown, Space, TextArea, TextInput, Image, CheckBox, Rect };

// Where a window lives: its own layer on screen, docked as a section of the track editor's details panel
// (shown only while pieces are selected, since the panel's section list is), or docked as a row of the game's track
// hub, under its header and page row (hub.hpp: DockPanel), or as the page of a tab of its own in the track editor's
// left panel (editor.hpp: AddTab).
enum class Dock { Screen, EditorDetails, Hub, EditorTab, CreatePage };

struct Window;

struct Widget {
    Window* window = nullptr;
    Kind kind = Kind::Text;
    int row = 0;
    bool inSidebar = false;
    // Placed at x, y (from the window's top left, inside its padding) on a layer over the rows, rather than in a
    // row: rectangles (Kind::Rect, w x h) and texts added with AddTextAt. Moved and resized in place, not rebuilt.
    bool placed = false;
    float px = 0, py = 0, pw = 0, ph = 0;
    bool placeDirty = false;
    eng::Weak placedSlot;
    bool retired = false;               // cleared from its view
    bool visible = true;                // hidden widgets take no space
    std::string text;                   // text, button label, icon name ("play" / "pause"), text input hint, or image file
    float size = 16;                    // text size
    std::string font, typeface;         // a game font asset and typeface ("": the window's, else the engine's)
    float width = 200;                  // slider, dropdown, space, text area, text input and image width; 0 = fill
    float height = 0;                   // text area and image height; 0 = fill
    float textWidth = 0;                // text: a fixed width (0 = as wide as the text)
    bool wrap = false;                  // text: wraps onto more lines at its fixed width
    std::string tooltip;                // button: shown when the cursor rests on it
    uint8_t justify = 0;                // text: 0 left, 1 centre, 2 right (ETextJustify)
    bool fill = false;                  // text: takes the row's leftover width, pushing what follows to the right
    float gapBefore = -1;               // pixels between it and the widget before it in its row; -1 the default
    Color background{0.15f, 0.15f, 0.15f, 1};                               // buttons
    float buttonRadius = 0;
    float iconW = 0, iconH = 0;                                             // icon button: SetSize
    bool iconFill = false;                                                  // icon button: SetIconFill (its picture covers it)
    float iconInset = 0;                                                    // ... that far in from its edges (SetIconInset)
    bool backgroundSet = false;                                                 // button: rounded (SetCornerRadius)
    bool styled = false;                                                    // dropdown: SetStyle given
    Color hoverBackground{0.2f, 0.2f, 0.2f, 1}, selectedColor{1, 1, 1, 1};  // dropdown
    bool backgroundDirty = false;
    Color color{1, 1, 1, 1};
    bool colorDirty = false;
    bool colorSet = false;              // a colour was given (check box labels keep white otherwise)
    bool clickPending = false, hovered = false, wasPressed = false;         // buttons
    float value = 0;                                                        // slider, 0..1
    bool dragging = false;
    std::vector<std::string> options;                                       // dropdown
    int selected = 0;
    bool changedPending = false;
    bool checked = false, shownChecked = false;                             // check box (text is its label)
    std::string submitted;                                                  // text input: the last submitted text
    std::string typed;                                                      // text input: what's in the box now
    bool clearOnSubmit = true;                                              // text input: empty the box after Enter
    bool readOnly = false, readOnlyPending = false;                         // text input: selectable, not editable
    std::string pendingValue;                                               // text input: text for the box
    bool valuePending = false;
    bool submitPending = false, submitRequested = false, focusRequested = false, focused = false;
    bool clearButton = false, clearedPending = false;                       // text input: an x that empties it
    int focusAttempts = 0;
    bool scrollToEnd = false;                                               // text area
    // live widgets and what they last showed (a text area's main is its ScrollBox, label its TextBlock)
    eng::Weak main, label, iconA, iconB, iconC, iconD, iconE;    // icon buttons: play, pause, down, up, cog (or a picture)
    eng::Weak iconPicture;                                       // icon buttons: the Image inside iconE
    eng::Weak outer;                    // what sits in the row (a SizeBox around sliders, images, ...)
    uint8_t normalVisibility = 0;       // the outer widget's visibility when shown
    bool shownVisible = true;
    std::string shownText;
    float shownValue = -1;
    int shownSelected = -2;
};

struct Window {
    int owner = -1;
    float anchorX = 0.5f, anchorY = 1.0f;       // point of the screen the window is anchored to (0..1)
    float pivotX = 0.5f, pivotY = 1.0f;         // point of the window placed there (0..1)
    float offsetX = 0, offsetY = -40;           // pixels from the anchor
    Color background{0, 0, 0, 0.65f};
    float cornerRadius = 0;                     // rounded corners (widget units), 0 square
    bool blocksClicks = false;                  // clicks on the window never reach what is underneath it
    int zOrder = 100;                           // windows with a higher z-order are drawn in front
    std::string font, typeface;                 // the texts' and buttons' font (SetFont), "" the engine's default
    Dock dock = Dock::Screen;
    int editorTab = -1;                         // Dock::EditorTab: its tab (editor::AddTab)
    int createTab = -1;                         // Dock::CreatePage: its tab (createpage::AddTab)
    eng::Weak dockedIn;                         // the container a docked window was built into
    // Movable: while the cursor is on screen the window can be dragged; its position is saved per plugin
    // (Storage "window.<n>.x/y", n = the plugin's nth window) and restored when it is made movable.
    bool movable = false;
    std::string storageOwner;                   // plugin id the position is saved under
    int ordinal = 0;
    float defaultOffsetX = 0, defaultOffsetY = 0;
    bool defaultKept = false;            // the plugin's own place is kept (the first time the window became movable)
    bool dragging = false;
    double dragMouseX = 0, dragMouseY = 0, dragOffsetX = 0, dragOffsetY = 0;
    float screenWidth = 0, screenHeight = 0;    // fraction of the screen covered, centred; 0 = fit the content
    float rectWidth = 0, rectHeight = 0;        // SetRect: a fixed size in pixels (0 = fit the content)
    bool rectPending = false;                   // SetRect on a built window: moved and sized in place, not rebuilt
    float sidebarWidth = 0;                     // 0 = no sidebar
    float paddingX = -1, paddingY = -1;         // SetPadding: space inside the edges; -1 the default
    float rowGap = -1;                          // SetRowGap: pixels between rows; -1 the default (8, 4 in a card)
    bool addingToSidebar = false;
    std::vector<int> rowView{0};                // the view each row belongs to; -1 for the header
    std::vector<bool> rowRetired{false};        // rows of a cleared view
    std::vector<int> rowCard{-1};               // the card each row is in, or -1
    int openCard = -1;                          // the card new rows go into, or -1
    int cards = 0;
    // Clickable cards (StartCard(true)): a click on the card anywhere but its buttons
    std::vector<bool> cardClickable;
    std::vector<eng::Weak> cardBoxes;
    std::vector<bool> cardPressed, cardClickPending, cardShownHover;
    std::vector<Color> cardColor;               // SetCardStyle: this card's own colour (alpha < 0: the window's)
    std::vector<float> cardPadX, cardPadY;      // and padding (-1: the default 14 x 10)
    Color cardBackground{0.12f, 0.13f, 0.16f, 1};
    int addRow = 0;                             // the row new widgets go into
    int views = 1;
    std::vector<int> scrollingViews;            // views whose rows scroll when taller than the window
    int shownView = 0;                          // the view on screen
    bool visible = true;
    bool layoutDirty = false;                   // rebuild on the next frame
    std::vector<std::unique_ptr<Widget>> items;
    eng::Weak host, border;
    std::vector<eng::Weak> viewBoxes;
    std::vector<eng::Weak> rowBoxes;            // each row's box: collapsed, gap and all, while every widget in it is hidden
    std::vector<int8_t> rowShown;               // as last applied: 1 shown, 0 collapsed, -1 not yet
    eng::Weak slot, dragSurface;                // the border's canvas slot, and the invisible button dragged
    int generation = -1;
    bool shownVisible = false;
    int appliedView = -1;
    // Placed by a HUD layout (hud.hpp): added to the window's own position, a size and an opacity.
    float hudX = 0, hudY = 0, hudScale = 1, hudOpacity = 1;
    float shownHudX = 0, shownHudY = 0, shownHudScale = 1, shownHudOpacity = 1;
    bool hudApplied = false;
};

Window* MakeWindow(int owner);
void NewRow(Window* w);                 // widgets added after this go on a new row underneath
void StartSidebar(Window* w, float width);  // widgets added after this stack in a column on the left
void StartMain(Window* w);              // ... and after this go back into the rows
int StartView(Window* w);               // widgets added after this go into a new view; returns its number
void ShowView(Window* w, int view);
void ClearView(Window* w, int view);    // retires the view's widgets; widgets added after this go into it
void SetScrolling(Window* w, int view, bool on);  // a view whose rows scroll (not for a view with a fill-height text area)
void StartHeader(Window* w);            // rows added after this sit above the views, shown with every view,
                                        // until StartView
int StartCard(Window* w, bool clickable = false);   // rows added after this share one rounded box, until EndCard
bool CardClicked(Window* w, int card);  // a clickable card clicked (not on one of its buttons) since last asked
void SetCardStyle(Window* w, int card, Color color, float padX, float padY);
void EndCard(Window* w);
void SetMovable(Window* w, bool movable, const std::string& pluginId);
void ResetPositions(const std::string& pluginId);   // movable windows of a plugin back where the plugin put them
bool HasMovable(const std::string& pluginId);
Widget* AddWidget(Window* w, Kind kind, const std::string& text, float sizeOrWidth);
// A rectangle or a text at x, y on the window's placed layer (see Widget::placed).
Widget* AddPlaced(Window* w, Kind kind, const std::string& text, float size, float x, float y, float width, float height);
void Place(Widget* item, float x, float y, float width, float height);
void AddOption(Widget* dropdown, const std::string& option);
void ClearOptions(Widget* dropdown);
bool Typing();                          // a text input has keyboard focus: keys belong to it, not to plugins

// Plugin windows on screen, as elements of the HUD a layout can move ("Window/<plugin id>/<n>", n counting that
// plugin's windows from 0), labelled with the plugin's name.
struct HudWindow {
    std::string key, label;
    Window* window;
};
std::vector<HudWindow> HudWindows();

// --- frame and test hooks ------------------------------------------------------------------------------------------
void Frame();                                   // game thread, every frame
bool SimulateClick(const std::string& label);   // a footer or window button by label ("icon", "window:<label>")
bool SimulateSelect(const std::string& firstOption, int index);     // a dropdown, found by its first option
// A click at a viewport position (widget units) on the top plugin-window button, check box or icon button there
// (what: its label); false if no window has one there.
bool SimulateClickAt(double x, double y, std::string* what);
void SimulateSlider(float value);               // every slider reports this value as dragged, for one frame
bool SimulateSubmit(const std::string& text);   // the first text input reports this text as submitted
bool SimulateType(const std::string& text);     // the first (or "@hint|") text input gets this text as if typed
std::string Status();

namespace footer {
void Frame();
void RemoveOwner(int owner);
void HideOwner(int owner);
bool SimulateClick(const std::string& label);
bool SimulateClickAt(double x, double y, std::string* what);    // a footer button at that viewport position
std::string Status();
double Height();                        // the footer bar's height on screen (UI units), 0 when there is none
const std::vector<std::unique_ptr<FooterButton>>& Buttons();     // every footer entry, for a screen to draw
}  // namespace footer

namespace menu {
void Frame();
bool Shown();                           // the main menu's list (play, create, ...) is on screen
void RemoveOwner(int owner);
bool SimulateClick(const std::string& label);
std::string Status();
}  // namespace menu

namespace windows {
void Frame();
bool SimulateClick(const std::string& label);
bool SimulateClickAt(double x, double y, std::string* what);
bool SimulateSelect(const std::string& firstOption, int index);
void SimulateSlider(float value);
bool SimulateSubmit(const std::string& text);
bool SimulateType(const std::string& text);
bool Typing();
bool Hovered(const Window* w);                   // the mouse is over the window as it was last drawn
void RemoveOwner(int owner);
void HideOwner(int owner);
std::string Status();
const std::vector<std::unique_ptr<Window>>& All();              // every window, for a screen to draw
}  // namespace windows

}  // namespace ui
