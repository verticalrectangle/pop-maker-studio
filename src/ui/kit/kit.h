#pragma once
// The desktop UI kit. Usage and examples: docs/UI.md. Every state of every
// control: run `pop-maker-studio --gallery`.
//
// Rules the kit enforces so panels do not have to:
//   - text never overflows: it is cut with an ellipsis and the full string
//     appears in a tooltip;
//   - one row height (metric::row), one label column, one value column;
//   - drop-in controls keep ImGui's item semantics, so IsItemActive(),
//     IsItemDeactivatedAfterEdit() and drag sources work after them.
#include "icons.h"
#include "tokens.h"
#include <imgui.h>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace kit {

// ── Setup and frame ──────────────────────────────────────────────────────────
void init();                 // fonts and ImGui style; once, after the backends
void begin_frame();          // right after ImGui::NewFrame()
void end_frame();            // before ImGui::Render(): toasts, texture upkeep
bool animating();            // something is mid-transition, keep drawing
void keep_awake();           // call every frame while a picture moves on its own
void shutdown();             // stops the thumbnail workers

// ── Text ─────────────────────────────────────────────────────────────────────
struct Fonts {
    ImFont *regular, *medium, *semibold;
    ImFont *num;             // tabular figures, for values that change
    ImFont *mono;
    ImFont *icon, *icon_fill;
};
extern Fonts fonts;

enum class Text {
    Display,                 // home title
    Title,                   // sheet and screen titles
    Heading,                 // panel titles
    Body,                    // default
    Strong,                  // body, emphasised
    Label,                   // controls and property names
    Caption,                 // hints, metadata
    Micro,                   // rail labels
    Num,                     // values
    NumSmall,                // ruler, badges
};
struct TextStyle { ImFont* font; float size; };
TextStyle text_style(Text t);

struct FontScope {           // PushFont/PopFont for a text style
    explicit FontScope(Text t);
    ~FontScope();
    FontScope(const FontScope&) = delete;
    FontScope& operator=(const FontScope&) = delete;
};

enum class Align { Left, Center, Right };

float text_width(Text t, std::string_view s);
// Layout item: one line, cut to `max_w` (0 = the rest of the row).
void text(Text t, std::string_view s, ImU32 col = color::text, float max_w = 0.f);
// Layout item: wrapped to `max_w` (0 = the rest of the row).
void text_wrapped(Text t, std::string_view s, ImU32 col = color::text_2, float max_w = 0.f);
// Draw-list text, vertically centred in the box and cut to it. Returns true
// when it was cut.
bool draw_text(ImDrawList* dl, Text t, ImVec2 min, ImVec2 max, ImU32 col,
               std::string_view s, Align align = Align::Left);

// ── Icons ────────────────────────────────────────────────────────────────────
void draw_icon(ImDrawList* dl, Icon icon, ImVec2 center, float size, ImU32 col, bool fill = false);
void icon(Icon icon, float size = 16.f, ImU32 col = color::text_2, bool fill = false);  // layout item

// ── Drawing helpers ──────────────────────────────────────────────────────────
float px();                                                     // one device pixel in UI units
float snap(float v);                                             // to the device pixel grid
inline float snap_mid(float a, float b) { return snap((a + b) * 0.5f); }
void hline(ImDrawList* dl, float x0, float x1, float y, ImU32 col = color::line);
void vline(ImDrawList* dl, float x, float y0, float y1, ImU32 col = color::line);
// Eased 0..1 for a state that turns on and off. `id` must be stable.
float anim(ImGuiID id, bool on, float ms = motion::fast);
void divider(float space_above = space::xs, float space_below = space::xs);
void gap(float h);                         // extra space, on top of the item spacing
void spinner(ImDrawList* dl, ImVec2 center, float radius, ImU32 col = color::text_2);
// progress 0..1, or below 0 for "unknown length".
void progress(ImDrawList* dl, ImVec2 pos, float w, float progress, ImU32 col = color::accent, float h = 4.f);

// ── Buttons ──────────────────────────────────────────────────────────────────
enum class Kind { Secondary, Primary, Ghost, Danger };
struct ButtonOpts {
    Kind kind = Kind::Secondary;
    Icon icon = 0;
    float width = 0.f;       // 0 = fit, below 0 = fill the row
    float height = metric::row;
    const char* tip = nullptr;
    const char* shortcut = nullptr;
    bool disabled = false;
    bool busy = false;       // spinner in place of the icon, not clickable
};
bool button(const char* label, const ButtonOpts& o = {});

struct IconButtonOpts {
    const char* shortcut = nullptr;
    float size = metric::row;      // button square
    float icon_size = 18.f;
    bool selected = false;
    bool fill = false;             // solid glyph
    bool disabled = false;
    ImU32 col = 0;                 // 0 = text_2, brighter on hover
};
bool icon_button(const char* id, Icon icon, const char* tip, const IconButtonOpts& o = {});

// Choice pill for wrapping filter rows and small option sets.
bool chip(const char* label, bool selected, float width = 0.f);
// Before each chip of a wrapping row: stays on the line while the next one fits.
void flow(const char* next_label, bool first, float gap = space::xs);

// ── Choosing one of several ──────────────────────────────────────────────────
struct Seg { const char* label = nullptr; Icon icon = 0; const char* tip = nullptr; bool disabled = false; };
// Two to five options in one row. `width` 0 = fill the row.
bool segmented(const char* id, int* value, std::span<const Seg> items, float width = 0.f);
bool segmented(const char* id, int* value, std::initializer_list<Seg> items, float width = 0.f);
// Panel tabs. Returns true when `value` changed.
bool tabs(const char* id, int* value, std::span<const char* const> labels);
// Dropdown. Drop-in for ImGui::BeginCombo/EndCombo around option() rows.
bool begin_select(const char* id, const char* preview, float width = 0.f);
bool option(const char* label, bool selected, Icon icon = 0);
void end_select();
bool select(const char* id, int* value, std::span<const char* const> items, float width = 0.f);

// ── Toggles ──────────────────────────────────────────────────────────────────
bool checkbox(const char* label, bool* v);
// Full-width row: label left, switch right.
bool toggle(const char* label, bool* v, const char* tip = nullptr);

// ── Values ───────────────────────────────────────────────────────────────────
// One line of an inspector: label, track, value and a keyframe diamond.
//   drag the value or the track to scrub (Shift = fine), click the value to
//   type, double-click to reset, right-click for reset / copy / paste.
enum class Key { None, Off, Animated, On };     // None = not animatable
struct Prop {
    float min = 0.f, max = 1.f;
    float def = 0.f;                            // double-click target
    const char* fmt = "%.2f";
    float scale = 1.f;                          // shown value = stored value * scale; min/max are in shown units
    bool log = false;
    Key key = Key::None;
    const char* tip = nullptr;
    const char* id = nullptr;                   // when the label repeats in a panel
    bool mixed = false;                         // several clips that disagree: shows "Mixed" until edited
};
struct PropEvent {
    bool changed = false;                       // value moved this frame
    bool committed = false;                     // edit finished: push history now
    bool reset = false;                         // set together with changed + committed
    bool key_toggle = false, key_prev = false, key_next = false;
    explicit operator bool() const { return changed; }
};
PropEvent prop(const char* label, float* v, const Prop& p);
PropEvent prop_int(const char* label, int* v, int min, int max, int def, const char* fmt = "%d");
// Keeps `right` px free at the end of the next row, for a button beside it.
void next_prop_inset(float right);
// Label column for any other control: prop_label("Font"); kit::select(...);
void prop_label(const char* label, const char* tip = nullptr);

// Drop-ins for ImGui::SliderFloat / SliderInt. "##id" gives a track and value in
// the item width, "Label##id" a full inspector row, and "X##id" with an item
// width under 100 a small field for pairs like X/Y.
bool slider(const char* id, float* v, float min, float max, const char* fmt = "%.2f", int flags = 0);
bool slider_int(const char* id, int* v, int min, int max, const char* fmt = "%d");

// ── Text entry ───────────────────────────────────────────────────────────────
// Drop-ins for ImGui::InputText*: focus ring, no other change.
bool input_text(const char* id, char* buf, size_t size, int flags = 0);
bool input_text_hint(const char* id, const char* hint, char* buf, size_t size, int flags = 0);
bool input_multiline(const char* id, char* buf, size_t size, ImVec2 box, int flags = 0);
bool input_text(const char* id, std::string* s, const char* hint = nullptr, int flags = 0);
// Magnifier, clear button, Esc clears.
bool search(const char* id, std::string* query, const char* hint, float width = 0.f, bool focus = false);

// ── Colour ───────────────────────────────────────────────────────────────────
struct ColorEvent { bool changed = false; bool committed = false; bool reset = false; bool key_toggle = false; };
struct ColorOpts {
    bool alpha = false;                         // `rgb` has 4 floats instead of 3
    Key key = Key::None;
    const float* def = nullptr;                 // enables reset when there is nothing to key
    const char* tip = nullptr;
};
// Swatch + hex, opens the picker. With `key` or `def` it ends where value rows
// do and uses the same right-hand column.
ColorEvent color_field(const char* label, float* rgb, const ColorOpts& o);
inline ColorEvent color_field(const char* label, float* rgb, bool alpha = false) { return color_field(label, rgb, ColorOpts{.alpha = alpha}); }
// Swatch only, for rows of several colours and as ImGui::ColorEdit drop-in.
bool color_swatch(const char* id, float* rgb, bool alpha = false, float size = metric::row_small);
// The picker body, for custom popovers. The popover closes while a colour is
// picked from the preview: pass an `owner` id and call dropper_take(owner)
// outside the popover every frame to receive it.
ColorEvent color_picker(const char* id, float* rgb, bool alpha = false, float width = 216.f, ImGuiID owner = 0);
bool dropper_take(ImGuiID owner, float rgb[3]);

// Eyedropper. Arm it from the picker or dropper_button(); the canvas feeds the
// sampled pixel back.
bool dropper_button(const char* id, float rgb_out[3]);
bool dropper_active();
void dropper_feed(float r, float g, float b);
void dropper_cancel();

// ── Thumbnails, cards, grids ─────────────────────────────────────────────────
enum class ThumbState { Loading, Ready, Missing };
struct Thumb { ImTextureID tex = 0; float w = 0, h = 0; ThumbState state = ThumbState::Missing; };
// Decodes off the UI thread, reloads when the file changes on disk, and is
// evicted when unused. Call every frame for what is on screen.
Thumb thumb(const std::string& path, int max_px = 384);
bool thumbs_busy();
// Covers the box (cropping the long side) or shows the loading/missing placeholder.
void draw_thumb(ImDrawList* dl, const Thumb& t, ImVec2 min, ImVec2 max, float rounding,
                Icon placeholder = ico::image);

struct Card {
    float w = 0.f, h = 0.f;            // whole card
    std::string_view title = {};
    std::string_view subtitle = {};
    const char* badge = nullptr;       // bottom right of the picture ("0:12")
    Icon placeholder = ico::image;
    bool selected = false;
    bool addable = false;              // shows the add button on hover
    bool disabled = false;
    float picture_h = 0.f;             // 0 = everything above the text
};
struct CardEvent {
    bool clicked = false, double_clicked = false, add = false, hovered = false, context = false;
    ImVec2 pic_min{}, pic_max{};       // where a custom picture goes
};
// The card is the last ImGui item afterwards, so BeginDragDropSource() works.
CardEvent card(const char* id, const Card& c, const Thumb* thumb = nullptr);
// Same, painting its own picture between card_begin and card_end.
CardEvent card_begin(const char* id, const Card& c);
void card_end(const CardEvent& e, const Card& c);
// Add button for hand-built cards: call after the card item, which needs
// ImGui::SetNextItemAllowOverlap() before it.
bool card_add(ImVec2 card_min, float card_w, int uid, bool card_hovered);
// Favourite star, top left; stays visible while `on`. Same rules as card_add().
bool card_star(ImVec2 card_min, int uid, bool on, bool card_hovered);

// Equal columns of at least `min_w`. cell_w() is the resulting width.
struct Grid {
    Grid(float min_w, float gap = space::s, float avail = 0.f);
    void next();                       // before each cell
    float cell_w() const { return w_; }
    int columns() const { return cols_; }
private:
    float w_, gap_, x0_;
    int cols_, i_ = 0;
};

// ── Panels ───────────────────────────────────────────────────────────────────
void group_label(const char* label);                      // small heading inside a panel
// Collapsible; remembers its state. `on` adds a switch in the header.
bool section(const char* title, bool open_by_default = true, bool* on = nullptr);
// Centred icon, title, hint and an optional button. True when it is pressed.
bool empty_state(Icon icon, const char* title, const char* hint, const char* action = nullptr);
enum class Note { Info, Ok, Warn, Error };
// Inline message box; true when `action` is pressed.
bool notice(Note kind, const char* message, const char* action = nullptr);

// ── Overlays ─────────────────────────────────────────────────────────────────
// Tooltip for the previous item, after a short rest.
void tip(const char* text, const char* shortcut = nullptr);
// Popup menu opened with ImGui::OpenPopup(id), or by right-clicking the last item.
bool menu_begin(const char* id);
bool menu_context(const char* id);
void menu_end();
bool menu_item(Icon icon, const char* label, const char* shortcut = nullptr, bool enabled = true,
               bool checked = false, bool danger = false);
bool submenu_begin(Icon icon, const char* label, bool enabled = true);
void submenu_end();
void menu_line();

// Centred sheet over a dimmed app. Call every frame; *open drives it. Esc and
// the close button clear *open. Only draw content when it returns true.
struct SheetOpts { float width = 480.f; float height = 0.f; const char* subtitle = nullptr; bool closable = true; };
bool sheet_begin(const char* id, const char* title, bool* open, const SheetOpts& o = {});
void sheet_footer(float buttons_w = 0.f);                 // divider, then right-aligned buttons
void sheet_end();

// Bottom-centre message. `action` runs `fn` and dismisses.
void toast(Note kind, std::string message, const char* action = nullptr, std::function<void()> fn = {});

// ── Layout ───────────────────────────────────────────────────────────────────
// Drag handle on the edge between two areas. `min`/`max` is the line it sits
// on; `size` follows the mouse, growing toward `grow` (+1 right/down, -1
// left/up). Double-click restores `def`. True while dragging.
bool splitter(const char* id, ImVec2 min, ImVec2 max, float* size, float lo, float hi, float def, int grow);
bool splitter_active();                                   // a handle is hot or held: canvas input stands down

// Shows every component in every state.
void gallery();

}  // namespace kit
