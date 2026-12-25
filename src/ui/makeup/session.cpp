#include "session.h"
#include "../kit/kit.h"
#include "../prefs.h"
#include "../../globals.h"   // g_managed_dir
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <random>

namespace fs = std::filesystem;

namespace studio {

using kit::Note;
using makeup::LinkState;

static json bare_doc(json d) { d.erase("modified"); return d; }

static std::string new_id(const char* stem) {
    static std::mt19937_64 rng{std::random_device{}()};
    std::string id = stem;
    id += '-';
    for (int i = 0; i < 8; ++i) id += "0123456789abcdefghijklmnopqrstuvwxyz"[rng() % 36];
    return id;
}

static std::string drafts_path() { return g_managed_dir + "/look_drafts.json"; }

Session& Session::get() {
    static Session s;
    return s;
}

// ── Opening ──────────────────────────────────────────────────────────────────

void Session::open() {
    if (opened_) return;
    opened_ = true;
    load_drafts();
    looks_ = makeup::list();
    select(info(prefs().makeup_look) ? prefs().makeup_look : looks_.empty() ? "" : looks_.front().id);
    refresh_captures();
    const bool known = std::any_of(captures_.begin(), captures_.end(), [](const auto& c) { return c.path == prefs().makeup_capture; });
    if ((known || fs::exists(prefs().makeup_capture + "/frames.jsonl")) && open_capture(prefs().makeup_capture)) {}
    else if (!captures_.empty()) open_capture(captures_.front().path);
    if (prefs().makeup_link) link_start();
}

void Session::shutdown() {
    if (!opened_) return;
    save_drafts(true);
    link_.stop();
    capture_.reset();
    frame_.reset();
}

// Unsaved edits outlive the app: a crash or a quit never costs a look.
void Session::load_drafts() {
    std::ifstream in(drafts_path());
    const json drafts = in ? json::parse(in, nullptr, false) : json();
    if (!drafts.is_object()) return;
    for (auto it = drafts.begin(); it != drafts.end(); ++it) {
        std::string err;
        if (!put_live(it.key(), it.value(), &err))
            fprintf(stderr, "[makeup] draft of %s not restored: %s\n", it.key().c_str(), err.c_str());
    }
}

void Session::save_drafts(bool now) {
    uint64_t sum = 0;
    for (const auto& l : looks_) if (l.dirty) sum = sum * 1000003u + makeup::revision(l.id);
    if (sum == drafts_sum_) { drafts_at_ = now_; return; }
    if (!now && now_ - drafts_at_ < 1.0) return;
    json drafts = json::object();
    for (const auto& l : looks_) {
        json d;
        if (l.dirty && makeup::get(l.id, d)) drafts[l.id] = bare_doc(std::move(d));
    }
    std::error_code ec;
    if (drafts.empty()) fs::remove(drafts_path(), ec);
    else {
        fs::create_directories(g_managed_dir, ec);
        const std::string tmp = drafts_path() + ".tmp";
        std::ofstream out(tmp, std::ios::trunc);
        out << drafts.dump();
        out.close();
        if (out) fs::rename(tmp, drafts_path(), ec);
    }
    drafts_sum_ = sum;
    drafts_at_ = now_;
}

// ── Looks ────────────────────────────────────────────────────────────────────

const makeup::LookInfo* Session::info(const std::string& id) const {
    for (const auto& l : looks_) if (l.id == id) return &l;
    return nullptr;
}
const makeup::LookInfo& Session::current() const {
    static const makeup::LookInfo none;
    const auto* l = info(look_);
    return l ? *l : none;
}

void Session::reload() {
    looks_ = makeup::list();
    json d;
    doc_ = makeup::get(look_, d) ? bare_doc(std::move(d)) : json();
    known_rev_ = makeup::revision(look_);
}

void Session::select(std::string id) {
    if (id == look_ && known_rev_) return;
    seal();
    look_ = id;
    reload();
    prefs().makeup_look = id;
}

// An edit that lands back on the saved version leaves nothing to save.
bool Session::put_live(const std::string& id, json doc, std::string* err) {
    json saved;
    doc = bare_doc(std::move(doc));
    if (makeup::saved(id, saved) && bare_doc(saved) == doc) return makeup::put(id, saved, err);
    return makeup::put(id, doc, err);
}

bool Session::edit(const std::string& label, const json& patch, const std::string& gesture) {
    if (doc_.is_null() || patch.empty()) return false;
    json next = doc_;
    next.merge_patch(patch);
    std::string err;
    if (!put_live(look_, next, &err)) {
        kit::toast(Note::Error, err);
        return false;
    }
    json before = std::move(doc_);
    reload();
    history_.record(label, look_, std::move(before), doc_, gesture);
    return true;
}

// Puts a look into a state from the history, bringing it back or removing it
// when that is what the step did.
void Session::apply(const std::string& id, const json& doc) {
    std::string err;
    if (doc.is_null()) {
        drop(id);
        return;
    }
    if (auto it = dropped_.find(id); it != dropped_.end()) {
        if (makeup::put(id, it->second, &err)) makeup::save(id, "", &err);
        dropped_.erase(it);
    }
    json live;
    if (makeup::get(id, live) && (live["name"] != doc["name"] || live["tags"] != doc["tags"]))
        store_details(id, doc["name"], doc["tags"]);
    if (!put_live(id, doc, &err)) kit::toast(Note::Error, err);
    look_ = id;
    prefs().makeup_look = id;
    reload();
}

void Session::undo() {
    if (const Step* s = history_.undo()) { const Step step = *s; apply(step.look, step.before); }
}
void Session::redo() {
    if (const Step* s = history_.redo()) { const Step step = *s; apply(step.look, step.after); }
}

bool Session::store(std::string id, const std::string& name) {
    std::string err;
    const std::string to = makeup::save(id, name, &err);
    if (to.empty()) {
        kit::toast(Note::Error, "The look could not be saved: " + err);
        return false;
    }
    look_ = to;
    prefs().makeup_look = to;
    reload();
    if (to != id) history_.moved(id, to, current().name);
    kit::toast(Note::Ok, "Saved " + current().name);
    return true;
}
bool Session::save() {
    const auto& l = current();
    return !l.id.empty() && !l.builtin && store(l.id, "");
}
bool Session::save_as(const std::string& name) { return !name.empty() && store(look_, name); }

void Session::revert() {
    json saved;
    if (!makeup::saved(look_, saved) || !current().dirty) return;
    json before = doc_;
    makeup::revert(look_);
    reload();
    history_.record("Revert to saved", look_, std::move(before), doc_);
}

static std::string free_name(const std::vector<makeup::LookInfo>& looks, const std::string& base) {
    std::string name = base;
    for (int n = 2; std::any_of(looks.begin(), looks.end(), [&](const auto& l) { return l.name == name; }); ++n)
        name = base + " " + std::to_string(n);
    return name;
}

std::string Session::create() {
    const std::string id = new_id("look");
    std::string err;
    if (!makeup::put(id, {{"version", 2}, {"name", free_name(looks_, "New look")}}, &err)) {
        kit::toast(Note::Error, err);
        return "";
    }
    select(id);
    history_.record("New look", id, nullptr, doc_);
    return id;
}

std::string Session::duplicate(std::string id) {
    json d;
    if (!makeup::get(id, d)) return "";
    const std::string name = d["name"].get<std::string>().substr(0, 70);
    d = bare_doc(std::move(d));
    d["name"] = free_name(looks_, name + " copy");
    const std::string to = new_id("look");
    std::string err;
    if (!makeup::put(to, d, &err) || makeup::save(to, "", &err).empty()) {
        kit::toast(Note::Error, "The look could not be copied: " + err);
        return "";
    }
    select(to);
    history_.record("Duplicate look", to, nullptr, doc_);
    return to;
}

// Takes a look out of the library, keeping its saved version for undo.
void Session::drop(std::string id) {
    json saved;
    const bool stored = makeup::saved(id, saved);
    if (!makeup::remove(id)) return;
    if (stored) dropped_[id] = std::move(saved);
    if (compare_look == id) { compare = Compare::Off; compare_look.clear(); }
    if (id == look_) {
        size_t at = 0;
        while (at < looks_.size() && looks_[at].id != id) ++at;
        looks_ = makeup::list();
        const std::string next = looks_.empty() ? "" : looks_[std::min(at, looks_.size() - 1)].id;
        known_rev_ = 0;
        select(next);
    } else {
        looks_ = makeup::list();
    }
}

void Session::remove(std::string id) {
    const auto* l = info(id);
    json d;
    if (!l || l->builtin || !makeup::get(id, d)) return;
    const std::string name = l->name;
    drop(id);
    history_.record("Delete look", id, bare_doc(std::move(d)), nullptr);
    kit::toast(Note::Info, "Deleted " + name, "Undo", [] { Session::get().undo(); });
}

// Name and tags are saved at once; unsaved makeup stays unsaved.
bool Session::store_details(const std::string& id, const std::string& name, const json& tags) {
    json live, saved;
    if (!makeup::get(id, live)) return false;
    std::string err;
    live["name"] = name;
    live["tags"] = tags;
    if (makeup::saved(id, saved)) {
        json next = bare_doc(saved);
        next["name"] = name;
        next["tags"] = tags;
        if (!makeup::put(id, next, &err) || makeup::save(id, "", &err).empty()) {
            makeup::revert(id);
            put_live(id, live, nullptr);
            kit::toast(Note::Error, "The look could not be renamed: " + err);
            return false;
        }
    }
    return put_live(id, std::move(live), &err);
}

void Session::set_details(std::string id, const std::string& name, const std::vector<std::string>& tags) {
    const auto* l = info(id);
    json before, after;
    if (!l || l->builtin || name.empty() || !makeup::get(id, before)) return;
    if (l->name == name && l->tags == tags) return;
    const char* label = l->name != name ? "Rename look" : "Edit tags";
    if (!store_details(id, name, tags)) return;
    makeup::get(id, after);
    history_.record(label, id, bare_doc(std::move(before)), bare_doc(std::move(after)));
    reload();
}

std::string Session::import_file(const std::string& path) {
    std::error_code ec;
    std::string err, text;
    if (fs::file_size(path, ec) > (1u << 20) || ec) err = ec ? "This file cannot be read." : "This file is too large to be a look.";
    std::string id;
    if (err.empty()) {
        std::ifstream in(path, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), {});
        id = makeup::import_look(text, &err);
        if (id.empty()) err = fs::path(path).filename().string() + ": " + err;
    }
    if (id.empty()) { kit::toast(Note::Error, err); return ""; }
    std::string why;
    if (makeup::save(id, "", &why).empty()) kit::toast(Note::Error, "The look could not be saved: " + why);
    select(id);
    history_.record("Import look", id, nullptr, doc_);
    kit::toast(Note::Ok, "Added " + current().name);
    return id;
}

bool Session::export_file(const std::string& id, const std::string& path) {
    json d;
    if (!makeup::get(id, d)) return false;
    std::ofstream out(path, std::ios::trunc);
    out << d.dump(2) << "\n";
    out.close();
    if (!out) { kit::toast(Note::Error, "The file could not be written."); return false; }
    kit::toast(Note::Ok, "Exported " + fs::path(path).filename().string());
    return true;
}

// The phone or an agent changed the look being edited.
void Session::changed_outside(const std::string& label, const std::string& gesture) {
    json before = std::move(doc_);
    reload();
    history_.record(label, look_, std::move(before), doc_, gesture);
    outside_at_ = now_;
}

// ── Picture ──────────────────────────────────────────────────────────────────

void Session::refresh_captures() { captures_ = makeup::list_captures(); }

bool Session::open_capture(const std::string& dir, std::string* err) {
    std::string why;
    auto c = makeup::Capture::open(dir, &why);
    if (!c) {
        if (err) *err = why;
        else kit::toast(Note::Error, why);
        return false;
    }
    capture_ = std::move(c);
    source_ = Source::Capture;
    ++epoch_;
    frame_.reset();
    playing_ = lost_ = frozen_ = false;
    shown_ = -1;
    // A guided capture opens on its first settled frame, looking at the lens.
    int first = 0;
    const auto& frames = capture_->frames();
    for (int i = 0; i < (int)frames.size(); ++i) if (frames[(size_t)i].settled) { first = i; break; }
    want_ = -1;
    seek(first);
    prefs().makeup_capture = capture_->path();
    return true;
}

void Session::show_live() {
    if (link_status_.state != LinkState::Connected || source_ == Source::Live) return;
    capture_.reset();
    source_ = Source::Live;
    ++epoch_;
    frame_.reset();
    playing_ = lost_ = frozen_ = false;
}

void Session::close_source() {
    capture_.reset();
    frame_.reset();
    source_ = Source::None;
    ++epoch_;
    playing_ = lost_ = frozen_ = false;
}

void Session::play(bool on) {
    if (source_ == Source::Live) { frozen_ = !on; return; }
    playing_ = on && capture_;
    if (playing_ && want_ + 1 >= (int)capture_->frames().size()) seek(0);
}

void Session::seek(int i) {
    if (!capture_ || capture_->frames().empty()) return;
    want_ = std::clamp(i, 0, (int)capture_->frames().size() - 1);
    clock_ = capture_->frames()[(size_t)want_].t;
    waited_ = 0.0;
}

void Session::step(int n) {
    if (!capture_) return;
    playing_ = false;
    const int count = (int)capture_->frames().size();
    seek(((want_ + n) % count + count) % count);
}

// ── Phone ────────────────────────────────────────────────────────────────────

std::shared_ptr<const makeup::LinkPairing> Session::pairing() const { return link_.pairing(); }

void Session::link_start() {
    prefs().makeup_link = true;
    link_.start();
    link_status_ = link_.status();
}
void Session::link_stop() {
    prefs().makeup_link = false;
    link_.stop();
    link_status_ = link_.status();
    lost_ = source_ == Source::Live;
}
void Session::link_forget() { link_.forget(); }

void Session::record(bool on) {
    std::string err;
    if (on) {
        if (!link_.record_start(&err)) kit::toast(Note::Error, err);
    } else {
        const std::string dir = link_.record_stop();
        refresh_captures();
        if (dir.empty()) kit::toast(Note::Warn, "Nothing was recorded");
        else kit::toast(Note::Ok, "Recording saved", "Open", [dir] { Session::get().open_capture(dir); });
    }
    link_status_ = link_.status();
}

// Keeps the phone's copy of the saved looks current, whoever changed them.
void Session::link_library() {
    uint64_t sum = 1;
    for (const auto& l : looks_)
        if (!l.builtin) sum = sum * 1000003u + (l.dirty ? 1u : (unsigned)makeup::revision(l.id)) + (unsigned)std::hash<std::string>{}(l.id);
    if (sum == library_sum_) return;
    library_sum_ = sum;
    json looks = json::array();
    std::set<std::string> ids;
    for (const auto& l : looks_) {
        json d;
        if (l.builtin || !makeup::saved(l.id, d)) continue;
        const json modified = d.value("modified", json(0));
        looks.push_back({{"id", l.id}, {"look", std::move(d)}, {"modified", modified}});
        ids.insert(l.id);
    }
    for (const auto& id : told_) if (!ids.count(id)) link_.send_delete(id);
    link_.send_library(looks);
    told_ = std::move(ids);
}

// The newer version of each look wins; edits in progress here stay on top.
void Session::merge_library(const json& looks) {
    int added = 0;
    for (const json& l : looks) {
        const std::string id = l.value("id", "");
        const json look = l.value("look", json());
        const auto* have = info(id);
        if ((have && have->builtin) || !look.is_object()) continue;
        json saved, live;
        if (makeup::saved(id, saved) && saved.value("modified", 0.0) >= l.value("modified", 0.0)) continue;
        const bool editing = have && have->dirty && makeup::get(id, live);
        json next = look;
        next["modified"] = l.value("modified", json(0));
        std::string err;
        if (!makeup::put(id, next, &err) || makeup::save(id, "", &err).empty()) {
            fprintf(stderr, "[makeup] look %s from the phone: %s\n", id.c_str(), err.c_str());
            continue;
        }
        dropped_.erase(id);
        told_.insert(id);
        if (editing) put_live(id, std::move(live), nullptr);
        added += !have;
    }
    looks_ = makeup::list();
    if (added) kit::toast(Note::Info, added == 1 ? "1 look arrived from the phone" : std::to_string(added) + " looks arrived from the phone");
}

void Session::link_events() {
    for (const makeup::LinkEvent& e : link_.poll_events()) {
        switch (e.kind) {
            case makeup::LinkEvent::Connected:
                library_sum_ = 0;
                told_.clear();
                sent_ = {};
                lost_ = false;
                show_live();
                kit::toast(Note::Ok, link_status_.device + " is connected");
                break;
            case makeup::LinkEvent::Disconnected:
                lost_ = source_ == Source::Live;
                refresh_captures();
                break;
            case makeup::LinkEvent::Look: {
                const std::string id = e.data.value("id", "");
                std::string err;
                json live;
                const bool known = makeup::get(id, live);
                if (!put_live(id, e.data.value("look", json::object()), &err)) {
                    kit::toast(Note::Warn, "The phone sent a look this version cannot show");
                    break;
                }
                amount = std::clamp((float)e.data.value("amount", 1.0), 0.f, 2.f);
                if (id != look_) {
                    // The same step as if the look had been open here all along.
                    seal();
                    look_ = id;
                    doc_ = known ? bare_doc(std::move(live)) : json();
                    prefs().makeup_look = id;
                }
                changed_outside("Edit on the phone", "phone");
                sent_ = {look_, known_rev_, amount};
                break;
            }
            case makeup::LinkEvent::Library: merge_library(e.data.value("looks", json::array())); break;
            case makeup::LinkEvent::Deleted: {
                const std::string id = e.data.value("id", "");
                const auto* l = info(id);
                json d;
                if (!l || l->builtin || !makeup::get(id, d)) break;
                const std::string name = l->name;
                told_.erase(id);
                drop(id);
                history_.record("Delete look", id, bare_doc(std::move(d)), nullptr);
                kit::toast(Note::Info, name + " was deleted on the phone", "Undo", [] { Session::get().undo(); });
                break;
            }
        }
    }
}

void Session::link_send() {
    if (link_status_.state != LinkState::Connected) return;
    link_library();
    if (doc_.is_null() || (sent_.look == look_ && sent_.revision == known_rev_ && sent_.amount == amount)) return;
    json d;
    if (makeup::get(look_, d)) link_.send_look(look_, d, amount, known_rev_);
    sent_ = {look_, known_rev_, amount};
}

// ── Every frame ──────────────────────────────────────────────────────────────

void Session::tick(double dt) {
    now_ += dt;
    link_status_ = link_.status();
    if (!link_status_.device.empty()) device_ = link_status_.device;
    link_events();

    const uint64_t rev = makeup::revision(look_);
    if (rev == 0) {
        looks_ = makeup::list();
        known_rev_ = 0;
        select(looks_.empty() ? "" : looks_.front().id);
    } else if (rev != known_rev_) {
        changed_outside("Edit by an agent", "outside");
    } else {
        looks_ = makeup::list();
    }
    if (outside_at_ > 0.0 && now_ - outside_at_ > 0.8) { seal(); outside_at_ = 0.0; }

    if (source_ == Source::Live) {
        if (const auto f = link_.latest_frame()) {
            if (!frozen_ && !lost_ && f != frame_) {
                frame_ = f;
                last_frame_at_ = now_;
            }
            link_.ack(*f);         // also while frozen: the phone keeps its pace
        }
    } else if (capture_) {
        if (playing_) {
            // The clock waits for a frame that is still being decoded, so slow
            // machines play slower instead of skipping.
            if (shown_ == want_) {
                clock_ += std::min(dt, 0.1);
                if (clock_ >= capture_->seconds()) {
                    if (prefs().makeup_loop) clock_ = std::fmod(clock_, std::max(capture_->seconds(), 0.01));
                    else { clock_ = capture_->frames().back().t; playing_ = false; }
                }
                want_ = capture_->frame_at(clock_);
                waited_ = 0.0;
            } else if ((waited_ += dt) > 2.0) {
                shown_ = want_;    // a damaged picture: go on without it
            }
        }
        if (shown_ != want_)
            if (auto f = capture_->frame(want_)) { frame_ = std::move(f); shown_ = want_; }
    }
    link_send();
    save_drafts(false);
}

bool Session::busy() const {
    return (capture_ && (playing_ || shown_ != want_)) || drafts_at_ < now_ ||
           (link_status_.state == LinkState::Connected && now_ - last_frame_at_ < 1.0) ||
           (source_ == Source::Live && !frame_) || outside_at_ > 0.0;
}

}  // namespace studio
