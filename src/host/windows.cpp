// Windows: rows of widgets anywhere on screen, in any map. Each is a plain UserWidget added to the viewport
// (the viewport keeps it alive) holding CanvasPanel > Border > [sidebar] + VerticalBox of views, each view a
// VerticalBox of rows (HorizontalBoxes). Built when the window is visible and a player controller exists, rebuilt
// after a map change or a layout change. Switching views only changes visibility.
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <set>

#include "cosmetics.hpp"
#include "createpage.hpp"
#include "editor.hpp"
#include "hub.hpp"
#include "game.hpp"
#include "input.hpp"
#include "log.hpp"
#include "plugins.hpp"
#include "storage.hpp"
#include "ui.hpp"
#include "ux.hpp"
#include "widgets.hpp"

using eng::Obj;
namespace w = ui::widgets;

namespace ui {
namespace {
const ui::Color kClearIdle{0.7f, 0.7f, 0.7f, 1};    // a text box's x when the pointer isn't on it
}  // namespace

namespace {

std::vector<std::unique_ptr<Window>> gWindows;
float gSimulatedSlider = -1;
bool gTyping = false;
constexpr int kEnterKey = 0x0D;             // VK_RETURN
constexpr int kFocusAttempts = 60;          // frames to keep asking for keyboard focus
constexpr Color kButtonColor{0.15f, 0.15f, 0.15f, 1};
constexpr Color kWhite{1, 1, 1, 1};
constexpr Color kInputBackground{0.08f, 0.08f, 0.1f, 1};

// A PNG or JPG file as a texture. Loaded once per file while the texture lives (textures nothing shows any more are
// collected by the engine and loaded again when needed).
// A card's colour: its own (SetCardStyle) or the window's card colour.
Color CardColorOf(const Window& win, size_t card) {
    return card < win.cardColor.size() && win.cardColor[card].a >= 0 ? win.cardColor[card] : win.cardBackground;
}

Obj LoadTexture(const std::string& path) {
    static std::map<std::string, eng::Weak> textures;
    if (Obj cached = eng::Get(textures[path])) return cached;
    const std::wstring wide = eng::Widen(path);
    // A texture of the game's ("/Game/Maps/Screenshots/IMG_TheTower.IMG_TheTower"): loaded as an asset.
    if (path.rfind("/Game/", 0) == 0) {
        Obj asset = cosmetics::LoadAsset(wide);
        textures[path] = eng::MakeWeak(asset);
        if (!asset) hostlog::Warn("image could not be loaded: " + path);
        return asset;
    }
    if (path.empty() || GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
    const eng::FString file{wide.c_str(), static_cast<int32_t>(wide.size() + 1), static_cast<int32_t>(wide.size() + 1)};
    Obj texture = eng::Call(eng::FindCdo("KismetRenderingLibrary"), "ImportFileAsTexture2D", game::PlayerController(), file).ReturnObj();
    if (!texture) hostlog::Warn("image could not be loaded: " + path);
    textures[path] = eng::MakeWeak(texture);
    return texture;
}

void ShowImage(Obj image, const std::string& path) {
    Obj texture = LoadTexture(path);
    if (image && texture) eng::Call(image, "SetBrushFromTexture", texture, uint8_t{0});
    // No picture (yet): a dark box rather than the image widget's plain white brush.
    if (image) eng::Call(image, "SetColorAndOpacity", texture ? ui::Color{1, 1, 1, 1} : ui::Color{0.02f, 0.022f, 0.03f, 1});
}

// Play is a right-pointing triangle built from stacked bars; pause is two bars. Drawn from rectangles rather
// than glyphs the game's font may not have. Icons never take hits, so the button under them gets the click.
Obj BuildIconButton(Obj tree, Widget& item) {
    Obj button = w::Spawn("Button", tree), frame = w::Spawn("SizeBox", tree), overlay = w::Spawn("Overlay", tree);
    Obj pause = w::Spawn("HorizontalBox", tree), play = w::Spawn("VerticalBox", tree);
    Obj down = w::Spawn("VerticalBox", tree), up = w::Spawn("VerticalBox", tree);
    if (!button || !frame || !overlay || !pause || !play || !down || !up) return nullptr;
    w::Unfocusable(button);
    // Button.SetSize / SetCornerRadius / SetBackground / SetTextColor: a round button of any size
    // with the icon in the text colour, scaled to the button
    if (item.buttonRadius > 0) w::RoundButton(button, item.buttonRadius);
    eng::Call(button, "SetBackgroundColor", item.backgroundSet ? item.background : kButtonColor);
    const Color ink = item.colorSet ? item.color : kWhite;
    const bool arrow = item.text == "down" || item.text == "up";
    const bool sized = item.iconW > 0 && item.iconH > 0;
    eng::Call(frame, "SetWidthOverride", sized ? item.iconW : (arrow ? 30.0f : 56.0f));
    eng::Call(frame, "SetHeightOverride", sized ? item.iconH : 22.0f);
    const float scale = sized ? item.iconH / 40.0f : 18.0f / 18.0f;   // icons drawn for a 40 px tall button when sized
    const float barW = sized ? 6.0f * scale : 5.0f, barH = sized ? 18.0f * scale : 18.0f, gap = sized ? 6.0f * scale : 5.0f;
    for (int i = 0; i < 2; ++i) w::AddToRow(pause, w::Block(tree, barW, barH, ink), i == 0 ? 0.0f : gap);
    // the triangle from 1 px rows (sized) or 2 px rows: a right-pointing triangle, its point at the middle row
    const int kRows = sized ? static_cast<int>(barH) : 9;
    const float rowH = sized ? 1.0f : 2.0f, maxW = sized ? barH * 0.9f : 17.5f;
    // optically centred: the triangle's mass sits left, so it is nudged right by a sixth of its width
    if (sized) eng::Call(play, "SetRenderTranslation", w::Vec2{maxW / 6.0f, 0.0f});
    for (int r = 0; r < kRows; ++r) {
        const float half = static_cast<float>(kRows - 1) / 2.0f;
        const float width = sized ? maxW * (1.0f - std::abs(static_cast<float>(r) - half) / (half + 0.5f)) : static_cast<float>(std::min(r, kRows - 1 - r) + 1) * 3.5f;
        if (Obj slot = eng::Call(play, "AddChildToVerticalBox", w::Block(tree, width < 1 ? 1 : width, rowH, ink)).ReturnObj())
            eng::Call(slot, "SetHorizontalAlignment", w::kAlignLeft);
    }
    // Arrows: rows of shrinking (down) or growing (up) width, centred.
    constexpr int kArrowRows = 6;
    for (int r = 0; r < kArrowRows; ++r)
        for (Obj box : {down, up}) {
            const int step = box == down ? kArrowRows - 1 - r : r;
            if (Obj slot = eng::Call(box, "AddChildToVerticalBox", w::Block(tree, 2.0f + 2.5f * static_cast<float>(step), 2, ink)).ReturnObj())
                eng::Call(slot, "SetHorizontalAlignment", w::kAlignCenter);
        }
    // the cog: the plugin manager's own picture (the classic menu's way into its settings)
    Obj cogBox = w::Spawn("SizeBox", tree), cog = w::Spawn("Image", tree);
    if (cogBox && cog) {
        // a picture of the plugin's own (a .png file named as the icon) is as tall as the play icon
        const float side = sized ? item.iconH * 0.6f : 20.0f;
        // SetIconFill: the picture covers the whole button (its size, no padding around it)
        const bool fill = sized && item.iconFill;
        // (SetIconInset: that far in from the edges, the button's colour round it as a frame)
        const float inset = fill ? std::max(0.0f, std::min(item.iconInset, std::min(item.iconW, item.iconH) / 2 - 1)) : 0;
        eng::Call(cogBox, "SetWidthOverride", fill ? item.iconW - 2 * inset : side);
        eng::Call(cogBox, "SetHeightOverride", fill ? item.iconH - 2 * inset : side);
        w::AddChild(cogBox, cog);
        item.iconPicture = eng::MakeWeak(cog);
    }
    for (Obj icon : {pause, play, down, up, cogBox}) w::AddToOverlay(overlay, icon, w::kAlignCenter, w::kAlignCenter, {0, 0, 0, 0});
    w::AddChild(frame, overlay);
    Obj frameSlot = w::AddChild(button, frame);
    if (item.iconW > 0 && item.iconH > 0 && item.iconFill) {
        if (frameSlot) eng::Call(frameSlot, "SetPadding", w::Margin{0, 0, 0, 0});
        w::NoButtonPadding(button);
    }
    item.main = eng::MakeWeak(button);
    item.iconA = eng::MakeWeak(play);
    item.iconB = eng::MakeWeak(pause);
    item.iconC = eng::MakeWeak(down);
    item.iconD = eng::MakeWeak(up);
    item.iconE = eng::MakeWeak(cogBox);
    item.shownText = "";                // never an icon name: the right icon (or none) is shown on the first sync
    return button;
}

void FontOf(Obj text, const Widget& item) {
    const std::string& font = !item.font.empty() ? item.font : (item.window ? item.window->font : item.font);
    const std::string& face = !item.font.empty() ? item.typeface : (item.window ? item.window->typeface : item.typeface);
    if (!font.empty()) w::SetFontFace(text, font, face);
}

Obj BuildWidget(Obj tree, Widget& item) {
    switch (item.kind) {
        case Kind::Text: {
            Obj text = w::Spawn("TextBlock", tree);
            w::SetVisibility(text, w::kHitTestInvisible);     // clicks go to what is under it (a drag surface)
            w::SetFontSize(text, item.size);
            FontOf(text, item);
            w::SetText(text, item.text);
            w::SetTextColor(text, item.color);
            if (item.justify) eng::Call(text, "SetJustification", item.justify);
            if (item.wrap && item.textWidth > 0) eng::Call(text, "SetAutoWrapText", uint8_t{1});
            item.main = eng::MakeWeak(text);
            item.shownText = item.text;
            item.colorDirty = false;
            if (item.textWidth <= 0) return text;
            Obj box = w::Spawn("SizeBox", tree);                // a column: the same width whatever the text
            if (!box) return text;
            eng::Call(box, "SetWidthOverride", item.textWidth);
            w::AddChild(box, text);
            return box;
        }
        case Kind::Button: {
            Obj button = w::Spawn("Button", tree), text = w::Spawn("TextBlock", tree);
            if (!button || !text) return nullptr;
            w::Unfocusable(button);
            if (item.buttonRadius > 0) w::RoundButton(button, item.buttonRadius);
            eng::Call(button, "SetBackgroundColor", item.background);
            item.backgroundDirty = false;
            w::SetFontSize(text, item.size > 0 && item.size != 16 ? item.size : 15);
            FontOf(text, item);
            w::SetText(text, item.text);
            w::SetTextColor(text, item.colorSet ? item.color : kWhite);
            item.colorDirty = false;
            w::AddChild(button, text);
            item.main = eng::MakeWeak(button);
            item.label = eng::MakeWeak(text);
            item.shownText = item.text;
            return button;
        }
        case Kind::IconButton:
            return BuildIconButton(tree, item);
        case Kind::Slider: {
            Obj box = w::Spawn("SizeBox", tree), slider = w::Spawn("Slider", tree);
            if (!box || !slider) return nullptr;
            w::Unfocusable(slider);
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);     // 0: the rest of the row
            eng::Call(slider, "SetMinValue", 0.0f);
            eng::Call(slider, "SetMaxValue", 1.0f);
            eng::Call(slider, "SetSliderBarColor", Color{0.4f, 0.4f, 0.4f, 1});
            eng::Call(slider, "SetSliderHandleColor", Color{0.55f, 0.85f, 0.0f, 1});    // the game's lime green
            w::AddChild(box, slider);
            item.main = eng::MakeWeak(slider);
            item.shownValue = -1;
            return box;
        }
        case Kind::Dropdown: {
            Obj box = w::Spawn("SizeBox", tree), combo = w::Spawn("ComboBoxString", tree);
            if (!box || !combo) return nullptr;
            w::Unfocusable(combo);
            // Left alone, the open list's text is black on the dark panel. The styles are read when the dropdown's
            // Slate widget is built, so they are set before it is on screen.
            {
                const Color text = item.colorSet ? item.color : kWhite;
                w::WriteSlateColor(combo, {"ForegroundColor"}, text);
                w::WriteSlateColor(combo, {"ItemStyle", "TextColor"}, text);
                w::WriteSlateColor(combo, {"ItemStyle", "SelectedTextColor"}, text);
            }
            if (item.styled) {
                // Dropdown.SetStyle: the box, its open list and their hover / press states in the plugin's colours
                const Color bg = item.background, hover = item.hoverBackground;
                for (const char* state : {"Normal", "Disabled"})
                    w::WriteSlateColor(combo, {"WidgetStyle", "ComboButtonStyle", "ButtonStyle", state, "TintColor"}, bg);
                for (const char* state : {"Hovered", "Pressed"})
                    w::WriteSlateColor(combo, {"WidgetStyle", "ComboButtonStyle", "ButtonStyle", state, "TintColor"}, hover);
                w::WriteSlateColor(combo, {"WidgetStyle", "ComboButtonStyle", "MenuBorderBrush", "TintColor"}, bg);
                for (const char* brush : {"EvenRowBackgroundBrush", "OddRowBackgroundBrush", "InactiveBrush"})
                    w::WriteSlateColor(combo, {"ItemStyle", brush, "TintColor"}, bg);
                for (const char* brush : {"EvenRowBackgroundHoveredBrush", "OddRowBackgroundHoveredBrush", "ActiveHoveredBrush",
                                          "InactiveHoveredBrush", "ActiveBrush", "SelectorFocusedBrush"})
                    w::WriteSlateColor(combo, {"ItemStyle", brush, "TintColor"}, hover);
                w::WriteSlateColor(combo, {"ItemStyle", "SelectedTextColor"}, item.selectedColor);
            }
            w::SetFontSize(combo, item.size > 0 && item.size != 16 ? item.size : 14, {"Font"});
            {
                const std::string& font = !item.font.empty() ? item.font : (item.window ? item.window->font : item.font);
                const std::string& face = !item.font.empty() ? item.typeface : (item.window ? item.window->typeface : item.typeface);
                if (!font.empty()) w::SetFontFace(combo, font, face, {"Font"});
            }
            eng::Call(box, "SetWidthOverride", item.width);
            w::AddChild(box, combo);
            for (const auto& option : item.options) {
                const std::wstring ws = eng::Widen(option);
                eng::Call(combo, "AddOption", eng::FString{ws.c_str(), static_cast<int32_t>(ws.size() + 1), static_cast<int32_t>(ws.size() + 1)});
            }
            item.main = eng::MakeWeak(combo);
            item.shownSelected = -2;        // the selection is applied once it is on screen
            return box;
        }
        case Kind::Space: {
            Obj box = w::Spawn("SizeBox", tree);
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            item.main = eng::MakeWeak(box);
            return box;
        }
        case Kind::TextArea: {
            Obj box = w::Spawn("SizeBox", tree), scroll = w::Spawn("ScrollBox", tree), text = w::Spawn("TextBlock", tree);
            if (!box || !scroll || !text) return nullptr;
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            if (item.height > 0) eng::Call(box, "SetHeightOverride", item.height);
            w::SetFontSize(text, item.size);
            eng::Call(text, "SetAutoWrapText", uint8_t{1});
            w::SetTextColor(text, item.color);
            w::SetText(text, item.text);
            w::AddChild(scroll, text);
            w::AddChild(box, scroll);
            item.main = eng::MakeWeak(scroll);
            item.label = eng::MakeWeak(text);
            item.shownText = item.text;
            item.scrollToEnd = true;
            return box;
        }
        case Kind::TextInput: {
            Obj box = w::Spawn("SizeBox", tree), input = w::Spawn("EditableTextBox", tree);
            if (!box || !input) return nullptr;
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            eng::WriteBool(input, "ClearKeyboardFocusOnCommit", false);    // keep typing after Enter
            eng::WriteBool(input, "IsReadOnly", item.readOnly);             // still selectable and copyable
            item.readOnlyPending = false;
            // Left alone the typed text is light grey on a light box. Styles are read when the Slate widget is
            // built, so they are set before it is on screen.
            for (const char* member : {"ForegroundColor", "FocusedForegroundColor"}) w::WriteSlateColor(input, {"WidgetStyle", member}, kWhite);
            w::WriteSlateColor(input, {"WidgetStyle", "TextStyle", "ColorAndOpacity"}, kWhite);
            w::WriteSlateColor(input, {"WidgetStyle", "BackgroundColor"}, kInputBackground);
            w::SetFontSize(input, item.size, {"WidgetStyle", "TextStyle", "Font"});
            if (!item.text.empty()) w::SetHintText(input, item.text);
            item.main = eng::MakeWeak(input);
            Obj over = item.clearButton ? w::Spawn("Overlay", tree) : nullptr;
            Obj x = over ? w::Spawn("Button", tree) : nullptr, mark = x ? w::Spawn("TextBlock", tree) : nullptr;
            if (mark) {
                // an x at the box's right end, drawn as text on a transparent button
                Obj inputSlot = eng::Call(over, "AddChildToOverlay", input).ReturnObj();
                if (inputSlot) {
                    eng::Call(inputSlot, "SetHorizontalAlignment", w::kAlignFill);
                    eng::Call(inputSlot, "SetVerticalAlignment", w::kAlignFill);
                }
                w::Unfocusable(x);
                w::Transparent(x);
                w::SetFontSize(mark, item.size + 2);
                w::SetText(mark, "x");
                w::SetTextColor(mark, kClearIdle);
                // a rounded patch behind the x that lights up under the pointer, and the hand cursor
                Obj patch = w::Spawn("Border", tree);
                if (patch) {
                    w::RoundCorners(patch, 9);
                    eng::Call(patch, "SetBrushColor", Color{1, 1, 1, 0});
                    eng::Call(patch, "SetPadding", w::Margin{7, 0, 7, 1});
                    w::AddChild(patch, mark);
                    w::AddChild(x, patch);
                } else {
                    w::AddChild(x, mark);
                }
                eng::Call(x, "SetCursor", uint8_t{9});             // EMouseCursor::Hand
                item.iconB = eng::MakeWeak(mark);
                item.iconC = eng::MakeWeak(patch);
                w::AddToOverlay(over, x, w::kAlignEnd, w::kAlignCenter, w::Margin{0, 0, 4, 0});
                w::SetVisibility(x, item.typed.empty() ? w::kCollapsed : 0);
                item.iconA = eng::MakeWeak(x);
                w::AddChild(box, over);
            } else {
                w::AddChild(box, input);
            }
            // A rebuild (the window's layout changed: a dropdown got new options, say) keeps what was typed and the
            // typing itself: the text goes back in and the new box takes the keyboard focus the old one had.
            if (!item.pendingValue.empty()) item.valuePending = true;       // shown again after a rebuild
            if (item.focused) {
                item.focusRequested = true;
                item.focusAttempts = 0;
            }
            return box;
        }
        case Kind::CheckBox: {
            Obj row = w::Spawn("HorizontalBox", tree), box = w::Spawn("CheckBox", tree), text = w::Spawn("TextBlock", tree);
            if (!row || !box || !text) return nullptr;
            w::Unfocusable(box);
            eng::Call(box, "SetIsChecked", static_cast<uint8_t>(item.checked));
            w::SetFontSize(text, item.size);
            w::SetText(text, item.text);
            w::SetTextColor(text, item.colorSet ? item.color : kWhite);
            item.colorDirty = false;
            w::SetVisibility(text, w::kHitTestInvisible);
            w::AddToRow(row, box, 0);
            w::AddToRow(row, text, 4);
            item.main = eng::MakeWeak(box);
            item.label = eng::MakeWeak(text);
            item.shownChecked = item.checked;
            return row;
        }
        case Kind::Rect: {
            Obj rect = w::Spawn("Border", tree);
            if (!rect) return nullptr;
            eng::Call(rect, "SetBrushColor", item.color);
            w::SetVisibility(rect, w::kHitTestInvisible);
            item.colorDirty = false;
            item.main = eng::MakeWeak(rect);
            return rect;
        }
        case Kind::Image: {
            Obj box = w::Spawn("SizeBox", tree), image = w::Spawn("Image", tree);
            if (!box || !image) return nullptr;
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            if (item.height > 0) eng::Call(box, "SetHeightOverride", item.height);
            ShowImage(image, item.text);
            w::SetVisibility(image, w::kHitTestInvisible);
            w::AddChild(box, image);
            item.main = eng::MakeWeak(image);
            item.shownText = item.text;
            return box;
        }
    }
    return nullptr;
}

void Forget(Window& win) {
    win.host = win.border = win.slot = win.dragSurface = {};
    win.hudApplied = false;
    win.dragging = false;
    win.viewBoxes.clear();
    win.rowBoxes.clear();
    win.rowShown.clear();
    win.shownVisible = false;
    win.appliedView = -1;
    for (auto& item : win.items) {
        item->main = item->label = item->iconA = item->iconB = item->iconC = item->iconD = item->iconE = item->outer = {};
        item->wasPressed = item->dragging = item->focused = false;
    }
}

Obj DockTarget(const Window& win) {
    switch (win.dock) {
        case Dock::Hub: return hub::DockPanel();
        case Dock::EditorDetails: return editor::DetailsContainer();
        case Dock::EditorTab: return editor::TabPage(win.editorTab);
        case Dock::CreatePage: return createpage::TabPage(win.createTab);
        default: return nullptr;
    }
}

void Build(Window& win) {
    Obj host = nullptr, tree = nullptr, canvas = nullptr, dock = nullptr;
    if (win.dock != Dock::Screen) {
        // A section of the editor's details panel, or a row of the track hub: built into that panel's own widget tree.
        dock = DockTarget(win);
        if (!dock) return;
        tree = eng::OuterOf(dock);
    } else if (!w::NewScreen(game::PlayerController(), &host, &tree, &canvas)) {
        return;
    }
    Obj border = w::Spawn("Border", tree), column = w::Spawn("VerticalBox", tree);
    if (!border || !column) return;
    const bool sized = !dock && win.screenWidth > 0 && win.screenHeight > 0;
    if (dock) {
        Obj slot = eng::Call(dock, "AddChildToVerticalBox", border).ReturnObj();
        if (!slot) return;
        eng::Call(slot, "SetPadding", win.dock == Dock::Hub         ? w::Margin{0, 0, 0, 8}
                                      : win.dock == Dock::EditorTab || win.dock == Dock::CreatePage ? w::Margin{0, 0, 0, 0}
                                                                    : w::Margin{0, 10, 0, 0});
        host = border;                          // what is removed when the section is rebuilt
    } else if (sized) {
        const double marginX = (1.0 - win.screenWidth) / 2, marginY = (1.0 - win.screenHeight) / 2;
        w::StretchOnCanvas(canvas, border, marginX, marginY, 1.0 - marginX, 1.0 - marginY);
    } else {
        win.slot = eng::MakeWeak(w::AddToCanvas(canvas, border, win.anchorX, win.anchorY, {win.pivotX, win.pivotY}, {win.offsetX, win.offsetY}));
        if (win.rectWidth > 0)
            if (Obj slot = eng::Get(win.slot)) {
                eng::Call(slot, "SetAutoSize", uint8_t{0});
                eng::Call(slot, "SetSize", w::Vec2{win.rectWidth, win.rectHeight});
            }
        win.rectPending = false;
    }
    if (win.cornerRadius > 0) w::RoundCorners(border, win.cornerRadius);     // as cards are
    eng::Call(border, "SetBrushColor", win.background);
    w::Margin padding = sized ? w::Margin{16, 16, 16, 16} : w::Margin{12, 8, 12, 8};
    if (win.paddingX >= 0) padding.left = padding.right = win.paddingX;        // (each axis on its own: a negative keeps
    if (win.paddingY >= 0) padding.top = padding.bottom = win.paddingY;        // the default)

    // With a sidebar: HorizontalBox > [SizeBox > sidebar VerticalBox, rows VerticalBox (fills)].
    Obj content = column, sidebar = nullptr;
    if (win.sidebarWidth > 0) {
        Obj body = w::Spawn("HorizontalBox", tree), sideBox = w::Spawn("SizeBox", tree);
        sidebar = w::Spawn("VerticalBox", tree);
        if (!body || !sideBox || !sidebar) return;
        eng::Call(sideBox, "SetWidthOverride", win.sidebarWidth);
        w::AddChild(sideBox, sidebar);
        if (Obj slot = eng::Call(body, "AddChildToHorizontalBox", sideBox).ReturnObj())
            eng::Call(slot, "SetPadding", w::Margin{0, 0, 16, 0});
        w::FillSlot(eng::Call(body, "AddChildToHorizontalBox", column).ReturnObj());
        content = body;
    }
    // Placed items: a CanvasPanel laid over the rows, the same size.
    Obj placedLayer = nullptr;
    if (std::any_of(win.items.begin(), win.items.end(), [](const auto& i) { return i->placed && !i->retired; })) {
        Obj layer = w::Spawn("Overlay", tree);
        placedLayer = w::Spawn("CanvasPanel", tree);
        if (!layer || !placedLayer) return;
        w::AddToOverlay(layer, content, w::kAlignFill, w::kAlignFill, {0, 0, 0, 0});
        w::AddToOverlay(layer, placedLayer, w::kAlignFill, w::kAlignFill, {0, 0, 0, 0});
        w::SetVisibility(placedLayer, w::kHitTestInvisible);
        content = layer;
    }
    const bool movable = win.movable && !sized;
    if (win.blocksClicks || movable || dock) {
        // Border > Overlay > [a button that draws nothing and fills the window, the content]. The button takes
        // every click that lands on the window between widgets, so nothing underneath (the game's menus, or the
        // game itself) receives it. The padding goes on the content so the button reaches the window's edges.
        // A window docked in one of the game's panels always has it: the wheel over its texts and gaps then
        // scrolls the panel (a button leaves the wheel to its scroll box) instead of reaching the game's camera.
        Obj overlay = w::Spawn("Overlay", tree), blocker = w::Spawn("Button", tree);
        if (!overlay || !blocker) return;
        w::Unfocusable(blocker);
        w::Transparent(blocker);
        w::AddChild(border, overlay);
        w::AddToOverlay(overlay, blocker, w::kAlignFill, w::kAlignFill, {0, 0, 0, 0});
        if (movable) win.dragSurface = eng::MakeWeak(blocker);
        w::AddToOverlay(overlay, content, w::kAlignFill, w::kAlignFill, padding);
    } else {
        eng::Call(border, "SetPadding", padding);
        w::AddChild(border, content);
    }

    // The header (rows of view -1, shown with every view) above one VerticalBox per view, each taking all the
    // height; only the shown view is visible. The gap under the header is only there when it has rows.
    Obj headerBox = w::Spawn("VerticalBox", tree);
    if (!headerBox) return;
    bool hasHeader = false;
    for (size_t r = 0; r < win.rowView.size(); ++r) hasHeader = hasHeader || (!win.rowRetired[r] && win.rowView[r] < 0);
    if (Obj slot = eng::Call(column, "AddChildToVerticalBox", headerBox).ReturnObj())
        if (hasHeader) eng::Call(slot, "SetPadding", w::Margin{0, 0, 0, 12});
    std::vector<Obj> viewBoxes;
    for (int v = 0; v < win.views; ++v) {
        Obj box = w::Spawn("VerticalBox", tree);
        // A scrolling view is its rows in a ScrollBox that takes the height; it is what is shown and hidden.
        const bool scrolls = std::find(win.scrollingViews.begin(), win.scrollingViews.end(), v) != win.scrollingViews.end();
        Obj outer = scrolls ? w::Spawn("ScrollBox", tree) : box;
        if (scrolls && outer) w::AddChild(outer, box);
        w::FillSlot(eng::Call(column, "AddChildToVerticalBox", outer).ReturnObj());
        viewBoxes.push_back(box);
        win.viewBoxes.push_back(eng::MakeWeak(outer));
    }

    // A row that holds something with a fill height (a text area of height 0) takes the leftover height. The rows
    // of a card go into that card's column, inside a rounded box; the card sits in the view like one row.
    std::vector<Obj> rows(win.rowView.size(), nullptr);
    std::vector<int> rowsInView(static_cast<size_t>(win.views) + 1, 0);    // [0] is the header, [v + 1] view v
    std::vector<Obj> cardColumns(static_cast<size_t>(win.cards), nullptr), cardSlots(static_cast<size_t>(win.cards), nullptr);
    std::vector<int> rowsInCard(static_cast<size_t>(win.cards), 0);
    for (size_t r = 0; r < rows.size(); ++r) {
        if (win.rowRetired[r]) continue;
        Obj row = w::Spawn("HorizontalBox", tree);
        const size_t viewSlot = static_cast<size_t>(win.rowView[r] + 1);
        Obj parent = win.rowView[r] < 0 ? headerBox : viewBoxes[viewSlot - 1];
        const int card = win.rowCard[r];
        bool firstInParent = rowsInView[viewSlot] == 0;
        if (card >= 0) {
            Obj& cardColumn = cardColumns[static_cast<size_t>(card)];
            if (!cardColumn) {
                Obj box = w::Spawn("Border", tree);
                cardColumn = w::Spawn("VerticalBox", tree);
                if (!box || !cardColumn) return;
                w::RoundCorners(box, 10);
                const size_t ci = static_cast<size_t>(card);
                eng::Call(box, "SetBrushColor", CardColorOf(win, ci));
                // Each of the two paddings on its own: -1 (any negative) keeps that one's default, 14 across, 10 down.
                const float padX = ci < win.cardPadX.size() && win.cardPadX[ci] >= 0 ? win.cardPadX[ci] : 14.0f;
                const float padY = ci < win.cardPadY.size() && win.cardPadY[ci] >= 0 ? win.cardPadY[ci] : 10.0f;
                eng::Call(box, "SetPadding", w::Margin{padX, padY, padX, padY});
                w::AddChild(box, cardColumn);
                Obj cardSlot = eng::Call(parent, "AddChildToVerticalBox", box).ReturnObj();
                if (!cardSlot) return;
                cardSlots[static_cast<size_t>(card)] = cardSlot;
                if (static_cast<size_t>(card) < win.cardBoxes.size()) {
                    win.cardBoxes[static_cast<size_t>(card)] = eng::MakeWeak(box);
                    win.cardShownHover[static_cast<size_t>(card)] = false;
                }
                if (rowsInView[viewSlot]++ > 0) eng::Call(cardSlot, "SetPadding", w::Margin{0, 8, 0, 0});
            }
            parent = cardColumn;
            firstInParent = rowsInCard[static_cast<size_t>(card)]++ == 0;
        } else {
            rowsInView[viewSlot]++;
        }
        Obj slot = eng::Call(parent, "AddChildToVerticalBox", row).ReturnObj();
        if (!slot) return;
        const float rowGap = win.rowGap >= 0 ? win.rowGap : card >= 0 ? 4.0f : 8.0f;
        if (!firstInParent && rowGap > 0) eng::Call(slot, "SetPadding", w::Margin{0, rowGap, 0, 0});
        for (const auto& item : win.items)
            if (!item->retired && !item->inSidebar && item->row == static_cast<int>(r) && item->kind == Kind::TextArea && item->height <= 0) {
                w::FillSlot(slot);
                if (card >= 0) w::FillSlot(cardSlots[static_cast<size_t>(card)]);     // the card takes the height too
            }
        rows[r] = row;
    }
    win.rowBoxes.assign(rows.size(), {});
    win.rowShown.assign(rows.size(), -1);
    for (size_t r = 0; r < rows.size(); ++r)
        if (rows[r]) win.rowBoxes[r] = eng::MakeWeak(rows[r]);
    std::vector<int> placedInRow(rows.size(), 0);
    int placedInSidebar = 0;
    for (auto& itemPtr : win.items) {
        Widget& item = *itemPtr;
        if (item.retired) continue;
        Obj widget = BuildWidget(tree, item);
        item.outer = eng::MakeWeak(widget);
        if (!item.tooltip.empty()) w::SetToolTip(eng::Get(item.main), item.tooltip);
        item.normalVisibility = widget ? eng::Call(widget, "GetVisibility").ReturnAs<uint8_t>(0) : 0;
        item.shownVisible = true;
        if (!item.visible) {
            w::SetVisibility(widget, w::kCollapsed);
            item.shownVisible = false;
        }
        if (item.placed) {
            Obj slot = placedLayer && widget ? w::AddToCanvas(placedLayer, widget, 0, 0, {0, 0}, {item.px, item.py}) : nullptr;
            if (slot && item.kind == Kind::Rect) {
                eng::Call(slot, "SetAutoSize", uint8_t{0});
                eng::Call(slot, "SetSize", w::Vec2{item.pw, item.ph});
            }
            item.placedSlot = eng::MakeWeak(slot);
            item.placeDirty = false;
            continue;
        }
        if (item.inSidebar) {
            // One per line, as wide as the sidebar.
            Obj slot = sidebar && widget ? eng::Call(sidebar, "AddChildToVerticalBox", widget).ReturnObj() : nullptr;
            if (slot) {
                eng::Call(slot, "SetHorizontalAlignment", w::kAlignFill);
                if (placedInSidebar++ > 0) eng::Call(slot, "SetPadding", w::Margin{0, 6, 0, 0});
            }
            continue;
        }
        int& placed = placedInRow[static_cast<size_t>(item.row)];
        const float gap = placed++ == 0 ? 0.0f : item.gapBefore >= 0 ? item.gapBefore : (item.kind == Kind::Text ? 14.0f : 8.0f);
        Obj slot = w::AddToRow(rows[static_cast<size_t>(item.row)], widget, gap);
        const bool fillsWidth =
            ((item.kind == Kind::Space || item.kind == Kind::TextArea || item.kind == Kind::TextInput || item.kind == Kind::Image ||
              item.kind == Kind::Slider) &&
             item.width <= 0) ||
            (item.kind == Kind::Text && item.fill);
        if (fillsWidth) w::FillSlot(slot);
        if (item.kind == Kind::TextArea && item.height <= 0) eng::Call(slot, "SetVerticalAlignment", w::kAlignFill);
    }
    w::SetVisibility(border, w::kSelfHitTestInvisible);
    if (!dock) eng::Call(host, "AddToViewport", static_cast<int32_t>(win.zOrder));
    win.dockedIn = eng::MakeWeak(dock);
    win.host = eng::MakeWeak(host);
    win.border = eng::MakeWeak(border);
    win.generation = game::Generation();
    win.shownVisible = true;
    win.layoutDirty = false;
    int live = 0;
    for (const auto& item : win.items) live += item->retired ? 0 : 1;
    hostlog::Info("window built with " + std::to_string(live) + " widgets");
}

std::string PositionKey(const Window& win, const char* axis) { return "window." + std::to_string(win.ordinal) + "." + axis; }

// While the drag surface is held (it can only be pressed while the cursor is on screen), the window follows the
// mouse; the position is saved when it is let go.
void Drag(Window& win) {
    Obj surface = eng::Get(win.dragSurface), slot = eng::Get(win.slot);
    if (!win.movable || !surface || !slot) return;
    const bool pressed = eng::Call(surface, "IsPressed").ReturnBool();
    if (!pressed) {
        if (win.dragging) {
            win.dragging = false;
            hostlog::Info("window moved to " + std::to_string(static_cast<int>(win.offsetX)) + ", " + std::to_string(static_cast<int>(win.offsetY)));
            storage::Set(win.storageOwner, PositionKey(win, "x"), std::to_string(static_cast<int>(win.offsetX)));
            storage::Set(win.storageOwner, PositionKey(win, "y"), std::to_string(static_cast<int>(win.offsetY)));
        }
        return;
    }
    struct Vec2d {
        double x, y;
    };
    const Vec2d mouse = eng::Call(eng::FindCdo("WidgetLayoutLibrary"), "GetMousePositionOnViewport", game::PlayerController())
                            .ReturnAs<Vec2d>(Vec2d{-1, -1});
    if (mouse.x < 0) return;
    if (!win.dragging) {
        win.dragging = true;
        hostlog::Info("window drag started at mouse " + std::to_string(static_cast<int>(mouse.x)) + ", " + std::to_string(static_cast<int>(mouse.y)));
        win.dragMouseX = mouse.x;
        win.dragMouseY = mouse.y;
        win.dragOffsetX = win.offsetX;
        win.dragOffsetY = win.offsetY;
    }
    win.offsetX = static_cast<float>(win.dragOffsetX + mouse.x - win.dragMouseX);
    win.offsetY = static_cast<float>(win.dragOffsetY + mouse.y - win.dragMouseY);
    eng::Call(slot, "SetPosition", w::Vec2{win.offsetX + win.hudX, win.offsetY + win.hudY});
}

// A HUD layout's offset, size and opacity, applied when they change or the window was rebuilt.
void ApplyHud(Window& win) {
    Obj slot = eng::Get(win.slot), border = eng::Get(win.border);
    if (!slot || !border) return;
    if (win.hudApplied && win.hudX == win.shownHudX && win.hudY == win.shownHudY && win.hudScale == win.shownHudScale &&
        win.hudOpacity == win.shownHudOpacity)
        return;
    if (!win.hudApplied && win.hudX == 0 && win.hudY == 0 && win.hudScale == 1 && win.hudOpacity == 1) return;
    eng::Call(slot, "SetPosition", w::Vec2{win.offsetX + win.hudX, win.offsetY + win.hudY});
    eng::Call(border, "SetRenderScale", w::Vec2{win.hudScale, win.hudScale});
    eng::Call(border, "SetRenderOpacity", win.hudOpacity);
    win.shownHudX = win.hudX;
    win.shownHudY = win.hudY;
    win.shownHudScale = win.hudScale;
    win.shownHudOpacity = win.hudOpacity;
    win.hudApplied = true;
}

void Sync(Widget& item) {
    Obj main = eng::Get(item.main);
    if (!main) return;
    if (item.visible != item.shownVisible) {
        w::SetVisibility(eng::Get(item.outer), item.visible ? item.normalVisibility : w::kCollapsed);
        item.shownVisible = item.visible;
    }
    if (item.placed && item.placeDirty) {
        if (Obj slot = eng::Get(item.placedSlot)) {
            eng::Call(slot, "SetPosition", w::Vec2{item.px, item.py});
            if (item.kind == Kind::Rect) eng::Call(slot, "SetSize", w::Vec2{item.pw, item.ph});
        }
        item.placeDirty = false;
    }
    switch (item.kind) {
        case Kind::Rect:
            if (item.colorDirty) {
                eng::Call(main, "SetBrushColor", item.color);
                item.colorDirty = false;
            }
            break;
        case Kind::Text:
            if (item.text != item.shownText) {
                w::SetText(main, item.text);
                item.shownText = item.text;
            }
            if (item.colorDirty) {
                w::SetTextColor(main, item.color);
                item.colorDirty = false;
            }
            break;
        case Kind::Button:
        case Kind::IconButton: {
            if (item.backgroundDirty) {
                eng::Call(main, "SetBackgroundColor", item.background);
                item.backgroundDirty = false;
            }
            if (item.colorDirty && item.kind == Kind::Button) {
                w::SetTextColor(eng::Get(item.label), item.color);
                item.colorDirty = false;
            }
            // An icon button's picture is tinted by its text colour (SetTextColor), and so are its drawn icons: each bar
            // of play, pause and the arrows (a size box holding a filled border, widgets::Block) gets the new colour.
            if (item.colorDirty && item.kind == Kind::IconButton && item.shownText == item.text) {
                if (Obj image = eng::Get(item.iconPicture)) eng::Call(image, "SetColorAndOpacity", item.color);
                for (const eng::Weak* drawn : {&item.iconA, &item.iconB, &item.iconC, &item.iconD}) {
                    Obj box = eng::Get(*drawn);
                    const int32_t n = box ? eng::Call(box, "GetChildrenCount").ReturnAs<int32_t>(0) : 0;
                    for (int32_t i = 0; i < n; ++i)
                        if (Obj bar = eng::Call(box, "GetChildAt", i).ReturnObj())
                            if (Obj fill = eng::Call(bar, "GetChildAt", int32_t{0}).ReturnObj()) eng::Call(fill, "SetBrushColor", item.color);
                }
                item.colorDirty = false;
            }
            if (item.text != item.shownText) {
                if (item.kind == Kind::Button) {
                    w::SetText(eng::Get(item.label), item.text);
                } else {
                    const std::string names[5] = {"play", "pause", "down", "up", "cog"};
                    const eng::Weak* icons[5] = {&item.iconA, &item.iconB, &item.iconC, &item.iconD, &item.iconE};
                    // any other name is a picture file, shown where the cog is; "" shows no icon (a plain button)
                    const bool picture = !item.text.empty() && std::find(std::begin(names), std::end(names), item.text) == std::end(names);
                    if (Obj image = eng::Get(item.iconPicture)) {
                        if (picture) {
                            ShowImage(image, item.text);
                            if (item.colorSet) eng::Call(image, "SetColorAndOpacity", item.color);
                        }
                        else if (item.text == "cog")
                            if (Obj texture = ux::Picture("pm-cog.png")) eng::Call(image, "SetBrushFromTexture", texture, uint8_t{0});
                    }
                    for (int n = 0; n < 5; ++n)
                        w::SetVisibility(eng::Get(*icons[n]), item.text == names[n] || (n == 4 && picture) ? w::kHitTestInvisible : w::kCollapsed);
                }
                item.shownText = item.text;
            }
            // A click is a press that ends while the pointer is still over the button.
            const bool pressed = eng::Call(main, "IsPressed").ReturnBool();
            item.hovered = eng::Call(main, "IsHovered").ReturnBool();
            if (item.wasPressed && !pressed && item.hovered) item.clickPending = true;
            item.wasPressed = pressed;
            break;
        }
        case Kind::Slider:
            item.dragging = eng::Call(main, "HasMouseCapture").ReturnBool();
            if (gSimulatedSlider >= 0) {
                item.dragging = true;
                item.value = gSimulatedSlider;
            } else if (item.dragging) {
                item.value = eng::Call(main, "GetValue").ReturnAs<float>(item.value);
            } else if (item.value != item.shownValue) {
                eng::Call(main, "SetValue", item.value);
            }
            item.shownValue = item.value;
            break;
        case Kind::Dropdown:
            item.hovered = eng::Call(main, "IsHovered").ReturnBool();
            if (item.selected != item.shownSelected) {
                eng::Call(main, "SetSelectedIndex", static_cast<int32_t>(item.selected));
                item.shownSelected = item.selected;
            } else {
                const int32_t index = eng::Call(main, "GetSelectedIndex").ReturnAs<int32_t>(item.selected);
                if (index >= 0 && index != item.selected) {
                    item.selected = item.shownSelected = index;
                    item.changedPending = true;
                }
            }
            break;
        case Kind::Space:
            break;
        case Kind::CheckBox: {
            if (item.colorDirty) {
                w::SetTextColor(eng::Get(item.label), item.color);
                item.colorDirty = false;
            }
            const bool now = eng::Call(main, "IsChecked").ReturnBool();
            if (now != item.shownChecked) {             // the player clicked it
                item.checked = item.shownChecked = now;
                item.changedPending = true;
            } else if (item.checked != item.shownChecked) {
                eng::Call(main, "SetIsChecked", static_cast<uint8_t>(item.checked));
                item.shownChecked = item.checked;
            }
            break;
        }
        case Kind::Image:
            if (item.text != item.shownText) {
                ShowImage(main, item.text);
                item.shownText = item.text;
            }
            break;
        case Kind::TextArea: {
            // Follow new text only when already scrolled to the end, so reading further up is not interrupted.
            const float offset = eng::Call(main, "GetScrollOffset").ReturnAs<float>(0);
            const float end = eng::Call(main, "GetScrollOffsetOfEnd").ReturnAs<float>(0);
            if (item.text != item.shownText) {
                w::SetText(eng::Get(item.label), item.text);
                item.shownText = item.text;
                if (offset >= end - 2) item.scrollToEnd = true;
            }
            if (item.scrollToEnd) {
                eng::Call(main, "ScrollToEnd");
                item.scrollToEnd = false;
            }
            break;
        }
        case Kind::TextInput: {
            if (item.valuePending) {
                w::SetText(main, item.pendingValue);
                item.typed = item.pendingValue;
                item.valuePending = false;
            }
            if (item.readOnlyPending) {
                eng::Call(main, "SetIsReadOnly", static_cast<uint8_t>(item.readOnly));
                item.readOnlyPending = false;
            }
            item.focused = eng::Call(main, "HasKeyboardFocus").ReturnBool();
            if (item.focused) {
                item.typed = w::ReadText(main);         // live, for filtering as you type
                item.pendingValue = item.typed;         // and what a rebuild puts back
            }
            if (Obj x = eng::Get(item.iconA)) {
                // the x: shown while there is text, a click empties the box (a press ending over it)
                w::SetVisibility(x, item.typed.empty() ? w::kCollapsed : 0);
                const bool pressed = eng::Call(x, "IsPressed").ReturnBool();
                const bool over = eng::Call(x, "IsHovered").ReturnBool();
                if (over != item.hovered) {
                    w::SetTextColor(eng::Get(item.iconB), over ? Color{1, 1, 1, 1} : kClearIdle);
                    if (Obj patch = eng::Get(item.iconC)) eng::Call(patch, "SetBrushColor", Color{1, 1, 1, over ? 0.18f : 0.0f});
                    item.hovered = over;
                }
                if (item.wasPressed && !pressed && over) {
                    w::SetText(main, "");
                    item.typed.clear();
                    item.pendingValue.clear();
                    item.clearedPending = true;
                }
                item.wasPressed = pressed;
            }
            // Focus can only be taken once the box is on screen, so it is asked for until it sticks.
            if (item.focusRequested) {
                if (item.focused || ++item.focusAttempts > kFocusAttempts) item.focusRequested = false;
                else eng::Call(main, "SetKeyboardFocus");
            }
            if ((item.focused && input::Pressed(kEnterKey)) || item.submitRequested) {
                item.submitRequested = false;
                const std::string typed = w::ReadText(main);
                if (!typed.empty()) {
                    item.submitted = typed;
                    item.submitPending = true;
                    if (item.clearOnSubmit) {
                        // Emptied: what's typed is empty too (an unfocused box isn't read again until it has focus),
                        // and the x goes with the text.
                        w::SetText(main, "");
                        item.typed.clear();
                        item.pendingValue.clear();
                        if (Obj x = eng::Get(item.iconA)) w::SetVisibility(x, w::kCollapsed);
                    } else {
                        item.pendingValue = typed;              // kept, and shown again after a rebuild
                    }
                }
            }
            break;
        }
    }
}

}  // namespace

namespace {
void AddRow(Window* win, int view) {
    win->rowView.push_back(view);
    win->rowRetired.push_back(false);
    win->rowCard.push_back(win->openCard);
    win->addRow = static_cast<int>(win->rowView.size()) - 1;
    win->layoutDirty = true;
}
}  // namespace

void NewRow(Window* win) { AddRow(win, win->rowView[static_cast<size_t>(win->addRow)]); }

int StartView(Window* win) {
    win->addingToSidebar = false;
    win->openCard = -1;
    AddRow(win, win->views++);
    return win->views - 1;
}

void SetScrolling(Window* win, int view, bool on) {
    auto& list = win->scrollingViews;
    const auto it = std::find(list.begin(), list.end(), view);
    if (on == (it != list.end())) return;
    if (on) list.push_back(view);
    else list.erase(it);
    win->layoutDirty = true;
}

void ShowView(Window* win, int view) {
    if (view >= 0 && view < win->views) win->shownView = view;
}

void ClearView(Window* win, int view) {
    if (view < 0 || view >= win->views) return;
    for (size_t r = 0; r < win->rowView.size(); ++r)
        if (win->rowView[r] == view) win->rowRetired[r] = true;
    for (auto& item : win->items)
        if (!item->inSidebar && win->rowView[static_cast<size_t>(item->row)] == view) item->retired = true;
    win->addingToSidebar = false;
    win->openCard = -1;
    AddRow(win, view);
}

bool RowEmpty(const Window* win, int row) {
    for (const auto& item : win->items)
        if (!item->retired && !item->inSidebar && item->row == row) return false;
    return true;
}

void StartHeader(Window* win) {
    win->addingToSidebar = false;
    win->openCard = -1;
    AddRow(win, -1);
}

int StartCard(Window* win, bool clickable) {
    win->addingToSidebar = false;
    win->openCard = win->cards++;
    win->cardClickable.push_back(clickable);
    win->cardBoxes.emplace_back();
    win->cardPressed.push_back(false);
    win->cardClickPending.push_back(false);
    win->cardShownHover.push_back(false);
    win->cardColor.push_back({0, 0, 0, -1});
    win->cardPadX.push_back(-1);
    win->cardPadY.push_back(-1);
    const int view = win->rowView[static_cast<size_t>(win->addRow)];
    if (RowEmpty(win, win->addRow) && win->rowCard[static_cast<size_t>(win->addRow)] < 0)
        win->rowCard[static_cast<size_t>(win->addRow)] = win->openCard;    // the empty row just started becomes the card's
    else
        AddRow(win, view);
    win->layoutDirty = true;
    return win->openCard;
}

void SetCardStyle(Window* win, int card, Color color, float padX, float padY) {
    if (card < 0 || static_cast<size_t>(card) >= win->cardColor.size()) return;
    const Color& was = win->cardColor[static_cast<size_t>(card)];
    if (was.r == color.r && was.g == color.g && was.b == color.b && was.a == color.a && win->cardPadX[static_cast<size_t>(card)] == padX &&
        win->cardPadY[static_cast<size_t>(card)] == padY)
        return;
    win->cardColor[static_cast<size_t>(card)] = color;
    win->cardPadX[static_cast<size_t>(card)] = padX;
    win->cardPadY[static_cast<size_t>(card)] = padY;
    win->layoutDirty = true;
}

bool CardClicked(Window* win, int card) {
    if (card < 0 || static_cast<size_t>(card) >= win->cardClickPending.size() || !win->cardClickPending[static_cast<size_t>(card)]) return false;
    win->cardClickPending[static_cast<size_t>(card)] = false;
    return true;
}

void EndCard(Window* win) {
    if (win->openCard < 0) return;
    win->openCard = -1;
    AddRow(win, win->rowView[static_cast<size_t>(win->addRow)]);
}

void StartSidebar(Window* win, float width) {
    win->sidebarWidth = width;
    win->addingToSidebar = true;
    win->layoutDirty = true;
}

void StartMain(Window* win) { win->addingToSidebar = false; }

void SetMovable(Window* win, bool movable, const std::string& pluginId) {
    if (movable && !win->movable) {
        win->storageOwner = pluginId;
        win->ordinal = 0;
        for (auto& other : gWindows) {
            if (other.get() == win) break;
            if (other->owner == win->owner) ++win->ordinal;
        }
        if (!win->defaultKept) {        // (made movable again: offset is the player's place by now, not the plugin's)
            win->defaultOffsetX = win->offsetX;
            win->defaultOffsetY = win->offsetY;
            win->defaultKept = true;
        }
        if (storage::Has(pluginId, PositionKey(*win, "x")) && storage::Has(pluginId, PositionKey(*win, "y"))) {
            win->offsetX = static_cast<float>(std::atof(storage::Get(pluginId, PositionKey(*win, "x"), "0").c_str()));
            win->offsetY = static_cast<float>(std::atof(storage::Get(pluginId, PositionKey(*win, "y"), "0").c_str()));
        }
    }
    if (win->movable == movable) return;
    win->movable = movable;
    win->layoutDirty = true;
}

void ResetPositions(const std::string& pluginId) {
    for (auto& win : gWindows) {
        if (!win->movable || win->storageOwner != pluginId) continue;
        win->offsetX = win->defaultOffsetX;
        win->offsetY = win->defaultOffsetY;
        storage::Erase(pluginId, PositionKey(*win, "x"));
        storage::Erase(pluginId, PositionKey(*win, "y"));
        win->layoutDirty = true;
    }
}

// Only windows the player can really drag: a window sized to the screen (SetScreenSize) or docked in one of the game's
// panels ignores `movable`, so it has no position to reset.
bool HasMovable(const std::string& pluginId) {
    for (auto& win : gWindows)
        if (win->movable && win->storageOwner == pluginId && win->dock == Dock::Screen && !(win->screenWidth > 0 && win->screenHeight > 0))
            return true;
    return false;
}

std::vector<HudWindow> HudWindows() {
    std::vector<HudWindow> out;
    std::map<int, int> counts;
    for (auto& win : gWindows) {
        const int n = counts[win->owner]++;
        if (win->dock != Dock::Screen || !win->visible || !eng::Get(win->border)) continue;
        out.push_back({"Window/" + plugins::IdAt(win->owner) + "/" + std::to_string(n), plugins::NameAt(win->owner), win.get()});
    }
    return out;
}

Window* MakeWindow(int owner) {
    gWindows.push_back(std::make_unique<Window>());
    gWindows.back()->owner = owner;
    return gWindows.back().get();
}

Widget* AddWidget(Window* win, Kind kind, const std::string& text, float sizeOrWidth) {
    auto item = std::make_unique<Widget>();
    item->window = win;
    item->kind = kind;
    item->row = win->addRow;
    item->inSidebar = win->addingToSidebar;
    item->text = text;
    (kind == Kind::Text ? item->size : item->width) = sizeOrWidth;
    win->items.push_back(std::move(item));
    win->layoutDirty = true;
    return win->items.back().get();
}

Widget* AddPlaced(Window* win, Kind kind, const std::string& text, float size, float x, float y, float width, float height) {
    Widget* item = AddWidget(win, kind, text, kind == Kind::Text ? size : width);
    item->placed = true;
    item->px = x;
    item->py = y;
    item->pw = width;
    item->ph = height;
    return item;
}

void Place(Widget* item, float x, float y, float width, float height) {
    if (item->px == x && item->py == y && item->pw == width && item->ph == height) return;
    item->px = x;
    item->py = y;
    item->pw = width;
    item->ph = height;
    item->placeDirty = true;
}

void AddOption(Widget* dropdown, const std::string& option) {
    dropdown->options.push_back(option);
    dropdown->window->layoutDirty = true;
}

void ClearOptions(Widget* dropdown) {
    dropdown->options.clear();
    dropdown->selected = -1;
    dropdown->window->layoutDirty = true;       // the window is built again, the dropdown with the options it has
}

namespace windows {

const std::vector<std::unique_ptr<Window>>& All() { return gWindows; }

void Frame() {
    gTyping = false;
    Obj typingWidget = nullptr;
    for (auto& winPtr : gWindows) {
        Window& win = *winPtr;
        // Built in an earlier map: those widgets went with it. Forgotten without being touched.
        if (win.host.o && win.generation != game::Generation()) Forget(win);
        // Docked into a panel that has been replaced (the editor was reopened): build it again in the new one.
        if (win.dock != Dock::Screen && eng::Get(win.host) && eng::Get(win.dockedIn) != DockTarget(win)) {
            eng::Call(eng::Get(win.host), "RemoveFromParent");
            Forget(win);
        }
        const bool built = eng::Get(win.host) != nullptr;
        if (win.visible && (!built || win.layoutDirty)) {
            if (built) {
                eng::Call(eng::Get(win.host), "RemoveFromParent");
                Forget(win);
            }
            if (game::PlayerController()) Build(win);
        }
        Obj border = eng::Get(win.border);
        // Not shown (hidden, or not built): nothing in it is under the mouse, has the keyboard or is being dragged.
        if (!border || !win.visible)
            for (auto& item : win.items) item->hovered = item->focused = item->dragging = item->wasPressed = false;
        if (!border) continue;
        if (win.visible != win.shownVisible) {
            w::SetVisibility(border, win.visible ? w::kSelfHitTestInvisible : w::kCollapsed);
            win.shownVisible = win.visible;
        }
        Drag(win);
        if (win.rectPending)
            if (Obj slot = eng::Get(win.slot)) {
                eng::Call(slot, "SetPosition", w::Vec2{win.offsetX + win.hudX, win.offsetY + win.hudY});
                eng::Call(slot, "SetSize", w::Vec2{win.rectWidth, win.rectHeight});
                win.rectPending = false;
            }
        ApplyHud(win);
        if (win.shownView != win.appliedView) {
            for (size_t v = 0; v < win.viewBoxes.size(); ++v)
                w::SetVisibility(eng::Get(win.viewBoxes[v]), static_cast<int>(v) == win.shownView ? w::kSelfHitTestInvisible : w::kCollapsed);
            win.appliedView = win.shownView;
        }
        if (win.visible)
            for (auto& item : win.items) {
                if (item->retired) continue;
                // Widgets of hidden views are not synced; their text inputs cannot have focus.
                const int view = win.rowView[static_cast<size_t>(item->row)];
                if (!item->inSidebar && view >= 0 && view != win.shownView) {
                    item->focused = false;
                    continue;
                }
                Sync(*item);
                gTyping = gTyping || item->focused;
                // A requested focus is given through the input mode too, which also keeps keys from the game.
                if (item->kind == Kind::TextInput && (item->focused || item->focusRequested) && !typingWidget)
                    typingWidget = eng::Get(item->main);
            }
        if (win.visible) {
            // Clickable cards: pressed and let go on the card, never on one of its buttons (they take their own
            // clicks); the card lightens under the cursor
            // (a press is taken by whatever is under it, the window's click catcher included, which then holds the
            // mouse: so the card's hover from before the press says where it began, and the pointer inside the card
            // when it is let go where it ended)
            const int mouse = input::PrimaryButton();
            double mx = 0, my = 0;
            const bool haveMouse = ux::Mouse(&mx, &my);
            for (size_t c = 0; c < win.cardBoxes.size(); ++c) {
                if (!win.cardClickable[c]) continue;
                Obj box = eng::Get(win.cardBoxes[c]);
                bool hovered = box && eng::Call(box, "IsHovered").ReturnBool();
                bool onButton = false;
                for (const auto& item : win.items)
                    if (!item->retired && item->hovered && item->row >= 0 && win.rowCard[static_cast<size_t>(item->row)] == static_cast<int>(c))
                        onButton = true;
                hovered = hovered && !onButton;
                if (input::Pressed(mouse)) win.cardPressed[c] = win.cardShownHover[c] && !onButton;
                else if (!input::Down(mouse)) {
                    if (win.cardPressed[c] && haveMouse) {
                        const ux::Rect r = ux::Bounds(box);
                        if (r.ok && mx >= r.x && my >= r.y && mx <= r.x + r.w && my <= r.y + r.h) win.cardClickPending[c] = true;
                    }
                    win.cardPressed[c] = false;
                }
                if (input::Down(mouse)) hovered = win.cardShownHover[c];     // held: the highlight stays as it was
                if (box && hovered != win.cardShownHover[c]) {
                    Color tint = CardColorOf(win, c);
                    if (hovered && tint.a < 0.05f) tint = {1, 1, 1, 0.05f};     // a see-through card: a faint light box
                    else if (hovered) tint = {std::min(1.0f, tint.r * 1.6f + 0.012f), std::min(1.0f, tint.g * 1.6f + 0.012f), std::min(1.0f, tint.b * 1.6f + 0.014f), tint.a};
                    eng::Call(box, "SetBrushColor", tint);
                    win.cardShownHover[c] = hovered;
                }
            }
        }
        if (win.visible && win.rowShown.size() == win.rowView.size()) {
            // A row whose widgets are all hidden takes no room, its gap above included (a collapsed box's slot
            // padding isn't counted); a row with nothing in it at all is left as it is.
            std::vector<int8_t> any(win.rowView.size(), -1);
            for (const auto& item : win.items)
                if (!item->retired && !item->inSidebar && !item->placed && item->row >= 0 && static_cast<size_t>(item->row) < any.size())
                    any[static_cast<size_t>(item->row)] = item->visible || any[static_cast<size_t>(item->row)] == 1 ? 1 : 0;
            for (size_t r = 0; r < any.size(); ++r) {
                const int8_t shown = any[r] == 0 ? 0 : 1;
                if (shown == win.rowShown[r]) continue;
                // a row is built visible: only one that was collapsed here is set back
                if (Obj row = eng::Get(win.rowBoxes[r]); row && (shown == 0 || win.rowShown[r] == 0))
                    w::SetVisibility(row, shown ? w::kSelfHitTestInvisible : w::kCollapsed);
                win.rowShown[r] = shown;
            }
        }
    }
    game::SetTypingWidget(typingWidget);
    gSimulatedSlider = -1;
    // Rows docked in the hub take height from the hub's pages, so the hub keeps its size on screen.
    double hubRows = 0;
    bool docked = false;
    for (auto& winPtr : gWindows)
        if (winPtr->dock == Dock::Hub && eng::Get(winPtr->border)) {
            docked = true;
            if (winPtr->visible) hubRows += eng::Call(eng::Get(winPtr->border), "GetDesiredSize").ReturnAs<w::Vec2>({0, 0}).y + 8;
        }
    if (docked) hub::SetDockedHeight(hubRows);
}

bool Typing() { return gTyping; }

bool Hovered(const Window* win) {
    Obj border = win->visible ? eng::Get(win->border) : nullptr;
    if (!border) return false;
    const ux::Rect r = ux::Bounds(border);
    double mx = 0, my = 0;
    if (!r.ok || !game::MousePosition(&mx, &my)) return false;
    return mx >= r.x && mx < r.Right() && my >= r.y && my < r.y + r.h;
}

void HideOwner(int owner) {
    for (auto& win : gWindows)
        if (win->owner == owner) win->visible = false;
}

void RemoveOwner(int owner) {
    for (auto it = gWindows.begin(); it != gWindows.end();) {
        if ((*it)->owner != owner) {
            ++it;
            continue;
        }
        if (Obj host = eng::Get((*it)->host)) eng::Call(host, "RemoveFromParent");
        it = gWindows.erase(it);
    }
}

// "label" is the first button with that label; "label#n" the nth (from 1), for cards that repeat a label.
bool SimulateClick(const std::string& label) {
    std::string wanted = label;
    int nth = 1;
    const size_t hash = label.rfind('#');
    if (hash != std::string::npos && hash + 1 < label.size() && std::isdigit(static_cast<unsigned char>(label[hash + 1]))) {
        wanted = label.substr(0, hash);
        nth = std::atoi(label.c_str() + hash + 1);
    }
    for (auto& win : gWindows)
        for (auto& item : win->items)
            if (!item->retired && (item->kind == Kind::Button || item->kind == Kind::IconButton || item->kind == Kind::CheckBox) &&
                (item->text == wanted || wanted == "icon") && --nth == 0) {
                if (item->kind != Kind::CheckBox) return item->clickPending = true;
                item->checked = !item->checked;             // shown on the next refresh, as a click on it would
                return item->changedPending = true;
            }
    // "card" (or "card#2"...): the nth clickable card of a view on screen, in the order they were made
    if (wanted == "card")
        for (auto& win : gWindows) {
            if (!win->shownVisible) continue;
            for (size_t c = 0; c < win->cardBoxes.size(); ++c) {
                if (!win->cardClickable[c]) continue;
                bool shownView = false;
                for (size_t r = 0; r < win->rowCard.size(); ++r)
                    if (win->rowCard[r] == static_cast<int>(c) && !win->rowRetired[r]) shownView = win->rowView[r] < 0 || win->rowView[r] == win->shownView;
                if (shownView && --nth == 0) return win->cardClickPending[c] = true;
            }
        }
    return false;
}

bool SimulateClickAt(double x, double y, std::string* what) {
    // the smallest button there (one inside another's area is on top of it), in a window on screen
    Widget* best = nullptr;
    double bestArea = 1e18;
    for (auto& win : gWindows) {
        if (!win->shownVisible) continue;
        for (auto& item : win->items) {
            if (item->retired || !(item->kind == Kind::Button || item->kind == Kind::IconButton || item->kind == Kind::CheckBox)) continue;
            if (!item->inSidebar && item->row >= 0) {
                const int view = win->rowView[static_cast<size_t>(item->row)];
                if (view >= 0 && view != win->shownView) continue;     // a view not on screen
            }
            if (!item->visible) continue;
            const ux::Rect r = ux::Bounds(eng::Get(item->main));
            if (!r.ok || x < r.x || y < r.y || x > r.x + r.w || y > r.y + r.h || r.w * r.h >= bestArea) continue;
            best = item.get();
            bestArea = r.w * r.h;
        }
    }
    if (!best) {
        // no button there: a clickable card of a view on screen
        for (auto& win : gWindows) {
            if (!win->shownVisible) continue;
            for (size_t c = 0; c < win->cardBoxes.size(); ++c) {
                if (!win->cardClickable[c]) continue;
                bool shownView = false;
                for (size_t r = 0; r < win->rowCard.size(); ++r)
                    if (win->rowCard[r] == static_cast<int>(c) && !win->rowRetired[r]) shownView = win->rowView[r] < 0 || win->rowView[r] == win->shownView;
                if (!shownView) continue;
                const ux::Rect r = ux::Bounds(eng::Get(win->cardBoxes[c]));
                if (!r.ok || x < r.x || y < r.y || x > r.x + r.w || y > r.y + r.h) continue;
                if (what) *what = "card " + std::to_string(c);
                win->cardClickPending[c] = true;
                return true;
            }
        }
        return false;
    }
    if (what) *what = best->text.empty() ? "icon button" : best->text;
    if (best->kind != Kind::CheckBox) return best->clickPending = true;
    best->checked = !best->checked;
    return best->changedPending = true;
}

bool SimulateSelect(const std::string& firstOption, int index) {
    // Windows on screen first: a hidden window of another plugin can have a dropdown with the same options.
    for (int pass = 0; pass < 2; ++pass)
        for (auto& win : gWindows)
            if (pass == 1 || win->shownVisible)
                for (auto& item : win->items)
                    if (!item->retired && item->kind == Kind::Dropdown && !item->options.empty() && item->options[0] == firstOption &&
                        index >= 0 && index < static_cast<int>(item->options.size())) {
                        item->selected = index;
                        item->changedPending = true;
                        return true;
                    }
    return false;
}

void SimulateSlider(float value) { gSimulatedSlider = value; }

bool SimulateSubmit(const std::string& command) {
    // "@<hint fragment>|<text>" picks the first text input whose hint contains the fragment; otherwise the first.
    std::string hint, text = command;
    if (command.rfind("@", 0) == 0 && command.find('|') != std::string::npos) {
        hint = command.substr(1, command.find('|') - 1);
        text = command.substr(command.find('|') + 1);
    }
    for (int pass = 0; pass < 2; ++pass)      // text inputs on screen first (a hidden search box comes before a console)
        for (auto& win : gWindows)
            if (pass == 1 || win->shownVisible)
                for (auto& item : win->items)
                    if (!item->retired && item->kind == Kind::TextInput && (pass == 1 || item->visible) && item->text.find(hint) != std::string::npos) {
                        item->submitted = text;
                        return item->submitPending = true;
                    }
    return false;
}

bool SimulateType(const std::string& command) {
    // As SimulateSubmit, but the text is put in the box as if typed (no Enter): for live searches.
    std::string hint, text = command;
    if (command.rfind("@", 0) == 0 && command.find('|') != std::string::npos) {
        hint = command.substr(1, command.find('|') - 1);
        text = command.substr(command.find('|') + 1);
    }
    for (int pass = 0; pass < 2; ++pass)      // text inputs on screen first (a hidden search box comes before a console)
        for (auto& win : gWindows)
            if (pass == 1 || win->shownVisible)
                for (auto& item : win->items)
                    if (!item->retired && item->kind == Kind::TextInput && (pass == 1 || item->visible) && item->text.find(hint) != std::string::npos) {
                        item->pendingValue = text;
                        return item->valuePending = true;
                    }
    return false;
}

std::string Status() {
    std::string s;
    for (auto& win : gWindows) {
        s += std::string(s.empty() ? "" : " ") + "window=" + (eng::Get(win->host) ? (win->shownVisible ? "shown" : "hidden") : "absent");
        for (auto& item : win->items)
            if (!item->retired && item->kind == Kind::Text && item->visible && item->shownVisible) {     // on screen only
                // A text in a view that isn't shown isn't on screen either (texts placed with AddTextAt and the
                // sidebar's show with every view).
                if (!item->placed && !item->inSidebar && item->row >= 0) {
                    const int view = win->rowView[static_cast<size_t>(item->row)];
                    if (view >= 0 && view != win->shownView) continue;
                }
                std::string text = item->text;
                for (char& c : text)
                    if (c == '\n') c = '/';        // one log line per status
                s += " text[" + text + "]";
            }
    }
    return s;
}

}  // namespace windows
}  // namespace ui
