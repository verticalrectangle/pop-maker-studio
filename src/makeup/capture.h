#pragma once
// capture.h — recorded face captures (docs/ARKIT_REPLAY_QA.md): a directory of
// camera JPEGs plus frames.jsonl, one ARFrame per line.
//
// Opening a capture only finds the lines; meshes are parsed and images decoded
// by a background thread a few frames ahead of the playhead, so playback never
// blocks the UI thread. Every face handed out has its eye rims on the measured
// eyelids (arkit_eyes.h), exactly as the phone corrects it on submit.
#include "arkit_face.h"
#include "json.hpp"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace makeup {

using json = nlohmann::json;

// One decoded camera frame and the face tracked on it.
struct StudioFrame {
    int64_t index = -1;                // capture frame, or the phone's frame number
    double  t = 0.0;                   // the frame's own clock, seconds
    int     w = 0, h = 0;
    std::unique_ptr<uint8_t[]> rgba;   // w * h * 4, top row first
    ARKitFace3D face;                  // !valid when no face was tracked
};
using FramePtr = std::shared_ptr<const StudioFrame>;

// ── Building blocks, shared with the live link ───────────────────────────────

constexpr int kFaceFloats = ARKIT_NPTS * 3;
constexpr int kMaxFrameSide = 4096;

// Fill `out` from a frames.jsonl record and its mesh (kFaceFloats floats; null
// when no face was tracked, which only needs t, w and h). Rejects wrong sizes,
// non-finite values and geometry no camera produces. False names the field.
bool face_from_record(const json& rec, const float* verts, ARKitFace3D& out, std::string* err);

// Pixel size of a JPEG; false when it is not one or is larger than allowed.
bool jpeg_size(const uint8_t* jpeg, size_t len, int& w, int& h);

// Decode a w × h JPEG into f.rgba (the size must match) and move the face's
// eye rims onto the eyelids. Any thread; calls are serialized internally.
bool decode_frame(const uint8_t* jpeg, size_t len, StudioFrame& f, std::string* err);

// ── Finding captures ─────────────────────────────────────────────────────────

struct CaptureInfo {
    std::string path;
    int     frames = 0;                // images on disk
    double  seconds = 0.0;
    int64_t recorded = 0;              // Unix time, 0 when unknown
};

// Where captures live: $PMS_CAPTURE_DIR when set, then <app data>/captures.
// New recordings go into the first one.
std::vector<std::string> capture_roots();
std::vector<CaptureInfo> list_captures();   // newest first; reads no meshes

// A small RGBA picture of the capture, at least min_width wide.
bool capture_thumbnail(const std::string& dir, int min_width,
                       std::vector<uint8_t>& rgba, int& w, int& h);

// ── Playing one back ─────────────────────────────────────────────────────────

class Capture {
public:
    struct Frame {
        double      t = 0.0;           // seconds from the first frame
        std::string cond;              // guided capture step, "" otherwise
        bool        settled = false;   // false during the step's lead-in
        int         number = 0;        // NNNN of its fNNNN.jpg
    };
    struct Condition { std::string name; int first = 0, last = 0; };

    static std::unique_ptr<Capture> open(const std::string& dir, std::string* err);
    ~Capture();
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    const std::string& path() const;
    // Frames whose image was recorded; the phone skips some under load.
    const std::vector<Frame>& frames() const;
    const std::vector<Condition>& conditions() const;
    double seconds() const;            // one whole loop, last frame's own time included
    int    frame_at(double seconds) const;

    // Moves the playhead to frame i and returns it, or null while it is still
    // being decoded — keep showing the previous one. Never blocks. The frames
    // after i are prepared next, wrapping around to the start.
    FramePtr frame(int i);
    // The same, waiting for the decode. Null when the frame cannot be read.
    FramePtr frame_wait(int i);

    // The recorded data, undecoded: the frames.jsonl record without `verts`
    // and `img`, the raw mesh (kFaceFloats) and the JPEG. Any thread.
    bool read_raw(int i, json& rec, std::vector<float>& verts,
                  std::vector<uint8_t>& jpeg, std::string* err) const;

private:
    struct Impl;
    explicit Capture(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ── Recording one ────────────────────────────────────────────────────────────

class CaptureWriter {
public:
    // Creates arkit_capture_<unix time>/ under `root`.
    static std::unique_ptr<CaptureWriter> create(const std::string& root, std::string* err);
    // Removes the directory again when nothing was recorded.
    ~CaptureWriter();
    CaptureWriter(const CaptureWriter&) = delete;
    CaptureWriter& operator=(const CaptureWriter&) = delete;

    // `rec` as in read_raw. Only documented keys are written. The image lands
    // before its line, so a capture can be opened while it is being recorded.
    bool append(const json& rec, const float* verts, const uint8_t* jpeg, size_t len,
                std::string* err);
    const std::string& path() const { return dir_; }
    int frames() const { return frames_; }

private:
    CaptureWriter() = default;
    std::string dir_;
    FILE* lines_ = nullptr;
    int   frames_ = 0;
};

}  // namespace makeup
