// GalileoX1 C++ demo — runs the full pipeline locally with stub STT,
// scripted brain and in-memory OS agent, printing per-stage timings.
// Production adds: STT final chunk (~30-90 ms streamed) on every path,
// Groq round-trip (~150-220 ms) on brain paths only, real UIA/AX walk
// (hidden by the background cache) and OS input injection (~5-20 ms).
#include "galileo/brain.hpp"
#include "galileo/memory_os.hpp"
#include "galileo/orchestrator.hpp"
#include "galileo/transcriber.hpp"
#include <cstdio>

using namespace galileo;

static UiNode node(uint32_t id, const char* role, const char* name) {
    UiNode n;
    n.id = id; n.role = role; n.name = name;
    n.x = (int)id * 10; n.y = (int)id * 5; n.w = 80; n.h = 30;
    return n;
}
static UiSnapshot demoSnap() {
    UiSnapshot s;
    s.app = "Demo Browser";
    s.windowTitle = "Example - Sign in";
    s.generation = 7;
    s.nodes = {node(1, "textbox", "Email"), node(2, "textbox", "Password"),
               node(3, "button", "Submit"), node(5, "button", "Pay now")};
    s.nodes[3].destructive = true;
    return s;
}
static void show(const char* title, const RunReport& r, const MemoryOsAgent& os,
                 int brainCalls) {
    std::printf("\n== %s ==\n", title);
    std::printf("transcript : %s\ncompleted  : %s (planner=%s, declined=%s)\n",
                r.transcript.c_str(), r.completed ? "yes" : "no",
                r.plannerUsed ? "yes" : "no", r.declined ? "yes" : "no");
    std::printf("brain calls: %d | steps: %d\n", brainCalls, r.steps);
    std::printf("os calls   : ");
    for (auto& c : os.calls()) std::printf("[%s] ", c.c_str());
    std::printf("\nstages     : ");
    for (auto& t : r.timings) std::printf("%s=%.3fms ", t.stage.c_str(), t.ms);
    std::printf("\nnotes      : ");
    for (auto& n : r.notes) std::printf("{%s} ", n.c_str());
    std::printf("\n");
}

// Brain that renumbers nodes between screen-build and execution.
struct RenumberBrain : IBrain {
    MemoryOsAgent* os;
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        if (++calls == 1) return Action::delegate("multi-step payment");
        if (calls == 2) {
            UiSnapshot s = os->snapshot();
            for (auto& n : s.nodes) if (n.id == 5) n.id = 9;  // tree rebuilt
            os->setSnapshot(s);
            return Action::click(5);  // stale id from the old tree
        }
        return Action::done("paid (demo)");
    }
    int callCount() const override { return calls; }
};

// Primary model that 429s once (exhausted quota), then would work again.
struct RateLimitedOnceBrain : IBrain {
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        if (++calls == 1)
            throw std::runtime_error("groq HTTP 429 retry-after: 30s");
        return Action::done("primary again");
    }
    int callCount() const override { return calls; }
};

int main() {
    std::printf("GalileoX1 C++ demo — local stages only (see header note)\n");

    // 1) Rule fast-path: zero LLM calls for "click submit".
    {
        Orchestrator orch;
        MemoryOsAgent os(demoSnap());
        MockBrain brain({});  // throws if consulted
        auto rep = orch.run("click submit", brain, os);
        show("1. Simple command — local rule, no brain", rep, os, brain.callCount());
    }

    // 2) Same command forced through the brain (rules off) for comparison.
    {
        Config cfg; cfg.useRuleEngine = false;
        Orchestrator orch(cfg);
        MemoryOsAgent os(demoSnap());
        MockBrain brain({Action::click(3), Action::done("Clicked Submit (demo)")});
        auto rep = orch.run("click submit", brain, os);
        show("2. Simple command — brain path (rules off)", rep, os, brain.callCount());
    }

    // 3) Destructive action without confirmation: refused, nothing executed.
    {
        Orchestrator orch;
        MemoryOsAgent os(demoSnap());
        MockBrain brain({Action::click(5), Action::done("paid")});
        auto rep = orch.run("hit the payment button right away", brain, os,
                            [](const Action&) { return false; });
        show("3. Destructive 'Pay now' — confirmation denied", rep, os,
             brain.callCount());
    }

    // 4) Complex task: delegate to planner + stale-id recovery mid-flight.
    {
        Orchestrator orch;
        MemoryOsAgent os(demoSnap());
        RenumberBrain brain;
        brain.os = &os;
        auto rep = orch.run("pay the invoice right now", brain, os,
                            [](const Action&) { return true; });
        show("4. Delegate + stale element (id renumbered) — fingerprint recovery", rep, os,
             brain.callCount());
    }

    // 5) Fallback models: primary 429s -> ladder falls to model B,
    //    then sticks to B for the rest of the run (no re-hammering A).
    {
        Orchestrator orch;
        MemoryOsAgent os(demoSnap());
        RateLimitedOnceBrain primary;
        MockBrain secondary({Action::click(3), Action::done("via fallback model")});
        LadderBrain ladder({&primary, &secondary});
        auto rep = orch.run("frobnicate the widget", ladder, os);
        show("5. Fallback models: 429 on primary -> secondary (sticky)", rep, os,
             ladder.callCount());
        std::printf("   primary calls=%d (sticky winner index=%d, fallbacks=%d)\n",
                    primary.callCount(), ladder.lastFastIndex(),
                    ladder.fallbackCount());
    }

    // 6) Learned rules: a verified brain decision replays locally next
    //    time the same command meets the same element — zero quota.
    {
        Orchestrator orch;
        MemoryOsAgent os(demoSnap());
        MockBrain brain({Action::click(3), Action::done("clicked")});
        auto r1 = orch.run("press the main action", brain, os);
        show("6a. First time — brain decides, verifies, learns", r1, os,
             brain.callCount());
        MemoryOsAgent os2(demoSnap());
        MockBrain empty({});
        auto r2 = orch.run("press the main action", empty, os2);
        show("6b. Repeat — learned rule replays locally", r2, os2, empty.callCount());
    }

    std::printf("\nRule path = 0 LLM calls. Brain paths locally cost the same\n"
                "fractions of a millisecond; production adds the Groq round-trip.\n");
    return 0;
}
