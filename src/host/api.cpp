// Script API bindings. Each namespace below is one area of the host; the C++ side of every function is a thin
// adapter onto the module that owns the behaviour (ui, input, replay, game, plugins). Handle types are
// registered as asOBJ_NOCOUNT: the host owns them for the plugin's lifetime and scripts cannot delete them.
#include "api.hpp"
#include "widgets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <windows.h>

#include <angelscript.h>
#include <scriptarray/scriptarray.h>
#include <scriptstdstring/scriptstdstring.h>

#include <sstream>
#include <cstring>
#include <cctype>
#include <map>
#include <string>
#include <utility>

#include "campaigns.hpp"
#include "codec.hpp"
#include "cosmetics.hpp"
#include "draw.hpp"
#include "postprocess.hpp"
#include "sky.hpp"
#include "prefabs.hpp"
#include "ghosts.hpp"
#include "ghostdata.hpp"
#include "tracks.hpp"
#include "workshop.hpp"
#include "hub.hpp"
#include "game.hpp"
#include "hud.hpp"
#include "input.hpp"
#include "leaderboard.hpp"
#include "log.hpp"
#include "manager.hpp"
#include "packages.hpp"
#include "pluginnet.hpp"
#include "screen.hpp"
#include "splitref.hpp"
#include "localrecords.hpp"
#include "json.hpp"
#include "steam.hpp"
#include "plugins.hpp"
#include "createpage.hpp"
#include "lobby.hpp"
#include "together.hpp"
#include "editor.hpp"
#include "engine.hpp"
#include "race.hpp"
#include "registry.hpp"
#include "replay.hpp"
#include "runs.hpp"
#include "settings.hpp"
#include "storage.hpp"
#include "testchannel.hpp"
#include "ui.hpp"

namespace api {
namespace {

asIScriptEngine* e = nullptr;

void Check(int result, const char* what) {
    if (result < 0) hostlog::Error(std::string("API registration failed: ") + what + " (" + std::to_string(result) + ")");
}
void Global(const char* decl, const asSFuncPtr& fn) { Check(e->RegisterGlobalFunction(decl, fn, asCALL_CDECL), decl); }
void Method(const char* type, const char* decl, const asSFuncPtr& fn) {
    Check(e->RegisterObjectMethod(type, decl, fn, asCALL_CDECL_OBJFIRST), decl);
}

// --- Log, Host -------------------------------------------------------------------------------------------------
// A plugin's message is one line of the log: its line breaks become spaces (a message can't write lines that look like
// the host's or another plugin's), and it is cut at kMaxLogMessage characters.
constexpr size_t kMaxLogMessage = 4000;
std::string OneLine(const std::string& m) {
    std::string out = m.size() > kMaxLogMessage ? m.substr(0, kMaxLogMessage) + "..." : m;
    for (char& c : out)
        if (c == '\r' || c == '\n') c = ' ';
    return out;
}
void LogInfo(const std::string& m) { hostlog::Write("info", plugins::CurrentId(), OneLine(m)); }
void LogWarn(const std::string& m) { hostlog::Write("warn", plugins::CurrentId(), OneLine(m)); }
void LogError(const std::string& m) { hostlog::Write("error", plugins::CurrentId(), OneLine(m)); }
unsigned LogLineCount() { return static_cast<unsigned>(hostlog::LineCount()); }
std::string LogLine(unsigned i) { return hostlog::Line(i); }
std::string HostVersion() { return plugins::kHostVersion; }
double HostTime() { return game::Seconds(); }
void ConsoleRun(const std::string& command) {
    // Not for plugins in general (review rule, now enforced here): the bundled plugin manager's console box, and the
    // API tests in a completely sandboxed test copy.
    if (!plugins::CurrentIsEssential() && !(plugins::CurrentId() == "api-tests" && testchannel::MutationsAllowed())) {
        hostlog::Write("warn", plugins::CurrentId(), "Console::Run is only for the plugin manager");
        return;
    }
    testchannel::Enqueue(command);
}
std::string StorageGet(const std::string& key, const std::string& fallback) { return storage::Get(plugins::CurrentId(), key, fallback); }
void StorageSet(const std::string& key, const std::string& value) { storage::Set(plugins::CurrentId(), key, value); }

// --- Plugins -----------------------------------------------------------------------------------------------------
std::string PluginFolder() {
    const std::wstring dir = plugins::CurrentDir();
    return dir.empty() ? "" : eng::Narrow(dir.c_str(), static_cast<int>(dir.size())) + "\\";
}
plugins::Info PluginAt(unsigned i) {
    const auto list = plugins::List();
    return i < list.size() ? list[i] : plugins::Info{};
}
unsigned PluginCount() { return static_cast<unsigned>(plugins::List().size()); }
std::string PluginId(unsigned i) { return PluginAt(i).id; }
std::string PluginName(unsigned i) { return PluginAt(i).name; }
std::string PluginVersion(unsigned i) { return PluginAt(i).version; }
std::string PluginStatus(unsigned i) { return PluginAt(i).status; }
std::string PluginAuthor(unsigned i) { return PluginAt(i).author; }
std::string PluginDescription(unsigned i) { return PluginAt(i).description; }
CScriptArray* PluginNetDomains(unsigned i);       // below (StringArrayOf)
std::string PluginIcon(unsigned i) { return PluginAt(i).icon; }
bool PluginEssential(unsigned i) { return PluginAt(i).essential; }
bool PluginInstalled(const std::string& id) { return plugins::Find(id, nullptr); }
std::string PluginInstalledVersion(const std::string& id) {
    plugins::Info info;
    return plugins::Find(id, &info) ? info.version : "";
}
// Installing and removing change what runs in the game, so only an essential plugin (the plugin manager) may.
bool MayManage() {
    if (plugins::CurrentIsEssential()) return true;
    hostlog::Write("warn", plugins::CurrentId(), "only the plugin manager can install or remove plugins");
    return false;
}
void PluginInstall(const std::string& id) {
    if (MayManage()) registry::Install(id);
}
void PluginRemove(const std::string& id) {
    if (MayManage()) registry::Remove(id);
}
bool PluginEnabled(unsigned i) { return !plugins::IsOff(PluginAt(i).id); }
void PluginSetEnabled(const std::string& id, bool on) {
    if (MayManage()) plugins::SetEnabled(id, on);
}
void UpdateHost() {
    if (MayManage()) registry::UpdateHost();
}
// The plugin manager window (manager.cpp), opened and closed from the plugin manager's footer button.
void PluginShowManager(bool on) {
    if (!MayManage()) return;
    if (on) manager::Open();
    else manager::Close();
}

// --- Settings ------------------------------------------------------------------------------------------------------
settings::Setting SettingAt(unsigned i) {
    const auto& list = settings::List();
    return i < list.size() ? list[i] : settings::Setting{};
}
unsigned SettingCount() { return static_cast<unsigned>(settings::List().size()); }
std::string SettingPlugin(unsigned i) { return SettingAt(i).pluginId; }
std::string SettingName(unsigned i) { return SettingAt(i).name; }
std::string SettingDescription(unsigned i) { return SettingAt(i).description; }
bool SettingHidden(unsigned i) { return SettingAt(i).hidden; }
bool SettingHasRange(unsigned i) { return SettingAt(i).hasRange; }
double SettingMin(unsigned i) { return SettingAt(i).min; }
double SettingMax(unsigned i) { return SettingAt(i).max; }
CScriptArray* SettingChoices(unsigned i) {
    const auto& choices = SettingAt(i).choices;
    CScriptArray* array = CScriptArray::Create(e->GetTypeInfoByDecl("array<string>"), static_cast<asUINT>(choices.size()));
    for (asUINT k = 0; k < choices.size(); ++k) *static_cast<std::string*>(array->At(k)) = choices[k];
    return array;
}
std::string SettingKind(unsigned i) {
    switch (SettingAt(i).kind) {
        case settings::Kind::Bool: return "bool";
        case settings::Kind::Int: return "int";
        case settings::Kind::UInt: return "uint";
        case settings::Kind::Float: return "float";
        case settings::Kind::Double: return "double";
        case settings::Kind::String: return "string";
    }
    return "";
}
// A hidden setting is a plugin's own saved data (it lives beside its Storage): only the plugin itself and the plugin
// manager read it.
std::string SettingGet(unsigned i) {
    const auto& list = settings::List();
    if (i < list.size() && list[i].hidden && list[i].plugin != plugins::Current() && !plugins::CurrentIsEssential()) return "";
    return settings::Get(i);
}
bool SettingIsDefault(unsigned i) { return settings::IsDefault(i); }
// Changing another plugin's settings is for the plugin manager; a plugin changes its own by assigning the variable.
// The plugin manager sets anyone's; a plugin its own (a settings panel of its own, as the ghost viewer's).
// The own-setting check comes first, so a plugin changing its own setting doesn't log a refusal; the warning is
// written only when the change is refused.
bool MaySet(unsigned i) {
    if (i < settings::List().size() && settings::List()[i].plugin == plugins::Current()) return true;
    if (plugins::CurrentIsEssential()) return true;
    hostlog::Write("warn", plugins::CurrentId(), "only the plugin manager can change another plugin's settings");
    return false;
}
bool SettingSet(unsigned i, const std::string& value) { return MaySet(i) && settings::Set(i, value); }
void SettingReset(unsigned i) {
    if (MaySet(i)) settings::Reset(i);
}

// --- Registry ------------------------------------------------------------------------------------------------------
registry::Entry EntryAt(unsigned i) {
    const auto& list = registry::Entries();
    return i < list.size() ? list[i] : registry::Entry{};
}
unsigned RegistryCount() { return static_cast<unsigned>(registry::Entries().size()); }
std::string RegistryId(unsigned i) { return EntryAt(i).id; }
std::string RegistryName(unsigned i) { return EntryAt(i).name; }
std::string RegistryDescription(unsigned i) { return EntryAt(i).description; }
std::string RegistryAuthor(unsigned i) { return EntryAt(i).author; }
std::string RegistryVersion(unsigned i) { return EntryAt(i).version; }
std::string RegistryPage(unsigned i) { return i < registry::Entries().size() ? EntryAt(i).Page() : ""; }
std::string RegistryIcon(unsigned i) { return EntryAt(i).icon; }
// Offered for installing in a plugin browser: the classic menu has no cosmetics page, so cosmetic plugins count too.
bool RegistryListed(unsigned i) {
    if (i >= registry::Entries().size()) return false;
    const registry::Entry entry = EntryAt(i);
    return entry.listed || entry.category == "cosmetics";
}

// Opens a page in the player's browser through the game (KismetSystemLibrary.LaunchURL). Only GitHub pages.
void OpenUrl(const std::string& url) {
    if (url.rfind("https://github.com/", 0) != 0 || url.find_first_of(" \"<>") != std::string::npos) {
        hostlog::Write("warn", plugins::CurrentId(), "not opening " + url + " (only https://github.com/ pages)");
        return;
    }
    const std::wstring w = eng::Widen(url);
    eng::Call(eng::FindCdo("KismetSystemLibrary"), "LaunchURL", eng::FString{w.c_str(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)});
    hostlog::Write("info", plugins::CurrentId(), "opened " + url);
}

// Puts a short line of text on the Windows clipboard (a code to share, say). Short and one line only, and logged: a
// plugin can't swap something long (an address, a command) into what the player pastes elsewhere unnoticed.
bool SetClipboard(const std::string& text) {
    // The limit is 200 characters (code points), not bytes: every UTF-8 byte that doesn't continue a character
    // starts one.
    size_t characters = 0;
    for (unsigned char c : text)
        if ((c & 0xC0) != 0x80) ++characters;
    if (text.empty() || characters > 200 || text.find_first_of("\r\n") != std::string::npos) return false;
    const std::wstring w = eng::Widen(text);
    // one line: no control characters and none of Unicode's other line breaks (NEL, line and paragraph separators)
    if (std::any_of(w.begin(), w.end(), [](wchar_t c) { return c < 0x20 || c == 0x7F || c == 0x85 || c == 0x2028 || c == 0x2029; }))
        return false;
    if (!OpenClipboard(nullptr)) return false;
    bool ok = false;
    if (EmptyClipboard()) {
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
        if (void* to = mem ? GlobalLock(mem) : nullptr) {
            std::memcpy(to, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        }
        if (!ok && mem) GlobalFree(mem);
    }
    CloseClipboard();
    hostlog::Write("info", plugins::CurrentId(), ok ? "copied \"" + text + "\" to the clipboard" : "couldn't copy to the clipboard");
    return ok;
}

// --- UI: footer ----------------------------------------------------------------------------------------------------
template <class T>
bool TakeFlag(T* holder, bool T::*flag) {
    const bool was = holder->*flag;
    holder->*flag = false;
    return was;
}
ui::FooterButton* AddFooterButton(const std::string& label) { return ui::AddFooterButton(plugins::Current(), label); }
ui::FooterButton* AddMenuButton(const std::string& label) { return ui::AddMenuButton(plugins::Current(), label); }
bool MainMenuShown() {
    plugins::GameWork work;
    return ui::menu::Shown();
}
bool FooterClicked(ui::FooterButton* b) { return TakeFlag(b, &ui::FooterButton::clickPending); }
bool FooterHovered(ui::FooterButton* b) { return b->hovered; }
void FooterLabel(ui::FooterButton* b, const std::string& s) { b->label = s; }

ui::Panel* CreatePanel() { return ui::CreatePanel(plugins::Current()); }
void PanelClear(ui::Panel* p) { p->lines.clear(); }
void PanelAddLine(ui::Panel* p, const std::string& s) { p->lines.push_back(s); }
void PanelTitle(ui::Panel* p, const std::string& s) { p->title = s; }
bool PanelGetVisible(ui::Panel* p) { return p->visible; }
void PanelSetVisible(ui::Panel* p, bool v) { p->visible = v; }
ui::FooterButton* PanelAddButton(ui::Panel* p, const std::string& s) { return ui::AddPanelButton(p, s); }
void SetCursorVisible(bool v) { game::RequestCursor(plugins::Current(), v); }
float UiFooterHeight() { return static_cast<float>(ui::footer::Height()); }
bool UiScreenSize(float& width, float& height) {
    double w = 0, h = 0;
    if (!game::ScreenSize(&w, &h)) return false;
    width = static_cast<float>(w);
    height = static_cast<float>(h);
    return true;
}

// --- UI: windows ---------------------------------------------------------------------------------------------------
ui::Window* NewWindow() { return ui::MakeWindow(plugins::Current()); }
void WinAnchor(ui::Window* w, float x, float y) {
    if (w->anchorX == x && w->anchorY == y) return;
    w->anchorX = x;
    w->anchorY = y;
    w->layoutDirty = true;
}
void WinPivot(ui::Window* w, float x, float y) {
    if (w->pivotX == x && w->pivotY == y) return;
    w->pivotX = x;
    w->pivotY = y;
    w->layoutDirty = true;
}
void WinOffset(ui::Window* w, float x, float y) {
    if (w->offsetX == x && w->offsetY == y) return;
    w->offsetX = x;
    w->offsetY = y;
    if (w->defaultKept) {               // (a movable window placed again: the place ResetPositions goes back to)
        w->defaultOffsetX = x;
        w->defaultOffsetY = y;
    }
    w->layoutDirty = true;
}
void DropdownStyle(ui::Widget* w, float br, float bg, float bb, float ba, float hr, float hg, float hb, float tr, float tg, float tb,
                   float sr, float sg, float sb) {
    const auto same = [](const auto& c, float r, float g, float b, float a) { return c.r == r && c.g == g && c.b == b && c.a == a; };
    if (w->styled && w->colorSet && same(w->background, br, bg, bb, ba) && same(w->hoverBackground, hr, hg, hb, ba) &&
        same(w->color, tr, tg, tb, 1) && same(w->selectedColor, sr, sg, sb, 1))
        return;
    w->styled = true;
    w->background = {br, bg, bb, ba};
    w->hoverBackground = {hr, hg, hb, ba};
    w->color = {tr, tg, tb, 1};
    w->colorSet = true;
    w->selectedColor = {sr, sg, sb, 1};
    if (w->window) w->window->layoutDirty = true;          // (a dropdown's styles are read when it is built)
}
void ButtonSize(ui::Widget* w, float width, float height) {
    if (w->iconW == width && w->iconH == height) return;
    w->iconW = width;
    w->iconH = height;
    if (w->window) w->window->layoutDirty = true;
}
void ButtonIconFill(ui::Widget* w, bool on) {
    if (w->iconFill == on) return;
    w->iconFill = on;
    if (w->window) w->window->layoutDirty = true;
}
void ButtonIconInset(ui::Widget* w, float inset) {
    if (w->iconInset == (inset < 0 ? 0 : inset)) return;
    w->iconInset = inset < 0 ? 0 : inset;
    if (w->window) w->window->layoutDirty = true;
}
void ButtonCornerRadius(ui::Widget* w, float radius) {
    if (w->buttonRadius == (radius < 0 ? 0 : radius)) return;
    w->buttonRadius = radius < 0 ? 0 : radius;
    if (w->window) w->window->layoutDirty = true;          // (its style brushes are set when it is built)
}
void ButtonTextColor(ui::Widget* w, float r, float g, float b, float a) {
    w->color = {r, g, b, a};
    w->colorSet = true;
    w->colorDirty = true;
}
void WinFont(ui::Window* w, const std::string& font, const std::string& typeface) {
    if (w->font == font && w->typeface == typeface) return;
    w->font = font;
    w->typeface = typeface;
    w->layoutDirty = true;                                  // (fonts are given when the widgets are built)
}
// Text/Button.SetFont: applied in place; "" (back to the window's or the default font) rebuilds the window. A path
// that isn't a font of the game's (/Game/..., a UFont) is ignored with one warning (widgets::GameFont).
void TextFont(ui::Widget* w, const std::string& font, const std::string& typeface) {
    w->font = font;
    w->typeface = typeface;
    if (font.empty()) {
        if (w->window) w->window->layoutDirty = true;
        return;
    }
    plugins::GameWork work;
    if (eng::Obj text = eng::Get(w->kind == ui::Kind::Button ? w->label : w->main)) ui::widgets::SetFontFace(text, font, typeface);
}
// A window's look changed builds it again (layoutDirty): only when it did change. A plugin setting the same value every
// frame (Draw Core's ring did, for its corner radius) rebuilt its window every frame: lag, and widgets piling up until
// the next garbage collection (measured 2026-10-25).
void WinCornerRadius(ui::Window* w, float radius) {
    const float r = radius < 0 ? 0 : radius;
    if (w->cornerRadius == r) return;
    w->cornerRadius = r;
    w->layoutDirty = true;
}
// SetPadding, SetRowGap and SetGapBefore: any negative value puts the host's default back.
void WinPadding(ui::Window* w, float x, float y) {
    const float px = x < 0 ? -1 : x, py = y < 0 ? -1 : y;          // (each axis on its own)
    if (w->paddingX == px && w->paddingY == py) return;
    w->paddingX = px;
    w->paddingY = py;
    w->layoutDirty = true;
}
void WinRowGap(ui::Window* w, float gap) {
    if (w->rowGap == (gap < 0 ? -1 : gap)) return;
    w->rowGap = gap < 0 ? -1 : gap;
    w->layoutDirty = true;
}
void WinBackground(ui::Window* w, float r, float g, float b, float a) {
    if (w->background.r == r && w->background.g == g && w->background.b == b && w->background.a == a) return;
    w->background = {r, g, b, a};
    w->layoutDirty = true;
}
bool WinGetVisible(ui::Window* w) { return w->visible; }
void WinSetVisible(ui::Window* w, bool v) { w->visible = v; }
ui::Widget* WinText(ui::Window* w, const std::string& s, float size) { return ui::AddWidget(w, ui::Kind::Text, s, size); }
ui::Widget* WinTextAt(ui::Window* w, const std::string& s, float size, float x, float y) {
    return ui::AddPlaced(w, ui::Kind::Text, s, size, x, y, 0, 0);
}
ui::Widget* WinRectAt(ui::Window* w, float x, float y, float width, float height) {
    return ui::AddPlaced(w, ui::Kind::Rect, "", 0, x, y, width, height);
}
void PlacedMove(ui::Widget* item, float x, float y) { ui::Place(item, x, y, item->pw, item->ph); }
void RectPlace(ui::Widget* item, float x, float y, float width, float height) { ui::Place(item, x, y, width, height); }
void RectColor(ui::Widget* item, float r, float g, float b, float a) {
    if (item->color.r == r && item->color.g == g && item->color.b == b && item->color.a == a) return;
    item->color = {r, g, b, a};
    item->colorDirty = true;
}
ui::Widget* WinButton(ui::Window* w, const std::string& s) { return ui::AddWidget(w, ui::Kind::Button, s, 0); }
ui::Widget* WinIconButton(ui::Window* w, const std::string& icon) { return ui::AddWidget(w, ui::Kind::IconButton, icon, 0); }
ui::Widget* WinSlider(ui::Window* w, float width) { return ui::AddWidget(w, ui::Kind::Slider, "", width); }
ui::Widget* WinDropdown(ui::Window* w, float width) { return ui::AddWidget(w, ui::Kind::Dropdown, "", width); }
void WinSpace(ui::Window* w, float width) { ui::AddWidget(w, ui::Kind::Space, "", width); }
void WinNewRow(ui::Window* w) { ui::NewRow(w); }
void WinStartSidebar(ui::Window* w, float width) { ui::StartSidebar(w, width); }
void WinStartMain(ui::Window* w) { ui::StartMain(w); }
// A place and size in pixels from the top left. On a window already on screen it is applied in place (no rebuild),
// so it can follow the mouse every frame.
void WinRect(ui::Window* w, float x, float y, float width, float height) {
    const bool anchored = w->anchorX == 0 && w->anchorY == 0 && w->pivotX == 0 && w->pivotY == 0 && w->rectWidth > 0;
    w->anchorX = w->anchorY = w->pivotX = w->pivotY = 0;
    w->offsetX = x;
    w->offsetY = y;
    w->rectWidth = std::max(1.0f, width);
    w->rectHeight = std::max(1.0f, height);
    if (anchored) w->rectPending = true;
    else w->layoutDirty = true;
}
void WinScreenSize(ui::Window* w, float width, float height) {
    if (w->screenWidth == width && w->screenHeight == height) return;
    w->screenWidth = width;
    w->screenHeight = height;
    w->layoutDirty = true;
}
void ButtonBackground(ui::Widget* w, float r, float g, float b, float a) {
    w->backgroundSet = true;
    w->background = {r, g, b, a};
    w->backgroundDirty = true;
}
ui::Widget* WinTextArea(ui::Window* w, float width, float height, float size) {
    ui::Widget* area = ui::AddWidget(w, ui::Kind::TextArea, "", width);
    area->height = height;
    area->size = size;
    return area;
}
int WinStartView(ui::Window* w) { return ui::StartView(w); }
void WinSetZOrder(ui::Window* w, int z) {
    if (w->zOrder == z) return;
    w->zOrder = z;
    w->layoutDirty = true;
}
int WinGetZOrder(ui::Window* w) { return w->zOrder; }
void WinBlocksClicks(ui::Window* w, bool block) {
    if (w->blocksClicks == block) return;
    w->blocksClicks = block;
    w->layoutDirty = true;
}
void WinShowView(ui::Window* w, int view) { ui::ShowView(w, view); }
void WinClearView(ui::Window* w, int view) { ui::ClearView(w, view); }
void WinSetScrolling(ui::Window* w, int view, bool on) { ui::SetScrolling(w, view, on); }
ui::Widget* WinImage(ui::Window* w, const std::string& path, float width, float height) {
    ui::Widget* image = ui::AddWidget(w, ui::Kind::Image, path, width);
    image->height = height;
    return image;
}
ui::Widget* WinTextInput(ui::Window* w, float width, const std::string& hint, float size) {
    ui::Widget* input = ui::AddWidget(w, ui::Kind::TextInput, hint, width);
    input->size = size;
    return input;
}

void SetWidgetText(ui::Widget* w, const std::string& s) { w->text = s; }
void SetTextSize(ui::Widget* w, float size) {
    if (size == w->size) return;
    w->size = size;
    w->window->layoutDirty = true;          // a font is only set while building (it holds a shared pointer)
}
float GetTextSize(ui::Widget* w) { return w->size; }
void SetTextWidth(ui::Widget* w, float width) {
    if (w->textWidth == width) return;
    w->textWidth = width;
    w->window->layoutDirty = true;
}
void SetTextWrap(ui::Widget* w, bool wrap) {
    if (w->wrap == wrap) return;
    w->wrap = wrap;
    w->window->layoutDirty = true;
}
void SetTextFill(ui::Widget* w, bool fill) {
    if (w->fill == fill) return;
    w->fill = fill;
    w->window->layoutDirty = true;
}
void SetWidgetGapBefore(ui::Widget* w, float gap) {
    if (w->gapBefore == (gap < 0 ? -1 : gap)) return;
    w->gapBefore = gap < 0 ? -1 : gap;
    w->window->layoutDirty = true;
}
void SetTextAlign(ui::Widget* w, int align) {
    if (w->justify == static_cast<uint8_t>(align < 0 ? 0 : align > 2 ? 2 : align)) return;
    w->justify = static_cast<uint8_t>(align < 0 ? 0 : align > 2 ? 2 : align);
    w->window->layoutDirty = true;
}
void SetWidgetVisible(ui::Widget* w, bool visible) { w->visible = visible; }
bool GetWidgetVisible(ui::Widget* w) { return w->visible; }
void WinSetMovable(ui::Window* w, bool movable) { ui::SetMovable(w, movable, plugins::CurrentId()); }
bool WinGetMovable(ui::Window* w) { return w->movable; }
bool WinGetHovered(ui::Window* w) { return ui::windows::Hovered(w); }
std::string GetWidgetText(ui::Widget* w) { return w->text; }
void TextColor(ui::Widget* w, float r, float g, float b, float a) {
    w->color = {r, g, b, a};
    w->colorDirty = true;
}
bool Clicked(ui::Widget* w) { return TakeFlag(w, &ui::Widget::clickPending); }
bool Hovered(ui::Widget* w) { return w->hovered; }
float SliderGet(ui::Widget* w) { return w->value; }
void SliderSet(ui::Widget* w, float v) {
    if (!w->dragging) w->value = v < 0 ? 0 : (v > 1 ? 1 : v);        // the user's drag wins
}
bool SliderDragging(ui::Widget* w) { return w->dragging; }
void DropdownAdd(ui::Widget* w, const std::string& s) { ui::AddOption(w, s); }
void DropdownClear(ui::Widget* w) { ui::ClearOptions(w); }
int DropdownGet(ui::Widget* w) { return w->selected; }
void DropdownSet(ui::Widget* w, int i) {
    if (i >= 0 && i < static_cast<int>(w->options.size())) w->selected = i;
}
bool DropdownChanged(ui::Widget* w) { return TakeFlag(w, &ui::Widget::changedPending); }
bool InputSubmitted(ui::Widget* w) { return TakeFlag(w, &ui::Widget::submitPending); }
std::string InputText(ui::Widget* w) { return w->submitted; }
std::string InputTyped(ui::Widget* w) { return w->typed; }
void HostMaximizeAtStart(int mode) { game::SetMaximizeAtStart(plugins::CurrentId(), mode); }
bool InputFocused(ui::Widget* w) { return w->focused; }
void InputFocus(ui::Widget* w) {
    w->focusRequested = true;
    w->focusAttempts = 0;
}
void InputSubmit(ui::Widget* w) { w->submitRequested = true; }
void InputSetValue(ui::Widget* w, const std::string& s) {
    w->pendingValue = s;
    w->valuePending = true;
}
void InputClearOnSubmit(ui::Widget* w, bool on) { w->clearOnSubmit = on; }
void InputClearButton(ui::Widget* w, bool on) { w->clearButton = on; }
bool InputCleared(ui::Widget* w) {
    const bool c = w->clearedPending;
    w->clearedPending = false;
    return c;
}
void InputReadOnly(ui::Widget* w, bool on) {
    w->readOnly = on;
    w->readOnlyPending = true;
}
bool CheckGet(ui::Widget* w) { return w->checked; }
void CheckSet(ui::Widget* w, bool on) { w->checked = on; }
bool CheckChanged(ui::Widget* w) { return TakeFlag(w, &ui::Widget::changedPending); }
void CheckColor(ui::Widget* w, float r, float g, float b, float a) {
    w->color = {r, g, b, a};
    w->colorSet = w->colorDirty = true;
}
ui::Widget* WinCheckBox(ui::Window* w, const std::string& label, float size) {
    ui::Widget* box = ui::AddWidget(w, ui::Kind::CheckBox, label, 0);
    box->size = size;
    return box;
}
void WinStartHeader(ui::Window* w) { ui::StartHeader(w); }
int WinStartCard(ui::Window* w, bool clickable) { return ui::StartCard(w, clickable); }
bool WinCardClicked(ui::Window* w, int card) { return ui::CardClicked(w, card); }
void WinSetCardStyle(ui::Window* w, int card, float r, float g, float b, float a, float padX, float padY) {
    ui::SetCardStyle(w, card, {r, g, b, a}, padX, padY);
}
void ButtonTooltip(ui::Widget* w, const std::string& text) {
    if (w->tooltip == text) return;
    w->tooltip = text;
    w->window->layoutDirty = true;
}
void WinEndCard(ui::Window* w) { ui::EndCard(w); }
void WinCardBackground(ui::Window* w, float r, float g, float b, float a) {
    if (w->cardBackground.r == r && w->cardBackground.g == g && w->cardBackground.b == b && w->cardBackground.a == a) return;
    w->cardBackground = {r, g, b, a};
    w->layoutDirty = true;
}
void WinDockInEditorDetails(ui::Window* w) {
    w->dock = ui::Dock::EditorDetails;
    w->layoutDirty = true;
}
void WinDockInHub(ui::Window* w) {
    w->dock = ui::Dock::Hub;
    w->layoutDirty = true;
}
std::string IconPath(const std::string& icon);      // below (Editor)
void WinDockInEditorTab(ui::Window* w, const std::string& icon) {
    if (w->dock == ui::Dock::EditorTab) return;      // one tab per window
    w->dock = ui::Dock::EditorTab;
    w->editorTab = editor::AddTab(plugins::Current(), IconPath(icon));
    w->layoutDirty = true;
}
void WinDockInCreatePage(ui::Window* w, const std::string& label) {
    if (w->dock == ui::Dock::CreatePage) return;     // one tab per window
    w->dock = ui::Dock::CreatePage;
    w->createTab = createpage::AddTab(plugins::Current(), label);
    w->layoutDirty = true;
}
bool WinIsTabOpen(ui::Window* w) {
    return (w->dock == ui::Dock::EditorTab && editor::TabOpen(w->editorTab)) || (w->dock == ui::Dock::CreatePage && createpage::TabOpen(w->createTab));
}
void WinOpenTab(ui::Window* w) {
    if (w->dock == ui::Dock::EditorTab) editor::OpenTab(w->editorTab);
    if (w->dock == ui::Dock::CreatePage) createpage::OpenTab(w->createTab);
}

// --- Editor ----------------------------------------------------------------------------------------------------------
CScriptArray* IdArray(const std::vector<int>& ids) {
    CScriptArray* array = CScriptArray::Create(e->GetTypeInfoByDecl("array<int>"), static_cast<asUINT>(ids.size()));
    for (size_t i = 0; i < ids.size(); ++i) *static_cast<int*>(array->At(static_cast<asUINT>(i))) = ids[i];
    return array;
}
std::vector<int> IdVector(const CScriptArray* array) {
    std::vector<int> ids;
    for (asUINT i = 0; array && i < array->GetSize(); ++i) ids.push_back(*static_cast<const int*>(array->At(i)));
    return ids;
}
CScriptArray* EditorSelection() { return IdArray(editor::Selection()); }
CScriptArray* EditorPlaced() { return IdArray(editor::Placed()); }
bool EditorScale(int id, double& x, double& y, double& z) {
    editor::Vec3 v{1, 1, 1};
    const bool ok = editor::Scale(id, &v);
    x = v.x, y = v.y, z = v.z;
    return ok;
}
// pieces: one class path each; transforms: x, y, z, pitch, yaw, roll, scale x, y, z for each, one after another
CScriptArray* EditorSpawnPieces(const CScriptArray* classes, const CScriptArray* transforms, bool drop) {
    plugins::GameWork work;
    std::vector<editor::Spawn> list;
    for (asUINT k = 0; classes && transforms && k < classes->GetSize() && (k + 1) * 9 <= transforms->GetSize(); ++k) {
        auto at = [&](asUINT i) { return *static_cast<const double*>(transforms->At(k * 9 + i)); };
        editor::Spawn s;
        s.classPath = *static_cast<const std::string*>(classes->At(k));
        s.location = {at(0), at(1), at(2)};
        s.rotation = {at(3), at(4), at(5)};
        s.scale = {at(6), at(7), at(8)};
        list.push_back(s);
    }
    return IdArray(editor::SpawnPieces(list, drop));
}
CScriptArray* EditorReplacePieces(const CScriptArray* remove, const CScriptArray* classes, const CScriptArray* transforms,
                                  bool drop) {
    plugins::GameWork work;
    std::vector<editor::Spawn> list;
    for (asUINT k = 0; classes && transforms && k < classes->GetSize() && (k + 1) * 9 <= transforms->GetSize(); ++k) {
        auto at = [&](asUINT i) { return *static_cast<const double*>(transforms->At(k * 9 + i)); };
        editor::Spawn s;
        s.classPath = *static_cast<const std::string*>(classes->At(k));
        s.location = {at(0), at(1), at(2)};
        s.rotation = {at(3), at(4), at(5)};
        s.scale = {at(6), at(7), at(8)};
        list.push_back(s);
    }
    std::vector<int> gone;
    for (asUINT k = 0; remove && k < remove->GetSize(); ++k) gone.push_back(*static_cast<const int*>(remove->At(k)));
    return IdArray(editor::SpawnPieces(list, drop, gone));
}
bool EditorUndo() {
    plugins::GameWork work;             // the editor's own work, not the plugin's
    return editor::Undo();
}
CScriptArray* EditorPlacePieces(const CScriptArray* classes, const CScriptArray* transforms, const CScriptArray* materials,
                                const std::string& group) {
    plugins::GameWork work;
    std::vector<editor::Spawn> list;
    for (asUINT k = 0; classes && transforms && k < classes->GetSize() && (k + 1) * 9 <= transforms->GetSize(); ++k) {
        auto at = [&](asUINT i) { return *static_cast<const double*>(transforms->At(k * 9 + i)); };
        editor::Spawn s;
        s.classPath = *static_cast<const std::string*>(classes->At(k));
        s.location = {at(0), at(1), at(2)};
        s.rotation = {at(3), at(4), at(5)};
        s.scale = {at(6), at(7), at(8)};
        list.push_back(s);
    }
    std::vector<std::string> paints;
    for (asUINT k = 0; materials && k < materials->GetSize(); ++k) paints.push_back(*static_cast<const std::string*>(materials->At(k)));
    return IdArray(editor::PlacePieces(list, paints, group));
}
bool EditorSetMaterial(int id, const std::string& material, int slot) {
    plugins::GameWork work;
    return editor::SetMaterial(id, material, slot);
}
std::string EditorMaterialName(int id, int slot) { return editor::MaterialName(id, slot); }
std::string EditorItemName(int id) { plugins::GameWork work; return editor::ItemName(id); }
std::string EditorCurveData(int id) { plugins::GameWork work; return editor::CurveData(id); }
std::string EditorCurvePoints(int id) { plugins::GameWork work; return editor::CurvePoints(id); }
std::string EditorSockets(int id) { plugins::GameWork work; return editor::Sockets(id); }
std::string EditorGreyTexture(const std::string& path, bool bumps) {
    plugins::GameWork work;
    return editor::GreyTexture(path, bumps);
}
// The game instance keeps the last map's name after the editor closes: outside the editor, "" as documented.
std::string EditorMapName() { return editor::Open() ? editor::MapName() : ""; }
CScriptArray* EditorPaletteMaterials() {
    plugins::GameWork work;
    // Empty outside the editor, as documented: the library asset can stay loaded after the editor closes.
    const std::vector<std::string> lines = editor::Open() ? editor::PaletteMaterials() : std::vector<std::string>{};
    CScriptArray* array = CScriptArray::Create(e->GetTypeInfoByDecl("array<string>"), static_cast<asUINT>(lines.size()));
    for (size_t i = 0; i < lines.size(); ++i) *static_cast<std::string*>(array->At(static_cast<asUINT>(i))) = lines[i];
    return array;
}
std::string EditorSelectionGroupName() {
    plugins::GameWork work;
    return editor::SelectionGroupName();
}
bool EditorNameSelectionGroup(const std::string& name) {
    plugins::GameWork work;
    return editor::NameSelectionGroup(name);
}
bool EditorGroupSelection(const std::string& name) {
    plugins::GameWork work;
    return editor::GroupSelection(name);
}
bool EditorBeginUndoStep(const std::string& description) {
    plugins::GameWork work;
    return editor::BeginUndoStep(description);
}
void EditorEndUndoStep() {
    plugins::GameWork work;
    editor::EndUndoStep();
}
bool EditorRedo() {
    plugins::GameWork work;
    return editor::Redo();
}
CScriptArray* EditorDuplicate() {
    plugins::GameWork work;
    return IdArray(editor::DuplicateSelection());
}
bool EditorLocation(int id, double& x, double& y, double& z) {
    editor::Vec3 v;
    const bool ok = editor::Location(id, &v);
    x = v.x, y = v.y, z = v.z;
    return ok;
}
bool EditorRotation(int id, double& pitch, double& yaw, double& roll) {
    editor::Rot r;
    const bool ok = editor::Rotation(id, &r);
    pitch = r.pitch, yaw = r.yaw, roll = r.roll;
    return ok;
}
bool EditorSetLocation(int id, double x, double y, double z) { return editor::SetLocation(id, {x, y, z}); }
bool EditorCanRecolorMaterial(const std::string& original, const std::string& paletteMaterial) {
    return editor::CanRecolorMaterial(original, paletteMaterial);
}
bool EditorRecolorPiece(int id, const std::string& original, const std::string& paletteMaterial) {
    return editor::RecolorPiece(id, original, paletteMaterial);
}
bool EditorSetRotation(int id, double pitch, double yaw, double roll) { return editor::SetRotation(id, {pitch, yaw, roll}); }
bool EditorSetOutline(int id, bool on) { return editor::SetOutline(id, on); }
bool EditorScreenPosition(int id, float& x, float& y) {
    double sx = 0, sy = 0;
    const bool ok = editor::ScreenPosition(id, &sx, &sy);
    x = static_cast<float>(sx);
    y = static_cast<float>(sy);
    return ok;
}
float InputWheel() { return static_cast<float>(game::MouseWheel()); }
bool InputMousePosition(float& x, float& y) {
    double mx = 0, my = 0;
    bool ok = game::MousePosition(&mx, &my);
    // Off the left or top edge, or past the right or bottom edge of the game's screen (UI::ScreenSize, the same units),
    // isn't over the game.
    if (ok && (mx < 0 || my < 0)) ok = false;
    if (double w = 0, h = 0; ok && game::ScreenSize(&w, &h) && (mx >= w || my >= h)) ok = false;
    x = static_cast<float>(mx);
    y = static_cast<float>(my);
    return ok;
}
void EditorViewForward(double& x, double& y, double& z) {
    const editor::Vec3 f = editor::ViewForward();
    x = f.x, y = f.y, z = f.z;
}
void EditorSelect(const CScriptArray* ids) {
    plugins::GameWork work;
    editor::Select(IdVector(ids));
}
bool EditorMoveSelection(double x, double y, double z) {
    plugins::GameWork work;
    return editor::MoveSelection({x, y, z});
}
void EditorRotatePieces(const CScriptArray* ids, double cx, double cy, double cz, double dx, double dy, double dz) {
    plugins::GameWork work;
    editor::RotatePieces(IdVector(ids), {cx, cy, cz}, dx, dy, dz);
}
bool EditorNextClick(int& piece, int& modifiers, bool& wasSelected) {
    editor::Click c;
    const bool got = editor::NextClick(&c);
    piece = c.piece, modifiers = c.modifiers, wasSelected = c.wasSelected;
    return got;
}
CScriptArray* EditorPieces() { return IdArray(editor::Pieces()); }
bool EditorTyping() {
    plugins::GameWork work;
    return ui::Typing() || editor::Typing();
}
std::wstring PluginFile(const std::string& path, bool* ok);
std::string PluginReadFile(const std::string& file);
CScriptArray* PluginListFiles(const std::string& folder);
CScriptArray* Base64Ints(const std::string& b64, int bytes);
// A game texture ("/Game/...") as it is, or a PNG inside the plugins folder; "" if it is neither.
std::string IconPath(const std::string& icon) {
    if (icon.rfind("/Game/", 0) == 0) return icon;
    bool ok = false;
    const std::wstring file = PluginFile(icon, &ok);
    return ok ? eng::Narrow(file.c_str(), static_cast<int>(file.size())) : "";
}
int EditorAddToolbarChoice(const std::string& icon, const CScriptArray* options, int selected) {
    std::vector<std::string> list;
    for (asUINT i = 0; options && i < options->GetSize(); ++i) list.push_back(*static_cast<const std::string*>(options->At(i)));
    return list.empty() ? -1 : editor::AddToolbarChoice(plugins::Current(), IconPath(icon), list, selected);
}
bool EditorSetBudgetLimit(int limit) { return editor::SetBudgetLimit(plugins::Current(), limit); }
int EditorHideByMaterial(const std::string& material) {
    plugins::GameWork work;
    return editor::HideByMaterial(plugins::Current(), material);
}
int EditorShowAll() {
    plugins::GameWork work;
    return editor::ShowAll(plugins::Current());
}
void EditorAddHotkey(const std::string& icon, const std::string& label, const std::string& second) {
    editor::AddHotkey(plugins::Current(), IconPath(icon), label, second.empty() ? "" : IconPath(second));
}

// --- Input, Replay -------------------------------------------------------------------------------------------------
// While a text input has keyboard focus the keys are being typed there, so plugins see none of them, except Escape,
// which types nothing and is how a player leaves a menu.
// While the plugin manager's window is open it has the keyboard, the mouse buttons and pads (as it takes them from the
// game): other plugins see no keys then, so a key pressed in it (typing in its search, Esc stepping back) doesn't also
// work a plugin's hotkey or close a plugin's window. The plugin manager's own script still sees them.
constexpr int kEscape = 0x1B;
bool InputTaken() { return manager::TookInputThisFrame() && !plugins::CurrentIsEssential(); }     // (and the frame it closed in)
bool KeyPressed(int key) { return !InputTaken() && (!ui::Typing() || key == kEscape) && input::Pressed(key); }
bool KeyDown(int key) { return !InputTaken() && (!ui::Typing() || key == kEscape) && input::Down(key); }

void RegisterCore() {
    RegisterScriptArray(e, true);
    RegisterStdString(e);
    RegisterStdStringUtils(e);          // string.split, join (needs the array type)
    // Math, with the names of AngelScript's own math add-on (in doubles).
    e->SetDefaultNamespace("Math");
    Global("double sin(double)", asFUNCTIONPR(std::sin, (double), double));
    Global("double cos(double)", asFUNCTIONPR(std::cos, (double), double));
    Global("double tan(double)", asFUNCTIONPR(std::tan, (double), double));
    Global("double asin(double)", asFUNCTIONPR(std::asin, (double), double));
    Global("double acos(double)", asFUNCTIONPR(std::acos, (double), double));
    Global("double atan(double)", asFUNCTIONPR(std::atan, (double), double));
    Global("double atan2(double, double)", asFUNCTIONPR(std::atan2, (double, double), double));
    Global("double sqrt(double)", asFUNCTIONPR(std::sqrt, (double), double));
    Global("double pow(double, double)", asFUNCTIONPR(std::pow, (double, double), double));
    Global("double abs(double)", asFUNCTIONPR(std::fabs, (double), double));
    Global("double floor(double)", asFUNCTIONPR(std::floor, (double), double));
    Global("double ceil(double)", asFUNCTIONPR(std::ceil, (double), double));
    e->SetDefaultNamespace("");
    e->SetDefaultNamespace("Log");
    Global("void Info(const string &in)", asFUNCTION(LogInfo));
    Global("void Warn(const string &in)", asFUNCTION(LogWarn));
    Global("void Error(const string &in)", asFUNCTION(LogError));
    Global("uint LineCount()", asFUNCTION(LogLineCount));
    Global("string Line(uint)", asFUNCTION(LogLine));

    e->SetDefaultNamespace("Host");
    Global("string Version()", asFUNCTION(HostVersion));
    Global("double Time()", asFUNCTION(HostTime));
    Global("int MapNumber()", asFUNCTION(game::Generation));
    Global("bool WindowMaximized()", asFUNCTION(game::WindowMaximized));
    Global("bool WindowFitsScreen()", asFUNCTION(game::WindowFitsScreen));
    Global("bool MaximizeWindow()", asFUNCTION(game::MaximizeWindow));
    Global("void MaximizeAtStart(int mode)", asFUNCTION(HostMaximizeAtStart));
    Global("void OpenUrl(const string &in)", asFUNCTION(OpenUrl));
    Global("bool SetClipboard(const string &in text)", asFUNCTION(SetClipboard));

    e->SetDefaultNamespace("Plugins");
    Global("uint Count()", asFUNCTION(PluginCount));
    Global("string Id(uint)", asFUNCTION(PluginId));
    Global("string Name(uint)", asFUNCTION(PluginName));
    Global("string Version(uint)", asFUNCTION(PluginVersion));
    Global("string Status(uint)", asFUNCTION(PluginStatus));
    Global("string Author(uint)", asFUNCTION(PluginAuthor));
    Global("string Description(uint)", asFUNCTION(PluginDescription));
    Global("array<string>@ NetDomains(uint)", asFUNCTION(PluginNetDomains));
    Global("string Icon(uint)", asFUNCTION(PluginIcon));
    Global("bool Essential(uint)", asFUNCTION(PluginEssential));
    Global("bool Enabled(uint)", asFUNCTION(PluginEnabled));
    Global("void SetEnabled(const string &in id, bool)", asFUNCTION(PluginSetEnabled));
    Global("bool IsInstalled(const string &in id)", asFUNCTION(PluginInstalled));
    Global("string InstalledVersion(const string &in id)", asFUNCTION(PluginInstalledVersion));
    Global("void Install(const string &in id)", asFUNCTION(PluginInstall));
    Global("void Remove(const string &in id)", asFUNCTION(PluginRemove));
    Global("string Pending(const string &in id)", asFUNCTION(registry::Pending));
    Global("string DefaultIcon()", asFUNCTION(registry::DefaultIcon));
    Global("void OpenFolder()", asFUNCTION(plugins::OpenFolder));
    Global("string Folder()", asFUNCTION(PluginFolder));
    Global("string ReadFile(const string &in file)", asFUNCTION(PluginReadFile));
    Global("array<string>@ ListFiles(const string &in folder = \"\")", asFUNCTION(PluginListFiles));
    Global("array<int>@ Base64Ints(const string &in b64, int bytes)", asFUNCTION(Base64Ints));
    Global("void UpdateHost()", asFUNCTION(UpdateHost));
    Global("void ShowManager(bool)", asFUNCTION(PluginShowManager));
    Global("bool ManagerShown()", asFUNCTION(manager::IsOpen));
    Global("string HostUpdateState()", asFUNCTION(registry::HostUpdateState));

    e->SetDefaultNamespace("Settings");
    Global("uint Count()", asFUNCTION(SettingCount));
    Global("string Plugin(uint)", asFUNCTION(SettingPlugin));
    Global("string Name(uint)", asFUNCTION(SettingName));
    Global("string Description(uint)", asFUNCTION(SettingDescription));
    Global("string Kind(uint)", asFUNCTION(SettingKind));
    Global("bool Hidden(uint)", asFUNCTION(SettingHidden));
    Global("bool HasRange(uint)", asFUNCTION(SettingHasRange));
    Global("double Min(uint)", asFUNCTION(SettingMin));
    Global("double Max(uint)", asFUNCTION(SettingMax));
    Global("array<string>@ Choices(uint)", asFUNCTION(SettingChoices));
    Global("string Get(uint)", asFUNCTION(SettingGet));
    Global("bool IsDefault(uint)", asFUNCTION(SettingIsDefault));
    Global("bool Set(uint, const string &in)", asFUNCTION(SettingSet));
    Global("void Reset(uint)", asFUNCTION(SettingReset));

    e->SetDefaultNamespace("Registry");
    Global("void Refresh()", asFUNCTION(registry::Refresh));
    Global("string State()", asFUNCTION(registry::State));
    Global("uint Count()", asFUNCTION(RegistryCount));
    Global("string Id(uint)", asFUNCTION(RegistryId));
    Global("string Name(uint)", asFUNCTION(RegistryName));
    Global("string Description(uint)", asFUNCTION(RegistryDescription));
    Global("string Author(uint)", asFUNCTION(RegistryAuthor));
    Global("string Version(uint)", asFUNCTION(RegistryVersion));
    Global("string Page(uint)", asFUNCTION(RegistryPage));
    Global("string Icon(uint)", asFUNCTION(RegistryIcon));
    Global("bool Listed(uint)", asFUNCTION(RegistryListed));
    Global("string HostVersion()", asFUNCTION(registry::HostVersion));

    e->SetDefaultNamespace("Console");
    Global("void Run(const string &in)", asFUNCTION(ConsoleRun));

    e->SetDefaultNamespace("Storage");
    Global("string Get(const string &in key, const string &in fallback = \"\")", asFUNCTION(StorageGet));
    Global("void Set(const string &in key, const string &in value)", asFUNCTION(StorageSet));
}

void RegisterUi() {
    e->SetDefaultNamespace("UI");
    for (const char* type : {"FooterButton", "Panel", "Window", "Text", "Button", "Slider", "Dropdown", "TextArea", "TextInput", "Image", "CheckBox", "Rect"})
        Check(e->RegisterObjectType(type, 0, asOBJ_REF | asOBJ_NOCOUNT), type);
    Global("void SetCursorVisible(bool)", asFUNCTION(SetCursorVisible));
    Global("bool ScreenSize(float &out, float &out)", asFUNCTION(UiScreenSize));
    Global("float FooterHeight()", asFUNCTION(UiFooterHeight));
    Global("bool CursorShown()", asFUNCTION(game::CursorShown));
    Global("void ResetPositions(const string &in pluginId)", asFUNCTION(ui::ResetPositions));
    Global("bool HasMovable(const string &in pluginId)", asFUNCTION(ui::HasMovable));

    Global("FooterButton@ AddFooterButton(const string &in)", asFUNCTION(AddFooterButton));
    Global("FooterButton@ AddMenuButton(const string &in)", asFUNCTION(AddMenuButton));
    Global("bool MainMenuShown()", asFUNCTION(MainMenuShown));
    Method("FooterButton", "bool Clicked()", asFUNCTION(FooterClicked));
    Method("FooterButton", "bool get_hovered() property", asFUNCTION(FooterHovered));
    Method("FooterButton", "void set_label(const string &in) property", asFUNCTION(FooterLabel));

    Global("Panel@ CreatePanel()", asFUNCTION(CreatePanel));
    Method("Panel", "void Clear()", asFUNCTION(PanelClear));
    Method("Panel", "void AddLine(const string &in)", asFUNCTION(PanelAddLine));
    Method("Panel", "void set_title(const string &in) property", asFUNCTION(PanelTitle));
    Method("Panel", "bool get_visible() property", asFUNCTION(PanelGetVisible));
    Method("Panel", "void set_visible(bool) property", asFUNCTION(PanelSetVisible));
    Method("Panel", "FooterButton@ AddButton(const string &in)", asFUNCTION(PanelAddButton));

    Global("Window@ CreateWindow()", asFUNCTION(NewWindow));
    Method("Window", "void SetAnchor(float, float)", asFUNCTION(WinAnchor));
    Method("Window", "void SetPivot(float, float)", asFUNCTION(WinPivot));
    Method("Window", "void SetOffset(float, float)", asFUNCTION(WinOffset));
    Method("Window", "void SetBackground(float, float, float, float)", asFUNCTION(WinBackground));
    Method("Window", "void SetCornerRadius(float)", asFUNCTION(WinCornerRadius));
    Method("Window", "void SetPadding(float x, float y)", asFUNCTION(WinPadding));
    Method("Window", "void SetRowGap(float)", asFUNCTION(WinRowGap));
    Method("Window", "void SetFont(const string &in font, const string &in typeface = \"\")", asFUNCTION(WinFont));
    Method("Text", "void SetFont(const string &in font, const string &in typeface = \"\")", asFUNCTION(TextFont));
    Method("Button", "void SetTextColor(float, float, float, float)", asFUNCTION(ButtonTextColor));
    Method("Button", "void SetCornerRadius(float)", asFUNCTION(ButtonCornerRadius));
    Method("Button", "void SetSize(float width, float height)", asFUNCTION(ButtonSize));
    Method("Button", "void SetIconFill(bool)", asFUNCTION(ButtonIconFill));
    Method("Button", "void SetIconInset(float)", asFUNCTION(ButtonIconInset));
    Method("Dropdown", "void SetStyle(float r, float g, float b, float a, float hoverR, float hoverG, float hoverB, float textR, float textG, float textB, float selectedR, float selectedG, float selectedB)", asFUNCTION(DropdownStyle));
    Method("Dropdown", "bool get_hovered() property", asFUNCTION(Hovered));
    Method("Button", "void SetFont(const string &in font, const string &in typeface = \"\")", asFUNCTION(TextFont));
    Method("Window", "bool get_visible() property", asFUNCTION(WinGetVisible));
    Method("Window", "void set_visible(bool) property", asFUNCTION(WinSetVisible));
    Method("Window", "Text@ AddText(const string &in, float size = 16)", asFUNCTION(WinText));
    Method("Window", "Text@ AddTextAt(const string &in, float size, float x, float y)", asFUNCTION(WinTextAt));
    Method("Window", "Rect@ AddRect(float x, float y, float width, float height)", asFUNCTION(WinRectAt));
    Method("Window", "Button@ AddButton(const string &in)", asFUNCTION(WinButton));
    Method("Window", "Button@ AddIconButton(const string &in)", asFUNCTION(WinIconButton));
    Method("Window", "Slider@ AddSlider(float)", asFUNCTION(WinSlider));
    Method("Window", "Dropdown@ AddDropdown(float)", asFUNCTION(WinDropdown));
    Method("Window", "void AddSpace(float)", asFUNCTION(WinSpace));
    Method("Window", "void NewRow()", asFUNCTION(WinNewRow));
    Method("Window", "void StartSidebar(float width)", asFUNCTION(WinStartSidebar));
    Method("Window", "void StartMain()", asFUNCTION(WinStartMain));
    Method("Window", "void SetScreenSize(float width, float height)", asFUNCTION(WinScreenSize));
    Method("Window", "void SetRect(float x, float y, float width, float height)", asFUNCTION(WinRect));
    Method("Window", "int StartView()", asFUNCTION(WinStartView));
    Method("Window", "void SetBlocksClicks(bool)", asFUNCTION(WinBlocksClicks));
    Method("Window", "CheckBox@ AddCheckBox(const string &in label, float size = 16)", asFUNCTION(WinCheckBox));
    Method("Window", "void DockInEditorDetails()", asFUNCTION(WinDockInEditorDetails));
    Method("Window", "void DockInHub()", asFUNCTION(WinDockInHub));
    Method("Window", "void DockInEditorTab(const string &in)", asFUNCTION(WinDockInEditorTab));
    Method("Window", "void DockInCreatePage(const string &in label)", asFUNCTION(WinDockInCreatePage));
    Method("Window", "bool IsTabOpen()", asFUNCTION(WinIsTabOpen));
    Method("Window", "void OpenTab()", asFUNCTION(WinOpenTab));
    Method("Window", "void StartHeader()", asFUNCTION(WinStartHeader));
    Method("Window", "int StartCard(bool clickable = false)", asFUNCTION(WinStartCard));
    Method("Window", "bool CardClicked(int card)", asFUNCTION(WinCardClicked));
    Method("Window", "void SetCardStyle(int card, float r, float g, float b, float a, float padX = -1, float padY = -1)", asFUNCTION(WinSetCardStyle));
    Method("Window", "void EndCard()", asFUNCTION(WinEndCard));
    Method("Window", "void SetCardBackground(float, float, float, float)", asFUNCTION(WinCardBackground));
    Method("Window", "void set_zOrder(int) property", asFUNCTION(WinSetZOrder));
    Method("Window", "int get_zOrder() property", asFUNCTION(WinGetZOrder));
    Method("Window", "void set_movable(bool) property", asFUNCTION(WinSetMovable));
    Method("Window", "bool get_movable() property", asFUNCTION(WinGetMovable));
    Method("Window", "bool get_hovered() property", asFUNCTION(WinGetHovered));
    Method("Window", "void ShowView(int)", asFUNCTION(WinShowView));
    Method("Window", "void ClearView(int)", asFUNCTION(WinClearView));
    Method("Window", "void SetScrolling(int, bool)", asFUNCTION(WinSetScrolling));
    Method("Window", "Image@ AddImage(const string &in path, float width, float height)", asFUNCTION(WinImage));
    Method("Window", "TextArea@ AddTextArea(float width, float height, float size = 14)", asFUNCTION(WinTextArea));
    Method("Window", "TextInput@ AddTextInput(float width, const string &in hint = \"\", float size = 18)", asFUNCTION(WinTextInput));

    Method("Text", "void set_text(const string &in) property", asFUNCTION(SetWidgetText));
    Method("Text", "string get_text() property", asFUNCTION(GetWidgetText));
    Method("Text", "void SetColor(float, float, float, float)", asFUNCTION(TextColor));
    Method("Text", "void SetPosition(float, float)", asFUNCTION(PlacedMove));
    Method("Rect", "void SetRect(float x, float y, float width, float height)", asFUNCTION(RectPlace));
    Method("Rect", "void SetColor(float, float, float, float)", asFUNCTION(RectColor));
    for (const char* type : {"Text", "Button", "Slider", "Dropdown", "TextArea", "TextInput", "Image", "Rect"}) {
        Method(type, "void set_visible(bool) property", asFUNCTION(SetWidgetVisible));
        Method(type, "bool get_visible() property", asFUNCTION(GetWidgetVisible));
    }
    Method("Text", "void set_size(float) property", asFUNCTION(SetTextSize));
    Method("Text", "float get_size() property", asFUNCTION(GetTextSize));
    Method("Text", "void SetWidth(float)", asFUNCTION(SetTextWidth));
    Method("Text", "void SetAlign(int)", asFUNCTION(SetTextAlign));
    Method("Text", "void SetFill(bool)", asFUNCTION(SetTextFill));
    Method("Text", "void SetWrap(bool)", asFUNCTION(SetTextWrap));
    Method("Button", "bool Clicked()", asFUNCTION(Clicked));
    Method("Button", "void SetTooltip(const string &in)", asFUNCTION(ButtonTooltip));
    Method("Button", "bool get_hovered() property", asFUNCTION(Hovered));
    Method("Button", "void SetBackground(float, float, float, float)", asFUNCTION(ButtonBackground));
    Method("Button", "void set_label(const string &in) property", asFUNCTION(SetWidgetText));
    Method("Button", "void set_icon(const string &in) property", asFUNCTION(SetWidgetText));
    Method("Slider", "float get_value() property", asFUNCTION(SliderGet));
    Method("Slider", "void set_value(float) property", asFUNCTION(SliderSet));
    Method("Slider", "bool get_dragging() property", asFUNCTION(SliderDragging));
    Method("Dropdown", "void AddOption(const string &in)", asFUNCTION(DropdownAdd));
    Method("Dropdown", "void ClearOptions()", asFUNCTION(DropdownClear));
    Method("Dropdown", "int get_selected() property", asFUNCTION(DropdownGet));
    Method("Dropdown", "void set_selected(int) property", asFUNCTION(DropdownSet));
    Method("Dropdown", "bool Changed()", asFUNCTION(DropdownChanged));
    Method("Image", "void set_path(const string &in) property", asFUNCTION(SetWidgetText));
    Method("Image", "string get_path() property", asFUNCTION(GetWidgetText));
    Method("TextArea", "void set_text(const string &in) property", asFUNCTION(SetWidgetText));
    Method("TextArea", "string get_text() property", asFUNCTION(GetWidgetText));
    Method("TextInput", "bool Submitted()", asFUNCTION(InputSubmitted));
    Method("TextInput", "string get_text() property", asFUNCTION(InputText));
    Method("TextInput", "string get_typed() property", asFUNCTION(InputTyped));
    Method("TextInput", "bool get_focused() property", asFUNCTION(InputFocused));
    Method("TextInput", "void Focus()", asFUNCTION(InputFocus));
    Method("TextInput", "void Submit()", asFUNCTION(InputSubmit));
    Method("TextInput", "void set_value(const string &in) property", asFUNCTION(InputSetValue));
    Method("TextInput", "void set_clearOnSubmit(bool) property", asFUNCTION(InputClearOnSubmit));
    // an x at the box's right end that empties it (set it straight after AddTextInput, before the window is shown)
    Method("TextInput", "void set_clearButton(bool) property", asFUNCTION(InputClearButton));
    Method("TextInput", "bool Cleared()", asFUNCTION(InputCleared));
    Method("TextInput", "void set_readOnly(bool) property", asFUNCTION(InputReadOnly));
    Method("CheckBox", "bool get_checked() property", asFUNCTION(CheckGet));
    Method("CheckBox", "void set_checked(bool) property", asFUNCTION(CheckSet));
    Method("CheckBox", "bool Changed()", asFUNCTION(CheckChanged));
    Method("CheckBox", "void SetColor(float, float, float, float)", asFUNCTION(CheckColor));
    Method("CheckBox", "void set_visible(bool) property", asFUNCTION(SetWidgetVisible));
    Method("CheckBox", "bool get_visible() property", asFUNCTION(GetWidgetVisible));
    for (const char* type : {"Text", "Button", "Slider", "Dropdown", "TextArea", "TextInput", "Image", "CheckBox"}) {
        Method(type, "void SetGapBefore(float)", asFUNCTION(SetWidgetGapBefore));
    }
}

// Keys are Windows virtual-key codes, and controller buttons after them (input.hpp); the common ones are named,
// plus A-Z and N0-N9.
const std::vector<std::pair<std::string, int>>& KeyNames() {
    static std::vector<std::pair<std::string, int>> names;
    if (!names.empty()) return names;
    names = {{"Space", 0x20}, {"Enter", 0x0D}, {"Escape", 0x1B}, {"Tab", 0x09}, {"Shift", 0x10}, {"Ctrl", 0x11}, {"Alt", 0x12}, {"Win", 0x5B}, {"RightWin", 0x5C},
             {"Left", 0x25}, {"Up", 0x26}, {"Right", 0x27}, {"Down", 0x28}, {"MouseLeft", 0x01}, {"MouseRight", 0x02},
             {"MouseMiddle", 0x04}, {"MouseBack", 0x05}, {"MouseForward", 0x06}, {"Backspace", 0x08}, {"PageUp", 0x21},
             {"PageDown", 0x22}, {"End", 0x23}, {"Home", 0x24}, {"Insert", 0x2D}, {"Delete", 0x2E}, {"Minus", 0xBD},
             {"Equals", 0xBB}, {"LeftBracket", 0xDB}, {"RightBracket", 0xDD}, {"Semicolon", 0xBA}, {"Quote", 0xDE},
             {"Comma", 0xBC}, {"Period", 0xBE}, {"Slash", 0xBF}, {"Backslash", 0xDC}, {"Tilde", 0xC0},
             {"NumpadPlus", 0x6B}, {"NumpadMinus", 0x6D}, {"NumpadMultiply", 0x6A}, {"NumpadDivide", 0x6F},
             {"F1", 0x70}, {"F2", 0x71}, {"F3", 0x72}, {"F4", 0x73}, {"F5", 0x74}, {"F6", 0x75},
             {"F7", 0x76}, {"F8", 0x77}, {"F9", 0x78}, {"F10", 0x79}, {"F11", 0x7A}, {"F12", 0x7B},
             {"PadA", input::kPadA}, {"PadB", input::kPadB}, {"PadX", input::kPadX}, {"PadY", input::kPadY},
             {"PadLB", input::kPadLB}, {"PadRB", input::kPadRB}, {"PadLT", input::kPadLT}, {"PadRT", input::kPadRT},
             {"PadL3", input::kPadL3}, {"PadR3", input::kPadR3}, {"PadView", input::kPadView}, {"PadMenu", input::kPadMenu},
             {"PadUp", input::kPadUp}, {"PadDown", input::kPadDown}, {"PadLeft", input::kPadLeft}, {"PadRight", input::kPadRight},
             {"PadStickUp", input::kPadStickUp}, {"PadStickDown", input::kPadStickDown}, {"PadStickLeft", input::kPadStickLeft},
             {"PadStickRight", input::kPadStickRight}};
    for (char c = 'A'; c <= 'Z'; ++c) names.push_back({std::string(1, c), c});
    for (char c = '0'; c <= '9'; ++c) names.push_back({std::string("N") + c, c});
    for (int i = 0; i < 10; ++i) names.push_back({"Numpad" + std::to_string(i), 0x60 + i});
    return names;
}
std::string KeyName(int key) {
    for (const auto& [name, code] : KeyNames())
        if (code == key) return name;
    return key ? "Key" + std::to_string(key) : "";
}
// As Pressed: while the player types in a plugin's text box only Escape reads, so it can still close a menu.
int AnyKeyPressed() {
    if (InputTaken()) return 0;
    if (ui::Typing()) return input::Pressed(kEscape) ? kEscape : 0;
    return input::AnyPressed();
}

void RegisterInput() {
    e->SetDefaultNamespace("Input");
    Check(e->RegisterEnum("Key"), "Input::Key");
    Check(e->RegisterEnumValue("Key", "None", 0), "None");
    for (const auto& [name, code] : KeyNames()) Check(e->RegisterEnumValue("Key", name.c_str(), code), name.c_str());
    Global("bool Pressed(Key)", asFUNCTION(KeyPressed));
    Global("bool Down(Key)", asFUNCTION(KeyDown));
    Global("bool MousePosition(float &out, float &out)", asFUNCTION(InputMousePosition));
    Global("float Wheel()", asFUNCTION(InputWheel));
    Global("Key AnyPressed()", asFUNCTION(AnyKeyPressed));
    Global("string Name(Key)", asFUNCTION(KeyName));
}

std::string RaceTrackKey() { return race::CurrentTrack().key; }
bool RaceBallPosition(double& x, double& y, double& z) { return race::BallPosition(&x, &y, &z); }
bool RaceBallVelocity(double& x, double& y, double& z) {
    plugins::GameWork work;
    return race::BallVelocity(&x, &y, &z);
}
bool RaceAddBallVelocity(double x, double y, double z) {
    plugins::GameWork work;
    return race::AddBallVelocity(x, y, z, plugins::Current());
}
bool RaceContinuousRespawn(bool enabled) {
    plugins::GameWork work;
    return race::ContinuousRespawn(plugins::Current(), enabled);
}
bool RaceCheckpointPosition(int index, double& x, double& y, double& z) { return race::CheckpointPosition(index, &x, &y, &z); }
std::string RaceTrackName() { return race::CurrentTrack().name; }
std::string RaceTrackAuthor() { return race::CurrentTrack().author; }
std::string RaceTrackImage() {
    const race::Track& t = race::CurrentTrack();
    return t.custom ? t.image : t.key.rfind("map:", 0) == 0 ? tracks::Image(t.key.substr(4)) : "";
}
double RaceAuthorTime() { return race::CurrentTrack().authorTime; }
bool RaceCustomTrack() { return race::CurrentTrack().custom; }
bool RaceInput(double& x, double& y, bool& jump) { return race::Input(&x, &y, &jump); }
bool RaceSetPaused(bool paused) {
    plugins::GameWork work;
    return race::SetPaused(paused);
}
bool RacePaused() { return race::Paused(); }
void RaceHideBall(bool hidden) { hud::HideBall(plugins::Current(), hidden); }
void RaceFreezeBall(bool frozen) { hud::FreezeBall(plugins::Current(), frozen); }
void RaceRollCamera(double degrees) { hud::RollCamera(plugins::Current(), degrees); }
void RaceMirrorSteering(bool mirrored) { hud::MirrorSteering(plugins::Current(), mirrored); }
std::string RaceSaveBall() {
    plugins::GameWork work;
    return race::SaveBall();
}
bool RaceLoadBall(const std::string& state, bool momentum) {
    plugins::GameWork work;
    return race::LoadBall(state, momentum);
}
void RaceStartPractice() {
    plugins::GameWork work;
    race::StartPractice();
}
bool RaceStartLocal() {
    plugins::GameWork work;
    return race::StartLocal();
}
bool RaceStartUnranked() {
    plugins::GameWork work;
    return race::StartUnranked();
}
bool RaceHoldStart(bool hold) {
    plugins::GameWork work;
    return race::HoldStart(plugins::Current(), hold);
}
bool RaceRestart() {
    plugins::GameWork work;
    return race::Restart();
}
bool RaceForceFreeCam(bool on) {
    plugins::GameWork work;
    return race::ForceFreeCam(plugins::Current(), on);
}

// Hud: Elements() takes a snapshot the other getters answer from, so a plugin walking the list sees one HUD.
std::vector<hud::Element> gHudSnapshot;
const hud::Element* HudFind(const std::string& key) {
    for (const auto& el : gHudSnapshot)
        if (el.key == key) return &el;
    return nullptr;
}
CScriptArray* HudElements() {
    plugins::GameWork work;
    gHudSnapshot = hud::Elements();
    CScriptArray* array = CScriptArray::Create(e->GetTypeInfoByDecl("array<string>"), static_cast<asUINT>(gHudSnapshot.size()));
    for (size_t i = 0; i < gHudSnapshot.size(); ++i) *static_cast<std::string*>(array->At(static_cast<asUINT>(i))) = gHudSnapshot[i].key;
    return array;
}
std::string HudName(const std::string& key) { const auto* el = HudFind(key); return el ? el->name : ""; }
std::string HudLabel(const std::string& key) { const auto* el = HudFind(key); return el ? el->label : ""; }
bool HudShown(const std::string& key) { const auto* el = HudFind(key); return el && el->shown; }
bool HudParentShown(const std::string& key) { const auto* el = HudFind(key); return el && el->parentShown; }
void HudSetLayout(const std::string& key, double x, double y, double scale, int mode) {
    hud::SetLayout(key, x, y, scale, mode, plugins::Current());
}
void HudClearLayout(const std::string& key) { hud::ClearLayout(key); }
void HudSetEditing(bool on) { hud::SetEditing(on, plugins::Current()); }
void HudSetBlink(const std::string& key) { hud::SetBlink(key, plugins::Current()); }
bool HudSetPartColor(const std::string& key, const std::string& part, float r, float g, float b, float a) {
    return hud::SetPartColor(key, part, r, g, b, a, plugins::Current());
}
void HudResetPartColor(const std::string& key, const std::string& part) { hud::ResetPartColor(key, part); }

bool RaceNextBounce(double& strength, double& x, double& y, double& z, double& nx, double& ny, double& nz, bool& ground);

void RegisterRace() {
    e->SetDefaultNamespace("Race");
    Global("bool OnTrack()", asFUNCTION(race::OnTrack));
    Global("bool IsActive()", asFUNCTION(race::Active));
    Global("int Restarts()", asFUNCTION(race::Restarts));
    Global("int Respawns()", asFUNCTION(race::Respawns));
    Global("int Falls()", asFUNCTION(race::Falls));
    Global("int CheckpointCount()", asFUNCTION(race::CheckpointCount));
    Global("bool CheckpointPosition(int, double &out, double &out, double &out)", asFUNCTION(RaceCheckpointPosition));
    Global("int CurrentCheckpoint()", asFUNCTION(race::CurrentCheckpoint));
    Global("int RunId()", asFUNCTION(race::RunId));
    Global("bool IsComplete()", asFUNCTION(race::Complete));
    Global("string TrackKey()", asFUNCTION(RaceTrackKey));
    Global("string TrackName()", asFUNCTION(RaceTrackName));
    Global("string TrackAuthor()", asFUNCTION(RaceTrackAuthor));
    Global("string TrackImage()", asFUNCTION(RaceTrackImage));
    Global("double AuthorTime()", asFUNCTION(RaceAuthorTime));
    Global("bool IsCustomTrack()", asFUNCTION(RaceCustomTrack));
    Global("bool GetInput(double &out, double &out, bool &out)", asFUNCTION(RaceInput));
    Global("bool SetPaused(bool)", asFUNCTION(RaceSetPaused));
    Global("bool IsPaused()", asFUNCTION(RacePaused));
    Global("string SaveBall()", asFUNCTION(RaceSaveBall));
    Global("bool LoadBall(const string &in, bool momentum = true)", asFUNCTION(RaceLoadBall));
    Global("void StartPractice()", asFUNCTION(RaceStartPractice));
    Global("bool StartLocal()", asFUNCTION(RaceStartLocal));
    Global("bool StartUnranked()", asFUNCTION(RaceStartUnranked));
    Global("bool IsUnranked()", asFUNCTION(race::Unranked));
    Global("int Phase()", asFUNCTION(race::RunPhase));
    Global("bool IsCountingDown()", asFUNCTION(race::CountingDown));
    Global("bool HoldStart(bool hold)", asFUNCTION(RaceHoldStart));
    Global("bool Restart()", asFUNCTION(RaceRestart));
    Global("bool ForceFreeCam(bool on)", asFUNCTION(RaceForceFreeCam));
    Global("bool IsPractice()", asFUNCTION(race::Practice));
    Global("void HideBall(bool)", asFUNCTION(RaceHideBall));
    Global("void FreezeBall(bool)", asFUNCTION(RaceFreezeBall));
    Global("void RollCamera(double degrees)", asFUNCTION(RaceRollCamera));
    Global("void MirrorSteering(bool mirrored = true)", asFUNCTION(RaceMirrorSteering));
    Global("bool BallPosition(double &out, double &out, double &out)", asFUNCTION(RaceBallPosition));
    Global("bool BallVelocity(double &out, double &out, double &out)", asFUNCTION(RaceBallVelocity));
    Global("bool AddBallVelocity(double, double, double)", asFUNCTION(RaceAddBallVelocity));
    Global("bool ContinuousRespawn(bool enabled = true)", asFUNCTION(RaceContinuousRespawn));
    Global("bool NextBounce(double &out strength, double &out x, double &out y, double &out z, double &out nx, double &out ny, "
           "double &out nz, bool &out ground)", asFUNCTION(RaceNextBounce));
}

void HudHideGame(bool hidden) { hud::HideGame(plugins::Current(), hidden); }
void HudHideEditor(bool hidden) { hud::HideEditor(plugins::Current(), hidden); }

void RegisterHud() {
    e->SetDefaultNamespace("Hud");
    Check(e->RegisterEnum("Mode"), "Hud::Mode");
    Check(e->RegisterEnumValue("Mode", "Normal", hud::kNormal), "Normal");
    Check(e->RegisterEnumValue("Mode", "Off", hud::kOff), "Off");
    Check(e->RegisterEnumValue("Mode", "On", hud::kOn), "On");
    Global("array<string>@ Elements()", asFUNCTION(HudElements));
    Global("string Name(const string &in)", asFUNCTION(HudName));
    Global("string Label(const string &in)", asFUNCTION(HudLabel));
    Global("bool Shown(const string &in)", asFUNCTION(HudShown));
    Global("bool ParentShown(const string &in)", asFUNCTION(HudParentShown));
    Global("void SetLayout(const string &in, double, double, double, Mode = Normal)", asFUNCTION(HudSetLayout));
    Global("void ClearLayout(const string &in)", asFUNCTION(HudClearLayout));
    Global("void SetEditing(bool)", asFUNCTION(HudSetEditing));
    Global("void SetBlink(const string &in)", asFUNCTION(HudSetBlink));
    Global("bool SetPartColor(const string &in, const string &in, float, float, float, float)", asFUNCTION(HudSetPartColor));
    Global("void ResetPartColor(const string &in, const string &in)", asFUNCTION(HudResetPartColor));
    Global("void HideGame(bool)", asFUNCTION(HudHideGame));
    Global("void HideEditor(bool)", asFUNCTION(HudHideEditor));
}

void RegisterEditor() {
    e->SetDefaultNamespace("Editor");
    Global("bool IsOpen()", asFUNCTION(editor::Open));
    Global("bool IsTesting()", asFUNCTION(race::EditorTesting));
    Global("array<int>@ Selection()", asFUNCTION(EditorSelection));
    Global("array<int>@ Placed()", asFUNCTION(EditorPlaced));
    Global("bool GetLocation(int, double &out, double &out, double &out)", asFUNCTION(EditorLocation));
    Global("bool GetRotation(int, double &out, double &out, double &out)", asFUNCTION(EditorRotation));
    Global("bool SetLocation(int, double, double, double)", asFUNCTION(EditorSetLocation));
    Global("bool CanRecolorMaterial(const string &in, const string &in)", asFUNCTION(EditorCanRecolorMaterial));
    Global("bool RecolorPiece(int, const string &in, const string &in)", asFUNCTION(EditorRecolorPiece));
    Global("bool SetRotation(int, double, double, double)", asFUNCTION(EditorSetRotation));
    Global("void ViewForward(double &out, double &out, double &out)", asFUNCTION(EditorViewForward));
    Global("bool ScreenPosition(int, float &out, float &out)", asFUNCTION(EditorScreenPosition));
    Global("bool SetOutline(int, bool)", asFUNCTION(EditorSetOutline));
    Global("void Select(const array<int>@)", asFUNCTION(EditorSelect));
    Global("bool MoveSelection(double, double, double)", asFUNCTION(EditorMoveSelection));
    Global("array<int>@ DuplicateSelection()", asFUNCTION(EditorDuplicate));
    Global("bool GetScale(int, double &out, double &out, double &out)", asFUNCTION(EditorScale));
    Global("bool Undo()", asFUNCTION(EditorUndo));
    Global("bool Redo()", asFUNCTION(EditorRedo));
    Global("int HistoryMoves()", asFUNCTION(editor::HistoryMoves));
    Global("bool BeginUndoStep(const string &in description = \"\")", asFUNCTION(EditorBeginUndoStep));
    Global("void EndUndoStep()", asFUNCTION(EditorEndUndoStep));
    Global("array<int>@ PlacePieces(const array<string>@ classes, const array<double>@ transforms, "
           "const array<string>@ materials = null, const string &in group = \"\")",
           asFUNCTION(EditorPlacePieces));
    Global("bool SetMaterial(int, const string &in, int slot = 0)", asFUNCTION(EditorSetMaterial));
    Global("bool GroupSelection(const string &in name = \"\")", asFUNCTION(EditorGroupSelection));
    Global("bool NameSelectionGroup(const string &in)", asFUNCTION(EditorNameSelectionGroup));
    Global("string SelectionGroupName()", asFUNCTION(EditorSelectionGroupName));
    Global("string GetMaterial(int, int slot = 0)", asFUNCTION(EditorMaterialName));
    Global("string ItemName(int)", asFUNCTION(EditorItemName));
    Global("string CurveData(int)", asFUNCTION(EditorCurveData));
    Global("string CurvePoints(int)", asFUNCTION(EditorCurvePoints));
    Global("string Sockets(int)", asFUNCTION(EditorSockets));
    Global("array<string>@ PaletteMaterials()", asFUNCTION(EditorPaletteMaterials));
    Global("string GreyTexture(const string &in, bool bumps = false)", asFUNCTION(EditorGreyTexture));
    Global("array<int>@ SpawnPieces(const array<string>@ classes, const array<double>@ transforms, bool drop = false)",
           asFUNCTION(EditorSpawnPieces));
    Global("array<int>@ ReplacePieces(const array<int>@ remove, const array<string>@ classes, const array<double>@ transforms, "
           "bool drop = false)",
           asFUNCTION(EditorReplacePieces));
    Global("void RotatePieces(const array<int>@, double, double, double, double, double, double)", asFUNCTION(EditorRotatePieces));
    Global("void SetTabCycling(bool)", asFUNCTION(editor::SetTabCycling));
    Global("void SetRotateAroundCenter(bool)", asFUNCTION(editor::SetRotateAroundCenter));
    Check(e->RegisterEnum("RotateMode"), "Editor::RotateMode");
    Check(e->RegisterEnumValue("RotateMode", "RotateDefault", editor::kRotateDefault), "RotateDefault");
    Check(e->RegisterEnumValue("RotateMode", "RotateAroundCenter", editor::kRotateAroundCenter), "RotateAroundCenter");
    Check(e->RegisterEnumValue("RotateMode", "RotateMirrored", editor::kRotateMirrored), "RotateMirrored");
    Global("void SetRotateMode(RotateMode)", asFUNCTION(editor::SetRotateMode));
    Global("RotateMode GetRotateMode()", asFUNCTION(editor::RotateMode));
    Check(e->RegisterEnum("ClickFlag"), "Editor::ClickFlag");
    Check(e->RegisterEnumValue("ClickFlag", "ClickShift", editor::kClickShift), "ClickShift");
    Check(e->RegisterEnumValue("ClickFlag", "ClickCtrl", editor::kClickCtrl), "ClickCtrl");
    Check(e->RegisterEnumValue("ClickFlag", "ClickAlt", editor::kClickAlt), "ClickAlt");
    Check(e->RegisterEnumValue("ClickFlag", "ClickOnGizmo", editor::kClickOnGizmo), "ClickOnGizmo");
    Global("bool NextClick(int &out, int &out, bool &out)", asFUNCTION(EditorNextClick));
    Global("array<int>@ Pieces()", asFUNCTION(EditorPieces));
    Global("string PieceClass(int)", asFUNCTION(editor::PieceClass));
    Global("string MapName()", asFUNCTION(EditorMapName));
    Global("bool Typing()", asFUNCTION(EditorTyping));
    Global("int AddToolbarChoice(const string &in, const array<string>@, int = 0)", asFUNCTION(EditorAddToolbarChoice));
    Global("int ToolbarChoice(int)", asFUNCTION(editor::ToolbarChoiceSelected));
    Global("void SetToolbarChoice(int, int)", asFUNCTION(editor::SetToolbarChoiceSelected));
    Global("void AddHotkey(const string &in, const string &in, const string &in = \"\")", asFUNCTION(EditorAddHotkey));
    Global("int BudgetLimit()", asFUNCTION(editor::BudgetLimit));
    Global("int BudgetUsed()", asFUNCTION(editor::BudgetUsed));
    Global("bool SetBudgetLimit(int)", asFUNCTION(EditorSetBudgetLimit));
    Global("int HideByMaterial(const string &in)", asFUNCTION(EditorHideByMaterial));
    Global("int ShowAll()", asFUNCTION(EditorShowAll));
}

// --- Cosmetics -----------------------------------------------------------------------------------------------------
// Image files must be inside the plugins folder: a plugin gives its own with Plugins::Folder().
std::wstring PluginFile(const std::string& path, bool* ok) {
    *ok = true;
    if (path.empty()) return L"";
    wchar_t full[MAX_PATH];
    const std::wstring wide = eng::Widen(path);
    const DWORD n = GetFullPathNameW(wide.c_str(), MAX_PATH, full, nullptr);
    const std::wstring root = plugins::Dir() + L"\\";
    const std::wstring resolved(full, n > 0 && n < MAX_PATH ? n : 0);
    if (resolved.empty() || _wcsnicmp(resolved.c_str(), root.c_str(), root.size()) != 0 ||
        GetFileAttributesW(resolved.c_str()) == INVALID_FILE_ATTRIBUTES) {
        hostlog::Write("warn", plugins::CurrentId(), "cosmetics: " + path + " is not a file in the plugins folder");
        *ok = false;
    }
    return resolved;
}
// A model file (models.hpp's format) in the plugins folder, read whole; "" for none. A 3D model file (.glb, .gltf,
// .obj) is a model of that mesh alone. The files a model's "mesh" lines name, and the pictures its "set" lines give a
// material, are found next to it, must be in the plugins folder too, and are passed on by their full path.
bool IsMeshFile(const std::string& path) {
    std::string lower = path;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char* ext : {".glb", ".gltf", ".obj"})
        if (lower.size() > std::strlen(ext) && lower.compare(lower.size() - std::strlen(ext), std::string::npos, ext) == 0) return true;
    return false;
}
bool ModelText(const std::string& path, std::string* text, bool hat = false) {
    text->clear();
    if (path.empty()) return true;
    bool ok = false;
    const std::wstring file = PluginFile(path, &ok);
    if (!ok) return false;
    if (IsMeshFile(path)) {
        // On a ball: standing on its bottom, 80 cm across; on a hat: on the hat slot, 40 cm across.
        *text = "mesh \"" + eng::Narrow(file.c_str(), static_cast<int>(file.size())) + (hat ? "\" size=40\n" : "\" size=80 at=0,0,-44\n");
        return true;
    }
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::string raw;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(h, buf, sizeof buf, &n, nullptr) && n > 0 && raw.size() < 256 * 1024) raw.append(buf, n);
    CloseHandle(h);
    const std::string folder = eng::Narrow(file.c_str(), static_cast<int>(file.find_last_of(L"\\/") + 1));
    std::stringstream lines(raw);
    std::string line;
    while (std::getline(lines, line)) {
        const size_t first = line.find_first_not_of(" \t");
        if (first != std::string::npos && line.compare(first, 5, "mesh ") == 0) {
            size_t at = line.find_first_not_of(" \t", first + 4), end;
            std::string name;
            if (at != std::string::npos && line[at] == '"') {
                end = line.find('"', at + 1);
                if (end == std::string::npos) end = line.size() - 1;
                name = line.substr(at + 1, end - at - 1);
                ++end;
            } else if (at != std::string::npos) {
                end = line.find_first_of(" \t\r", at);
                if (end == std::string::npos) end = line.size();
                name = line.substr(at, end - at);
            } else {
                end = line.size();
            }
            const bool absolute = name.size() > 1 && name[1] == ':';
            bool inside = false;
            const std::wstring resolved = PluginFile(absolute ? name : folder + name, &inside);
            if (!inside) return false;
            line = line.substr(0, first) + "mesh \"" + eng::Narrow(resolved.c_str(), static_cast<int>(resolved.size())) + "\"" + line.substr(end);
        } else if (first != std::string::npos && line.compare(first, 4, "set ") == 0) {
            // set <material> "<parameter>" <value>: a value that is a picture file (not a game asset, "/...") is the
            // plugin's own, next to the model.
            std::string value;
            size_t start = line.size(), stop = line.size(), at = first + 3;
            for (int word = 0; word < 3 && at < line.size(); ++word) {
                at = line.find_first_not_of(" \t", at);
                if (at == std::string::npos) break;
                size_t end;
                if (line[at] == '"') {
                    end = line.find('"', at + 1);
                    end = end == std::string::npos ? line.size() : end + 1;
                } else {
                    end = line.find_first_of(" \t\r", at);
                    if (end == std::string::npos) end = line.size();
                }
                if (word == 2) {
                    start = at, stop = end;
                    value = line[at] == '"' ? line.substr(at + 1, end - at - 2) : line.substr(at, end - at);
                }
                at = end;
            }
            std::string lower = value;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            auto ends = [&](const char* tail) {
                const size_t n = std::strlen(tail);
                return lower.size() > n && lower.compare(lower.size() - n, n, tail) == 0;
            };
            if (!value.empty() && value[0] != '/' && (ends(".png") || ends(".jpg") || ends(".jpeg"))) {
                const bool absolute = value.size() > 1 && value[1] == ':';
                bool inside = false;
                const std::wstring resolved = PluginFile(absolute ? value : folder + value, &inside);
                if (!inside) return false;
                line = line.substr(0, start) + "\"" + eng::Narrow(resolved.c_str(), static_cast<int>(resolved.size())) + "\"" + line.substr(stop);
            }
        }
        *text += line + "\n";
    }
    return true;
}
// Each cosmetic a plugin adds is also noted (packages.cpp), as one of its plugin's pack (the cosmetics page).
std::wstring ModelFile(const std::string& model) {
    bool ok = false;
    const std::wstring file = PluginFile(model, &ok);
    return ok ? file : L"";
}
bool CosmeticsAddBall(const std::string& id, const std::string& name, const std::string& image, const std::string& preview,
                      const std::string& model) {
    bool imageOk = false, previewOk = false;
    std::string text;
    const std::wstring file = PluginFile(image, &imageOk), picture = PluginFile(preview, &previewOk);
    const bool ok = imageOk && previewOk && ModelText(model, &text) && cosmetics::AddBall(id, name, file, picture, text);   // image "": clear
    if (ok) packages::NoteBall(id, name, file, picture, ModelFile(model));
    return ok;
}
bool CosmeticsSetBallModel(const std::string& id, const std::string& model) {
    std::string text, why;
    if (!packages::AddedByCaller("ball", id)) why = "this plugin hasn't added that ball";
    else if (!ModelText(model, &text)) why = "the model file can't be read, or isn't in this plugin's folder";
    else if (!cosmetics::SetBallModel(id, text)) why = "the model isn't valid";
    if (!why.empty()) {
        hostlog::Write("warn", plugins::CurrentId(), "Cosmetics::SetBallModel: " + id + ": " + why);
        return false;
    }
    packages::NoteModel("ball", id, ModelFile(model));
    return true;
}
bool CosmeticsAddHat(const std::string& id, const std::string& name, const std::string& mesh, double scale,
                     const std::string& preview, const std::string& model) {
    bool ok = false;
    std::string text;
    const std::wstring picture = PluginFile(preview, &ok);
    ok = ok && scale > 0 && ModelText(model, &text, true) && cosmetics::AddHat(id, name, mesh, scale, picture, text);
    if (ok) packages::NoteHat(id, name, mesh, scale, picture, ModelFile(model));
    return ok;
}
bool CosmeticsAddBfx(const std::string& id, const std::string& name, const std::string& base, double scale,
                     const std::string& preview, const std::string& system, const std::string& sound) {
    bool ok = false;
    const std::wstring picture = PluginFile(preview, &ok);
    ok = ok && scale > 0 && cosmetics::AddBfx(id, name, base, scale, picture, system, sound);
    if (ok) packages::NoteBfx(id, name, base, scale, picture, system, sound);
    return ok;
}
bool CosmeticsAddExtra(const std::string& slot, const std::string& id, const std::string& name, const std::string& preview,
                       const std::string& model) {
    bool ok = false;
    std::string text;
    const std::wstring picture = PluginFile(preview, &ok);
    ok = ok && ModelText(model, &text) && cosmetics::AddExtra(slot, id, name, picture, text);
    if (ok) packages::NoteExtra(slot, id, name, picture, ModelFile(model));
    return ok;
}
bool CosmeticsEquipExtra(const std::string& slot, const std::string& id) { return cosmetics::EquipExtra(slot, id); }
std::string CosmeticsEquippedExtra(const std::string& slot) { return cosmetics::EquippedExtra(slot); }
bool CosmeticsPreviewBall(double& x, double& y, double& z, double& radius, double& facing) {
    return cosmetics::PreviewBall(&x, &y, &z, &radius, &facing);
}
cosmetics::Kind KindOf(int kind) { return static_cast<cosmetics::Kind>(kind < 0 || kind > 2 ? 0 : kind); }
int CosmeticsCount(int kind) { return cosmetics::Count(KindOf(kind)); }
bool CosmeticsEquip(int kind, const std::string& id) { return kind >= 0 && kind <= 2 && cosmetics::Equip(KindOf(kind), id); }
std::string CosmeticsEquipped(int kind) { return kind >= 0 && kind <= 2 ? cosmetics::Equipped(KindOf(kind)) : ""; }

void LeaderboardNote(const std::string& note) { leaderboard::SetTitleNote(plugins::Current(), note); }
void LeaderboardOverallNote(const std::string& note) { leaderboard::SetOverallNote(plugins::Current(), note); }

void RegisterLeaderboard() {
    e->SetDefaultNamespace("Leaderboard");
    Global("int Players()", asFUNCTION(leaderboard::Players));
    Global("void SetTitleNote(const string &in)", asFUNCTION(LeaderboardNote));
    Global("int OverallPlayers()", asFUNCTION(leaderboard::OverallPlayers));
    Global("void SetOverallNote(const string &in)", asFUNCTION(LeaderboardOverallNote));
}

void RegisterCosmetics() {
    e->SetDefaultNamespace("Cosmetics");
    Check(e->RegisterEnum("Kind"), "Cosmetics::Kind");
    Check(e->RegisterEnumValue("Kind", "Ball", 0), "Ball");
    Check(e->RegisterEnumValue("Kind", "Hat", 1), "Hat");
    Check(e->RegisterEnumValue("Kind", "Bfx", 2), "Bfx");
    Global("bool AddBall(const string &in, const string &in, const string &in, const string &in = \"\", const string &in = \"\")",
           asFUNCTION(CosmeticsAddBall));
    Global("bool SetBallModel(const string &in, const string &in)", asFUNCTION(CosmeticsSetBallModel));
    Global("bool AddHat(const string &in, const string &in, const string &in, double, const string &in = \"\", const string &in = \"\")",
           asFUNCTION(CosmeticsAddHat));
    Global("bool AddBfx(const string &in, const string &in, const string &in, double, const string &in = \"\", const string &in = \"\", "
           "const string &in = \"\")",
           asFUNCTION(CosmeticsAddBfx));
    Global("int Count(Kind)", asFUNCTION(CosmeticsCount));
    Global("bool Equip(Kind, const string &in)", asFUNCTION(CosmeticsEquip));
    Global("string Equipped(Kind)", asFUNCTION(CosmeticsEquipped));
    Global("bool AddExtra(const string &in, const string &in, const string &in, const string &in, const string &in)",
           asFUNCTION(CosmeticsAddExtra));
    Global("bool EquipExtra(const string &in, const string &in)", asFUNCTION(CosmeticsEquipExtra));
    Global("string EquippedExtra(const string &in)", asFUNCTION(CosmeticsEquippedExtra));
    Global("bool PreviewBall(double &out x, double &out y, double &out z, double &out radius, double &out facing)",
           asFUNCTION(CosmeticsPreviewBall));
}

// --- ghosts, drawing and the camera -------------------------------------------------------------------------------
const ghosts::Ghost* GhostAt(int i) {
    const auto& all = ghosts::All();
    return i >= 0 && static_cast<size_t>(i) < all.size() ? &all[static_cast<size_t>(i)] : nullptr;
}
bool GhostsLoad(const std::string& leaderboard, int count) { return ghosts::Load(leaderboard, count); }
// A file of the calling plugin's own folder ("" if the name leaves it or the file can't be read).
// Refused: "..", a drive or stream (":"), a leading slash, a NUL, and Windows device names (CON, NUL, COM1...) in any part.
bool DeviceName(std::string part) {
    part = part.substr(0, part.find('.'));
    while (!part.empty() && (part.back() == ' ')) part.pop_back();
    for (char& ch : part) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (part == "CON" || part == "PRN" || part == "AUX" || part == "NUL" || part == "CONIN$" || part == "CONOUT$") return true;
    return part.size() == 4 && (part.rfind("COM", 0) == 0 || part.rfind("LPT", 0) == 0) && part[3] >= '0' && part[3] <= '9';
}
std::wstring OwnFile(const std::string& file) {
    if (file.empty() || file.find("..") != std::string::npos || file.find(':') != std::string::npos || file[0] == 92 || file[0] == 47 ||
        file.find('\0') != std::string::npos)
        return L"";
    for (size_t a = 0; a <= file.size();) {
        const size_t b = file.find_first_of("/\\", a);
        if (DeviceName(file.substr(a, b == std::string::npos ? std::string::npos : b - a))) return L"";
        if (b == std::string::npos) break;
        a = b + 1;
    }
    const std::wstring dir = plugins::CurrentDir();
    return dir.empty() ? L"" : dir + L"\\" + eng::Widen(file);
}
bool GhostsCrowdTrailStyle(int id, bool glow, float brightness, double fadeSeconds, float fadeMin) {
    return ghosts::CrowdTrailStyle(plugins::Current(), id, glow, brightness, fadeSeconds, fadeMin);
}
bool GhostsCrowdGroupGlass(int id, int group, float opacity) { return ghosts::CrowdGroupGlass(plugins::Current(), id, group, opacity); }
bool GhostsCrowdTrailsPending() { return ghosts::CrowdTrailsPending(plugins::Current()); }
bool GhostsCrowdBallScale(int id, double scale) { return ghosts::CrowdBallScale(plugins::Current(), id, scale); }
void GhostsPrefetchFile(const std::string& file) {
    const std::wstring path = OwnFile(file);
    if (!path.empty()) ghosts::PrefetchLocal(path);
}
bool GhostsPrefetchReady(const std::string& file) {
    const std::wstring path = OwnFile(file);
    return !path.empty() && ghosts::PrefetchReady(path);
}
int GhostsLoadFile(const std::string& file) {
    const std::wstring path = OwnFile(file);
    if (path.empty()) return -1;
    plugins::GameWork work;
    return ghosts::LoadLocal(path);
}
std::string PluginReadFile(const std::string& file) {
    const std::wstring path = OwnFile(file);
    if (path.empty()) return "";
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return "";
    std::string text;
    char buf[65536];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    fclose(f);
    std::erase(text, '\r');                     // (Windows line ends: scripts split on "\n" only)
    return text;
}
CScriptArray* PluginListFiles(const std::string& folder) {
    CScriptArray* array = CScriptArray::Create(e->GetTypeInfoByDecl("array<string>"));
    const std::wstring dir = folder.empty() ? plugins::CurrentDir() : OwnFile(folder);
    if (dir.empty()) return array;
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return array;
    std::vector<std::string> names;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        names.push_back(eng::Narrow(fd.cFileName, static_cast<int>(wcslen(fd.cFileName))));
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    std::sort(names.begin(), names.end());
    array->Resize(static_cast<asUINT>(names.size()));
    for (size_t i = 0; i < names.size(); ++i)
        *static_cast<std::string*>(array->At(static_cast<asUINT>(i))) = names[i];
    return array;
}
int GhostsPlayerBall(int i, bool realSkin) {
    plugins::GameWork work;
    return i < 0 ? 0 : ghosts::PlayerBall(plugins::Current(), static_cast<size_t>(i), realSkin);
}
bool GhostsBallName(int id, bool shown) { return ghosts::ShowPlayerName(plugins::Current(), id, shown); }
template <typename T>
std::vector<T> VectorOf(const CScriptArray* a) {
    std::vector<T> out;
    if (a)
        for (asUINT i = 0; i < a->GetSize(); ++i) out.push_back(*static_cast<const T*>(a->At(i)));
    return out;
}
int GhostsCrowdCreate(double radius, const CScriptArray* palette) {
    plugins::GameWork work;
    return ghosts::CrowdCreate(plugins::Current(), radius, VectorOf<float>(palette));
}
bool GhostsCrowdMembers(int id, const CScriptArray* ghostsIn, const CScriptArray* groups) {
    plugins::GameWork work;
    return ghosts::CrowdMembers(plugins::Current(), id, VectorOf<int>(ghostsIn), VectorOf<int>(groups));
}
bool GhostsCrowdSkins(int id) { return ghosts::CrowdSkins(plugins::Current(), id); }
bool GhostsCrowdTrails(int id, double radius, float opacity, double chunk) { return ghosts::CrowdTrails(plugins::Current(), id, radius, opacity, chunk); }
bool GhostsCrowdTrailsUpTo(int id, double t) { return ghosts::CrowdTrailsUpTo(plugins::Current(), id, t); }
bool GhostsCrowdShowTrails(int id, bool shown) { return ghosts::CrowdShowTrails(plugins::Current(), id, shown); }
bool GhostsCrowdTimes(int id, const CScriptArray* offsets, const CScriptArray* shown) {
    return ghosts::CrowdTimes(plugins::Current(), id, VectorOf<double>(offsets), VectorOf<bool>(shown));
}
bool GhostsCrowdPlace(int id, double t) {
    plugins::GameWork work;
    return ghosts::CrowdPlace(plugins::Current(), id, t);
}
bool GhostsPlaceBall(int id, int i, double t) { return i >= 0 && ghosts::PlacePlayerBall(plugins::Current(), id, static_cast<size_t>(i), t); }
bool DrawGlow(int id, float r, float g, float b, float bright) { return draw::Glow(plugins::Current(), id, r, g, b, bright); }
bool DrawFade(int id, float opacity) { return draw::Fade(plugins::Current(), id, opacity); }
bool GhostsView(int i, double t, double& x, double& y, double& z, double& pitch, double& yaw, double& fov) {
    plugins::GameWork work;
    double out[6];
    if (i < 0 || !ghosts::View(static_cast<size_t>(i), t, out)) return false;
    x = out[0];
    y = out[1];
    z = out[2];
    pitch = out[3];
    yaw = out[4];
    fov = out[5];
    return true;
}
std::string GhostsState() { return ghosts::State(); }
std::string GhostsLeaderboard() { return ghosts::Leaderboard(); }
int GhostsEntries() { return ghosts::Entries(); }
int GhostsWithoutReplay() { return ghosts::WithoutReplay(); }
int GhostsCount() { return static_cast<int>(ghosts::All().size()); }
std::string GhostName(int i) { const auto* g = GhostAt(i); return g ? g->replay.name : ""; }
int GhostRank(int i) { const auto* g = GhostAt(i); return g ? g->rank : 0; }
double GhostTime(int i) { const auto* g = GhostAt(i); return g ? g->replay.time : 0; }
bool GhostIsOwn(int i) { const auto* g = GhostAt(i); return g && g->own; }
int GhostSampleCount(int i) { const auto* g = GhostAt(i); return g ? static_cast<int>(g->replay.samples.size()) : 0; }
bool GhostSample(int i, int j, double& t, double& x, double& y, double& z) {
    const auto* g = GhostAt(i);
    if (!g || j < 0 || static_cast<size_t>(j) >= g->replay.samples.size()) return false;
    const auto& s = g->replay.samples[static_cast<size_t>(j)];
    t = s.t;
    x = s.at.x;
    y = s.at.y;
    z = s.at.z;
    return true;
}
bool GhostPosition(int i, double t, double& x, double& y, double& z) {
    const auto* g = GhostAt(i);
    if (!g) return false;
    const auto p = ghostdata::At(g->replay, t);
    x = p.x;
    y = p.y;
    z = p.z;
    return true;
}
CScriptArray* DoubleArray(const std::vector<double>& values) {
    CScriptArray* array = CScriptArray::Create(e->GetTypeInfoByDecl("array<double>"), static_cast<asUINT>(values.size()));
    for (asUINT k = 0; k < values.size(); ++k) *static_cast<double*>(array->At(k)) = values[k];
    return array;
}
CScriptArray* GhostSplits(int i) { const auto* g = GhostAt(i); return DoubleArray(g ? g->replay.splits : std::vector<double>{}); }
CScriptArray* GhostOrder(int i) { return IdArray(i >= 0 ? ghosts::Order(static_cast<size_t>(i)) : std::vector<int>{}); }
int GhostsCheckpointCount() { return static_cast<int>(ghosts::Checkpoints().size()); }
bool GhostsCheckpoint(int k, int& number, double& x, double& y, double& z) {
    const auto all = ghosts::Checkpoints();
    if (k < 0 || static_cast<size_t>(k) >= all.size()) return false;
    const auto& c = all[static_cast<size_t>(k)];
    number = c.number;
    x = c.at.x;
    y = c.at.y;
    z = c.at.z;
    return true;
}

std::vector<std::array<double, 3>> PathOf(const CScriptArray* xyz) {
    std::vector<std::array<double, 3>> path;
    if (!xyz) return path;
    for (asUINT k = 0; k + 2 < xyz->GetSize(); k += 3)
        path.push_back({*static_cast<const double*>(xyz->At(k)), *static_cast<const double*>(xyz->At(k + 1)), *static_cast<const double*>(xyz->At(k + 2))});
    return path;
}
int DrawTube(const CScriptArray* xyz, double radius, float r, float g, float b, bool glow, float opacity) {
    plugins::GameWork work;
    return draw::Tube(plugins::Current(), PathOf(xyz), radius, r, g, b, glow, opacity < 0 ? 0 : opacity);
}
int DrawSegments(const CScriptArray* xyz, double radius, float r, float g, float b, bool glow, float opacity) {
    plugins::GameWork work;
    return draw::Segments(plugins::Current(), PathOf(xyz), radius, r, g, b, glow, opacity);
}
bool DrawRetube(int id, const CScriptArray* xyz, double radius) {
    plugins::GameWork work;
    return draw::Retube(plugins::Current(), id, PathOf(xyz), radius);
}
// base64 of little-endian signed integers (bytes 1, 2 or 4 each; 1 = unsigned bytes) as numbers: compact data files
CScriptArray* Base64Ints(const std::string& b64, int bytes) {
    static const std::string kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> raw;
    raw.reserve(b64.size() * 3 / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : b64) {
        const size_t v = kAlphabet.find(ch);
        if (v == std::string::npos) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            raw.push_back(static_cast<uint8_t>((acc >> bits) & 0xff));
        }
    }
    if (bytes != 1 && bytes != 2 && bytes != 4) bytes = 1;
    const size_t n = raw.size() / static_cast<size_t>(bytes);
    asITypeInfo* type = asGetActiveContext()->GetEngine()->GetTypeInfoByDecl("array<int>");
    CScriptArray* out = CScriptArray::Create(type, static_cast<asUINT>(n));
    for (size_t k = 0; k < n; ++k) {
        int v = 0;
        if (bytes == 1) v = raw[k];
        else if (bytes == 2) { int16_t x; std::memcpy(&x, raw.data() + k * 2, 2); v = x; }
        else { int32_t x; std::memcpy(&x, raw.data() + k * 4, 4); v = x; }
        *static_cast<int*>(out->At(static_cast<asUINT>(k))) = v;
    }
    return out;
}
int DrawBall(double radius, float r, float g, float b, bool glow) {
    plugins::GameWork work;
    return draw::Ball(plugins::Current(), radius, r, g, b, glow);
}
bool DrawMove(int id, double x, double y, double z) { return draw::Move(plugins::Current(), id, x, y, z); }
int DrawModel(const std::string& file) {
    std::string text, error;
    if (!ModelText(file, &text)) return 0;
    plugins::GameWork work;         // building the meshes (measured: 4 MB of glTF took over 50 ms) isn't the script's time
    const int id = draw::Model(plugins::Current(), text, &error);
    if (!id) hostlog::Write("warn", plugins::CurrentId(), "draw: " + file + ": the model is not valid (" + error + ")");
    return id;
}
bool SkySetPanorama(const std::string& image, const std::string& mesh, const std::string& material) {
    bool okImage = false, okMesh = false;
    const std::wstring img = PluginFile(image, &okImage);
    const std::wstring msh = PluginFile(mesh, &okMesh);
    if (!okImage || !okMesh || img.empty() || msh.empty() || material.rfind("/Game/Mods/", 0) != 0) return false;
    plugins::GameWork work;
    std::string error;
    if (sky::SetPanorama(plugins::Current(), img, msh, eng::Widen(material), &error)) return true;
    hostlog::Write("warn", plugins::CurrentId(), "sky: " + mesh + " or its material is not valid (" + error + ")");
    return false;
}
bool SkySetExposure(double exposure) {
    plugins::GameWork work;
    return sky::SetExposure(plugins::Current(), exposure);
}
bool SkySetTint(double r, double g, double b) {
    plugins::GameWork work;
    return sky::SetTint(plugins::Current(), r, g, b);
}
bool SkySetRadius(double radius) {
    plugins::GameWork work;
    return sky::SetRadius(plugins::Current(), radius);
}
bool SkySetYaw(double degrees) {
    plugins::GameWork work;
    return sky::SetYaw(plugins::Current(), degrees);
}
void SkyClear() {
    plugins::GameWork work;
    sky::Clear(plugins::Current());
}
bool DrawCollide(int id, bool on) {
    plugins::GameWork work;         // cooking the collision of a whole track's triangles is the host's time
    std::string why;
    if (draw::Collide(plugins::Current(), id, on, &why)) return true;
    hostlog::Write("warn", plugins::CurrentId(), "draw: Collide refused: " + why);
    return false;
}
bool DrawTurn(int id, double pitch, double yaw, double roll) { return draw::Turn(plugins::Current(), id, pitch, yaw, roll); }
bool DrawScale(int id, double scale) { return draw::Scale(plugins::Current(), id, scale); }
bool DrawEffect(const std::string& system, double x, double y, double z, double scale, double nx, double ny, double nz) {
    return draw::Effect(system, x, y, z, scale, nx, ny, nz);
}
bool DrawSound(const std::string& sound, double volume, double pitch) { return draw::Sound(sound, volume, pitch); }
bool PostProcessSet(const std::string& name, double x, double y, double z, double w) {
    std::string error;
    if (postprocess::Set(plugins::Current(), name, x, y, z, w, &error)) return true;
    hostlog::Write("warn", plugins::CurrentId(), "post-process: " + error);
    return false;
}
bool PostProcessWeight(double weight) { return postprocess::Weight(plugins::Current(), weight); }
void PostProcessClear() { postprocess::Clear(plugins::Current()); }
bool CameraShake(double scale) { return draw::Shake(scale); }
// Bounces: each plugin reads from its own place in the list (race.hpp), starting from the first call.
std::map<int, int> gBounceRead;
bool RaceNextBounce(double& strength, double& x, double& y, double& z, double& nx, double& ny, double& nz, bool& ground) {
    const int plugin = plugins::Current();
    auto it = gBounceRead.find(plugin);
    if (it == gBounceRead.end()) it = gBounceRead.emplace(plugin, race::LatestBounce()).first;
    race::Bounce b;
    if (!race::BounceAfter(it->second, &b)) return false;
    it->second = b.serial;
    strength = b.strength, x = b.x, y = b.y, z = b.z, nx = b.nx, ny = b.ny, nz = b.nz, ground = b.ground;
    return true;
}
bool DrawShow(int id, bool shown) { return draw::Show(plugins::Current(), id, shown); }
void DrawRemove(int id) { draw::Remove(plugins::Current(), id); }
void DrawClear() { draw::Clear(plugins::Current()); }
bool CameraProject(double x, double y, double z, float& sx, float& sy) {
    double a = 0, b = 0;
    const bool ok = draw::Project(x, y, z, &a, &b);
    sx = static_cast<float>(a);
    sy = static_cast<float>(b);
    return ok;
}
bool CameraDeproject(float sx, float sy, double& ox, double& oy, double& oz, double& dx, double& dy, double& dz) {
    double o[3] = {0, 0, 0}, d[3] = {0, 0, 0};
    const bool ok = draw::Deproject(sx, sy, o, d);
    ox = o[0], oy = o[1], oz = o[2], dx = d[0], dy = d[1], dz = d[2];
    return ok;
}
bool CameraInspecting() { return draw::Inspecting(); }
bool CameraTake() { return draw::TakeCamera(plugins::Current()); }
bool CameraSet(double x, double y, double z, double pitch, double yaw, double fov) {
    return draw::SetCamera(plugins::Current(), x, y, z, pitch, yaw, fov);
}
void CameraRelease() { draw::ReleaseCamera(plugins::Current()); }
bool CameraHas() { return draw::HasCamera(plugins::Current()); }
// The actors camera traces ignore: the pawn and every ball (the player's, other balls on the track and their skin
// actors): a plugin camera follows balls, so a ball between it and its target must not pull the shot in, and a line
// drawn on the track goes under a ball, not over it. The list of balls is refreshed twice a second.
std::vector<eng::Obj> TraceIgnored(eng::Obj controller) {
    eng::Obj pawn = eng::Call(controller, "K2_GetPawn").ReturnObj();
    static std::vector<eng::Weak> balls;
    static double ballsAt = -1;
    const double now = game::Seconds();
    if (now - ballsAt > 0.5 || now < ballsAt) {
        ballsAt = now;
        balls.clear();
        static eng::Obj actorCls = nullptr;
        if (!actorCls) actorCls = eng::FindClass("Actor");
        eng::ForEachObject([&](eng::Obj o) {
            if (!eng::IsA(o, actorCls) || eng::IsDefaultObject(o)) return true;
            const std::string n = eng::ObjName(o);
            if (n.find("RollingBall") != std::string::npos || n.find("BP_LBall") != std::string::npos) balls.push_back(eng::MakeWeak(o));
            return true;
        });
    }
    std::vector<eng::Obj> ignore;
    if (pawn) ignore.push_back(pawn);
    for (auto& w : balls)
        if (eng::Obj o = eng::Get(w)) ignore.push_back(o);
    return ignore;
}

// Camera::Sweep: a sphere swept from (sx,sy,sz) to (ex,ey,ez) on the Camera trace channel, the balls ignored.
// fraction = how far along it got before the first blocking hit (1 = clear). For plugin cameras: pull in when blocked.
bool CameraSweep(double sx, double sy, double sz, double ex, double ey, double ez, double radius, double& fraction) {
    fraction = 1;
    plugins::GameWork work;
    eng::Obj controller = game::PlayerController();
    eng::Obj library = eng::FindCdo("KismetSystemLibrary");
    if (!controller || !library) return false;
    std::vector<eng::Obj> ignore = TraceIgnored(controller);
    struct {
        eng::Obj* data;
        int32_t num, max;
    } actors{ignore.data(), static_cast<int32_t>(ignore.size()), static_cast<int32_t>(ignore.size())};
    eng::Params trace(eng::FunctionOn(library, "SphereTraceSingle"));
    const editor::Vec3 a{sx, sy, sz}, b{ex, ey, ez};
    trace.Set("WorldContextObject", controller);
    trace.Set("Start", a);
    trace.Set("End", b);
    trace.Set("Radius", static_cast<float>(radius));
    trace.Set("TraceChannel", uint8_t{1});              // TraceTypeQuery2 = ECC_Camera
    trace.Set("ActorsToIgnore", actors);
    trace.Set("bIgnoreSelf", uint8_t{1});
    if (!eng::Invoke(library, trace)) return false;
    if (!trace.ReturnBool()) return true;
    static eng::Prop timeProp;
    if (!timeProp) timeProp = eng::FindProp(eng::StructOf(eng::FindProp(trace.Fn(), "OutHit")), "Time");
    const uint8_t* hit = trace.Get("OutHit");
    if (!hit || !timeProp) return true;
    float t = 1;
    std::memcpy(&t, hit + timeProp.offset, sizeof t);
    fraction = t < 0 ? 0 : t > 1 ? 1 : t;
    return true;
}

// Camera::Pick / PickOn: what is under a point on screen. Pick is the first thing the cursor's ray meets on the
// Visibility or Camera channel (balls ignored), with an id for the object (its component) that stays the same for that object until the map
// changes; PickOn traces that one object alone, whatever is in front of it. For lines drawn on surfaces that keep to the
// surface they started on.
std::vector<eng::Weak> gPickSurfaces;
int gPickGeneration = -1;

int PickSurfaceId(eng::Obj component) {
    if (gPickGeneration != game::Generation()) {
        gPickSurfaces.clear();
        gPickGeneration = game::Generation();
    }
    for (size_t k = 0; k < gPickSurfaces.size(); ++k)
        if (eng::Get(gPickSurfaces[k]) == component) return static_cast<int>(k) + 1;
    gPickSurfaces.push_back(eng::MakeWeak(component));
    return static_cast<int>(gPickSurfaces.size());
}

constexpr double kPickReach = 1.0e6;

bool CameraPick(float sx, float sy, double& x, double& y, double& z, double& nx, double& ny, double& nz, int& surface) {
    x = y = z = nx = ny = nz = 0;
    surface = 0;
    plugins::GameWork work;
    double o[3], d[3];
    eng::Obj controller = game::PlayerController();
    eng::Obj library = eng::FindCdo("KismetSystemLibrary"), statics = eng::FindCdo("GameplayStatics");
    if (!controller || !library || !statics || !draw::Deproject(sx, sy, o, d)) return false;
    std::vector<eng::Obj> ignore = TraceIgnored(controller);
    struct {
        eng::Obj* data;
        int32_t num, max;
    } actors{ignore.data(), static_cast<int32_t>(ignore.size()), static_cast<int32_t>(ignore.size())};
    const editor::Vec3 a{o[0], o[1], o[2]}, b{o[0] + d[0] * kPickReach, o[1] + d[1] * kPickReach, o[2] + d[2] * kPickReach};
    // The nearer hit of the Visibility and Camera channels: neither alone is what is seen (measured on stasis: the
    // start pad blocks only Camera, so Visibility passes through it to the track under it; the arena floor blocks
    // only Visibility).
    float nearest = 2;
    eng::Obj component = nullptr;
    double at[3] = {0, 0, 0}, normal[3] = {0, 0, 0};
    for (uint8_t channel : {uint8_t{0}, uint8_t{1}}) {      // TraceTypeQuery1 = ECC_Visibility, 2 = ECC_Camera
        eng::Params trace(eng::FunctionOn(library, "LineTraceSingle"));
        trace.Set("WorldContextObject", controller);
        trace.Set("Start", a);
        trace.Set("End", b);
        trace.Set("TraceChannel", channel);
        trace.Set("bTraceComplex", uint8_t{0});
        trace.Set("ActorsToIgnore", actors);
        trace.Set("bIgnoreSelf", uint8_t{1});
        if (!eng::Invoke(library, trace) || !trace.ReturnBool()) continue;
        size_t size = 0;
        const uint8_t* hit = trace.Get("OutHit", &size);
        eng::Params broken(eng::FunctionOn(statics, "BreakHitResult"));
        if (!hit || !broken.Set("Hit", hit, size) || !eng::Invoke(statics, broken)) continue;
        float time = 2;
        if (const uint8_t* t = broken.Get("Time")) std::memcpy(&time, t, sizeof time);
        if (time >= nearest) continue;
        nearest = time;
        component = broken.GetObj("HitComponent");
        if (const uint8_t* l = broken.Get("ImpactPoint")) std::memcpy(at, l, sizeof at);
        if (const uint8_t* n = broken.Get("ImpactNormal")) std::memcpy(normal, n, sizeof normal);
    }
    if (nearest > 1) return false;
    x = at[0], y = at[1], z = at[2], nx = normal[0], ny = normal[1], nz = normal[2];
    surface = component ? PickSurfaceId(component) : 0;
    return true;
}

bool CameraPickOn(int surface, float sx, float sy, double& x, double& y, double& z, double& nx, double& ny, double& nz) {
    x = y = z = nx = ny = nz = 0;
    plugins::GameWork work;
    if (gPickGeneration != game::Generation() || surface < 1 || surface > static_cast<int>(gPickSurfaces.size())) return false;
    eng::Obj component = eng::Get(gPickSurfaces[static_cast<size_t>(surface - 1)]);
    double o[3], d[3];
    if (!component || !draw::Deproject(sx, sy, o, d)) return false;
    const editor::Vec3 a{o[0], o[1], o[2]}, b{o[0] + d[0] * kPickReach, o[1] + d[1] * kPickReach, o[2] + d[2] * kPickReach};
    eng::Params trace(eng::FunctionOn(component, "K2_LineTraceComponent"));
    trace.Set("TraceStart", a);
    trace.Set("TraceEnd", b);
    trace.Set("bTraceComplex", uint8_t{0});
    trace.Set("bShowTrace", uint8_t{0});
    trace.Set("bPersistentShowTrace", uint8_t{0});
    if (!eng::Invoke(component, trace) || !trace.ReturnBool()) return false;
    if (const uint8_t* l = trace.Get("HitLocation")) std::memcpy(&x, l, sizeof x), std::memcpy(&y, l + 8, sizeof y), std::memcpy(&z, l + 16, sizeof z);
    if (const uint8_t* n = trace.Get("HitNormal")) std::memcpy(&nx, n, sizeof nx), std::memcpy(&ny, n + 8, sizeof ny), std::memcpy(&nz, n + 16, sizeof nz);
    return true;
}

CScriptArray* StringArrayOf(const std::vector<std::string>& values) {
    CScriptArray* array = CScriptArray::Create(e->GetTypeInfoByDecl("array<string>"), static_cast<asUINT>(values.size()));
    for (asUINT k = 0; k < values.size(); ++k) *static_cast<std::string*>(array->At(k)) = values[k];
    return array;
}
CScriptArray* PluginNetDomains(unsigned i) { return StringArrayOf(PluginAt(i).netDomains); }
CScriptArray* TracksOfficial() {
    plugins::GameWork work;
    std::vector<std::string> levels;
    for (const auto& t : tracks::OfficialTracks()) levels.push_back(t.level);
    return StringArrayOf(levels);
}
std::string TracksGroup(const std::string& level) {
    plugins::GameWork work;
    for (const auto& t : tracks::OfficialTracks())
        if (t.level == level) return t.group;
    return "";
}
std::string TracksImage(const std::string& level) {
    plugins::GameWork work;
    return tracks::Image(level);
}
bool TracksOpen(const std::string& level) {
    plugins::GameWork work;
    return tracks::Open(level);
}
std::string TracksResultImage(int i) { return i < 0 ? "" : tracks::ResultImage(static_cast<size_t>(i)); }
std::string TracksTitle(const std::string& level) {
    plugins::GameWork work;
    return tracks::Title(level);
}
void TracksSearch(const std::string& text) { tracks::Search(text); }
std::string TracksSearchState() { return tracks::SearchState(); }
int TracksResultCount() { return static_cast<int>(tracks::Results().size()); }
int TracksTotal() { return tracks::Total(); }
std::string TracksResultTitle(int i) {
    const auto& r = tracks::Results();
    return i >= 0 && static_cast<size_t>(i) < r.size() ? r[static_cast<size_t>(i)].title : "";
}
std::string TracksResultId(int i) {
    const auto& r = tracks::Results();
    return i >= 0 && static_cast<size_t>(i) < r.size() ? std::to_string(r[static_cast<size_t>(i)].id) : "";
}
bool TracksOpenWorkshop(const std::string& id) {
    plugins::GameWork work;
    return tracks::OpenWorkshop(std::strtoull(id.c_str(), nullptr, 10));
}
std::string TracksOpenState() { return tracks::OpenState(); }
bool TracksOpenLocal(const std::string& file) {
    plugins::GameWork work;
    return tracks::OpenLocal(file);
}
std::string TracksLocalFolder() { return tracks::LocalMapsFolder(); }
std::string TracksCreateTemporaryMap(const std::string& key, const std::string& mapJson) {
    plugins::GameWork work;
    return tracks::CreateTemporaryMap(plugins::Current(), plugins::CurrentId(), key, mapJson);
}
bool TracksRemoveTemporaryMap(const std::string& file) {
    plugins::GameWork work;
    return tracks::RemoveTemporaryMap(plugins::Current(), file);
}
// A path OwnFile refuses (outside the plugin's folder) says so in OpenState, as the host's other refusals do.
constexpr char kNotOwnFile[] = "not a file in the plugin's own folder (a relative path, no '..')";
int TracksInstallLocalMap(const std::string& file) {
    const std::wstring path = OwnFile(file);
    if (path.empty()) {
        tracks::RefuseOpen(kNotOwnFile);
        return -1;
    }
    plugins::GameWork work;
    return tracks::InstallLocalMap(path);
}
int TracksInstallLocalMapAs(const std::string& file, const std::string& target) {
    const std::wstring path = OwnFile(file);
    if (path.empty()) {
        tracks::RefuseOpen(kNotOwnFile);
        return -1;
    }
    plugins::GameWork work;
    return tracks::InstallLocalMapAs(path, eng::Widen(target));
}
bool TracksOpenLocalList(const CScriptArray* files, int index) {
    std::vector<std::string> names;
    for (asUINT i = 0; files && i < files->GetSize(); ++i) names.push_back(*static_cast<const std::string*>(files->At(i)));
    plugins::GameWork work;
    return tracks::OpenLocalList(names, index);
}

// --- Workshop ------------------------------------------------------------------------------------------------------
uint64_t IdOf(const std::string& s) { return std::strtoull(s.c_str(), nullptr, 10); }
std::string IdText(uint64_t id) { return id ? std::to_string(id) : ""; }
int Reported(int query, const std::string& error) {
    if (query < 0) hostlog::Write("warn", plugins::CurrentId(), "Workshop: " + error);
    return query;
}
int WorkshopFind(const std::string& text, const std::string& sort, int page, int days, const CScriptArray* with,
                 const CScriptArray* without, bool anyTag) {
    std::string error;
    return Reported(workshop::Find(text, sort, page, days, VectorOf<std::string>(with), VectorOf<std::string>(without), anyTag, &error), error);
}
int WorkshopFindList(const std::string& list, const std::string& user, const std::string& sort, int page) {
    std::string error;
    return Reported(workshop::FindList(list, IdOf(user), sort, page, &error), error);
}
int WorkshopFindIds(const CScriptArray* ids) {
    std::vector<uint64_t> numbers;
    for (const auto& id : VectorOf<std::string>(ids))
        if (uint64_t n = IdOf(id)) numbers.push_back(n);
    std::string error;
    return Reported(workshop::FindIds(numbers, &error), error);
}
std::string WorkshopState(int q) { return workshop::State(q); }
int WorkshopCount(int q) { return workshop::Count(q); }
int WorkshopTotal(int q) { return workshop::Total(q); }
std::string WorkshopId(int q, int i) { return IdText(workshop::IdAt(q, i)); }
void WorkshopForget(int q) { workshop::Forget(q); }
const steam::Details& ItemOf(const std::string& id) {
    static const steam::Details none;
    const steam::Details* item = workshop::Item(IdOf(id));
    return item ? *item : none;
}
std::string WorkshopTitle(const std::string& id) { return ItemOf(id).title; }
std::string WorkshopAuthor(const std::string& id) { return IdText(ItemOf(id).owner); }
std::string WorkshopDescription(const std::string& id) { return ItemOf(id).description; }
std::string WorkshopTags(const std::string& id) { return ItemOf(id).tags; }
int64_t WorkshopCreated(const std::string& id) { return ItemOf(id).created; }
int64_t WorkshopUpdated(const std::string& id) { return ItemOf(id).updated; }
int WorkshopVotesUp(const std::string& id) { return static_cast<int>(ItemOf(id).votesUp); }
int WorkshopVotesDown(const std::string& id) { return static_cast<int>(ItemOf(id).votesDown); }
float WorkshopScore(const std::string& id) { return ItemOf(id).score; }
int64_t WorkshopPlays(const std::string& id) { return static_cast<int64_t>(ItemOf(id).plays); }
int64_t WorkshopSubscribers(const std::string& id) { return static_cast<int64_t>(ItemOf(id).subscribers); }
int64_t WorkshopFavorites(const std::string& id) { return static_cast<int64_t>(ItemOf(id).favorites); }
int64_t WorkshopSize(const std::string& id) { return ItemOf(id).size; }
std::string WorkshopImage(const std::string& id) { return workshop::Image(IdOf(id)); }
std::string WorkshopName(const std::string& steamId) { return workshop::Name(IdOf(steamId)); }
std::string WorkshopMe() { return IdText(workshop::Me()); }
double WorkshopMyBest(const std::string& id) {
    plugins::GameWork work;
    return workshop::MyBest(IdOf(id));
}
int WorkshopMyMedal(const std::string& id) {
    plugins::GameWork work;
    return workshop::MyMedal(IdOf(id));
}
CScriptArray* WorkshopFinished() {
    plugins::GameWork work;
    std::vector<std::string> ids;
    for (uint64_t id : workshop::Finished()) ids.push_back(std::to_string(id));
    return StringArrayOf(ids);
}
int WorkshopMyRank(const std::string& id) { return workshop::MyRank(IdOf(id)); }
int WorkshopPlayers(const std::string& id) { return workshop::Players(IdOf(id)); }

bool HubShown() {
    plugins::GameWork work;
    return hub::Shown();
}
bool HubSearch(const std::string& text, const std::string& sort, int days, const std::string& author, const CScriptArray* withTags,
               bool anyTag, bool gameTags, bool show) {
    plugins::GameWork work;
    std::string error;
    if (hub::Search(text, sort, days, IdOf(author), VectorOf<std::string>(withTags), show, anyTag, gameTags, &error)) return true;
    hostlog::Write("warn", plugins::CurrentId(), "Hub::Search: " + error);
    return false;
}
std::string HubView() {
    plugins::GameWork work;
    return hub::View();
}
bool HubListShown() {
    plugins::GameWork work;
    return hub::ListShown();
}
CScriptArray* HubEntries() {
    plugins::GameWork work;
    std::vector<std::string> ids;
    for (uint64_t id : hub::Entries()) ids.push_back(std::to_string(id));
    return StringArrayOf(ids);
}
bool HubHideEntry(const std::string& id, bool hidden) {
    plugins::GameWork work;
    return hub::HideEntry(IdOf(id), hidden);
}
void HubSetAuthorButton(const std::string& label) {
    plugins::GameWork work;
    hub::SetAuthorButton(label);
}
bool HubAuthorButtonClicked() { return hub::AuthorButtonClicked(); }
CScriptArray* HubThumbnails() {
    plugins::GameWork work;
    std::vector<std::string> ids;
    for (uint64_t id : hub::Thumbnails()) ids.push_back(std::to_string(id));
    return StringArrayOf(ids);
}
bool HubSetEntryBadge(const std::string& id, const std::string& text) {
    plugins::GameWork work;
    return hub::SetEntryBadge(IdOf(id), text);
}
std::string HubFocused() {
    plugins::GameWork work;
    return IdText(hub::Focused());
}
std::string HubFocusedAuthor() {
    plugins::GameWork work;
    return IdText(hub::FocusedAuthor());
}

void RegisterWorkshop() {
    e->SetDefaultNamespace("Workshop");
    Global("int Find(const string &in text = \"\", const string &in sort = \"top\", int page = 1, int days = 7, "
           "const array<string>@ withTags = null, const array<string>@ withoutTags = null, bool anyTag = false)",
           asFUNCTION(WorkshopFind));
    Global("int FindList(const string &in list, const string &in user = \"\", const string &in sort = \"new\", int page = 1)",
           asFUNCTION(WorkshopFindList));
    Global("int FindIds(const array<string>@ ids)", asFUNCTION(WorkshopFindIds));
    Global("string State(int)", asFUNCTION(WorkshopState));
    Global("int Count(int)", asFUNCTION(WorkshopCount));
    Global("int Total(int)", asFUNCTION(WorkshopTotal));
    Global("string Id(int, int)", asFUNCTION(WorkshopId));
    Global("void Forget(int)", asFUNCTION(WorkshopForget));
    Global("string Title(const string &in)", asFUNCTION(WorkshopTitle));
    Global("string Author(const string &in)", asFUNCTION(WorkshopAuthor));
    Global("string Description(const string &in)", asFUNCTION(WorkshopDescription));
    Global("string Tags(const string &in)", asFUNCTION(WorkshopTags));
    Global("int64 Created(const string &in)", asFUNCTION(WorkshopCreated));
    Global("int64 Updated(const string &in)", asFUNCTION(WorkshopUpdated));
    Global("int VotesUp(const string &in)", asFUNCTION(WorkshopVotesUp));
    Global("int VotesDown(const string &in)", asFUNCTION(WorkshopVotesDown));
    Global("float Score(const string &in)", asFUNCTION(WorkshopScore));
    Global("int64 Plays(const string &in)", asFUNCTION(WorkshopPlays));
    Global("int64 Subscribers(const string &in)", asFUNCTION(WorkshopSubscribers));
    Global("int64 Favorites(const string &in)", asFUNCTION(WorkshopFavorites));
    Global("int64 Size(const string &in)", asFUNCTION(WorkshopSize));
    Global("string Image(const string &in)", asFUNCTION(WorkshopImage));
    Global("string Name(const string &in)", asFUNCTION(WorkshopName));
    Global("string Me()", asFUNCTION(WorkshopMe));
    Global("double MyBest(const string &in)", asFUNCTION(WorkshopMyBest));
    Global("int MyMedal(const string &in)", asFUNCTION(WorkshopMyMedal));
    Global("array<string>@ Finished()", asFUNCTION(WorkshopFinished));
    Global("int MyRank(const string &in)", asFUNCTION(WorkshopMyRank));
    Global("int Players(const string &in)", asFUNCTION(WorkshopPlayers));
    e->SetDefaultNamespace("Hub");
    Global("bool Shown()", asFUNCTION(HubShown));
    Global("bool Search(const string &in text = \"\", const string &in sort = \"top\", int days = 7, const string &in author = \"\", "
           "const array<string>@ withTags = null, bool anyTag = false, bool gameTags = true, bool show = true)",
           asFUNCTION(HubSearch));
    Global("bool ListShown()", asFUNCTION(HubListShown));
    Global("string View()", asFUNCTION(HubView));
    Global("array<string>@ Entries()", asFUNCTION(HubEntries));
    Global("bool HideEntry(const string &in, bool)", asFUNCTION(HubHideEntry));
    Global("array<string>@ Thumbnails()", asFUNCTION(HubThumbnails));
    Global("void SetAuthorButton(const string &in label)", asFUNCTION(HubSetAuthorButton));
    Global("bool AuthorButtonClicked()", asFUNCTION(HubAuthorButtonClicked));
    Global("bool SetEntryBadge(const string &in id, const string &in text)", asFUNCTION(HubSetEntryBadge));
    Global("string Focused()", asFUNCTION(HubFocused));
    Global("string FocusedAuthor()", asFUNCTION(HubFocusedAuthor));
}

void RegisterGhosts() {
    e->SetDefaultNamespace("Ghosts");
    Global("bool Load(const string &in leaderboard = \"\", int count = 25)", asFUNCTION(GhostsLoad));
    Global("int LoadFile(const string &in file)", asFUNCTION(GhostsLoadFile));
    Global("void PrefetchFile(const string &in file)", asFUNCTION(GhostsPrefetchFile));
    Global("bool PrefetchReady(const string &in file)", asFUNCTION(GhostsPrefetchReady));
    Global("void CrowdTrailDetail(int points, double budgetMs)", asFUNCTION(ghosts::CrowdTrailDetail));
    Global("bool CrowdTrailsPending()", asFUNCTION(GhostsCrowdTrailsPending));
    Global("bool CrowdTrailStyle(int id, bool glow, float brightness, double fadeSeconds = 0, float fadeMin = 0)", asFUNCTION(GhostsCrowdTrailStyle));
    Global("bool CrowdBallScale(int id, double scale)", asFUNCTION(GhostsCrowdBallScale));
    Global("bool CrowdGroupGlass(int id, int group, float opacity)", asFUNCTION(GhostsCrowdGroupGlass));
    Global("string State()", asFUNCTION(GhostsState));
    Global("string Leaderboard()", asFUNCTION(GhostsLeaderboard));
    Global("int Entries()", asFUNCTION(GhostsEntries));
    Global("int WithoutReplay()", asFUNCTION(GhostsWithoutReplay));
    Global("int Count()", asFUNCTION(GhostsCount));
    Global("string Name(int)", asFUNCTION(GhostName));
    Global("int Rank(int)", asFUNCTION(GhostRank));
    Global("double Time(int)", asFUNCTION(GhostTime));
    Global("bool IsOwn(int)", asFUNCTION(GhostIsOwn));
    Global("int SampleCount(int)", asFUNCTION(GhostSampleCount));
    Global("bool Sample(int, int, double &out, double &out, double &out, double &out)", asFUNCTION(GhostSample));
    Global("bool Position(int, double, double &out, double &out, double &out)", asFUNCTION(GhostPosition));
    Global("array<double>@ Splits(int)", asFUNCTION(GhostSplits));
    Global("array<int>@ CheckpointOrder(int)", asFUNCTION(GhostOrder));
    Global("int CheckpointCount()", asFUNCTION(GhostsCheckpointCount));
    Global("int PlayerBall(int ghost, bool realSkin = false)", asFUNCTION(GhostsPlayerBall));
    Global("bool PlaceBall(int id, int ghost, double time)", asFUNCTION(GhostsPlaceBall));
    Global("bool ShowBallName(int id, bool shown)", asFUNCTION(GhostsBallName));
    Global("int CrowdCreate(double radius, const array<float>@ palette)", asFUNCTION(GhostsCrowdCreate));
    Global("bool CrowdMembers(int id, const array<int>@ ghosts, const array<int>@ groups)", asFUNCTION(GhostsCrowdMembers));
    Global("bool CrowdSkins(int id)", asFUNCTION(GhostsCrowdSkins));
    Global("bool CrowdTrails(int id, double radius, float opacity, double chunkSeconds = 0)", asFUNCTION(GhostsCrowdTrails));
    Global("bool CrowdTrailsUpTo(int id, double time)", asFUNCTION(GhostsCrowdTrailsUpTo));
    Global("bool CrowdShowTrails(int id, bool shown)", asFUNCTION(GhostsCrowdShowTrails));
    Global("bool CrowdTimes(int id, const array<double>@ offsets, const array<bool>@ shown)", asFUNCTION(GhostsCrowdTimes));
    Global("bool CrowdPlace(int id, double time)", asFUNCTION(GhostsCrowdPlace));
    Global("bool View(int, double, double &out, double &out, double &out, double &out, double &out, double &out)", asFUNCTION(GhostsView));
    Global("bool Checkpoint(int, int &out, double &out, double &out, double &out)", asFUNCTION(GhostsCheckpoint));
    e->SetDefaultNamespace("Tracks");
    Global("array<string>@ Official()", asFUNCTION(TracksOfficial));
    Global("string Title(const string &in)", asFUNCTION(TracksTitle));
    Global("string Group(const string &in)", asFUNCTION(TracksGroup));
    Global("string Image(const string &in)", asFUNCTION(TracksImage));
    Global("bool Open(const string &in)", asFUNCTION(TracksOpen));
    Global("void Search(const string &in)", asFUNCTION(TracksSearch));
    Global("string SearchState()", asFUNCTION(TracksSearchState));
    Global("int ResultCount()", asFUNCTION(TracksResultCount));
    Global("int Total()", asFUNCTION(TracksTotal));
    Global("string ResultTitle(int)", asFUNCTION(TracksResultTitle));
    Global("string ResultId(int)", asFUNCTION(TracksResultId));
    Global("string ResultImage(int)", asFUNCTION(TracksResultImage));
    Global("bool OpenWorkshop(const string &in)", asFUNCTION(TracksOpenWorkshop));
    Global("string OpenState()", asFUNCTION(TracksOpenState));
    Global("bool OpenLocal(const string &in)", asFUNCTION(TracksOpenLocal));
    Global("int InstallLocalMap(const string &in)", asFUNCTION(TracksInstallLocalMap));
    Global("int InstallLocalMapAs(const string &in file, const string &in target)", asFUNCTION(TracksInstallLocalMapAs));
    Global("string LocalFolder()", asFUNCTION(TracksLocalFolder));
    Global("string CreateTemporaryMap(const string &in key, const string &in mapJson)", asFUNCTION(TracksCreateTemporaryMap));
    Global("bool RemoveTemporaryMap(const string &in file)", asFUNCTION(TracksRemoveTemporaryMap));
    Global("bool OpenLocalList(const array<string>@, int)", asFUNCTION(TracksOpenLocalList));
    e->SetDefaultNamespace("Draw");
    Global("int Tube(const array<double>@ path, double radius, float r, float g, float b, bool glow = false, float opacity = 1)", asFUNCTION(DrawTube));
    Global("bool Glow(int id, float r, float g, float b, float brightness)", asFUNCTION(DrawGlow));
    Global("bool Fade(int id, float opacity)", asFUNCTION(DrawFade));
    Global("int Ball(double radius, float r, float g, float b, bool glow = false)", asFUNCTION(DrawBall));
    Global("int Segments(const array<double>@ pairs, double radius, float r, float g, float b, bool glow = false, float opacity = 1)", asFUNCTION(DrawSegments));
    Global("bool Retube(int id, const array<double>@ path, double radius)", asFUNCTION(DrawRetube));
    Global("bool Move(int, double, double, double)", asFUNCTION(DrawMove));
    Global("bool Show(int, bool)", asFUNCTION(DrawShow));
    Global("void Remove(int)", asFUNCTION(DrawRemove));
    Global("void Clear()", asFUNCTION(DrawClear));
    Global("int Model(const string &in)", asFUNCTION(DrawModel));
    Global("bool Turn(int, double pitch, double yaw, double roll)", asFUNCTION(DrawTurn));
    Global("bool Collide(int, bool on = true)", asFUNCTION(DrawCollide));
    Global("bool Scale(int, double)", asFUNCTION(DrawScale));
    Global("bool Effect(const string &in, double x, double y, double z, double scale = 1, double nx = 0, double ny = 0, double nz = 1)",
           asFUNCTION(DrawEffect));
    Global("bool Sound(const string &in, double volume = 1, double pitch = 1)", asFUNCTION(DrawSound));
    e->SetDefaultNamespace("PostProcess");
    Global("bool Set(const string &in, double x, double y = 0, double z = 0, double w = 1)", asFUNCTION(PostProcessSet));
    Global("bool SetWeight(double)", asFUNCTION(PostProcessWeight));
    Global("void Clear()", asFUNCTION(PostProcessClear));
    e->SetDefaultNamespace("Sky");
    Global("bool SetPanorama(const string &in image, const string &in mesh, const string &in material)", asFUNCTION(SkySetPanorama));
    Global("bool SetExposure(double exposure)", asFUNCTION(SkySetExposure));
    Global("bool SetTint(double r, double g, double b)", asFUNCTION(SkySetTint));
    Global("bool SetRadius(double cm)", asFUNCTION(SkySetRadius));
    Global("bool SetYaw(double degrees)", asFUNCTION(SkySetYaw));
    Global("void Clear()", asFUNCTION(SkyClear));
    e->SetDefaultNamespace("Camera");
    Global("bool Shake(double scale = 1)", asFUNCTION(CameraShake));
    Global("bool Project(double, double, double, float &out, float &out)", asFUNCTION(CameraProject));
    Global("bool Deproject(float, float, double &out, double &out, double &out, double &out, double &out, double &out)",
           asFUNCTION(CameraDeproject));
    Global("bool Inspecting()", asFUNCTION(CameraInspecting));
    Global("bool Take()", asFUNCTION(CameraTake));
    Global("bool Set(double x, double y, double z, double pitch, double yaw, double fov = 90)", asFUNCTION(CameraSet));
    Global("void Release()", asFUNCTION(CameraRelease));
    Global("bool IsTaken()", asFUNCTION(CameraHas));
    Global("bool Sweep(double sx, double sy, double sz, double ex, double ey, double ez, double radius, double &out fraction)",
           asFUNCTION(CameraSweep));
    Global("bool Pick(float, float, double &out x, double &out y, double &out z, double &out nx, double &out ny, double &out nz, int &out surface)",
           asFUNCTION(CameraPick));
    Global("bool PickOn(int surface, float, float, double &out x, double &out y, double &out z, double &out nx, double &out ny, double &out nz)",
           asFUNCTION(CameraPickOn));
}

bool ReplayPrepareGhosts(const CScriptArray* names, const CScriptArray* recordings) {
    plugins::GameWork work;
    return replay::PrepareGhosts(plugins::Current(), VectorOf<std::string>(names), VectorOf<std::string>(recordings));
}
bool ReplayGhostsReady() { return replay::GhostsReady(plugins::Current()); }
bool ReplayStartGhosts() {
    plugins::GameWork work;
    return replay::StartGhosts(plugins::Current());
}
void ReplayStopGhosts() { replay::StopGhosts(plugins::Current()); }
double ReplayGhostTime() { return replay::GhostTime(plugins::Current()); }
int ReplayGhostCount() { return replay::GhostCount(plugins::Current()); }
std::string ReplayGhostName(int index) { return replay::GhostName(plugins::Current(), index); }
double ReplayGhostDuration(int index) { return replay::GhostDuration(plugins::Current(), index); }
std::string ReplayGhostError() { return replay::GhostError(plugins::Current()); }

void RegisterReplay() {
    e->SetDefaultNamespace("Replay");
    Check(e->RegisterEnum("Camera"), "Replay::Camera");
    Check(e->RegisterEnumValue("Camera", "Default", replay::CameraDefault), "Default");
    Check(e->RegisterEnumValue("Camera", "Follow3D", replay::CameraFollow3D), "Follow3D");
    Check(e->RegisterEnumValue("Camera", "Free", replay::CameraFree), "Free");
    Global("bool IsActive()", asFUNCTION(replay::Active));
    Global("double Time()", asFUNCTION(replay::Time));
    Global("double Length()", asFUNCTION(replay::Length));
    Global("void Seek(double)", asFUNCTION(replay::Seek));
    Global("void Restart()", asFUNCTION(replay::Restart));
    Global("int CameraMode()", asFUNCTION(replay::CameraMode));
    Global("void SetCameraMode(int)", asFUNCTION(replay::SetCameraMode));
    Global("double CameraDistance()", asFUNCTION(replay::CameraDistance));
    Global("void SetCameraDistance(double)", asFUNCTION(replay::SetCameraDistance));
    Global("bool SeeThrough()", asFUNCTION(replay::SeeThrough));
    Global("void SetSeeThrough(bool)", asFUNCTION(replay::SetSeeThrough));
    Global("bool PrepareGhosts(const array<string> &in names, const array<string> &in recordings)", asFUNCTION(ReplayPrepareGhosts));
    Global("bool GhostsReady()", asFUNCTION(ReplayGhostsReady));
    Global("bool StartGhosts()", asFUNCTION(ReplayStartGhosts));
    Global("void StopGhosts()", asFUNCTION(ReplayStopGhosts));
    Global("double GhostTime()", asFUNCTION(ReplayGhostTime));
    Global("int GhostCount()", asFUNCTION(ReplayGhostCount));
    Global("string GhostName(int)", asFUNCTION(ReplayGhostName));
    Global("double GhostDuration(int)", asFUNCTION(ReplayGhostDuration));
    Global("string GhostError()", asFUNCTION(ReplayGhostError));
}

}  // namespace

// --- Runs: the player's own recent runs -------------------------------------------------------------------------------
void RunsSetKeep(int count) { runs::SetKeep(count); }
int RunsCount() { return runs::Count(); }
std::string RunsId(int i) { return runs::Id(i); }
std::string RunsTrackKey(int i) { return runs::TrackKey(i); }
std::string RunsTrackName(int i) { return runs::TrackName(i); }
double RunsTime(int i) { return runs::Time(i); }
bool RunsFinished(int i) { return runs::Finished(i); }
double RunsAge(int i) { return runs::Age(i); }
bool RunsPinned(int i) { return runs::Pinned(i); }
void RunsSetPinned(int i, bool pinned) { runs::SetPinned(i, pinned); }
double RunsElapsed() { return runs::Elapsed(); }
int RunsBall(int i) {
    plugins::GameWork work;
    return runs::Ball(plugins::Current(), i);
}
bool RunsPlace(int id, int i, double t) {
    plugins::GameWork work;
    return runs::Place(plugins::Current(), id, i, t);
}

void LeaderboardExtraRows(const std::string& title, const CScriptArray* names, const CScriptArray* times, const CScriptArray* ghostsOn,
                          const CScriptArray* pinned) {
    plugins::GameWork work;
    leaderboard::SetExtraRows(plugins::Current(), title, VectorOf<std::string>(names), VectorOf<double>(times), VectorOf<bool>(ghostsOn),
                              VectorOf<bool>(pinned));
}
void LeaderboardExtraRowsIcon(const std::string& file) {
    plugins::GameWork work;
    // a file of the plugin's own folder (or a full path)
    std::wstring path = eng::Widen(file);
    if (!file.empty() && file.find(':') == std::string::npos) path = plugins::CurrentDir() + L"\\" + path;
    leaderboard::SetExtraRowsIcon(plugins::Current(), path);
}
bool LeaderboardExtraRowsShown() { return leaderboard::ExtraRowsShown(); }
int LeaderboardExtraRowClicked() { return leaderboard::ExtraRowClicked(); }
int LeaderboardExtraRowPinClicked() { return leaderboard::ExtraRowPinClicked(); }

// --- Leaderboard sources, Net, Steam identity, plugin-record taint --------------------------------------------------
void LeaderboardSetSource(const std::string& key, const std::string& title, const CScriptArray* names, const CScriptArray* times,
                          const CScriptArray* ranks, int highlight, const CScriptArray* ghostsOn) {
    plugins::GameWork work;
    leaderboard::SetSource(plugins::Current(), key, title, VectorOf<std::string>(names), VectorOf<double>(times), VectorOf<int>(ranks), highlight,
                           VectorOf<bool>(ghostsOn));
}
void LeaderboardClearSource() { leaderboard::ClearSource(plugins::Current()); }
bool LeaderboardSetRowGhost(int row, const std::string& steamId, const std::string& replay) {
    plugins::GameWork work;
    std::string error;
    const bool ok = leaderboard::SetRowGhost(plugins::Current(), row, steamId, replay, &error);
    if (!ok) hostlog::Write("warn", plugins::CurrentId(), "Leaderboard::SetRowGhost: " + error);
    return ok;
}
bool LeaderboardClearRowGhost() {
    plugins::GameWork work;
    return leaderboard::ClearRowGhost(plugins::Current());
}
std::string LeaderboardRowGhost() { return leaderboard::RowGhost(); }
bool LeaderboardWatchRowReplay(int row, const std::string& steamId, const std::string& replay) {
    plugins::GameWork work;
    std::string error;
    const bool ok = leaderboard::WatchRowReplay(plugins::Current(), row, steamId, replay, &error);
    if (!ok) hostlog::Write("warn", plugins::CurrentId(), "Leaderboard::WatchRowReplay: " + error);
    return ok;
}
int LeaderboardExtraRowGhostClicked() { return leaderboard::ExtraRowGhostClicked(); }
bool LeaderboardSourceShown() { return leaderboard::SourceShown(); }

int NetSend(const std::string& method, const std::string& url, const std::string& body, const std::string& contentType, const std::string& bearer,
            int timeoutMs) {
    return pluginnet::Start(plugins::Current(), plugins::CurrentId(), plugins::CurrentNetDomains(), method, url, body, contentType, bearer, timeoutMs);
}
int NetGet(const std::string& url, const std::string& bearer, int timeoutMs) { return NetSend("GET", url, "", "", bearer, timeoutMs); }
int NetPost(const std::string& url, const std::string& json, const std::string& bearer, int timeoutMs) {
    return NetSend("POST", url, json, "", bearer, timeoutMs);
}
bool ScreenCapture(const std::string& name) {
    plugins::GameWork work;
    return screen::Capture(plugins::Current(), plugins::CurrentId(), name, nullptr);
}
std::string ScreenCaptureState() { return screen::State(plugins::Current()); }
std::string NetSaveBody(int id, const std::string& name) { return pluginnet::SaveBody(plugins::Current(), plugins::CurrentId(), id, name); }
bool NetDone(int id) { return pluginnet::Done(plugins::Current(), id); }
int NetStatus(int id) { return pluginnet::Status(plugins::Current(), id); }
std::string NetBody(int id) { return pluginnet::Body(plugins::Current(), id); }
std::string NetError(int id) { return pluginnet::Error(plugins::Current(), id); }
void NetForget(int id) { pluginnet::Forget(plugins::Current(), id); }
std::string NetRefusal() { return pluginnet::LastRefusal(plugins::Current()); }
CScriptArray* NetDomains() { return StringArrayOf(plugins::CurrentNetDomains()); }

std::string SteamOwnId() {
    const uint64_t id = steam::OwnSteamId();
    return id ? std::to_string(id) : std::string();
}
std::string SteamPersonaName(const std::string& id) {
    const uint64_t n = std::strtoull(id.c_str(), nullptr, 10);
    std::string name = steam::PersonaName(n);
    if (name.empty() && n) steam::RequestPersona(n);
    return name;
}
// The identity is always "ballest-plugin:<plugin id>" (whatever is passed; the parameter stays for scripts written
// before), and only a plugin with [net] domains (a server to show the ticket to) may ask.
bool SteamRequestWebTicket(const std::string&) {
    const std::string id = plugins::CurrentId();
    if (plugins::CurrentNetDomains().empty()) {
        hostlog::Write("warn", id, "Steam::RequestWebTicket refused: the plugin declares no [net] domains (info.toml)");
        return false;
    }
    const bool ok = steam::RequestWebTicket(plugins::Current(), id);
    hostlog::Write(ok ? "info" : "warn", id, "Steam web API ticket for '" + steam::WebTicketIdentity(id) + "': " + steam::WebTicketState(plugins::Current()));
    return ok;
}
std::string SteamWebTicketState() { return steam::WebTicketState(plugins::Current()); }
std::string SteamWebTicket() { return steam::WebTicket(plugins::Current()); }
std::string SteamWebTicketIdentity() { return steam::WebTicketIdentity(plugins::CurrentId()); }

// Json: reading a value out of a JSON text by a dotted path ("entries.0.name"; array items by index). The last text
// parsed is kept, so reading many values of one response parses it once.
const json::Value* JsonAt(const std::string& text, const std::string& path) {
    static std::string lastText;
    static json::Value lastValue;
    static bool lastOk = false;
    if (text != lastText) {
        lastText = text;
        std::string error;
        lastValue = json::Value{};
        lastOk = json::Parse(text, lastValue, error);
    }
    if (!lastOk) return nullptr;
    const json::Value* v = &lastValue;
    size_t start = 0;
    while (v && !path.empty() && start <= path.size()) {
        const size_t dot = path.find('.', start);
        const std::string key = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (v->type == json::Value::Array) {
            char* end = nullptr;
            const unsigned long i = std::strtoul(key.c_str(), &end, 10);
            v = !key.empty() && end && *end == 0 && i < v->items.size() ? &v->items[i] : nullptr;
        } else if (v->type == json::Value::Object) {
            v = v->Get(key);
        } else {
            v = nullptr;
        }
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return v;
}
bool JsonHas(const std::string& text, const std::string& path) { return JsonAt(text, path) != nullptr; }
std::string JsonString(const std::string& text, const std::string& path, const std::string& fallback) {
    const json::Value* v = JsonAt(text, path);
    if (!v) return fallback;
    if (v->type == json::Value::String) return v->string;
    if (v->type == json::Value::Number) {
        // 15 significant digits write 0.1 as "0.1"; only a number they don't give back exactly gets all 17.
        char text15[32], text17[32];
        std::snprintf(text15, sizeof text15, "%.15g", v->number);
        if (std::strtod(text15, nullptr) == v->number) return text15;
        std::snprintf(text17, sizeof text17, "%.17g", v->number);
        return text17;
    }
    if (v->type == json::Value::Bool) return v->boolean ? "true" : "false";
    return fallback;
}
double JsonNumber(const std::string& text, const std::string& path, double fallback) {
    const json::Value* v = JsonAt(text, path);
    return v && v->type == json::Value::Number ? v->number : fallback;
}
bool JsonBool(const std::string& text, const std::string& path, bool fallback) {
    const json::Value* v = JsonAt(text, path);
    return v && v->type == json::Value::Bool ? v->boolean : fallback;
}
int JsonCount(const std::string& text, const std::string& path) {
    const json::Value* v = JsonAt(text, path);
    if (!v) return -1;
    if (v->type == json::Value::Array) return static_cast<int>(v->items.size());
    if (v->type == json::Value::Object) return static_cast<int>(v->members.size());
    return -1;
}
// A string as a JSON string literal (quotes and escapes), for building request bodies.
std::string JsonQuote(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') out += std::string("\\") + static_cast<char>(c);
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else out += static_cast<char>(c);
    }
    return out + "\"";
}

// Replays handed over as text (a downloaded ghost): parsed once, kept by the ball's Draw id.
struct HeldReplay {
    int owner = -1;
    ghostdata::Replay replay;
};
std::map<int, HeldReplay> gHeldReplays;
std::string RunsReplay(int i) { return runs::ReplayText(i); }
int GhostsReplayBall(const std::string& text, bool realSkin) {
    plugins::GameWork work;
    HeldReplay held;
    held.owner = plugins::Current();
    std::string error;
    if (!ghostdata::Parse(text, &held.replay, &error) || held.replay.samples.empty()) {
        hostlog::Write("warn", plugins::CurrentId(), "Ghosts::ReplayBall: not a replay (" + error + ")");
        return 0;
    }
    // (an entry whose ball is gone is dropped the next time it is placed: PlaceReplayBall)
    const int id = ghosts::PlayerBallFor(held.owner, held.replay, realSkin);
    if (id) gHeldReplays[id] = std::move(held);
    return id;
}
bool GhostsPlaceReplayBall(int id, double t) {
    plugins::GameWork work;
    auto it = gHeldReplays.find(id);
    if (it == gHeldReplays.end() || it->second.owner != plugins::Current()) return false;
    if (ghosts::PlaceBallFor(it->second.owner, id, it->second.replay, t)) return true;
    gHeldReplays.erase(it);
    return false;
}
// The calling plugin's held replay for a ball that still exists; an entry whose ball is gone (Draw::Remove, a new map)
// is dropped here, so its time and name aren't read after the ball.
const HeldReplay* LiveHeldReplay(int id) {
    auto it = gHeldReplays.find(id);
    if (it == gHeldReplays.end() || it->second.owner != plugins::Current()) return nullptr;
    if (draw::ActorOf(it->second.owner, id)) return &it->second;
    gHeldReplays.erase(it);
    return nullptr;
}
double GhostsReplayTime(int id) {
    plugins::GameWork work;
    const HeldReplay* held = LiveHeldReplay(id);
    return held ? held->replay.time : -1;
}
std::string GhostsReplayName(int id) {
    plugins::GameWork work;
    const HeldReplay* held = LiveHeldReplay(id);
    return held ? held->replay.name : "";
}
std::string GhostsMyLook() {
    plugins::GameWork work;
    return ghosts::MyLook();
}
int GhostsLiveBall(const std::string& look, const std::string& name, bool realSkin, bool collide) {
    plugins::GameWork work;
    return ghosts::LiveBall(plugins::Current(), look, name, realSkin, collide);
}
bool GhostsMoveLiveBall(int id, double x, double y, double z, double vx, double vy, double vz) {
    plugins::GameWork work;
    return ghosts::MoveLiveBall(plugins::Current(), id, x, y, z, vx, vy, vz);
}

bool RaceSetSplitReference(const std::string& key, const CScriptArray* splits, double total) {
    std::string error;
    const bool ok = splitref::Set(plugins::Current(), key, VectorOf<double>(splits), total, &error);
    if (!ok) hostlog::Write("warn", plugins::CurrentId(), "Race::SetSplitReference: " + error);
    return ok;
}
void RaceClearSplitReference() { splitref::Clear(plugins::Current()); }
bool RaceClearLocalRecord(const std::string& level) {
    plugins::GameWork work;
    std::string error;
    const bool ok = localrecords::Clear(level, &error);
    if (!ok) hostlog::Write("warn", plugins::CurrentId(), "Race::ClearLocalRecord: " + error);
    return ok;
}
bool RaceSuppressLocalRecords(const std::string& level) {
    plugins::GameWork work;
    std::string error;
    const bool ok = localrecords::Suppress(level, &error);
    if (!ok) hostlog::Write("warn", plugins::CurrentId(), "Race::SuppressLocalRecords: " + error);
    return ok;
}
double RaceLocalRecordTime(const std::string& level) {
    plugins::GameWork work;
    double best = 0;
    int splits = 0, samples = 0;
    return localrecords::Read(level, &best, &splits, &samples) ? best : -1;
}
bool LeaderboardSetOwnReplay(const std::string& replay) {
    plugins::GameWork work;
    std::string error;
    const bool ok = leaderboard::SetOwnReplay(plugins::Current(), replay, &error);
    if (!ok) hostlog::Write("warn", plugins::CurrentId(), "Leaderboard::SetOwnReplay: " + error);
    return ok;
}

bool RaceRunTainted(std::string& why) {
    why.clear();
    return race::RunTaintedForPlugin(plugins::Current(), &why);
}

void RegisterSources() {
    e->SetDefaultNamespace("Data");
    Global("string Pack(const string &in text)", asFUNCTION(codec::Pack));
    Global("string Unpack(const string &in packed)", asFUNCTION(codec::Unpack));
    Global("string Digest(const string &in text)", asFUNCTION(codec::Digest));
    e->SetDefaultNamespace("Leaderboard");
    Global("void SetSource(const string &in trackKey, const string &in title, const array<string>@ names, const array<double>@ times, "
           "const array<int>@ ranks = null, int highlight = -1, const array<bool>@ ghosts = null)",
           asFUNCTION(LeaderboardSetSource));
    Global("void ClearSource()", asFUNCTION(LeaderboardClearSource));
    Global("bool SetRowGhost(int row, const string &in steamId, const string &in replayJson)", asFUNCTION(LeaderboardSetRowGhost));
    Global("bool ClearRowGhost()", asFUNCTION(LeaderboardClearRowGhost));
    Global("string RowGhost()", asFUNCTION(LeaderboardRowGhost));
    Global("bool SetOwnReplay(const string &in replayJson)", asFUNCTION(LeaderboardSetOwnReplay));
    Global("bool WatchRowReplay(int row, const string &in steamId, const string &in replayJson)", asFUNCTION(LeaderboardWatchRowReplay));
    Global("int ExtraRowGhostClicked()", asFUNCTION(LeaderboardExtraRowGhostClicked));
    Global("bool SourceShown()", asFUNCTION(LeaderboardSourceShown));
    e->SetDefaultNamespace("Net");
    Global("int Get(const string &in url, const string &in bearer = \"\", int timeoutMs = 10000)", asFUNCTION(NetGet));
    Global("int Post(const string &in url, const string &in json, const string &in bearer = \"\", int timeoutMs = 10000)", asFUNCTION(NetPost));
    Global("int Send(const string &in method, const string &in url, const string &in body = \"\", const string &in contentType = \"\", "
           "const string &in bearer = \"\", int timeoutMs = 10000)",
           asFUNCTION(NetSend));
    Global("string SaveBody(int id, const string &in name)", asFUNCTION(NetSaveBody));
    Global("bool Done(int id)", asFUNCTION(NetDone));
    Global("int Status(int id)", asFUNCTION(NetStatus));
    Global("string Body(int id)", asFUNCTION(NetBody));
    Global("string Error(int id)", asFUNCTION(NetError));
    Global("void Forget(int id)", asFUNCTION(NetForget));
    Global("string Refusal()", asFUNCTION(NetRefusal));
    Global("array<string>@ Domains()", asFUNCTION(NetDomains));
    e->SetDefaultNamespace("Screen");
    Global("bool Capture(const string &in name)", asFUNCTION(ScreenCapture));
    Global("string CaptureState()", asFUNCTION(ScreenCaptureState));
    e->SetDefaultNamespace("Json");
    Global("bool Has(const string &in json, const string &in path)", asFUNCTION(JsonHas));
    Global("string String(const string &in json, const string &in path, const string &in fallback = \"\")", asFUNCTION(JsonString));
    Global("double Number(const string &in json, const string &in path, double fallback = 0)", asFUNCTION(JsonNumber));
    Global("bool Bool(const string &in json, const string &in path, bool fallback = false)", asFUNCTION(JsonBool));
    Global("int Count(const string &in json, const string &in path)", asFUNCTION(JsonCount));
    Global("string Quote(const string &in text)", asFUNCTION(JsonQuote));
    e->SetDefaultNamespace("Steam");
    Global("string OwnId()", asFUNCTION(SteamOwnId));
    Global("string PersonaName(const string &in steamId)", asFUNCTION(SteamPersonaName));
    Global("bool RequestWebTicket(const string &in identity = \"\")", asFUNCTION(SteamRequestWebTicket));
    Global("string WebTicketIdentity()", asFUNCTION(SteamWebTicketIdentity));
    Global("string WebTicketState()", asFUNCTION(SteamWebTicketState));
    Global("string WebTicket()", asFUNCTION(SteamWebTicket));
    e->SetDefaultNamespace("Race");
    Global("bool RunTainted(string &out why)", asFUNCTION(RaceRunTainted));
    Global("bool SetSplitReference(const string &in trackKey, const array<double>@ splits, double total)", asFUNCTION(RaceSetSplitReference));
    Global("void ClearSplitReference()", asFUNCTION(RaceClearSplitReference));
    Global("bool ClearLocalRecord(const string &in levelName)", asFUNCTION(RaceClearLocalRecord));
    Global("bool SuppressLocalRecords(const string &in levelName)", asFUNCTION(RaceSuppressLocalRecords));
    Global("double LocalRecordTime(const string &in levelName)", asFUNCTION(RaceLocalRecordTime));
    e->SetDefaultNamespace("Runs");
    Global("string Replay(int run)", asFUNCTION(RunsReplay));
    e->SetDefaultNamespace("Ghosts");
    Global("int ReplayBall(const string &in replay, bool realSkin = false)", asFUNCTION(GhostsReplayBall));
    Global("bool PlaceReplayBall(int id, double time)", asFUNCTION(GhostsPlaceReplayBall));
    Global("double ReplayTime(int id)", asFUNCTION(GhostsReplayTime));
    Global("string ReplayName(int id)", asFUNCTION(GhostsReplayName));
    Global("string MyLook()", asFUNCTION(GhostsMyLook));
    Global("int LiveBall(const string &in look, const string &in name, bool realSkin = true, bool collide = false)", asFUNCTION(GhostsLiveBall));
    Global("bool MoveLiveBall(int id, double x, double y, double z, double vx, double vy, double vz)", asFUNCTION(GhostsMoveLiveBall));
}

void RegisterRuns() {
    e->SetDefaultNamespace("Leaderboard");
    Global("void SetExtraRows(const string &in title, const array<string>@ names, const array<double>@ times, const array<bool>@ ghosts, "
           "const array<bool>@ pinned = null)",
           asFUNCTION(LeaderboardExtraRows));
    Global("void SetExtraRowsIcon(const string &in file)", asFUNCTION(LeaderboardExtraRowsIcon));
    Global("bool ExtraRowsShown()", asFUNCTION(LeaderboardExtraRowsShown));
    Global("int ExtraRowClicked()", asFUNCTION(LeaderboardExtraRowClicked));
    Global("int ExtraRowPinClicked()", asFUNCTION(LeaderboardExtraRowPinClicked));
    e->SetDefaultNamespace("Runs");
    Global("void SetKeep(int)", asFUNCTION(RunsSetKeep));
    Global("int Count()", asFUNCTION(RunsCount));
    Global("string Id(int)", asFUNCTION(RunsId));
    Global("string TrackKey(int)", asFUNCTION(RunsTrackKey));
    Global("string TrackName(int)", asFUNCTION(RunsTrackName));
    Global("double Time(int)", asFUNCTION(RunsTime));
    Global("bool IsFinished(int)", asFUNCTION(RunsFinished));
    Global("double Age(int)", asFUNCTION(RunsAge));
    Global("bool IsPinned(int)", asFUNCTION(RunsPinned));
    Global("void SetPinned(int, bool)", asFUNCTION(RunsSetPinned));
    Global("double Elapsed()", asFUNCTION(RunsElapsed));
    Global("int Ball(int)", asFUNCTION(RunsBall));
    Global("bool PlaceBall(int id, int run, double time)", asFUNCTION(RunsPlace));
}

// --- Campaigns -----------------------------------------------------------------------------------------------------
// A campaign's or course's picture: a game texture ("/Game/...") as it is; a file inside the plugins folder, given
// from the plugin's own folder ("images/banner.png") or in full (Plugins::Folder() + ...); "" if it is neither.
std::string CampaignImage(const std::string& image) {
    if (image.empty() || image.rfind("/Game/", 0) == 0) return image;
    const bool full = image.size() > 1 && (image[1] == ':' || image[0] == '\\' || image[0] == '/');
    return IconPath(full ? image : PluginFolder() + image);
}
int CampaignsRegister(const std::string& title, const std::string& image, const std::string& description) {
    return campaigns::Register(plugins::Current(), title, CampaignImage(image), description);
}
bool CampaignsRemove(int id) { return campaigns::Remove(plugins::Current(), id); }
int CampaignsAddCourse(int id, const std::string& title, const std::string& image) {
    return campaigns::AddCourse(plugins::Current(), id, title, CampaignImage(image));
}
bool CampaignsSetCourseInfo(int id, int course, const std::string& info) { return campaigns::SetCourseInfo(plugins::Current(), id, course, info); }
bool CampaignsSetCourseDetail(int id, int course, const std::string& detail) {
    return campaigns::SetCourseDetail(plugins::Current(), id, course, detail);
}
bool CampaignsSetTheme(int id, const std::string& theme) {
    std::string error;
    if (campaigns::SetTheme(plugins::Current(), id, theme, &error)) return true;
    hostlog::Write("warn", plugins::CurrentId(), "campaigns: SetTheme refused: " + error);
    return false;
}
bool CampaignsSetNote(int id, const std::string& note) { return campaigns::SetNote(plugins::Current(), id, note); }
bool CampaignsOpened(int id) { return campaigns::TakeOpened(plugins::Current(), id); }
int CampaignsPicked(int id) { return campaigns::TakePicked(plugins::Current(), id); }
bool CampaignsShow(int id) { return campaigns::Show(plugins::Current(), id); }

void RegisterCampaigns() {
    e->SetDefaultNamespace("Campaigns");
    Global("int Register(const string &in title, const string &in image, const string &in description)", asFUNCTION(CampaignsRegister));
    Global("bool Remove(int id)", asFUNCTION(CampaignsRemove));
    Global("int AddCourse(int id, const string &in title, const string &in image)", asFUNCTION(CampaignsAddCourse));
    Global("bool SetCourseInfo(int id, int course, const string &in info)", asFUNCTION(CampaignsSetCourseInfo));
    Global("bool SetCourseDetail(int id, int course, const string &in detail)", asFUNCTION(CampaignsSetCourseDetail));
    Global("bool SetTheme(int id, const string &in theme)", asFUNCTION(CampaignsSetTheme));
    Global("bool SetNote(int id, const string &in note)", asFUNCTION(CampaignsSetNote));
    Global("bool Opened(int id)", asFUNCTION(CampaignsOpened));
    Global("int Picked(int id)", asFUNCTION(CampaignsPicked));
    Global("bool Show(int id)", asFUNCTION(CampaignsShow));
    Global("bool Shown(int id)", asFUNCTION(campaigns::Shown));
    Global("bool ListShown()", asFUNCTION(campaigns::ListShown));
}

// --- Prefabs ---------------------------------------------------------------------------------------------------------
CScriptArray* PrefabsList() { return StringArrayOf(prefabs::List()); }
std::string PrefabsWrite(const std::string& name, const std::string& text) {
    if (together::IsClient())                   // the map's pieces are the host's while editing together
        return "only the host can write prefabs while editing together";
    return prefabs::Write(name, text);
}
bool PrefabsSave(const std::string& name, bool overwrite, std::string& reply) {
    if (together::IsClient()) {             // the map is the host's: its pieces aren't a joiner's to keep
        reply = "only the host can save pieces as a prefab while editing together";
        return false;
    }
    plugins::GameWork work;
    bool saved = false;
    reply = prefabs::SaveSelection(name, overwrite, &saved).text;
    return saved;
}
CScriptArray* PrefabsSpawn(const std::string& name, std::string& reply) {
    plugins::GameWork work;
    std::vector<int> made;
    reply = prefabs::Spawn(name, &made).text;
    return IdArray(made);
}
bool PrefabsDelete(const std::string& name, std::string& reply) {
    const prefabs::Reply r = prefabs::Delete(name);
    reply = r.text;
    // Gone means no file at all: Read is also "" for an empty or oversized file that is still there.
    return r.ran && !prefabs::Exists(name);
}

void RegisterPrefabs() {
    e->SetDefaultNamespace("Prefabs");
    Global("string Folder()", asFUNCTION(prefabs::Folder));
    Global("bool ValidName(const string &in)", asFUNCTION(prefabs::ValidName));
    Global("array<string>@ List()", asFUNCTION(PrefabsList));
    Global("string Read(const string &in)", asFUNCTION(prefabs::Read));
    Global("string Write(const string &in name, const string &in text)", asFUNCTION(PrefabsWrite));
    Global("bool Save(const string &in name, bool overwrite, string &out reply)", asFUNCTION(PrefabsSave));
    Global("array<int>@ Spawn(const string &in name, string &out reply)", asFUNCTION(PrefabsSpawn));
    Global("bool Delete(const string &in name, string &out reply)", asFUNCTION(PrefabsDelete));
}

// --- Together (Create Together: editing one map with other players) ----------------------------------------------------
std::vector<lobby::Found> gFound;            // the last lobby search's results, as FoundCount took them
CScriptArray* TogetherSavedMaps() { return StringArrayOf(together::SavedMaps()); }
CScriptArray* TogetherMembers() {
    std::vector<std::string> names;
    for (const auto& m : lobby::Members()) names.push_back(m.name);
    return StringArrayOf(names);
}
int TogetherFoundCount() {
    gFound = lobby::Results();
    return static_cast<int>(gFound.size());
}
const lobby::Found* FoundAt(int i) { return i >= 0 && i < static_cast<int>(gFound.size()) ? &gFound[static_cast<size_t>(i)] : nullptr; }
std::string TogetherFoundId(int i) { return FoundAt(i) ? FoundAt(i)->id : ""; }
std::string TogetherFoundData(int i, const std::string& key) {
    const lobby::Found* f = FoundAt(i);
    if (!f) return "";
    auto it = f->data.find(key);
    return it == f->data.end() ? "" : it->second;
}
int TogetherFoundMembers(int i) { return FoundAt(i) ? FoundAt(i)->members : 0; }
int TogetherFoundMax(int i) { return FoundAt(i) ? FoundAt(i)->max : 0; }
bool TogetherFoundFriend(int i) { return FoundAt(i) && FoundAt(i)->friends; }
// The plugin that last started a session (hosting, a lobby, a join): if it stops, its session goes with it.
void TogetherUsedBy() { together::SetOwner(plugins::Current()); }
void TogetherHostNext(bool on) {
    if (on) TogetherUsedBy();           // (disarming doesn't make the session another plugin's)
    together::ListenNextEditor(on);
}
void TogetherCreateLobby(int type, int most) {
    TogetherUsedBy();
    lobby::Create(type, most);
}
void TogetherJoinLobby(const std::string& id) {
    TogetherUsedBy();
    lobby::Join(id);
}
bool TogetherJoin(const std::string& address) {
    TogetherUsedBy();
    plugins::GameWork work;
    return together::Join(address);
}
CScriptArray* TogetherMemberIds() {
    std::vector<std::string> ids;
    for (const auto& m : lobby::Members()) ids.push_back(m.id);
    return StringArrayOf(ids);
}
void TogetherLeave() {
    // (outside a session nothing: a solo editor and its unsaved work stay)
    if (together::IsServer() || together::IsClient() || together::JoinPending()) together::Leave();
}
bool TogetherNewMap() {
    plugins::GameWork work;                 // the game's own work: not the plugin's time
    return together::NewMap();
}
bool TogetherOpenMap(const std::string& file) {
    plugins::GameWork work;
    return together::OpenMap(file);
}
bool TogetherSendPluginMessage(const std::string& message) {
    return together::SendPluginMessage(plugins::CurrentId(), message);
}
bool TogetherNextPluginMessage(std::string& sender, std::string& message) {
    return together::NextPluginMessage(plugins::CurrentId(), sender, message);
}

void RegisterTogether() {
    e->SetDefaultNamespace("Together");
    Check(e->RegisterEnum("LobbyType"), "Together::LobbyType");
    Check(e->RegisterEnumValue("LobbyType", "InviteOnly", lobby::kInviteOnly), "InviteOnly");
    Check(e->RegisterEnumValue("LobbyType", "Friends", lobby::kFriends), "Friends");
    Check(e->RegisterEnumValue("LobbyType", "Public", lobby::kPublic), "Public");
    Check(e->RegisterEnumValue("LobbyType", "Code", lobby::kCode), "Code");
    // the editor's own networking
    Global("string Backend()", asFUNCTION(lobby::Backend));
    Global("string NetMode()", asFUNCTION(together::NetMode));
    Global("bool IsHosting()", asFUNCTION(together::IsServer));
    Global("bool IsJoined()", asFUNCTION(together::IsClient));
    Global("int Players()", asFUNCTION(together::Players));
    Global("void HostNextEditor(bool on = true)", asFUNCTION(TogetherHostNext));
    Global("bool HostNextArmed()", asFUNCTION(together::ListenArmed));
    Global("string OwnAddress()", asFUNCTION(together::OwnAddress));
    Global("bool Join(const string &in address)", asFUNCTION(TogetherJoin));
    Global("void Leave()", asFUNCTION(TogetherLeave));
    Global("bool NewMap()", asFUNCTION(TogetherNewMap));
    Global("bool OpenMap(const string &in file)", asFUNCTION(TogetherOpenMap));
    Global("string NewSessionCode()", asFUNCTION(together::NewSessionCode));
    Global("array<string>@ SavedMaps()", asFUNCTION(TogetherSavedMaps));
    // lobbies
    Global("string LobbyState()", asFUNCTION(lobby::State));
    Global("void CreateLobby(LobbyType type, int maxPlayers)", asFUNCTION(TogetherCreateLobby));
    Global("void JoinLobby(const string &in id)", asFUNCTION(TogetherJoinLobby));
    Global("void LeaveLobby()", asFUNCTION(lobby::Leave));
    Global("string LobbyId()", asFUNCTION(lobby::Id));
    Global("bool IsLobbyOwner()", asFUNCTION(lobby::IsOwner));
    Global("bool SetLobbyData(const string &in key, const string &in value)", asFUNCTION(lobby::SetData));
    Global("string LobbyData(const string &in key)", asFUNCTION(lobby::Data));
    Global("bool SetLobbyType(LobbyType type)", asFUNCTION(lobby::SetType));
    Global("bool SetLobbyJoinable(bool joinable)", asFUNCTION(lobby::SetJoinable));
    Global("int LobbyMaxPlayers()", asFUNCTION(lobby::MaxMembers));
    Global("array<string>@ LobbyMembers()", asFUNCTION(TogetherMembers));
    Global("array<string>@ LobbyMemberIds()", asFUNCTION(TogetherMemberIds));
    Global("string LobbyOwnerId()", asFUNCTION(lobby::OwnerId));
    Global("string OwnId()", asFUNCTION(lobby::OwnId));
    Global("void SetSessionCode(const string &in code)", asFUNCTION(together::SetSessionCode));
    Global("void SetJoinCode(const string &in code)", asFUNCTION(together::SetJoinCode));
    Global("string TakeNotice()", asFUNCTION(together::TakeNotice));
    Global("bool CodeAccepted()", asFUNCTION(together::CodeAccepted));
    Global("void FindLobbies(const string &in code = \"\")", asFUNCTION(lobby::Find));
    Global("bool Searching()", asFUNCTION(lobby::Searching));
    Global("int FoundCount()", asFUNCTION(TogetherFoundCount));
    Global("string FoundId(int)", asFUNCTION(TogetherFoundId));
    Global("string FoundData(int, const string &in key)", asFUNCTION(TogetherFoundData));
    Global("int FoundPlayers(int)", asFUNCTION(TogetherFoundMembers));
    Global("int FoundMaxPlayers(int)", asFUNCTION(TogetherFoundMax));
    Global("bool FoundIsFriend(int)", asFUNCTION(TogetherFoundFriend));
    Global("bool InviteDialog()", asFUNCTION(lobby::InviteDialog));
    Global("string TakeInvite()", asFUNCTION(lobby::TakeInvite));
    Global("string OwnName()", asFUNCTION(lobby::OwnName));
    Global("bool SendPluginMessage(const string &in message)", asFUNCTION(TogetherSendPluginMessage));
    Global("bool NextPluginMessage(string &out senderId, string &out message)", asFUNCTION(TogetherNextPluginMessage));
}

void Register(asIScriptEngine* engine) {
    e = engine;
    RegisterCore();
    RegisterUi();
    RegisterInput();
    RegisterGhosts();
    RegisterWorkshop();
    RegisterRuns();
    RegisterSources();
    RegisterRace();
    RegisterHud();
    RegisterEditor();
    RegisterPrefabs();
    RegisterTogether();
    RegisterReplay();
    RegisterCosmetics();
    RegisterLeaderboard();
    RegisterCampaigns();
    e->SetDefaultNamespace("");
}

}  // namespace api
