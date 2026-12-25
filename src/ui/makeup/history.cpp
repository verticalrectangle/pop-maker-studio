#include "history.h"

namespace studio {

void History::record(std::string label, const std::string& look, json before, json after, const std::string& gesture) {
    if (before == after) return;
    if (!gesture.empty() && gesture == gesture_ && pos_ == steps_.size() && pos_ > 0 && steps_.back().look == look) {
        Step& s = steps_.back();
        s.after = std::move(after);
        // Dragged back to where it started: nothing happened.
        if (s.after == s.before) { steps_.pop_back(); --pos_; seal(); }
        return;
    }
    steps_.erase(steps_.begin() + (std::ptrdiff_t)pos_, steps_.end());
    steps_.push_back({std::move(label), look, std::move(before), std::move(after)});
    if (steps_.size() > kLimit) steps_.pop_front();
    pos_ = steps_.size();
    gesture_ = gesture;
}

const Step* History::undo() {
    seal();
    return pos_ > 0 ? &steps_[--pos_] : nullptr;
}

const Step* History::redo() {
    seal();
    return pos_ < steps_.size() ? &steps_[pos_++] : nullptr;
}

void History::moved(const std::string& from, const std::string& to, const std::string& name) {
    seal();
    for (Step& s : steps_) {
        if (s.look != from) continue;
        s.look = to;
        for (json* doc : {&s.before, &s.after}) if (doc->is_object()) (*doc)["name"] = name;
    }
}

}  // namespace studio
