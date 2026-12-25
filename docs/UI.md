# Desktop UI

The desktop interface is Dear ImGui drawn through one kit, `src/ui/kit/`. Panels
include `kit/kit.h` and build from its controls. They do not call
`ImGui::Button`, `SliderFloat`, `Combo` and the like, and do not write raw
colours or font sizes.

See every control in every state:

    pop-maker-studio --gallery
    pop-maker-studio --gallery --ui-scale 1.5

## Look

- Near-black neutral surfaces. Areas are separated by tone, not by boxes.
- One accent, lavender `#B5A8FF`, for selection, focus and the primary action.
- Inter for text, Phosphor for icons. No emoji and no symbols typed as text.
- 4 px grid. Controls are 28 px high (`metric::row`).
- Motion under 150 ms, and only as feedback.
- Sentence case. Say what a control does in the user's words; internal names
  such as brick, glass or pipeline stay in the code.

## Tokens (`tokens.h`)

| Group | Use |
|---|---|
| `color::floor`, `panel`, `raised`, `hover`, `active`, `overlay` | Surfaces, back to front |
| `color::text`, `text_2`, `text_3`, `text_off` | Primary, secondary, hints, disabled |
| `color::accent`, `accent_soft`, `accent_line`, `on_accent` | Selection and primary action |
| `color::ok`, `warn`, `danger`, `record`, `key` | Status, recording, keyframes |
| `color::clip_*` | Timeline clip kinds |
| `space::xs` to `xxl`, `radius::s` to `l`, `metric::*`, `motion::*` | Spacing, corners, sizes, durations |

`fade(c, a)` changes opacity, `mix(a, b, t)` blends, `hex(0xRRGGBB)` is for
colours that belong to content, not to the interface.

## Text and icons

    kit::text(Text::Strong, name);                       // one line, cut to the row
    kit::text_wrapped(Text::Caption, hint, color::text_3);
    kit::draw_text(dl, Text::Label, min, max, col, s);   // centred vertically, cut to the box
    kit::icon(ico::scissors);
    kit::draw_icon(dl, ico::scissors, center, 16.f, color::text_2);

Text never overflows: the kit cuts it with an ellipsis and, for layout items and
controls, shows the whole string in a tooltip. `draw_text` returns true when it
cut something, so custom drawing can call `kit::tip()`.

Icons are in `icons.h`, generated with the fonts by `scripts/gen_ui_fonts.py`.

## Controls

    if (kit::button("Export", {.kind = Kind::Primary, .icon = ico::export_})) ...
    if (kit::icon_button("##split", ico::scissors, "Split", {.shortcut = "S"})) ...
    kit::segmented("##align", &v, {{"Left"}, {"Center"}, {"Right"}});
    kit::tabs("##tabs", &page, names);
    kit::prop_label("Font"); kit::select("##font", &i, names);
    kit::toggle("Shadow", &on);
    kit::search("##q", &query, "Search");

Wrapping chips:

    for (auto& o : options) {
        kit::flow(o.name, &o == options);
        if (kit::chip(o.name, selected == o.id)) selected = o.id;
    }

### Property rows

    kit::PropEvent e = kit::prop("Opacity", &v, {.min = 0, .max = 100, .def = 1,
                                                 .fmt = "%.0f%%", .scale = 100.f});
    if (e.changed)   apply(v);
    if (e.committed) history_push(state, "Opacity");

Drag to scrub (Shift for fine steps), click the value to type, double-click to
reset. `.key` adds the keyframe diamond. `.mixed` shows "Mixed" for several
clips that disagree, until the value is edited.

For anything stored on a clip use the `Rows` in `inspector.h` instead. They push
history, know the default of a fresh clip, and connect the diamond to the clip's
keyframes:

    r.key_pct("opacity", "Opacity", &c.opacity);          // can be animated
    r.value("Delay", &c.anim_stagger, 0.01f, 0.5f, "%.2f s");
    if (section("Fade", false)) r.fades();

Order in every inspector: `inspector_header()`, the few everyday rows, then
folded sections with the rest. A label is a plain word or two; the unit belongs
in the value.

`kit::slider("Label##id", ...)` is the same row with ImGui's return value, and
`IsItemDeactivatedAfterEdit()` works after it.

Push history on `committed`, never on `changed`.

### Colour

`kit::color_field("Color", rgb, alpha)` is a full row, `kit::color_swatch()` a
square. Both open the same picker with an eyedropper. Do not add another
dropper button beside them. Pass `ColorOpts` for a keyframe diamond or a reset
to a default.

## Cards and grids

    kit::Grid grid(130.f);
    for (auto& it : items) {
        grid.next();
        kit::Thumb t = kit::thumb(it.path);
        kit::Card c{.w = grid.cell_w(), .h = 110.f, .title = it.name, .addable = true};
        kit::CardEvent e = kit::card(it.id, c, &t);
        if (e.clicked) ...
    }

`thumb()` decodes off the UI thread, notices when the file changes and frees
unused textures. Use `card_begin()` / `card_end()` to paint your own picture.
`card_star()` puts a favourite star on a card.
The card is the last item afterwards, so a drag source can follow it.

## Structure

`section()` is a collapsible group that remembers its state. `group_label()` is a
small heading inside one. `empty_state()` fills an empty panel and says what to
do next. `notice()` is an inline message, `toast()` a passing one.

## Menus and sheets

    if (kit::menu_context("##row_menu")) {
        if (kit::menu_item(ico::copy, "Duplicate", "Ctrl+D")) ...
        kit::menu_line();
        if (kit::menu_item(ico::trash, "Delete", nullptr, true, false, true)) ...
        kit::menu_end();
    }

    if (kit::sheet_begin("##rename", "Rename", &open)) {
        ...
        kit::sheet_footer(120.f);
        if (kit::button("Rename", {.kind = Kind::Primary, .width = 120.f})) open = false;
        kit::sheet_end();
    }

Escape is handled for you: it closes the topmost menu or sheet. Code that reads
Escape itself must first check that no popup is open.

Close every `FontScope` before the `End` call of the window it was opened in.

## Home (`screen_home.cpp`)

Making a video and the makeup studio are equal: the same height, side by side.
Below them the projects, two rows at most until "Show all", and the makeup looks,
which open the studio wearing them. With few projects the cards are larger and
the rest of the row says that files can be dropped.

## Shell (`shell.h`)

- `shell_show(Workspace::Makeup)` switches between full-window workspaces. The
  Makeup screen is `workspace_makeup.cpp`; it owns everything below the top bar.
- `shell_open_library(PanelView)` opens a library panel. To add one, add a tab to
  `kGroups` in `shell.cpp` and a case in `library.cpp`.
- `shell_inspect(PanelView)` opens an inspector view.
- Panel sizes and visibility are kept in `prefs()`.

## Commands (`commands.cpp`)

Every action is one row in `kCommands`: id, title, icon, function, shortcuts,
search words and when it is available. The menus, the palette (Ctrl+K), tooltips
and the keyboard all read that table. Add an action there first, then place it
with `command_item()` or `command_run()`.

## Speed

The interface sleeps when nothing changes. Animation through `kit::anim()` keeps
it awake; other background work must be listed in the `busy` condition in
`main.cpp`. Do not decode, compile or read files while drawing a panel.
