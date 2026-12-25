#pragma once
// history.h — one undo history for everything the makeup studio does to looks.
// A step holds whole documents, so undoing never depends on what came between.
#include "json.hpp"
#include <cstddef>
#include <deque>
#include <string>

namespace studio {

using json = nlohmann::json;

struct Step {
    std::string label;             // "Blush color"
    std::string look;              // id
    json before, after;            // null = the look did not exist
};

class History {
public:
    static constexpr size_t kLimit = 200;

    // Notes a change that has just been made. While `gesture` stays the same
    // and nothing calls seal(), changes add to one step: a drag undoes at once.
    void record(std::string label, const std::string& look, json before, json after,
                const std::string& gesture = {});
    void seal() { gesture_.clear(); }

    // The step to take back or repeat; the caller applies `before` or `after`.
    // Null when there is none. Valid until the next call.
    const Step* undo();
    const Step* redo();
    const Step* can_undo() const { return pos_ > 0 ? &steps_[pos_ - 1] : nullptr; }
    const Step* can_redo() const { return pos_ < steps_.size() ? &steps_[pos_] : nullptr; }

    // Saving a built-in moves its edits to a new look: its steps go along and
    // keep the name it was saved under.
    void moved(const std::string& from, const std::string& to, const std::string& name);

    size_t size() const { return steps_.size(); }
    size_t position() const { return pos_; }

private:
    std::deque<Step> steps_;
    size_t pos_ = 0;               // steps before it are applied
    std::string gesture_;
};

}  // namespace studio
