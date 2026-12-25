// The makeup_studio* methods (docs/MAKEUP.md "Commands"): everything the
// studio's panels do to the session, for agents.
#include "levers.h"
#include "ui.h"
#include "../prefs.h"
#include "../shell.h"
#include "../../ipc_server.h"
#include <algorithm>

namespace studio {

static json picture_state(Session& s) {
    json j;
    j["source"] = s.source() == Source::Live ? "live" : s.source() == Source::Capture ? "capture" : "none";
    j["face"] = s.frame() && s.frame()->face.valid;
    if (s.frame()) j["size"] = {s.frame()->w, s.frame()->h};
    if (const auto* c = s.capture()) {
        json steps = json::array();
        for (const auto& k : c->conditions()) steps.push_back({{"name", k.name}, {"first", k.first}, {"last", k.last}});
        const auto& frames = c->frames();
        j["capture"] = {{"path", c->path()}, {"frame", s.position()}, {"frames", frames.size()}, {"seconds", c->seconds()},
                        {"playing", s.playing()}, {"loop", prefs().makeup_loop}, {"conditions", std::move(steps)}};
        if (!frames.empty()) {
            const auto& f = frames[(size_t)std::clamp(s.position(), 0, (int)frames.size() - 1)];
            j["capture"]["time"] = f.t;
            j["capture"]["condition"] = f.cond;
        }
    }
    json list = json::array();
    for (const auto& c : s.captures()) list.push_back({{"path", c.path}, {"frames", c.frames}, {"seconds", c.seconds}});
    j["captures"] = std::move(list);
    return j;
}

static json state(Session& s) {
    Ui& u = ui();
    json j = {{"open", shell_workspace() == Workspace::Makeup}, {"look", s.look()}, {"name", s.current().name},
              {"dirty", s.current().dirty}, {"amount", s.amount}, {"section", u.section}, {"solo", u.solo}, {"bare", u.bare_lever},
              {"picture", picture_state(s)}};
    static constexpr const char* kCompare[] = {"off", "bare", "saved", "look"};
    j["compare"] = s.compare == Compare::Look ? json(s.compare_look) : json(kCompare[(int)s.compare]);
    j["split"] = s.split;
    j["zoom"] = {{"part", u.view.part().empty() ? "all" : u.view.part()}, {"scale", u.view.scale()}};
    j["stage"] = {u.stage_min.x, u.stage_min.y, u.stage_max.x, u.stage_max.y};
    j["stage_ms"] = u.stage_ms;
    j["cards_pending"] = u.cards.pending();
    json grips = json::array();
    for (const auto& g : u.grips) grips.push_back({{"id", g.id}, {"side", g.side}, {"x", g.at.x}, {"y", g.at.y}});
    j["handles"] = std::move(grips);
    const auto &h = s.history();
    j["history"] = {{"position", h.position()}, {"steps", h.size()}, {"undo", h.can_undo() ? json(h.can_undo()->label) : json()},
                    {"redo", h.can_redo() ? json(h.can_redo()->label) : json()}};
    static constexpr const char* kLink[] = {"off", "waiting", "connected"};
    const auto& l = s.link();
    // The pairing link holds the key: it is on screen, never in a reply.
    j["link"] = {{"state", kLink[(int)l.state]}, {"device", l.device}, {"fps", l.fps}, {"latency_ms", l.latency_ms}, {"frames", l.frames},
                 {"dropped", l.dropped}, {"message", l.message}, {"hint", l.hint}, {"hint_command", l.hint_command},
                 {"recording", l.recording}, {"recorded", l.recorded}, {"lost", s.link_lost()}, {"frozen", s.frozen()}};
    return j;
}

// Checks every value before changing anything, so a refused command does nothing.
static bool change(Session& s, const json& p, std::string& err) {
    Ui& u = ui();
    static constexpr const char* kKnown[] = {"open", "look", "source", "frame", "time", "condition", "playing", "loop", "frozen", "zoom",
                                             "compare", "split", "bare", "solo", "section", "amount"};
    for (auto it = p.begin(); it != p.end(); ++it)
        if (std::find_if(std::begin(kKnown), std::end(kKnown), [&](const char* k) { return it.key() == k; }) == std::end(kKnown)) {
            err = it.key() + " is not a studio setting";
            return false;
        }
    for (const char* k : {"open", "playing", "loop", "frozen", "bare"})
        if (p.contains(k) && !p[k].is_boolean()) { err = std::string(k) + " must be true or false"; return false; }
    for (const char* k : {"frame", "time", "split", "amount"})
        if (p.contains(k) && !p[k].is_number()) { err = std::string(k) + " must be a number"; return false; }
    for (const char* k : {"look", "source", "condition", "compare", "solo", "section"})
        if (p.contains(k) && !p[k].is_string()) { err = std::string(k) + " must be text"; return false; }
    if (p.contains("look") && !s.info(p["look"])) { err = "no look with id " + p["look"].get<std::string>(); return false; }
    for (const char* k : {"solo", "section"})
        if (p.contains(k) && p[k] != "" && !find_section(p[k])) { err = "no section " + p[k].get<std::string>(); return false; }
    const std::string cmp = p.value("compare", "off");
    if (cmp != "off" && cmp != "bare" && cmp != "saved" && !s.info(cmp)) { err = "compare must be off, bare, saved or a look id"; return false; }
    if (p.contains("zoom")) {
        const json& z = p["zoom"];
        static constexpr const char* kParts[] = {"all", "face", "eyes", "lips", "cheeks"};
        const bool part = z.is_string() && std::any_of(std::begin(kParts), std::end(kParts), [&](const char* k) { return z == k; });
        if (!part && !(z.is_number() && z.get<double>() > 0.0)) { err = "zoom must be all, face, eyes, lips, cheeks or screen units per picture pixel"; return false; }
    }
    if (p.contains("source")) {
        const std::string src = p["source"];
        if (src == "live") {
            if (s.link().state != makeup::LinkState::Connected) { err = "no phone is connected"; return false; }
            s.show_live();
        } else if (src == "none") s.close_source();
        else if (!s.open_capture(src, &err)) return false;
    }
    for (const char* k : {"frame", "time", "condition"})
        if (p.contains(k) && !s.capture()) { err = std::string(k) + " needs a recording"; return false; }
    if (p.contains("condition")) {
        const auto& all = s.capture()->conditions();
        const auto it = std::find_if(all.begin(), all.end(), [&](const auto& c) { return c.name == p["condition"].get<std::string>(); });
        if (it == all.end()) { err = "no condition " + p["condition"].get<std::string>(); return false; }
        s.play(false);
        s.seek(it->first);
    }
    if (p.contains("frame")) { s.play(false); s.seek(p["frame"]); }
    if (p.contains("time")) { s.play(false); s.seek(s.capture()->frame_at(p["time"])); }
    if (p.contains("open")) shell_show(p["open"] ? Workspace::Makeup : Workspace::Edit);
    if (p.contains("look")) s.select(p["look"]);
    if (p.contains("loop")) prefs().makeup_loop = p["loop"];
    if (p.contains("playing")) s.play(p["playing"]);
    if (p.contains("frozen")) s.freeze(p["frozen"]);
    if (p.contains("zoom")) { if (p["zoom"].is_string()) u.view.show(p["zoom"] == "all" ? "" : p["zoom"].get<std::string>()); else u.view.zoom_to(p["zoom"]); }
    if (p.contains("compare")) {
        s.compare = cmp == "off" ? Compare::Off : cmp == "bare" ? Compare::Bare : cmp == "saved" ? Compare::Saved : Compare::Look;
        s.compare_look = s.compare == Compare::Look ? cmp : "";
    }
    if (p.contains("split")) s.split = std::clamp(p["split"].get<float>(), 0.f, 1.f);
    if (p.contains("bare")) u.bare_lever = p["bare"];
    if (p.contains("solo")) u.solo = p["solo"];
    if (p.contains("section")) u.section = p["section"];
    if (p.contains("amount")) s.amount = std::clamp(p["amount"].get<float>(), 0.f, 2.f);
    return true;
}

static json command(const std::string& method, const json& p, std::string& err) {
    Session& s = Session::get();
    s.open();
    if (method == "makeup_studio_set") {
        if (!change(s, p, err)) return {};
    } else if (method == "makeup_studio_undo") {
        if (!s.history().can_undo()) { err = "nothing to undo"; return {}; }
        s.undo();
    } else if (method == "makeup_studio_redo") {
        if (!s.history().can_redo()) { err = "nothing to redo"; return {}; }
        s.redo();
    } else if (method == "makeup_studio_link") {
        const std::string a = p.value("action", "");
        if (a == "start") s.link_start();
        else if (a == "stop") s.link_stop();
        else if (a == "forget") s.link_forget();
        else if (a == "record_start" || a == "record_stop") {
            if (s.link().state != makeup::LinkState::Connected && a == "record_start") { err = "no phone is connected"; return {}; }
            s.record(a == "record_start");
        } else { err = "action must be start, stop, forget, record_start or record_stop"; return {}; }
    } else if (method == "makeup_studio_snapshot") {
        const std::string path = p.value("path", "");
        int w = 0, h = 0;
        if (path.empty()) { err = "path is required"; return {}; }
        if (!write_still(s, path, p.value("before_after", false), w, h, &err)) return {};
        return {{"path", path}, {"w", w}, {"h", h}};
    }
    return state(s);
}

void register_levers() { ipc_set_makeup_studio(command); }

}  // namespace studio
