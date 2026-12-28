#pragma once
// Built-in demo scenarios (shared by the Win32 wizard and the
// cross-platform web app): runs the real orchestrator against an
// in-memory desktop and returns the human-readable log. No network,
// no microphone, no OS access — the same scenarios as apps/demo.cpp,
// condensed to the three most illustrative ones.
#include "galileo/brain.hpp"
#include "galileo/memory_os.hpp"
#include "galileo/orchestrator.hpp"
#include "galileo/types.hpp"
#include <cstdint>
#include <cstdio>
#include <string>

namespace galileo {

// Built-in demo (same scenarios as apps/demo.cpp, condensed): runs the
// real orchestrator against an in-memory desktop and returns its log.
inline std::string runEmbeddedDemo() {
    std::string out;
    auto line = [&out](const std::string& s) { out += s; out += "\r\n"; };
    auto makeNode = [](uint32_t id, const char* role, const char* name) {
        UiNode n;
        n.id = id; n.role = role; n.name = name;
        n.x = (int)id * 10; n.y = (int)id * 5; n.w = 80; n.h = 30;
        return n;
    };
    auto makeSnap = [&]() {
        UiSnapshot s;
        s.app = "Demo Browser";
        s.windowTitle = "Example - Sign in";
        s.generation = 7;
        s.nodes = {makeNode(1, "textbox", "Email"),
                   makeNode(2, "textbox", "Password"),
                   makeNode(3, "button", "Submit"),
                   makeNode(5, "button", "Pay now")};
        s.nodes[3].destructive = true;
        return s;
    };
    auto show = [&line](const char* title, const RunReport& r,
                        const MemoryOsAgent& os, int brainCalls) {
        char buf[64];
        line("");
        line(std::string("== ") + title + " ==");
        line("transcript : " + r.transcript);
        line(std::string("completed  : ") + (r.completed ? "yes" : "no") +
             " (planner=" + (r.plannerUsed ? "yes" : "no") +
             ", declined=" + (r.declined ? "yes" : "no") + ")");
        line("brain calls: " + std::to_string(brainCalls) +
             " | steps: " + std::to_string(r.steps));
        std::string calls = "os calls   : ";
        for (auto& c : os.calls()) calls += "[" + c + "] ";
        line(calls);
        std::string stages = "stages     : ";
        for (auto& t : r.timings) {
            std::snprintf(buf, sizeof(buf), "%.3fms ", t.ms);
            stages += t.stage + "=" + buf;
        }
        line(stages);
    };
    line("GalileoX1 built-in demo — runs entirely on this PC.");
    {
        Orchestrator orch;
        MemoryOsAgent os(makeSnap());
        MockBrain brain({});
        auto rep = orch.run("click submit", brain, os);
        show("1. Simple command — local rule, no brain", rep, os,
             brain.callCount());
    }
    {
        Config cfg;
        cfg.useRuleEngine = false;
        Orchestrator orch(cfg);
        MemoryOsAgent os(makeSnap());
        MockBrain brain({Action::click(3),
                         Action::done("Clicked Submit (demo)")});
        auto rep = orch.run("click submit", brain, os);
        show("2. Simple command — brain path (rules off)", rep, os,
             brain.callCount());
    }
    {
        Orchestrator orch;
        MemoryOsAgent os(makeSnap());
        MockBrain brain({Action::click(5), Action::done("paid")});
        auto rep = orch.run("hit the payment button right away", brain, os,
                            [](const Action&) { return false; });
        show("3. Destructive 'Pay now' — confirmation denied, "
             "nothing clicked",
             rep, os, brain.callCount());
    }
    line("");
    line("Rule path = 0 AI calls. That speed is the point of GalileoX1.");
    return out;
}

}  // namespace galileo
