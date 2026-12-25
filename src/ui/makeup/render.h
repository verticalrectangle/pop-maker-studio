#pragma once
// render.h — the studio's pictures: the stage at the source's own resolution,
// and a small picture of every look on the wearer's current face. OpenGL, on
// the UI thread; nothing is drawn again unless something it shows changed.
#include "session.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace studio {

struct Texture { unsigned id = 0; int w = 0, h = 0; };

class StagePicture {
public:
    void update(Session& s);                       // once per frame, after Session::tick
    void release();

    const Texture& camera() const { return camera_; }   // the bare face
    const Texture& worn() const { return worn_; }       // with the look
    const Texture& other() const { return other_; }     // the look or version compared with
    bool ready() const { return frame_ != nullptr; }
    const char* status() const { return status_; }      // "applied", "no_face", …

    // Mean colour of a few pixels, sRGB 0..1. `worn` = as shown, else bare.
    bool pixel(bool worn, int x, int y, float rgb[3]) const;
    // The wearer's bare skin on this frame, from both cheeks.
    bool skin(float rgb[3]) const;
    // The look as RGBA; twice as wide with the bare face on the left.
    bool still(Session& s, bool before_after, std::vector<uint8_t>& rgba, int& w, int& h);

private:
    struct Key {
        const void* frame = nullptr;
        std::string look, solo;
        uint64_t revision = 0;
        float amount = -1.f;
        bool still = false;
        bool operator==(const Key&) const = default;
    };
    void draw(Session& s, const std::string& look, uint64_t revision, int slot, Texture& into, Key& key);

    makeup::FramePtr frame_;
    Texture camera_, worn_, other_;
    Key worn_key_, other_key_;
    std::string held_look_;                        // whose saved version ":compare" holds
    uint64_t held_revision_ = 0;
    const char* status_ = "";
};

// Look cards. A card is drawn when it is on screen and out of date, a few
// milliseconds' worth per frame, so a full library fills in without a hitch.
class Cards {
public:
    static constexpr int kW = 320, kH = 400;
    void begin(Session& s, bool editing);          // `editing`: a drag is in progress
    // 0 until it is drawn or when there is no face yet.
    unsigned get(const std::string& look);
    void draw_pending();
    bool pending() const { return pending_; }
    bool has_face() const { return face_ != nullptr; }
    void release();

private:
    struct Entry { unsigned tex = 0; uint64_t revision = 0, face = 0; bool wanted = false; };
    void take_face(Session& s);
    std::map<std::string, Entry> cards_;
    makeup::FramePtr face_, resting_;
    uint64_t face_no_ = 0, epoch_ = 0;
    double rested_ = 0.0;
    Texture small_, drawn_;
    uint64_t small_face_ = 0;
    std::string current_;
    bool editing_ = false, pending_ = false;
};

// Pictures of recorded captures for the source list, one decoded per frame.
class CapturePictures {
public:
    Texture get(const std::string& path);
    void draw_pending();
    bool pending() const { return !wanted_.empty(); }
    void release();
private:
    std::map<std::string, Texture> made_;
    std::vector<std::string> wanted_;
};

}  // namespace studio
