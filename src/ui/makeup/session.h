#pragma once
// session.h — what the makeup studio is working on: the look being edited and
// its history, the picture it is worn on, playback, and the phone. Panels,
// shortcuts and IPC all act through it; nothing here draws.
#include "document.h"
#include "history.h"
#include "../../makeup/capture.h"
#include "../../makeup/link.h"
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace studio {

enum class Source { None, Capture, Live };
enum class Compare { Off, Bare, Saved, Look };

class Session {
public:
    static Session& get();

    void open();                   // first use: drafts, last look, last source, link
    void tick(double dt);          // once per UI frame, before drawing
    bool busy() const;             // something moves: keep drawing frames
    void shutdown();

    // ── Looks ──
    // Every change to a look goes through here, so all of it can be undone.
    // Ids are taken by value: callers pass look(), which these change.
    const std::vector<makeup::LookInfo>& looks() const { return looks_; }
    const makeup::LookInfo* info(const std::string& id) const;
    const makeup::LookInfo& current() const;
    const std::string& look() const { return look_; }
    const json& doc() const { return doc_; }       // the current look, edits included
    uint64_t revision() const { return known_rev_; }
    void select(std::string id);

    // `gesture` names a continuous edit (a drag); seal() ends it.
    bool edit(const std::string& label, const json& patch, const std::string& gesture = {});
    void seal() { history_.seal(); }
    void undo();
    void redo();
    const History& history() const { return history_; }

    bool save();                                   // a built-in asks for a name first: save_as
    bool save_as(const std::string& name);
    void revert();
    std::string create();                          // a bare face to start from
    std::string duplicate(std::string id);
    void remove(std::string id);
    void set_details(std::string id, const std::string& name, const std::vector<std::string>& tags);
    std::string import_file(const std::string& path);
    bool export_file(const std::string& id, const std::string& path);

    // ── Picture ──
    Source source() const { return source_; }
    const makeup::FramePtr& frame() const { return frame_; }   // null before the first one
    uint64_t source_epoch() const { return epoch_; }           // another capture or phone
    makeup::Capture* capture() const { return capture_.get(); }
    bool open_capture(const std::string& dir, std::string* err = nullptr);
    void show_live();
    void close_source();
    const std::vector<makeup::CaptureInfo>& captures() const { return captures_; }
    void refresh_captures();

    bool playing() const { return playing_; }
    void play(bool on);
    void seek(int frame);
    void step(int frames);
    int  position() const { return want_; }        // frame of the capture
    bool frozen() const { return frozen_; }        // live picture held still
    void freeze(bool on) { frozen_ = on; }
    bool moving() const { return source_ == Source::Capture ? playing_ : source_ == Source::Live && !frozen_ && !lost_; }

    // ── Phone ──
    const makeup::LinkStatus& link() const { return link_status_; }
    std::shared_ptr<const makeup::LinkPairing> pairing() const;
    bool link_on() const { return link_status_.state != makeup::LinkState::Off; }
    const std::string& device() const { return device_; }      // the last phone seen
    bool link_lost() const { return lost_; }       // the phone on the stage went away
    void link_start();
    void link_stop();
    void link_forget();
    void record(bool on);

    // ── On screen only ──
    float amount = 1.f;            // strength of the whole look, 0..2
    std::string solo;              // section shown alone, "" = all
    bool  bare = false;            // showing the bare face for now
    Compare compare = Compare::Off;
    std::string compare_look;      // for Compare::Look
    float split = 0.5f;            // where the two sides meet, 0..1 of the picture's visible part
    SectionCopy clipboard;

private:
    bool put_live(const std::string& id, json doc, std::string* err);
    void apply(const std::string& id, const json& doc);
    void changed_outside(const std::string& label, const std::string& gesture);
    void reload();
    void drop(std::string id);
    bool store(std::string id, const std::string& name);
    bool store_details(const std::string& id, const std::string& name, const json& tags);
    void link_events();
    void link_send();
    void merge_library(const json& looks);
    void save_drafts(bool now);
    void load_drafts();
    void link_library();

    bool opened_ = false;
    std::vector<makeup::LookInfo> looks_;
    std::string look_;
    json doc_;                     // without "modified", which only saving changes
    uint64_t known_rev_ = 0;
    History history_;
    double outside_at_ = 0.0;      // last change that did not come from this window
    std::map<std::string, json> dropped_;   // saved versions of deleted looks, for undo

    Source source_ = Source::None;
    uint64_t epoch_ = 0;
    std::unique_ptr<makeup::Capture> capture_;
    std::vector<makeup::CaptureInfo> captures_;
    makeup::FramePtr frame_;
    int    want_ = 0, shown_ = -1;
    double clock_ = 0.0, waited_ = 0.0;
    bool   playing_ = false, frozen_ = false, lost_ = false;

    makeup::Link link_;
    makeup::LinkStatus link_status_;
    std::string device_;
    double last_frame_at_ = -1e9;
    uint64_t library_sum_ = 0;     // of the saved looks last sent
    std::set<std::string> told_;   // looks the phone has
    struct { std::string look; uint64_t revision = 0; float amount = -1.f; } sent_;

    double now_ = 0.0, drafts_at_ = 0.0;
    uint64_t drafts_sum_ = 0;
};

}  // namespace studio
