// library.cpp — built-in and user looks, live edits, revisions.
#include "look.h"
#include "globals.h"   // g_managed_dir
#include "makeup_looks.h"   // generated from models/face/arkit
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>

namespace makeup {
namespace fs = std::filesystem;
namespace {

struct Entry {
    bool     builtin = false;
    json     saved;                // normalized; null for a look never saved
    json     live;                 // normalized, edits included
    uint64_t revision = 0;
    std::shared_ptr<const LookSnapshot> snap;   // of `revision`, made on demand
    bool dirty() const { return live != saved; }
};

struct Library {
    std::mutex mtx;
    bool loaded = false;
    uint64_t counter = 0;
    std::map<std::string, Entry> looks;
    std::map<std::string, Entry> held;     // hold(): ids start with ':'
};
Library& lib() {
    static Library l;
    return l;
}

std::string user_dir() {
    const char* home = getenv("HOME");
    const std::string data = !g_managed_dir.empty() ? g_managed_dir
                             : std::string(home ? home : "/tmp") + "/.local/share/pop-maker-studio";
    return data + "/looks";
}

// Ids become file names and arrive from other devices.
bool valid_id(const std::string& id) {
    return !id.empty() && id.size() <= 64 && std::all_of(id.begin(), id.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '-' || c == '_';
           });
}

bool fail(std::string* err, const std::string& m) {
    if (err) *err = m;
    return false;
}

void add_look(Library& l, const std::string& id, const json& raw, bool builtin) {
    Entry e;
    std::string why = "not valid JSON";
    if (raw.is_discarded() || !normalize(raw, e.saved, &why)) {
        fprintf(stderr, "[makeup] skipping look %s: %s\n", id.c_str(), why.c_str());
        return;
    }
    e.builtin = builtin;
    e.live = e.saved;
    e.revision = ++l.counter;
    l.looks[id] = std::move(e);
}

void load_user_looks(Library& l) {
    std::error_code ec;
    for (fs::directory_iterator it(user_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".json") continue;
        const std::string id = it->path().stem().string();
        if (!valid_id(id) || l.looks.count(id)) continue;
        std::ifstream in(it->path());
        add_look(l, id, json::parse(in, nullptr, false), false);
    }
}

// Every entry point locks through here; the first one reads the looks.
std::unique_lock<std::mutex> open_library() {
    Library& l = lib();
    std::unique_lock<std::mutex> lk(l.mtx);
    if (!l.loaded) {
        l.loaded = true;
        for (const BuiltinLook& b : kBuiltinLooks) add_look(l, b.id, json::parse(b.json, nullptr, false), true);
        load_user_looks(l);
    }
    return lk;
}

Entry* find(const std::string& id) {
    auto it = lib().looks.find(id);
    return it == lib().looks.end() ? nullptr : &it->second;
}
Entry* find_any(const std::string& id) {
    if (id.empty() || id[0] != ':') return find(id);
    auto it = lib().held.find(id);
    return it == lib().held.end() ? nullptr : &it->second;
}

void touch(Entry& e) {
    e.revision = ++lib().counter;
    e.snap.reset();
}

int64_t now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

// Written beside the target and renamed over it: a crash never leaves half a look.
bool write_look(const std::string& id, const json& doc, std::string* err) {
    std::error_code ec;
    fs::create_directories(user_dir(), ec);
    const std::string path = user_dir() + "/" + id + ".json", tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << doc.dump(2) << "\n";
        out.close();
        if (!out) return fail(err, "cannot write " + tmp);
    }
    fs::rename(tmp, path, ec);
    return ec ? fail(err, "cannot write " + path + ": " + ec.message()) : true;
}

// Readable, and unique across devices: looks travel between them by id.
std::string make_id(const std::string& name) {
    std::string slug;
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) slug += c;
        else if (!slug.empty() && slug.back() != '-') slug += '-';
        if (slug.size() >= 32) break;
    }
    if (slug.empty()) slug = "look";
    if (slug.back() != '-') slug += '-';
    static std::mt19937_64 rng{std::random_device{}()};
    std::string id;
    do {
        id = slug;
        for (int i = 0; i < 6; ++i) id += "0123456789abcdefghijklmnopqrstuvwxyz"[rng() % 36];
    } while (find(id));
    return id;
}

bool set_live(Entry& e, const json& doc, std::string* err) {
    if (!validate(doc, err)) return false;
    json next;
    if (!normalize(doc, next, err)) return false;
    if (next == e.live) return true;
    e.live = std::move(next);
    touch(e);
    return true;
}

}  // namespace

std::vector<LookInfo> list() {
    const auto lk = open_library();
    std::vector<LookInfo> out;
    for (const auto& [id, e] : lib().looks) {
        LookInfo i;
        i.id = id;
        i.name = e.live.at("name").get<std::string>();
        i.builtin = e.builtin;
        i.dirty = e.dirty();
        i.tags = e.live.at("tags").get<std::vector<std::string>>();
        i.swatches = swatches(e.live);
        out.push_back(std::move(i));
    }
    std::sort(out.begin(), out.end(), [](const LookInfo& a, const LookInfo& b) {
        return a.builtin != b.builtin ? a.builtin : a.name != b.name ? a.name < b.name : a.id < b.id;
    });
    return out;
}

bool get(const std::string& id, json& out) {
    const auto lk = open_library();
    const Entry* e = find(id);
    if (e) out = e->live;
    return e != nullptr;
}

bool patch(const std::string& id, const json& merge_patch, std::string* err) {
    const auto lk = open_library();
    Entry* e = find(id);
    if (!e) return fail(err, "no look with id " + id);
    if (!merge_patch.is_object()) return fail(err, "a patch must be an object");
    json next = e->live;
    next.erase("modified");        // stamped again on save
    next.merge_patch(merge_patch);
    return set_live(*e, next, err);
}

bool put(const std::string& id, const json& doc, std::string* err) {
    const auto lk = open_library();
    if (!valid_id(id)) return fail(err, "a look id is 1 to 64 letters, digits, - or _");
    if (Entry* e = find(id)) return set_live(*e, doc, err);
    Entry e;                       // a user look, unsaved until save()
    if (!set_live(e, doc, err)) return false;
    lib().looks[id] = std::move(e);
    return true;
}

bool revert(const std::string& id) {
    const auto lk = open_library();
    Entry* e = find(id);
    if (!e) return false;
    if (e->saved.is_null()) { lib().looks.erase(id); return true; }
    if (e->dirty()) {
        e->live = e->saved;
        touch(*e);
    }
    return true;
}

std::string save(const std::string& id, const std::string& as_name, std::string* err) {
    const auto lk = open_library();
    Entry* e = find(id);
    if (!e) { fail(err, "no look with id " + id); return ""; }
    json doc = e->live;
    if (!as_name.empty()) doc["name"] = as_name;
    else if (e->builtin) doc["name"] = "My " + doc.at("name").get<std::string>();
    if (!validate(doc, err)) return "";
    if (!doc.contains("modified")) doc["modified"] = now_s();
    const bool copy = e->builtin || !as_name.empty();
    const std::string to = copy ? make_id(doc.at("name").get<std::string>()) : id;
    if (!write_look(to, doc, err)) return "";
    if (copy) {                    // the edits move to the new look
        if (e->saved.is_null()) lib().looks.erase(id);
        else if (e->dirty()) { e->live = e->saved; touch(*e); }
        e = &lib().looks[to];
    }
    e->saved = e->live = std::move(doc);
    touch(*e);
    return to;
}

bool rename(const std::string& id, const std::string& name) {
    const auto lk = open_library();
    Entry* e = find(id);
    if (!e || e->builtin || !validate(json{{"name", name}}, nullptr)) return false;
    if (!e->saved.is_null()) {
        json saved = e->saved;
        saved["name"] = name;
        saved["modified"] = now_s();
        if (!write_look(id, saved, nullptr)) return false;
        e->saved = std::move(saved);
        // Unsaved edits stay unsaved; a clean look stays clean.
        if (e->live.contains("modified")) e->live["modified"] = e->saved["modified"];
    }
    e->live["name"] = name;
    touch(*e);
    return true;
}

bool remove(const std::string& id) {
    const auto lk = open_library();
    Entry* e = find(id);
    if (!e || e->builtin) return false;
    std::error_code ec;
    if (!e->saved.is_null()) fs::remove(user_dir() + "/" + id + ".json", ec);
    if (ec) return false;
    lib().looks.erase(id);
    return true;
}

uint64_t revision(const std::string& id) {
    const auto lk = open_library();
    const Entry* e = find(id);
    return e ? e->revision : 0;
}

bool saved(const std::string& id, json& out) {
    const auto lk = open_library();
    const Entry* e = find(id);
    if (!e || e->saved.is_null()) return false;
    out = e->saved;
    return true;
}

bool hold(const std::string& id, const json& doc, std::string* err) {
    const auto lk = open_library();
    if (id.size() < 2 || id[0] != ':') return fail(err, "a held look's id starts with ':'");
    Entry next;
    if (auto it = lib().held.find(id); it != lib().held.end()) next = it->second;
    if (!set_live(next, doc, err)) return false;
    lib().held[id] = std::move(next);
    return true;
}

std::string import_look(const std::string& text, std::string* err) {
    const auto lk = open_library();
    constexpr size_t kMaxBytes = 256 << 10;
    if (text.size() > kMaxBytes) { fail(err, "this file is too large to be a look"); return ""; }
    const json raw = json::parse(text, nullptr, false);
    const bool v1 = raw.is_object() && raw.contains("masks");
    const bool sections = raw.is_object() && std::any_of(schema().begin(), schema().end(), [&](const SectionDesc& s) {
        auto it = raw.find(s.id);
        return it != raw.end() && it->is_object();
    });
    if (!sections && !v1) { fail(err, "this file is not a makeup look"); return ""; }
    const json version = raw.value("version", json(1));
    if (!version.is_number_integer() || version.get<int64_t>() > 2) {
        fail(err, "this look was made with a newer version of the app");
        return "";
    }
    Entry e;
    if (!normalize(raw, e.live, err)) return "";
    e.live.erase("modified");      // it becomes this library's own look
    touch(e);
    const std::string id = make_id(e.live.at("name").get<std::string>());
    lib().looks[id] = std::move(e);
    return id;
}

std::shared_ptr<const LookSnapshot> snapshot(const std::string& id) {
    const auto lk = open_library();
    Entry* e = find_any(id);
    if (!e) return nullptr;
    if (!e->snap) {
        auto s = std::make_shared<LookSnapshot>();
        s->revision = e->revision;
        s->look = resolve(e->live);
        e->snap = std::move(s);
    }
    return e->snap;
}

}  // namespace makeup
