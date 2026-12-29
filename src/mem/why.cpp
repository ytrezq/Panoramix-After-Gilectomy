#include "mem/why.hpp"

#include <cstdio>
#include <string>

#include "core/dump.hpp"
#include "mem/memory.hpp"

namespace pan::mem {

const char* loss_name(Loss l) noexcept {
    switch (l) {
        case Loss::Never: return "never known";
        case Loss::Reads: return "reads what a write may change";
        case Loss::Overlap: return "a write may overlap";
        case Loss::Unknown: return "unknown bytes written";
        case Loss::Clear: return "a write anywhere";
        case Loss::Place: return "state its place reads";
        case Loss::State: return "state its value reads";
        case Loss::Name: return "a variable set again";
        case Loss::JoinValues: return "join: two values";
        case Loss::JoinPath: return "join: one path only";
    }
    return "?";
}

WhyFlags& why_flags() noexcept {
    thread_local WhyFlags flags;
    return flags;
}

void LossLog::add(Value range, Value value, Value by, Loss why) {
    if (log_.size() >= kMaxLosses) log_.erase(log_.begin(), log_.begin() + kMaxLosses / 4);
    log_.push_back(Lost{range, value, by, why, why_flags().loop});
}

void LossLog::join(const LossLog& other) {
    usize k = 0;
    const usize n = std::min(log_.size(), other.log_.size());
    while (k < n && log_[k].range == other.log_[k].range && log_[k].by == other.log_[k].by && log_[k].why == other.log_[k].why) ++k;
    log_.insert(log_.end(), other.log_.begin() + std::ptrdiff_t(k), other.log_.end());
    if (log_.size() > kMaxLosses) log_.erase(log_.begin(), log_.end() - std::ptrdiff_t(kMaxLosses));
}

const Lost* LossLog::last(Value range, const alg::Facts* facts, bool& whole) const {
    const Lost* part = nullptr;
    for (usize k = log_.size(); k-- > 0;) {
        const Lost& x = log_[k];
        if (x.range == range || contains(x.range, range, facts) == Tri::True) {
            whole = true;
            return &x;
        }
        if (!part && overlaps(x.range, range, facts) == Tri::True) part = &x;
    }
    whole = false;
    return part;
}

namespace {

std::string text(Value v) {
    if (v.nil()) return "-";
    std::string s = dump(v);
    for (char& c : s)
        if (c == '\n' || c == '\t') c = ' ';
    constexpr usize kMax = 240;
    if (s.size() > kMax) s.resize(kMax);
    return s;
}

}  // namespace

void why_trace(bool second) { std::fprintf(stderr, second ? "MEMWHY\tsecond\n" : "MEMWHY\ttrace\n"); }
void why_taken() { std::fprintf(stderr, "MEMWHY\ttaken\n"); }

void why_read(const char* kind, const Lost* lost, bool whole, Value range) {
    std::fprintf(stderr, "MEMWHY\tread\t%s\t%s%s%s\t%s\t%s\t%s\n", kind, lost && lost->loop ? "loop " : "",
                 loss_name(lost ? lost->why : Loss::Never), lost && !whole ? " in part" : "", text(range).c_str(),
                 text(lost ? lost->by : Value()).c_str(), text(lost ? lost->value : Value()).c_str());
}

void why_head(Value what, Value value, Value line, Value now) {
    std::fprintf(stderr, "MEMWHY\thead\t%s\t%s\t%s\t%s\n", text(what).c_str(), text(value).c_str(), text(line).c_str(), text(now).c_str());
}

void why_loop(const char* cause, Value range, Value source, Value loop) {
    std::fprintf(stderr, "MEMWHY\tloop\t%s\t%s\t%s\t%s\n", cause, text(range).c_str(), text(source).c_str(), text(loop).c_str());
}

void why_write(const char* cause, Value range, Value line, Value live) {
    std::fprintf(stderr, "MEMWHY\twrite\t%s\t%s\t%s\t%s\n", cause, text(range).c_str(), text(line).c_str(), text(live).c_str());
}

}  // namespace pan::mem
