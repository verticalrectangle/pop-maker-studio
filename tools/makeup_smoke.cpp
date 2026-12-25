// makeup-smoke — the makeup system end to end (docs/MAKEUP.md): registry and
// documents, the library on disk, the levers, mask baking, and the renderer on
// a synthetic head, offscreen. Exit 0 = all of it holds.
#include "egl_offscreen.h"
#include "arkit_cam.h"
#include "arkit_lips.h"
#include "makeup/frame.h"
#include "makeup/makeup.h"
#include "makeup/regions.h"
#include "pms_engine.h"
#include "generated/arkit_canonical.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using makeup::json;
namespace fs = std::filesystem;

static const char* k_root = "/tmp/pms-makeup-smoke";

static void fail(const std::string& msg) {
    fprintf(stderr, "makeup smoke: FAIL — %s\n", msg.c_str());
    exit(1);
}
static void expect(bool cond, const std::string& msg) {
    if (!cond) fail(msg);
}
static bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// ── Registry and documents ───────────────────────────────────────────────────
static void test_documents() {
    std::set<std::string> paths;
    for (const auto& s : makeup::schema()) {
        bool amount = false, toggle = false;
        for (const auto& p : s.params) {
            expect(paths.insert(p.path).second, std::string("duplicate setting ") + p.path);
            expect(p.def >= p.min && p.def <= p.max, std::string(p.path) + ": default out of range");
            amount |= std::string(p.path) == s.amount;
            toggle |= std::string(p.path) == s.toggle && p.kind == makeup::ParamKind::Toggle && p.def == 1.f;
        }
        expect(toggle, std::string(s.id) + ": no on/off switch");
        expect(amount, std::string(s.id) + ": amount is not one of its settings");
    }

    json bare, again;
    std::string err;
    expect(makeup::normalize(json::object(), bare, &err), err);
    expect(makeup::validate(bare, &err), "defaults do not validate: " + err);
    expect(makeup::normalize(bare, again, &err) && again == bare, "normalizing twice changes a look");
    expect(json::parse(bare.dump()) == bare, "a look does not survive its file format");

    // Files from elsewhere load as far as they make sense.
    json odd;
    makeup::normalize({{"version", 2}, {"lips", {{"overline_mm", 99}, {"color", "red"}, {"glow", 1}}}}, odd, nullptr);
    expect(odd["lips"]["overline_mm"] == 2.5, "out-of-range value not clamped on load");
    expect(odd["lips"]["color"] == bare["lips"]["color"] && !odd["lips"].contains("glow"), "bad values kept on load");

    // The one document format before this one.
    const json v1 = {{"name", "Old"}, {"masks", {"a.png", "b.png"}}, {"reference_skin", "#c08070"},
                     {"blush", {{"color", "#c08070"}, {"amount", 0.5}}},
                     {"lips", {{"color", "#a02030"}, {"cover", 0.8}, {"gloss", 1.0}}},
                     {"liner", {{"color", "#100808"}, {"amount", 1.0}, {"outer_mm", 1.2}, {"wing_mm", 7.0}}},
                     {"lashes", {{"amount", 0.9}, {"upper", {{"len_outer_mm", 9.0}}}}}};
    json v2;
    expect(makeup::normalize(v1, v2, &err) && makeup::validate(v2, &err), "migration: " + err);
    expect(v2["name"] == "Old" && v2["lips"]["color"] == "#a02030" && v2["lips"]["amount"] == 0.8 &&
           v2["lips"]["finish"] == "gloss" && v2["liner"]["wing_mm"] == 7.0 && v2["lashes"]["length_mm"] == 9.0,
           "migration lost a value: " + v2.dump());
    expect(v2["blush"]["color"] == "#deb7ae", "a layer that matched its old reference skin must match the new one");

    // A switched-off section is not worn, and keeps every value for later.
    json off = v2;
    off["lips"]["on"] = false;
    makeup::normalize(off, off, nullptr);
    const makeup::Look worn = makeup::resolve(v2), without = makeup::resolve(off);
    expect(worn.lips.amount > 0.f && without.lips.amount == 0.f && without.liner.amount == worn.liner.amount, "section switch");
    expect(off["lips"]["amount"] == 0.8 && makeup::swatches(off) != makeup::swatches(v2), "a switched-off section lost its values");
}

// ── Library, through the levers ──────────────────────────────────────────────
static json send(pms_engine* e, const std::string& method, const json& params) {
    char* r = pms_command(e, json{{"id", "s"}, {"method", method}, {"params", params}}.dump().c_str());
    const json reply = json::parse(r ? r : "", nullptr, false);
    pms_free(r);
    if (reply.is_discarded()) fail(method + ": unparsable reply");
    return reply;
}
static json ok(pms_engine* e, const std::string& method, const json& params = json::object()) {
    const json r = send(e, method, params);
    if (r.contains("error")) fail(method + ": " + r["error"].dump());
    return r["result"];
}
static std::string error(pms_engine* e, const std::string& method, const json& params) {
    const json r = send(e, method, params);
    if (!r.contains("error")) fail(method + " accepted " + params.dump());
    return r["error"].get<std::string>();
}
static json info(pms_engine* e, const std::string& id) {
    const json looks = ok(e, "makeup_list")["looks"];
    for (const json& l : looks) if (l["id"] == id) return l;
    return nullptr;
}

static void test_library(pms_engine* e) {
    expect(ok(e, "makeup_schema")["sections"].size() == makeup::schema().size(), "makeup_schema is incomplete");
    const json listed = ok(e, "makeup_list")["looks"];
    expect(listed.size() >= 4, "built-in looks missing");
    for (const json& l : listed) {
        const json raw = json::parse(std::ifstream(std::string(PMS_SOURCE_DIR) + "/models/face/arkit/" +
                                                   l["id"].get<std::string>() + ".json"));
        std::string err;
        expect(makeup::validate(raw, &err), l["id"].get<std::string>() + ": " + err);
        expect(!l["swatches"].empty() && l["swatches"].size() <= 4, "swatches");
    }

    const json before = ok(e, "makeup_get", {{"id", "egirl"}});
    std::string m = error(e, "makeup_patch", {{"id", "egirl"}, {"patch", {{"lips", {{"overline_mm", 9}}}}}});
    expect(has(m, "lips.overline_mm") && has(m, "2.5"), "range error does not name path and range: " + m);
    m = error(e, "makeup_patch", {{"id", "egirl"}, {"patch", {{"lips", {{"colour", "#ffffff"}}}}}});
    expect(has(m, "lips.colour"), "unknown setting not named: " + m);
    m = error(e, "makeup_patch", {{"id", "egirl"}, {"patch", {{"shadow", {{"lid", {{"finish", "wet"}}}}}}}});
    expect(has(m, "shadow.lid.finish") && has(m, "shimmer"), "choice error does not list the choices: " + m);
    error(e, "makeup_patch", {{"id", "nope"}, {"patch", json::object()}});
    expect(ok(e, "makeup_get", {{"id", "egirl"}}) == before, "a refused patch changed the look");

    ok(e, "makeup_patch", {{"id", "egirl"}, {"patch", {{"lips", {{"color", "#112233"}, {"blur", 0.5}}}}}});
    json live = ok(e, "makeup_get", {{"id", "egirl"}});
    expect(live["look"]["lips"]["color"] == "#112233" && live["revision"] > before["revision"], "patch not applied");
    expect(info(e, "egirl")["dirty"] == true, "edited look not dirty");
    ok(e, "makeup_patch", {{"id", "egirl"}, {"patch", {{"lips", {{"blur", nullptr}}}}}});
    expect(ok(e, "makeup_get", {{"id", "egirl"}})["look"]["lips"]["blur"] == 0.0, "null does not restore the default");

    // Saving an edited built-in makes a user look and leaves the built-in clean.
    const std::string id = ok(e, "makeup_save", {{"id", "egirl"}, {"name", "Blue Lip"}})["id"];
    const std::string file = std::string(k_root) + "/looks/" + id + ".json";
    expect(fs::exists(file) && json::parse(std::ifstream(file))["lips"]["color"] == "#112233", "saved look not on disk");
    expect(info(e, "egirl")["dirty"] == false && ok(e, "makeup_get", {{"id", "egirl"}})["look"] == before["look"],
           "edits stayed on the built-in");
    expect(info(e, id)["name"] == "Blue Lip" && info(e, id)["dirty"] == false, "saved look listed wrong");

    ok(e, "makeup_patch", {{"id", id}, {"patch", {{"blush", {{"amount", 0.9}}}}}});
    ok(e, "makeup_revert", {{"id", id}});
    expect(ok(e, "makeup_get", {{"id", id}})["look"]["blush"]["amount"] == before["look"]["blush"]["amount"], "revert");
    ok(e, "makeup_patch", {{"id", id}, {"patch", {{"blush", {{"amount", 0.1}}}}}});
    ok(e, "makeup_rename", {{"id", id}, {"name", "Bluer Lip"}});
    json disk = json::parse(std::ifstream(file));
    expect(disk["name"] == "Bluer Lip" && disk["blush"]["amount"] != 0.1, "renaming saved unsaved edits");
    expect(info(e, id)["dirty"] == true, "renaming dropped unsaved edits");
    expect(ok(e, "makeup_save", {{"id", id}})["id"] == id, "saving a user look made a copy");
    expect(json::parse(std::ifstream(file))["blush"]["amount"] == 0.1, "save lost the edit");

    // Looks from another device keep their id; ids are file names and must stay inside the folder.
    ok(e, "makeup_put", {{"id", "from-phone"}, {"look", {{"version", 2}, {"name", "Phone"}, {"modified", 1000}}}});
    expect(ok(e, "makeup_save", {{"id", "from-phone"}})["id"] == "from-phone", "synced look changed id");
    expect(ok(e, "makeup_get", {{"id", "from-phone"}})["look"]["modified"] == 1000, "synced look lost its time");
    error(e, "makeup_put", {{"id", "../evil"}, {"look", json::object()}});
    // Look files from elsewhere: only looks, and never over an existing one.
    const std::string shared = std::string(k_root) + "/shared.json";
    ok(e, "makeup_export", {{"id", "egirl"}, {"path", shared}});
    const std::string in1 = ok(e, "makeup_import", {{"path", shared}})["id"], in2 = ok(e, "makeup_import", {{"path", shared}})["id"];
    expect(in1 != in2 && in1 != "egirl" && info(e, in1)["builtin"] == false && info(e, in1)["dirty"] == true, "import");
    expect(ok(e, "makeup_get", {{"id", in1}})["look"]["lips"] == ok(e, "makeup_get", {{"id", "egirl"}})["look"]["lips"], "import changed the look");
    json none;
    expect(!makeup::saved(in1, none) && makeup::saved("egirl", none), "saved()");
    for (const char* text : {"", "not json", "[1,2]", "{\"version\":2}", "{\"version\":2,\"name\":\"Song\",\"tracks\":[]}"})
        expect(has(error(e, "makeup_import", {{"text", text}}), text[0] ? "not a makeup look" : "required"), std::string("imported ") + text);
    expect(has(error(e, "makeup_import", {{"text", "{\"version\":3,\"lips\":{}}"}}), "newer version"), "future look imported");
    error(e, "makeup_import", {{"text", std::string(300 << 10, ' ')}});
    ok(e, "makeup_revert", {{"id", in1}});
    ok(e, "makeup_revert", {{"id", in2}});
    expect(info(e, in1).is_null(), "reverting a never-saved look must drop it");

    // A held document renders and is not in the library.
    std::string why;
    expect(makeup::hold(":compare", {{"version", 2}, {"lips", {{"amount", 1.0}}}}, &why), why);
    expect(!makeup::hold("compare", json::object(), &why) && !makeup::hold(":compare", {{"nope", 1}}, &why), "hold() must refuse");
    expect(makeup::snapshot(":compare") && makeup::snapshot(":compare")->look.lips.amount == 1.f, "held look lost");
    expect(info(e, ":compare").is_null(), "held look listed");

    // The studio itself is not part of the engine.
    expect(has(error(e, "makeup_studio", json::object()), "desktop app"), "makeup_studio without a studio");

    error(e, "makeup_delete", {{"id", "egirl"}});
    error(e, "makeup_rename", {{"id", "egirl"}, {"name", "Mine"}});
    ok(e, "makeup_delete", {{"id", "from-phone"}});
    ok(e, "makeup_delete", {{"id", id}});
    expect(!fs::exists(file) && info(e, id).is_null(), "deleted look still there");
}

// ── Masks ────────────────────────────────────────────────────────────────────
static void test_masks() {
    using R = makeup::Regions;
    auto look = [](const json& doc) {
        json full;
        makeup::normalize(doc, full, nullptr);
        return makeup::resolve(full);
    };
    // Mask value under a mesh vertex.
    auto at = [](const R& r, R::Atlas a, int channel, int v) {
        const int x = std::min((int)(k_arkit_uv[v][0] * (float)R::size(a)), R::size(a) - 1);
        const int y = std::min((int)(k_arkit_uv[v][1] * (float)R::size(a)), R::size(a) - 1);
        return (int)r.pixels(a)[((size_t)y * (size_t)R::size(a) + (size_t)x) * 4 + (size_t)channel];
    };
    auto vertex = [](float x, float y) {      // front of the head nearest (x, y) mm
        int best = 0;
        float bd = 1e9f;
        for (int i = 0; i < ARKIT_NPTS; ++i) {
            const float* c = k_arkit_canonical[i];
            const float d = std::hypot(c[0] - x, c[1] - y) - 0.01f * c[2];
            if (d < bd) { bd = d; best = i; }
        }
        return best;
    };
    R r;
    json doc = {{"version", 2}, {"blush", {{"amount", 1.0}}}};
    expect(r.bake(look(doc)) == (1u << R::kAtlases) - 1u, "first bake must fill every atlas");
    const int cheek[2] = {vertex(-42.f, -2.f), vertex(42.f, -2.f)};
    expect(at(r, R::kSkin, 3, cheek[0]) > 200 && at(r, R::kSkin, 3, cheek[1]) > 200, "no blush on the cheeks");
    expect(std::abs(at(r, R::kSkin, 3, cheek[0]) - at(r, R::kSkin, 3, cheek[1])) < 12, "blush is lopsided");
    for (float y : {60.f, -60.f}) expect(at(r, R::kSkin, 3, vertex(0.f, y)) == 0, "blush off the cheeks");
    const int lid = at(r, R::kLids, 0, vertex(33.f, 32.f));
    expect(lid > 120, "no eyeshadow on the lid: " + std::to_string(lid));
    for (int c = 0; c < 4; ++c) expect(at(r, R::kLids, c, cheek[1]) == 0, "eyeshadow on the cheek");
    for (int v : makeup::head_topology().outline)
        for (int c = 0; c < 4; ++c)
            expect(at(r, R::kSkin, c, v) < 12, "a mask reaches the edge of the mesh");

    expect(r.bake(look(doc)) == 0, "nothing changed, yet masks re-baked");
    doc["blush"]["color"] = "#ff0000";
    expect(r.bake(look(doc)) == 0, "a color re-baked masks");
    doc["blush"]["up_mm"] = 12.0;
    expect(r.bake(look(doc)) == 1u << R::kSkin, "moving blush must re-bake its atlas alone");
    expect(at(r, R::kSkin, 3, vertex(44.f, 12.f)) > at(r, R::kSkin, 3, vertex(44.f, -14.f)), "blush did not move up");
    doc["shadow"]["blend_mm"] = 4.0;
    expect(r.bake(look(doc)) == 1u << R::kLids, "eyeshadow blending must re-bake the lids alone");
    doc["freckles"]["density"] = 1.0;
    expect(r.bake(look(doc)) == 1u << R::kFreckles, "freckles must re-bake alone");

    // What one step of a placement slider costs, for the record.
    const std::pair<const char*, json> drags[] = {
        {"contour", {{"contour", {{"softness_mm", 9.0}}}}}, {"blush", {{"blush", {{"size", 1.3}}}}},
        {"highlight", {{"highlight", {{"size", 1.4}}}}},    {"crease", {{"shadow", {{"crease", {{"height_mm", 12.0}}}}}}},
        {"eye blending", {{"shadow", {{"blend_mm", 1.0}}}}}, {"freckles", {{"freckles", {{"spread", 1.0}}}}}};
    printf("makeup smoke: re-bake ms");
    for (const auto& [name, change] : drags) {
        doc.merge_patch(change);
        const makeup::Look l = look(doc);
        const auto t0 = std::chrono::steady_clock::now();
        expect(r.bake(l) != 0, std::string(name) + " did not re-bake");
        printf(", %s %.1f", name, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    printf("\n");
}

// ── Renderer ─────────────────────────────────────────────────────────────────
constexpr int W = 1080, H = 1440;     // the phone's picture
using Pixels = std::vector<uint8_t>;

static ARKitFace3D head(float yaw_deg, bool blink) {
    ARKitFace3D f{};
    f.valid = true;
    f.w = W; f.h = H;
    for (int i = 0; i < ARKIT_NPTS; ++i)
        for (int c = 0; c < 3; ++c) f.verts[i][c] = k_arkit_canonical[i][c] * 1e-3f;
    if (blink)
        for (int e = 0; e < 2; ++e)
            for (int k = 1; k < 11; ++k) {     // each upper-rim vertex onto the lower rim
                float* v = f.verts[kArkitUpper[e][k]];
                for (int j = 1; j < 14; ++j) {
                    const float *a = f.verts[kArkitLower[e][j - 1]], *b = f.verts[kArkitLower[e][j]];
                    if ((v[0] - a[0]) * (v[0] - b[0]) > 0.f || a[0] == b[0]) continue;
                    v[1] = a[1] + (b[1] - a[1]) * (v[0] - a[0]) / (b[0] - a[0]);
                }
            }
    const float c = std::cos(yaw_deg * 0.0174533f), s = std::sin(yaw_deg * 0.0174533f);
    const float model[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 0, 0, -0.42f, 1};
    const float view[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const float fy = 3.2f, fx = fy * H / W, n = 0.01f, z = 10.f;
    const float proj[16] = {fx, 0, 0, 0, 0, fy, 0, 0, 0, 0, z / (n - z), -1, 0, 0, n * z / (n - z), 0};
    std::memcpy(f.model, model, sizeof(model));
    std::memcpy(f.view, view, sizeof(view));
    std::memcpy(f.proj, proj, sizeof(proj));
    return f;
}

// ── On the picture ───────────────────────────────────────────────────────────
static void test_picture() {
    std::string err;
    const ARKitFace3D f = head(6.f, false);
    makeup::PictureBox face, eyes, lips;
    expect(makeup::picture_box(f, "face", face) && makeup::picture_box(f, "eyes", eyes) && makeup::picture_box(f, "lips", lips), "boxes");
    expect(eyes.y1 < lips.y0 && face.y0 < eyes.y0 && face.y1 > lips.y1 && face.x0 < lips.x0 && face.x1 > lips.x1, "boxes out of place");
    expect(!makeup::picture_box(f, "ears", face) && !makeup::picture_box(ARKitFace3D{}, "face", face), "a box for nothing");

    expect(makeup::put("grab", {{"version", 2}, {"blush", {{"amount", 0.5}}}, {"liner", {{"amount", 1.0}}}}, &err), err);
    // Dragging puts the point where the pointer is, whatever the pose.
    const struct { const char *section, *id; float dx, dy; } drags[] = {
        {"blush", "blush.place", 9.f, -12.f}, {"blush", "blush.size", -8.f, -9.f}, {"liner", "liner.wing", 10.f, -6.f},
        {"shadow", "shadow.crease", 0.f, -8.f}, {"contour", "contour.place", 0.f, 9.f}};
    for (const auto& d : drags)
        for (int side = 0; side < 2; ++side) {
            auto grab = [&] {
                for (const auto& h : makeup::handles(f, "grab", d.section)) if (!std::strcmp(h.id, d.id) && h.side == side) return h;
                fail(std::string(d.id) + ": no handle");
                return makeup::Handle{};
            };
            const makeup::Handle start = grab();
            const float sx = side ? 1.f : -1.f, tx = start.x + sx * d.dx, ty = start.y + d.dy;
            for (int i = 0; i < 8; ++i) {
                const makeup::Handle h = grab();
                expect(makeup::patch("grab", makeup::drag(h, "grab", tx - h.x, ty - h.y), &err), err);
            }
            const makeup::Handle end = grab();
            // One-setting handles only follow along their own direction.
            const float off = start.param[1] ? std::hypot(end.x - tx, end.y - ty) : std::fabs(end.y - ty);
            expect(off < 2.f, std::string(d.id) + " stopped " + std::to_string(off) + " px away");
        }
    // The cheek that is turned away has nothing to grab.
    const auto turned = makeup::handles(head(50.f, false), "grab", "blush");
    expect(!turned.empty(), "the near cheek lost its handles");
    for (const auto& h : turned) expect(h.side == turned[0].side, "handles on skin the camera cannot see");
    for (int i = 0; i < 8; ++i)
        for (const auto& h : makeup::handles(f, "grab", "blush"))
            expect(makeup::patch("grab", makeup::drag(h, "grab", 900.f, 900.f), &err), "a drag left the allowed range: " + err);
    makeup::revert("grab");
}

// ── Lips ─────────────────────────────────────────────────────────────────────
// Whatever measured them, lips thin to nothing at the corners and lose paint,
// never gain it, as they turn away.
static void test_lips() {
    auto build = [](const ARKitFace3D& f) {
        makeup::RenderOptions opt;
        opt.still = true;
        makeup::Look look;
        look.lips.amount = 1.f;
        makeup::FrameBuilder b;
        b.build(f, look, opt, {W, H, false});
        return b.u;
    };
    // A measurement as wrong as they get: both borders 9 mm off a closed seam, all the way.
    auto fat_lips = [](float yaw) {
        ARKitFace3D f = head(yaw, false);
        f.lips.measured = true;
        for (int j = 0; j < kLipPts; ++j) {
            const float t = lip_column(j) * 16.f;
            const int i = std::min((int)t, 15);
            for (int c = 0; c < 3; ++c) {
                const float *a = f.verts[kArkitMouthUpper[i]], *b = f.verts[kArkitMouthUpper[i + 1]];
                const float v = a[c] + (b[c] - a[c]) * (t - (float)i);
                for (int l = 0; l < 2; ++l) {
                    f.lips.inner[l][j][c] = v;
                    f.lips.outer[l][j][c] = v + (c == 1 ? (l ? -0.009f : 0.009f) : 0.f);
                }
            }
        }
        return f;
    };
    constexpr int N = makeup::kLipSide;
    auto height = [&](const makeup::FrameUniforms& u, int l, int j) {      // mm from seam to border
        const int k = l * N + (l ? N - 1 - j : j);
        return std::hypot(u.lip_outer[k].x - u.lip_inner[k].x, u.lip_outer[k].y - u.lip_inner[k].y) / u.scale.x;
    };
    const makeup::FrameUniforms front = build(fat_lips(0.f));
    for (int l = 0; l < 2; ++l) {
        expect(height(front, l, 0) < 0.6f && height(front, l, N - 1) < 0.6f, "lips do not close at the corners");
        expect(height(front, l, 2) < 4.f && height(front, l, N - 3) < 4.f, "lips bulge beside the corners");
        expect(height(front, l, N / 2) > 7.f, "the middle of the lips was cut");
        for (int j = 1; j <= N / 2; ++j)
            expect(height(front, l, j) > height(front, l, j - 1) - 0.3f, "a lip gets thicker toward its corner");
    }
    expect(front.lip_outer[0].z == 0.f && front.lip_outer[N / 2].z > 0.99f, "coverage does not die into the corner");
    const makeup::FrameUniforms edge = build(fat_lips(75.f));               // the left corner faces away
    float far_mm = 0.f, near_mm = 0.f;
    for (int j = 1; j < N / 2; ++j)
        for (int l = 0; l < 2; ++l) {
            far_mm += std::max(height(edge, l, N - 1 - j) - height(front, l, N - 1 - j), 0.f);
            near_mm += height(edge, l, j);
            expect(edge.lip_outer[l * N + (l ? j : N - 1 - j)].z <= front.lip_outer[l * N + (l ? j : N - 1 - j)].z + 1e-3f,
                   "a lip turned away holds more product");
        }
    expect(far_mm < 0.5f && near_mm > 5.f, "a turned lip grew: " + std::to_string(far_mm) + " mm");
}

// The lips of a painted head, followed while the mesh under them jerks about.
// The skin in the picture never moves, so nothing that is drawn may.
static void test_lip_tracking() {
    // The mesh's own line along the border, corner to corner, and a wearer whose
    // border lies `mm` outside it.
    static const int kEdge[2][19] = {
        {190, 396, 186, 104, 107, 108, 96, 94, 92, 21, 541, 543, 545, 557, 556, 553, 635, 826, 639},
        {190, 407, 117, 120, 122, 278, 287, 271, 262, 28, 697, 706, 722, 713, 571, 569, 566, 837, 639}};
    struct P { float x, y; };
    struct Wearer { std::vector<uint8_t> rgba; P border[2][19]; P seam[17]; };
    const ARKitFace3D truth = head(0.f, false);
    arkit::Cam cam;
    cam.setup(truth);
    auto px = [&](const float* v) { P p{}; cam.to_px(arkit::v3(v[0], v[1], v[2]), p.x, p.y); return p; };
    auto wearer = [&](float mm) {
        Wearer w;
        for (int l = 0; l < 2; ++l)
            for (int i = 0; i < 19; ++i) {
                float v[3];
                std::copy_n(truth.verts[kEdge[l][i]], 3, v);
                v[1] += (l ? -1e-3f : 1e-3f) * mm * std::sin((float)i / 18.f * 3.14159f);
                w.border[l][i] = px(v);
            }
        for (int i = 0; i < 17; ++i) w.seam[i] = px(truth.verts[kArkitMouthUpper[i]]);
        auto height = [](const P* p, int n, float x) {
            int i = 0;
            while (i < n - 2 && p[i + 1].x < x) ++i;
            return p[i].y + (p[i + 1].y - p[i].y) * std::clamp((x - p[i].x) / std::max(p[i + 1].x - p[i].x, 1e-3f), 0.f, 1.f);
        };
        w.rgba.resize((size_t)W * H * 4, 255);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const float fx = (float)x + 0.5f, fy = (float)y + 0.5f;
                const float up = height(w.border[0], 19, fx), low = height(w.border[1], 19, fx), mid = height(w.seam, 17, fx);
                const bool across = fx > w.border[0][0].x && fx < w.border[0][18].x;
                const float lip = across ? std::clamp(std::min(fy - up, low - fy) / 5.f + 0.5f, 0.f, 1.f) : 0.f;
                const float dark = across ? 0.35f * std::exp(-(fy - mid) * (fy - mid) / 8.f) : 0.f;
                const float skin_grain = 6.f * std::sin(fx * 0.21f + 2.f * std::sin(fy * 0.13f)) * std::sin(fy * 0.17f);
                const float skin[3] = {205.f, 150.f, 125.f}, red[3] = {190.f, 105.f, 110.f};
                for (int c = 0; c < 3; ++c)
                    w.rgba[((size_t)y * W + (size_t)x) * 4 + (size_t)c] =
                        (uint8_t)std::clamp((skin[c] + (red[c] - skin[c]) * lip) * (1.f - dark) + skin_grain, 0.f, 255.f);
            }
        return w;
    };
    // Landmarks as wrong as they come: both borders `off` px too far in.
    auto landmarks = [&](const Wearer& w, float off) {
        LipLandmarks n{};
        for (int l = 0; l < 2; ++l)
            for (int j = 0; j < kMpLipPts; ++j) {
                const int i = (int)std::lround((float)j * 1.8f), k = (int)std::lround((float)j * 1.6f);
                const float in = j == 0 || j == kMpLipPts - 1 ? 0.f : off;
                n.p[0][l][j][0] = w.border[l][i].x; n.p[0][l][j][1] = w.border[l][i].y + (l ? -in : in);
                n.p[1][l][j][0] = w.seam[k].x; n.p[1][l][j][1] = w.seam[k].y;
            }
        return n;
    };
    LipTracker lips;
    ARKitFace3D f;
    auto step = [&](const Wearer& w, float jerk_mm, float off, float (&y)[2]) {
        f = truth;
        for (auto& v : f.verts) v[1] += jerk_mm * 1e-3f;
        ArkitPixels p;
        p.data = w.rgba.data(); p.w = W; p.h = H; p.stride = W * 4; p.rgba = true;
        lips.update(&f, p, cam, landmarks(w, off), 1.f / 30.f);
        for (int l = 0; l < 2; ++l) y[l] = px(f.lips.outer[l][kLipPts / 2]).y;
    };
    auto wrong = [&](const Wearer& w) {                   // px from the true border, the worse lip
        float most = 0.f;
        for (int l = 0; l < 2; ++l) {
            const P p = px(f.lips.outer[l][kLipPts / 2]);
            int i = 0;
            while (i < 17 && w.border[l][i + 1].x < p.x) ++i;
            const P a = w.border[l][i], b = w.border[l][i + 1];
            most = std::max(most, std::fabs(a.y + (b.y - a.y) * (p.x - a.x) / (b.x - a.x) - p.y));
        }
        return most;
    };
    const Wearer full = wearer(2.f), thin = wearer(-0.5f);
    float y[2], was[2] = {}, jump = 0.f;
    step(full, 0.f, 6.f, y);
    expect(wrong(full) < 3.f, "one picture is not enough to find the lips: " + std::to_string(wrong(full)) + " px");
    for (int i = 0; i < 40; ++i) {
        step(full, 0.8f * std::sin((float)i * 2.4f), 6.f + 3.f * std::sin((float)i * 1.7f), y);
        if (i >= 15) for (int l = 0; l < 2; ++l) jump = std::max(jump, std::fabs(y[l] - was[l]));
        std::copy_n(y, 2, was);
    }
    expect(jump < 0.7f, "the lip border swims with the mesh: " + std::to_string(jump) + " px");
    expect(wrong(full) < 2.f, "the lip border settled in the wrong place: " + std::to_string(wrong(full)) + " px");
    // Someone else, with and without the face having been lost in between.
    for (int i = 0; i < 30; ++i) step(thin, 0.f, 3.f, y);
    expect(wrong(thin) < 2.f, "another wearer keeps the last one's lips: " + std::to_string(wrong(thin)) + " px");
    lips.reset();
    step(full, 0.f, 6.f, y);
    expect(wrong(full) < 3.f, "a face that came back is not measured afresh: " + std::to_string(wrong(full)) + " px");
}

struct Box { int x0 = W, y0 = H, x1 = 0, y1 = 0; };
// Screen bounds of the canonical head's part between two heights.
static Box bounds(const ARKitFace3D& f, float y0, float y1, float xmax, int pad) {
    Box b;
    for (int i = 0; i < ARKIT_NPTS; ++i) {
        const float* c = k_arkit_canonical[i];
        if (c[1] < y0 || c[1] > y1 || std::fabs(c[0]) > xmax) continue;
        const float* v = f.verts[i];
        const float* m = f.model;
        const float x = m[0] * v[0] + m[8] * v[2] + m[12], y = v[1] + m[13], z = m[2] * v[0] + m[10] * v[2] + m[14];
        const int px = (int)((f.proj[0] * x / -z * 0.5f + 0.5f) * W), py = (int)((0.5f - f.proj[5] * y / -z * 0.5f) * H);
        b.x0 = std::min(b.x0, px - pad); b.x1 = std::max(b.x1, px + pad);
        b.y0 = std::min(b.y0, py - pad); b.y1 = std::max(b.y1, py + pad);
    }
    return b;
}
// Pixels in (or, inverted, outside) the box that differ by more than `tol`.
static int differ(const Pixels& a, const Pixels& b, const Box& box, bool outside, int tol) {
    int n = 0;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const bool in = x >= box.x0 && x <= box.x1 && y >= box.y0 && y <= box.y1;
            if (in == outside) continue;
            const size_t i = ((size_t)y * W + (size_t)x) * 4;
            int d = 0;
            for (size_t c = 0; c < 3; ++c) d = std::max(d, std::abs((int)a[i + c] - (int)b[i + c]));
            n += d > tol;
        }
    return n;
}

static void test_renderer() {
    expect(egl_offscreen(), "no OpenGL context");
    // Light brown skin with lips where the mesh has them, under a soft gradient.
    Pixels skin((size_t)W * H * 4, 255);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            uint8_t* p = &skin[((size_t)y * W + (size_t)x) * 4];
            const float l = 1.f - 0.25f * (float)x / W;
            p[0] = (uint8_t)(200 * l); p[1] = (uint8_t)(150 * l); p[2] = (uint8_t)(130 * l);
        }
    GLuint tex[2], fbo;
    glGenTextures(2, tex);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, i ? nullptr : skin.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    }
    glGenFramebuffers(1, &fbo);
    makeup::RenderOptions opt;
    opt.still = true;
    auto draw = [&](const ARKitFace3D& f, const std::string& id) {
        const char* status = "";
        if (!makeup::gl_render(tex[0], tex[1], W, H, f, id, opt, &status)) fail(id + ": " + status);
        Pixels out((size_t)W * H * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[1], 0);
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        return out;
    };
    const Box everything{0, 0, W, H};
    const ARKitFace3D open = head(0.f, false), shut = head(0.f, true);

    std::string err;
    expect(makeup::put("bare", {{"version", 2}}, &err), err);
    expect(differ(draw(open, "bare"), skin, everything, false, 1) == 0, "an empty look changes the picture");

    for (const auto& l : makeup::list()) {
        if (!l.builtin) continue;
        for (float yaw : {0.f, 25.f, -35.f}) {
            const ARKitFace3D f = head(yaw, false);
            const Pixels p = draw(f, l.id);
            const Box face = bounds(f, -100.f, 100.f, 100.f, W / 50);   // far lashes pass the silhouette
            const int stray = differ(p, skin, face, true, 0);
            expect(stray == 0, l.name + ": pigment outside the face at yaw " + std::to_string((int)yaw) + ", " +
                               std::to_string(stray) + " px");
            expect(differ(p, skin, face, false, 4) > 2000, l.name + ": nothing drawn");
        }
        const Pixels a = draw(open, l.id), b = draw(shut, l.id);
        expect(differ(a, b, bounds(open, 12.f, 36.f, 50.f, 0), false, 12) > 300, l.name + ": a blink leaves the eye makeup");
        expect(differ(a, b, bounds(open, -58.f, -24.f, 28.f, 0), false, 2) == 0, l.name + ": a blink moves the lips");
    }

    const Pixels full = draw(open, "egirl");
    opt.split = 0.5f;
    const Pixels half = draw(open, "egirl");
    expect(differ(half, skin, {0, 0, W / 2 - 1, H}, false, 0) == 0, "split: the bare side is made up");
    expect(differ(half, full, {W / 2, 0, W, H}, false, 0) == 0, "split: the made-up side changed");
    opt.split = -1.f;
    opt.solo = "lips";
    expect(differ(draw(open, "egirl"), skin, bounds(open, -62.f, -20.f, 34.f, 4), true, 1) == 0, "solo lips drew elsewhere");
    opt.solo.clear();
    opt.amount = 0.f;
    expect(differ(draw(open, "egirl"), skin, everything, false, 1) == 0, "amount 0 changes the picture");
    opt.amount = 1.f;

    // Live: the wearer's mean colors settle over time and never step.
    opt.still = false;
    auto show = [&](float light) {
        Pixels lit = skin;
        for (size_t i = 0; i < lit.size(); ++i) if (i % 4 != 3) lit[i] = (uint8_t)((float)lit[i] * light);
        glBindTexture(GL_TEXTURE_2D, tex[0]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, lit.data());
    };
    auto cheek = [&](const ARKitFace3D& f, const Pixels& p) {
        const Box b = bounds(f, -24.f, 0.f, 32.f, 0);
        std::array<double, 3> sum{};
        for (int y = b.y0; y < b.y1; ++y)
            for (int x = b.x0; x < b.x0 + 30; ++x)
                for (size_t c = 0; c < 3; ++c) sum[c] += p[((size_t)y * W + (size_t)x) * 4 + c];
        for (double& v : sum) v /= 30.0 * (b.y1 - b.y0);
        return sum;
    };
    auto apart = [](const std::array<double, 3>& a, const std::array<double, 3>& b) {
        return std::max({std::fabs(a[0] - b[0]), std::fabs(a[1] - b[1]), std::fabs(a[2] - b[2])});
    };
    std::array<double, 3> last{};
    opt.solo = "base";
    for (int i = 0; i < 160; ++i) {                     // a head at arm's length drifting across the picture
        ARKitFace3D f = open;
        f.model[12] = (float)(i - 80) * 6e-4f;
        f.model[13] = (float)(i - 80) * 4e-4f;
        f.model[14] = -0.6f;
        opt.time_s = 10.0 + i / 30.0;
        const auto now = cheek(f, draw(f, "goth"));
        if (i) expect(apart(now, last) < 0.6, "makeup changes color while the skin does not, frame " + std::to_string(i) + ": " + std::to_string(apart(now, last)));
        last = now;
    }
    opt.solo.clear();
    expect(draw(open, "goth") == draw(open, "goth"), "the same frame drawn twice differs");
    opt.still = true;
    show(0.8f);
    const auto dim = cheek(open, draw(open, "goth"));
    show(1.f);
    opt.still = false;
    auto live = [&](double t) { opt.time_s = t; return cheek(open, draw(open, "goth")); };
    live(20.0);
    show(0.8f);
    live(20.03);
    for (int i = 0; i < 60; ++i) last = live(20.07 + i / 30.0);
    expect(apart(last, dim) < 1.0, "makeup does not settle in new light: " + std::to_string(apart(last, dim)));
    show(1.f);
    live(30.0);
    show(0.8f);
    expect(apart(live(31.0), dim) < 0.1, "a face that came back wears the old light");
    show(1.f);
    opt.still = true;

    const char* status = "";
    expect(!makeup::gl_render(tex[0], tex[1], W, H, open, "nope", opt, &status) && !std::strcmp(status, "look_missing"),
           "unknown look");
    expect(!makeup::gl_render(tex[0], tex[1], W, H, ARKitFace3D{}, "egirl", opt, &status) && !std::strcmp(status, "no_face"),
           "no face");

    // The caller's GL state comes back as it was.
    glEnable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_DST_COLOR, GL_ZERO, GL_ONE, GL_SRC_ALPHA);
    glViewport(1, 2, 3, 4);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, tex[0]);
    draw(open, "egirl");
    GLint vp[4], src = 0, unit = 0, bound = 0, vao = -1;
    glGetIntegerv(GL_VIEWPORT, vp);
    glGetIntegerv(GL_BLEND_SRC_RGB, &src);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    expect(vp[0] == 1 && vp[3] == 4 && src == GL_DST_COLOR && unit == GL_TEXTURE3 && bound == (GLint)tex[0] && vao == 0 &&
           glIsEnabled(GL_SCISSOR_TEST) && glIsEnabled(GL_BLEND) && !glIsEnabled(GL_CULL_FACE), "GL state not restored");
    expect(glGetError() == GL_NO_ERROR, "GL error");
    makeup::gl_shutdown();
}

int main() {
    std::error_code ec;
    fs::remove_all(k_root, ec);
    pms_engine* e = pms_create(nullptr, PMS_SOURCE_DIR, k_root);
    expect(e != nullptr, "pms_create");
    test_documents();
    test_library(e);
    test_masks();
    test_lips();
    test_lip_tracking();
    test_picture();
    test_renderer();
    pms_destroy(e);
    fs::remove_all(k_root, ec);
    printf("makeup smoke: OK\n");
    return 0;
}
