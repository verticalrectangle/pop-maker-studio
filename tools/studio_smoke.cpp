// studio-smoke — the makeup studio's logic without a window: the undo history,
// copying sections between looks, colours, file names, and the view that keeps
// a part of the face in place. Exit 0 = all of it holds.
#include "ui/makeup/document.h"
#include "ui/makeup/history.h"
#include "ui/makeup/view.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace studio;

static void expect(bool cond, const char* what) {
    if (cond) return;
    fprintf(stderr, "studio smoke: FAIL — %s\n", what);
    exit(1);
}
static bool near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

static void test_history() {
    auto doc = [](int v) { return json{{"name", "A"}, {"v", v}}; };
    History h;
    // A drag is one step, however many values it went through.
    for (int v = 1; v <= 5; ++v) h.record("Drag", "a", doc(v - 1), doc(v), "lips.color");
    h.seal();
    h.record("Drag", "a", doc(5), doc(6), "lips.color");
    expect(h.size() == 2, "sealing must end a gesture");
    expect(h.undo()->before == doc(5) && h.undo()->before == doc(0) && !h.undo(), "undo goes back gesture by gesture");
    expect(h.redo()->after == doc(5) && h.can_redo(), "redo");
    // Something new after undoing forgets the undone steps, and never joins them.
    h.record("Other", "a", doc(5), doc(9), "lips.color");
    expect(h.size() == 2 && !h.can_redo() && h.can_undo()->label == "Other", "a new step replaces what was undone");
    // Dragging back to the start is no step; neither is changing nothing.
    h.seal();
    h.record("Back", "a", doc(9), doc(10), "x");
    h.record("Back", "a", doc(10), doc(9), "x");
    h.record("Nothing", "a", doc(9), doc(9));
    expect(h.size() == 2 && h.can_undo()->label == "Other", "steps that change nothing are dropped");
    // The same gesture on another look is another step.
    h.record("Drag", "a", doc(9), doc(1), "g");
    h.record("Drag", "b", doc(0), doc(1), "g");
    expect(h.size() == 4, "a gesture belongs to one look");
    h.moved("a", "mine", "Mine");
    h.undo();
    const Step* s = h.undo();
    expect(s->look == "mine" && s->before["name"] == "Mine" && s->before["v"] == 9, "edits follow a look saved under a new name");
    History full;
    for (int v = 0; v < (int)History::kLimit + 20; ++v) full.record("n", "a", doc(v), doc(v + 1));
    expect(full.size() == History::kLimit && full.position() == History::kLimit, "the history is bounded");
}

static void test_documents() {
    std::string err;
    expect(makeup::put("one", {{"version", 2}, {"name", "One"}, {"lips", {{"amount", 0.9}, {"color", "#aa2030"}, {"on", false}}}}, &err), err.c_str());
    expect(makeup::put("two", {{"version", 2}, {"name", "Two"}, {"lips", {{"liner", 0.7}}}, {"blush", {{"amount", 0.4}}}}, &err), err.c_str());
    json one, two;
    makeup::get("one", one);
    makeup::get("two", two);
    const SectionCopy c = copy_section(one, "lips");
    expect(c.from == "One" && makeup::patch("two", paste_patch(c), &err), "a copied section pastes");
    json pasted;
    makeup::get("two", pasted);
    expect(pasted["lips"] == one["lips"] && pasted["blush"] == two["blush"] && pasted["name"] == "Two", "pasting replaces that section and nothing else");
    expect(copy_section(one, "hat").values.is_null() && paste_patch({}).empty(), "nothing to copy, nothing to paste");
    expect(makeup::patch("two", reset_patch("lips"), &err), err.c_str());
    makeup::get("two", pasted);
    const auto* lips = find_section("lips");
    expect(section_on(pasted, *lips) && !section_worn(pasted, *lips), "a cleared section is on and empty");
    expect(!section_worn(one, *lips) && section_worn(two, *lips), "worn: not when switched off, yes with only a liner");
    expect(worn_colors(one).empty() && !worn_colors(two).empty(), "colours come from what is worn");
    for (const auto& s : makeup::schema())
        for (const auto& p : s.params) expect(!at(one, p.path).is_null() && set(p.path, 1).size() == 1, "every setting is reachable by path");

    float rgb[3], out[3];
    expect(parse_color("#dc8a86", rgb) && color_text(rgb) == "#dc8a86", "colours survive the round trip");
    expect(!parse_color("dc8a86", rgb) && !parse_color("#dc8a8", rgb) && !parse_color("#dc8a8g", rgb), "bad colours refused");
    // Picking her own skin gives the reference skin, whatever her skin or light.
    const float skin[3] = {0.55f, 0.38f, 0.31f};
    pixel_to_document(skin, skin, out);
    expect(color_text(out) == "#deb7ae", "her skin reads as the reference skin");
    const float redder[3] = {0.55f, 0.19f, 0.2f};
    pixel_to_document(redder, skin, out);
    expect(near(out[0], 0xde / 255.f, 0.01f) && out[1] < 0.5f && out[2] < 0.55f, "a red pixel stays red");
    expect(file_name("Soft / Glam: 'x'", ".json").find_first_of("/:\"") == std::string::npos && file_name("..", ".json") == "Look.json", "file names");
}

static void test_view() {
    View v;
    v.resize(800.f, 1000.f, 1080.f, 1440.f);
    expect(near(v.scale(), 1000.f / 1440.f, 1e-4f), "opens on the whole picture");
    // Zooming keeps the point under the pointer.
    const Point p{620.f, 300.f}, under = v.to_picture(p);
    v.zoom_at(p, 3.f);
    const Point after = v.to_picture(p);
    expect(near(under.x, after.x, 0.1f) && near(under.y, after.y, 0.1f) && v.moved(), "zoom to the pointer");
    const Point back = v.to_picture(v.to_stage({123.f, 456.f}));
    expect(near(back.x, 123.f, 0.05f) && near(back.y, 456.f, 0.05f), "there and back");
    for (int i = 0; i < 60; ++i) v.zoom_at(p, 2.f);
    expect(v.scale() <= View::kMaxScale + 1e-3f, "zoom stops");
    v.pan(-1e6f, 1e6f);
    const Point mid = v.to_picture({400.f, 500.f});
    expect(mid.x >= -1.f && mid.x <= 1081.f && mid.y >= -1.f && mid.y <= 1441.f, "the picture cannot be lost");

    // Following: the part stays where it is on the stage while the head moves.
    makeup::PictureBox eyes{300.f, 500.f, 700.f, 600.f};
    v.show("eyes");
    v.follow(&eyes, 1.f, true);
    const Point at = v.to_stage({500.f, 550.f});
    expect(near(at.x, 400.f, 1.f) && near(at.y, 500.f, 1.f) && v.scale() > 1.2f, "a part is centred and enlarged");
    v.pan(60.f, 0.f);
    const Point shifted = v.to_stage({500.f, 550.f});
    for (int i = 0; i < 60; ++i) {
        eyes.x0 += 2.f; eyes.x1 += 2.f; eyes.y0 += 1.f; eyes.y1 += 1.f;
        v.follow(&eyes, 1.f / 30.f, false);
    }
    for (int i = 0; i < 30; ++i) v.follow(&eyes, 1.f / 30.f, false);
    const Point later = v.to_stage({620.f, 610.f});
    expect(near(later.x, shifted.x, 2.f) && near(later.y, shifted.y, 2.f), "it follows, keeping what was panned by hand");
    const float scale = v.scale();
    v.follow(nullptr, 1.f, false);
    expect(near(v.scale(), scale, 1e-4f), "a lost face holds the view");
}

int main() {
    test_history();
    test_documents();
    test_view();
    printf("studio smoke: OK\n");
}
