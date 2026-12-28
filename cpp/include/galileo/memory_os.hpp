#pragma once
// In-memory IOsAgent: the Linux/demo/test agent (and the stand-in used on
// unsupported platforms). Real snapshot replacement via setSnapshot()
// simulates the background cache thread refreshing the foreground tree;
// setHook() lets tests mutate the world in response to actions (the
// "app navigated after click" case).
#include "galileo/os_agent.hpp"
#include <functional>
#include <mutex>

namespace galileo {

class MemoryOsAgent : public IOsAgent {
public:
    explicit MemoryOsAgent(UiSnapshot snap) : snap_(std::move(snap)) {
        gen_ = snap_.generation;
    }
    MemoryOsAgent() = default;

    UiSnapshot snapshot() const override {
        std::lock_guard<std::mutex> lk(m_);
        return snap_;
    }
    uint64_t generation() const override {
        std::lock_guard<std::mutex> lk(m_);
        return gen_;
    }
    std::string foregroundApp() const override {
        std::lock_guard<std::mutex> lk(m_);
        return snap_.app;
    }

    void setSnapshot(UiSnapshot s) {
        std::lock_guard<std::mutex> lk(m_);
        snap_ = std::move(s);
        snap_.generation = ++gen_;
    }
    // Called (outside the lock) after every successful mutating action with
    // the recorded call string, e.g. "click#3". May call setSnapshot().
    void setHook(std::function<void(MemoryOsAgent&, const std::string&)> h) {
        std::lock_guard<std::mutex> lk(m_);
        hook_ = std::move(h);
    }
    std::vector<std::string> calls() const {
        std::lock_guard<std::mutex> lk(m_);
        return calls_;
    }
    void clearCalls() {
        std::lock_guard<std::mutex> lk(m_);
        calls_.clear();
    }

    ExecResult click(uint32_t id) override { return actById("click", id); }
    ExecResult typeInto(uint32_t id, const std::string& text) override {
        std::string rec;
        {
            std::lock_guard<std::mutex> lk(m_);
            UiNode* n = findLocked(id);
            if (!n) return ExecResult::fail("stale id: no node #" + std::to_string(id));
            n->value = text;
            snap_.generation = ++gen_;
            rec = "type#" + std::to_string(id) + ":" + text;
            calls_.push_back(rec);
        }
        fireHook(rec);
        return ExecResult::success();
    }
    ExecResult scroll(ScrollDir dir, int amount) override {
        return actFree("scroll:" + std::string(dir == ScrollDir::Up ? "up" : "down") +
                       ":" + std::to_string(amount));
    }
    ExecResult shortcut(const std::vector<std::string>& keys) override {
        std::string rec = "shortcut:";
        for (size_t i = 0; i < keys.size(); i++) { if (i) rec += "+"; rec += keys[i]; }
        return actFree(rec);
    }
    ExecResult openUrl(const std::string& url) override { return actFree("open_url:" + url); }
    ExecResult shell(const std::string& cmd) override { return actFree("shell:" + cmd); }

private:
    UiNode* findLocked(uint32_t id) {
        for (auto& n : snap_.nodes) if (n.id == id) return &n;
        return nullptr;
    }
    ExecResult actById(const std::string& verb, uint32_t id) {
        std::string rec;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!findLocked(id))
                return ExecResult::fail("stale id: no node #" + std::to_string(id));
            snap_.generation = ++gen_;
            rec = verb + "#" + std::to_string(id);
            calls_.push_back(rec);
        }
        fireHook(rec);
        return ExecResult::success();
    }
    ExecResult actFree(const std::string& rec) {
        {
            std::lock_guard<std::mutex> lk(m_);
            snap_.generation = ++gen_;
            calls_.push_back(rec);
        }
        fireHook(rec);
        return ExecResult::success();
    }
    void fireHook(const std::string& rec) {
        std::function<void(MemoryOsAgent&, const std::string&)> h;
        {
            std::lock_guard<std::mutex> lk(m_);
            h = hook_;
        }
        if (h) h(*this, rec);
    }

    mutable std::mutex m_;
    UiSnapshot snap_;
    uint64_t gen_ = 0;
    std::vector<std::string> calls_;
    std::function<void(MemoryOsAgent&, const std::string&)> hook_;
};

}  // namespace galileo
