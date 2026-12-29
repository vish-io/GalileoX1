// GalileoX1 C++ test suite — no framework, deterministic, no network/mic.
// Exit code 0 iff every check passes.
#include "galileo/app_paths.hpp"
#include "galileo/audio_capture.hpp"
#include "galileo/audio.hpp"
#include "galileo/brain.hpp"
#include "galileo/compressor.hpp"
#include "galileo/demo_runner.hpp"
#include "galileo/json.hpp"
#include "galileo/groq_brain.hpp"
#include "galileo/groq_key.hpp"
#include "galileo/memory_os.hpp"
#include "galileo/model_manager.hpp"
#include "galileo/orchestrator.hpp"
#include "galileo/sha256.hpp"
#include "galileo/token_bucket.hpp"
#include "galileo/transcriber.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <thread>

using namespace galileo;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) { g_pass++; }                                                \
        else { g_fail++; std::printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

static UiNode node(uint32_t id, const char* role, const char* name) {
    UiNode n;
    n.id = id; n.role = role; n.name = name;
    n.x = (int)id * 10; n.y = (int)id * 5; n.w = 80; n.h = 30;
    return n;
}

static UiSnapshot baseSnap() {
    UiSnapshot s;
    s.app = "Demo Browser";
    s.windowTitle = "Example - Sign in";
    s.generation = 7;
    s.nodes = {
        node(1, "textbox", "Email"),
        node(2, "textbox", "Password"),
        node(3, "button", "Submit"),
        UiNode{node(4, "button", "Delete account")},
        UiNode{node(5, "button", "Pay now")},
        node(6, "link", "Forgot password?"),
    };
    s.nodes[3].destructive = true;
    return s;
}

static bool notesContain(const RunReport& r, const std::string& sub) {
    for (auto& n : r.notes) if (n.find(sub) != std::string::npos) return true;
    return false;
}
static bool callsContain(const MemoryOsAgent& os, const std::string& sub) {
    for (auto& c : os.calls()) if (c.find(sub) != std::string::npos) return true;
    return false;
}

// Brain that renumbers the OS tree mid-flight (stale-id scenario).
struct MutatingBrain : IBrain {
    MemoryOsAgent* os;
    UiSnapshot renumbered;
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        ++calls;
        if (calls == 1) {
            os->setSnapshot(renumbered);   // id 5 -> 9, same fingerprint
            return Action::click(5);       // stale on purpose
        }
        return Action::done("paid");
    }
    int callCount() const override { return calls; }
};

struct FailOnceBrain : IBrain {
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        if (++calls == 1) throw std::runtime_error("unexpected token in JSON");
        return Action::done("repaired");
    }
    int callCount() const override { return calls; }
};

struct RepeatBrain : IBrain {
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        ++calls;
        return Action::scroll(ScrollDir::Down, 3);
    }
    int callCount() const override { return calls; }
};

struct SleepBrain : IBrain {
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        ++calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return calls == 1 ? Action::scroll(ScrollDir::Down, 1) : Action::done("late");
    }
    int callCount() const override { return calls; }
};

// OS stub whose typeInto claims success but never writes (verify must fail).
struct NoWriteOs : IOsAgent {
    UiSnapshot snap;
    int typeCalls = 0;
    UiSnapshot snapshot() const override { return snap; }
    uint64_t generation() const override { return snap.generation; }
    std::string foregroundApp() const override { return snap.app; }
    ExecResult click(uint32_t) override { return ExecResult::success(); }
    ExecResult typeInto(uint32_t, const std::string&) override {
        ++typeCalls;
        return ExecResult::success();  // lies: value unchanged
    }
    ExecResult scroll(ScrollDir, int) override { return ExecResult::success(); }
    ExecResult shortcut(const std::vector<std::string>&) override { return ExecResult::success(); }
    ExecResult openUrl(const std::string&) override { return ExecResult::success(); }
    ExecResult shell(const std::string&) override { return ExecResult::success(); }
};

static void testJson() {
    Action a = parseAction(R"({"tool":"click","id":3})");
    CHECK(a.type == ActionType::Click && a.id == 3, "parse click");
    Action s = parseAction(R"({"tool":"scroll","dir":"down","amount":5})");
    CHECK(s.type == ActionType::Scroll && s.amount == 5 && s.dir == ScrollDir::Down, "parse scroll");
    Action d = parseAction(R"({"tool":"delegate"})");
    CHECK(d.type == ActionType::Delegate, "parse delegate w/o reason");
    Action t = Action::typeText(9, "say \"hi\"\nnow");
    Action rt = parseAction(actionToJson(t));
    CHECK(rt.type == ActionType::Type && rt.id == 9 && rt.text == t.text, "type JSON roundtrip w/ escapes");
    bool threw = false;
    try { parseAction("{not json"); } catch (...) { threw = true; }
    CHECK(threw, "malformed JSON throws");
    threw = false;
    try { parseAction(R"({"tool":"explode"})"); } catch (...) { threw = true; }
    CHECK(threw, "unknown tool throws");
}

static void testCompression() {
    UiSnapshot big;
    big.app = "Big"; big.windowTitle = "W"; big.generation = 42;
    const char* roles[] = {"button", "textbox", "link", "text", "checkbox"};
    for (int i = 1; i <= 5000; i++) {
        UiNode n = node((uint32_t)i, roles[i % 5],
                        (std::string("Element number ") + std::to_string(i) +
                         " invoice total submit").c_str());
        n.enabled = (i % 7) != 0;
        big.nodes.push_back(n);
    }
    Compressor c;
    auto r1 = c.compress(big, "click submit invoice", 400, 40);
    CHECK(r1.tokens <= 400, "compressed tokens within budget");
    CHECK(!r1.cacheHit, "first compress is a miss");
    auto r2 = c.compress(big, "click submit invoice", 400, 40);
    CHECK(r2.cacheHit && r2.prompt == r1.prompt, "second compress cache-hits");
    auto r3 = c.compress(big, "click submit invoice please", 400, 40);
    CHECK(r3.cacheHit, "stopword-only transcript change still hits (prewarm-friendly)");
}

static void testRulePaths() {
    Orchestrator orch;
    {   // unique click: brain must never be consulted
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});  // throws if called
        auto rep = orch.run("click submit", brain, os);
        CHECK(rep.completed && brain.callCount() == 0, "rule click: zero brain calls");
        CHECK(callsContain(os, "click#3"), "rule click executed on Submit");
    }
    {   // ambiguous submit (two matches) -> brain decides
        UiSnapshot s = baseSnap();
        s.nodes.push_back(node(7, "button", "Submit form"));
        MemoryOsAgent os(s);
        MockBrain brain({Action::done("which one did you mean?")});
        auto rep = orch.run("click submit", brain, os);
        CHECK(rep.completed && brain.callCount() == 1, "ambiguous rule defers to brain");
        CHECK(os.calls().empty(), "ambiguous rule executes nothing");
    }
    {   // scroll with amount
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("scroll down 5", brain, os);
        CHECK(rep.completed && callsContain(os, "scroll:down:5"), "rule scroll parses amount");
    }
    {   // type into unique field (verify reads value back)
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("type hello@example.com into email", brain, os);
        CHECK(rep.completed && callsContain(os, "type#1:hello@example.com"),
              "rule type-into fills unique textbox");
    }
    {   // destructive rule requires confirmation; denied -> nothing happens
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("click delete", brain, os,
                            [](const Action&) { return false; });
        CHECK(rep.declined && os.calls().empty(), "destructive rule declined, no OS calls");
    }
    {   // explicit URL
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("open https://example.com/billing", brain, os);
        CHECK(rep.completed && callsContain(os, "open_url:https://example.com/billing"),
              "rule open-url");
    }
}

static void testBrainPaths() {
    Orchestrator orch;
    {   // delegate -> planner completes a multi-step task
        MemoryOsAgent os(baseSnap());
        MockBrain brain({Action::delegate("multi-step"), Action::openUrl("https://example.com"),
                         Action::click(3), Action::done("opened and clicked")});
        auto rep = orch.run("find my invoice total and handle the billing portal", brain, os);
        CHECK(rep.completed && rep.plannerUsed, "delegate switches to planner and completes");
        CHECK(brain.callCount() == 4, "planner used 4 brain calls");
        CHECK(callsContain(os, "open_url:https://example.com") && callsContain(os, "click#3"),
              "planner actions executed in order");
    }
    {   // destructive brain action denied by confirmation
        MemoryOsAgent os(baseSnap());
        MockBrain brain({Action::click(4), Action::done("x")});
        auto rep = orch.run("delete my account permanently", brain, os,
                            [](const Action&) { return false; });
        CHECK(rep.declined && os.calls().empty(), "destructive brain action declined");
    }
    {   // destructive allowed when user confirms
        MemoryOsAgent os(baseSnap());
        MockBrain brain({Action::click(4), Action::done("deleted")});
        auto rep = orch.run("delete my account permanently", brain, os,
                            [](const Action&) { return true; });
        CHECK(rep.completed && callsContain(os, "click#4"), "confirmed destructive executes");
    }
    {   // shell refused when disabled; planner recovers with done
        MemoryOsAgent os(baseSnap());
        MockBrain brain({Action::shell("rm -rf /"), Action::done("refused")});
        auto rep = orch.run("run the cleanup command on everything", brain, os);
        CHECK(rep.completed && os.calls().empty(), "shell refused while enable_shell=false");
        CHECK(notesContain(rep, "shell refused"), "shell refusal explained in notes");
    }
    {   // malformed JSON -> one repair retry succeeds
        MemoryOsAgent os(baseSnap());
        FailOnceBrain brain;
        auto rep = orch.run("frobnicate the widget", brain, os);
        CHECK(rep.completed && brain.callCount() == 2, "malformed reply repaired once");
    }
    {   // stuck planner repeating itself -> loop detection aborts
        MemoryOsAgent os(baseSnap());
        RepeatBrain brain;
        auto rep = orch.run("keep scrolling forever", brain, os);
        CHECK(!rep.completed && notesContain(rep, "loop detected"),
              "loop detection aborts repeats");
        CHECK(rep.steps < 8, "loop abort beats maxSteps (default 8)");
    }
}

static void testStaleRecovery() {
    Orchestrator orch;
    MemoryOsAgent os(baseSnap());
    UiSnapshot renum = baseSnap();
    for (auto& n : renum.nodes) if (n.id == 5) n.id = 9;  // same role/name/rect
    MutatingBrain brain;
    brain.os = &os;
    brain.renumbered = renum;
    auto rep = orch.run("pay the invoice right now", brain, os);
    CHECK(rep.completed, "stale-id task still completes");
    CHECK(callsContain(os, "click#9"), "stale id re-resolved by fingerprint to #9");
    CHECK(notesContain(rep, "re-resolved stale id"), "re-resolution noted");
}

static void testVerifyFailure() {
    Orchestrator orch;
    NoWriteOs os;
    os.snap = baseSnap();
    MockBrain brain({Action::typeText(1, "hello"), Action::done("gave up gracefully")});
    auto rep = orch.run("write hello into the first field", brain, os);
    CHECK(rep.completed, "verify-fail replans instead of claiming success");
    CHECK(notesContain(rep, "verify failed"), "verify failure noted");
}

static void testGuards() {
    {   // token bucket unit behaviour
        TokenBucket b(100, 0, 0);
        CHECK(b.tryAcquire(60, 0), "bucket acquires within capacity");
        CHECK(!b.tryAcquire(60, 0), "bucket refuses over capacity");
        TokenBucket b2(100, 60000, 0);  // full refill per minute
        CHECK(!b2.tryAcquire(150, 0), "bucket refuses > capacity");
        CHECK(b2.tryAcquire(50, 30000), "bucket refills over time");
    }
    {   // tiny TPM: abort before ever calling the brain
        Config cfg;
        cfg.fastTpmPerMinute = 1;
        cfg.plannerTpmPerMinute = 1;
        Orchestrator orch(cfg);
        MemoryOsAgent os(baseSnap());
        MockBrain brain({Action::done("should not be reached")});
        auto rep = orch.run("xyzzy frobnicate the widget", brain, os);
        CHECK(!rep.completed && brain.callCount() == 0, "token guard prevents brain call");
        CHECK(notesContain(rep, "token bucket"), "token guard explained");
    }
    {   // deadline aborts between steps
        Config cfg;
        cfg.deadlineMs = 1;
        cfg.useRuleEngine = false;
        Orchestrator orch(cfg);
        MemoryOsAgent os(baseSnap());
        SleepBrain brain;
        auto rep = orch.run("scroll around a bit", brain, os);
        CHECK(!rep.completed && brain.callCount() == 1, "deadline stops planner loop");
    }
}

static void testAudioAndStt() {
    SpscRingBuffer<int, 8> rb;  // holds Cap-1 = 7 (one slot marks full)
    for (int i = 1; i <= 7; i++) CHECK(rb.push(i), "ring push");
    CHECK(!rb.push(8), "ring full refuses");
    int v = 0;
    CHECK(rb.pop(v) && v == 1, "ring pop order");
    CHECK(rb.push(8), "ring wraparound push after pop");
    CHECK(rb.size() == 7, "ring size after wrap");
    CHECK(rb.pop(v) && v == 2, "ring order preserved after wrap");

    EnergyVad vad(0.02f, 120, 10);  // 12 quiet frames to end
    float loud[160], quiet[160] = {};
    for (float& x : loud) x = 0.5f;
    for (int i = 0; i < 3; i++)
        CHECK(vad.pushFrame(loud, 160) == VadEvent::Continue, "vad during speech");
    bool ended = false;
    for (int i = 0; i < 20 && !ended; i++)
        ended = vad.pushFrame(quiet, 160) == VadEvent::SpeechEnded;
    CHECK(ended, "vad fires SpeechEnded after ~120ms silence");
    EnergyVad vad2;
    bool fired = false;
    for (int i = 0; i < 30; i++)
        fired = fired || vad2.pushFrame(quiet, 160) == VadEvent::SpeechEnded;
    CHECK(!fired, "vad silent-before-speech never fires");

    StubTranscriber stt("click submit");
    float dummy[4] = {};
    CHECK(stt.transcribe(dummy, 4, 16000) == "click submit", "stub transcriber");
}

struct ThrowBrain : IBrain {
    explicit ThrowBrain(std::string m) : msg(std::move(m)) {}
    std::string msg;
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        ++calls;
        throw std::runtime_error(msg);
    }
    int callCount() const override { return calls; }
};

struct ThrowOnceBrain : IBrain {
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        if (++calls == 1) throw std::runtime_error("groq HTTP 429 retry-after: 30s");
        return Action::done("direct");
    }
    int callCount() const override { return calls; }
};

struct RateLimitOnceBrain : IBrain {
    explicit RateLimitOnceBrain(std::string m) : msg(std::move(m)) {}
    std::string msg;
    int calls = 0;
    Action nextAction(const BrainRequest&) override {
        if (++calls == 1) throw std::runtime_error(msg);
        return Action::done("after wait");
    }
    int callCount() const override { return calls; }
};

static void testRateLimitHelpers() {
    CHECK(parseRetryAfterSec("groq HTTP 429 retry-after: 7s") == 7, "parse retry-after");
    CHECK(parseRetryAfterSec("no header here") == -1, "retry-after absent -> -1");
    CHECK(parseRetryAfterSec("Retry-After:  42") == 42, "retry-after case/space tolerant");
    CHECK(rateLimitBackoffMs(0, 3) == 3000, "backoff honours Retry-After");
    uint64_t b0 = rateLimitBackoffMs(0, -1), b2 = rateLimitBackoffMs(2, -1);
    CHECK(b0 >= 250 && b0 < 500 && b2 >= 1000, "exponential backoff grows");
    CHECK(rateLimitBackoffMs(9, -1) <= 2000, "backoff capped at 2s");
    TokenBucket tb(100, 60000, 0);
    CHECK(tb.msUntilAvailable(100, 0) == 0, "msUntilAvailable now");
    CHECK(tb.msUntilAvailable(150, 0) == -1, "msUntilAvailable impossible > capacity");
    tb.tryAcquire(100, 0);
    int64_t w = tb.msUntilAvailable(50, 0);
    CHECK(w > 0 && w <= 100, "msUntilAvailable estimates refill (50tok @1/ms ~= 50ms)");
    TokenBucket sb(100, 6000, 0);
    sb.tryAcquire(90, 0);
    sb.syncFromProvider(50, 0);
    CHECK(sb.available(0) == 10, "telemetry sync keeps the stricter local estimate");
    sb.syncFromProvider(5, 0);
    CHECK(sb.available(0) == 5, "telemetry sync adopts stricter provider quota");
}

static void testLadder() {
    ThrowBrain a{"groq HTTP 429 retry-after: 30s"};
    MockBrain b({Action::done("via fallback")});
    LadderBrain ladder({&a, &b});
    BrainRequest req;
    Action out = ladder.nextAction(req);
    CHECK(out.type == ActionType::Done, "ladder falls through on 429");
    CHECK(a.calls == 1 && b.callCount() == 1 && ladder.callCount() == 2,
          "ladder attempts counted");
    // Planner request with empty planner chain uses the fast chain.
    BrainRequest preq;
    preq.usePlanner = true;
    ThrowBrain c{"boom"};
    MockBrain d({Action::click(1)});
    LadderBrain l2({&c, &d});
    CHECK(l2.nextAction(preq).type == ActionType::Click,
          "planner falls back to fast chain when planner chain empty");

    // Sticky: after a fallback win, the winner is tried first next time,
    // so the exhausted model is not re-hit (and re-429'd) every step.
    ThrowOnceBrain once;
    MockBrain good2({Action::done("fallback"), Action::done("sticky")});
    LadderBrain l3({&once, &good2});
    BrainRequest r3;
    l3.nextAction(r3);
    CHECK(once.calls == 1 && l3.lastFastIndex() == 1 && l3.fallbackCount() == 1,
          "sticky: fell back once and remembered the winner");
    l3.nextAction(r3);
    CHECK(once.calls == 1 && good2.callCount() == 2 && l3.fallbackCount() == 1,
          "sticky: second call goes straight to the winner");
}

static void testGroqFactory() {
    Config cfg;
    auto ladder = makeGroqLadder("test-key", cfg);
    CHECK(ladder->fastChainSize() == 2 && ladder->plannerChainSize() == 2,
          "factory: default chains are 2 fast + 2 planner models");
    CHECK(ladder->lastFastIndex() == -1, "factory: ladder starts unsticky");
    Config custom;
    custom.fastModelChain = {"m1", "m2", "m3"};
    custom.plannerModelChain = {"p1"};
    auto l2 = makeGroqLadder("k", custom);
    CHECK(l2->fastChainSize() == 3 && l2->plannerChainSize() == 1,
          "factory: honours custom chains");
    Config single;
    single.fastModelChain.clear();
    single.plannerModelChain.clear();
    single.fastModel = "only-fast";
    single.plannerModel = "only-planner";
    auto l3 = makeGroqLadder("k", single);
    CHECK(l3->fastChainSize() == 1 && l3->plannerChainSize() == 1,
          "factory: empty chain falls back to single fast/planner model");
}

static void testOrchestratorLadder() {
    Config cfg;
    cfg.useRuleEngine = false;
    Orchestrator orch(cfg);
    MemoryOsAgent os(baseSnap());
    ThrowBrain always429{"groq HTTP 429 retry-after: 30s"};
    MockBrain good({Action::click(3), Action::done("via fallback model")});
    LadderBrain ladder({&always429, &good});
    auto rep = orch.run("frobnicate widget", ladder, os);
    CHECK(rep.completed, "orchestrator+ladder completes via fallback model");
    CHECK(rep.brainCalls == 2, "orchestrator sees only the 2 successful decisions");
    CHECK(always429.calls == 1 && ladder.lastFastIndex() == 1 &&
              ladder.fallbackCount() == 1,
          "sticky ladder stops hammering the exhausted model");
}

static void testDecisionCache() {
    Config cfg;
    cfg.useLearnedRules = false;  // isolate decision cache from learned layer
    Orchestrator orch(cfg);
    MemoryOsAgent os(baseSnap());
    MockBrain brain({Action::click(3), Action::done("one"), Action::done("two")});
    auto r1 = orch.run("frobnicate the widget", brain, os);
    CHECK(r1.completed && r1.brainCalls == 2, "cache: first run pays 2 brain calls");
    auto r2 = orch.run("frobnicate the widget", brain, os);
    CHECK(r2.completed && r2.brainCalls == 1,
          "cache: identical repeat reuses verified click, brain only for done");
    CHECK(notesContain(r2, "decision cache hit"), "cache hit noted");
    int clicks = 0;
    for (auto& c : os.calls()) if (c == "click#3") clicks++;
    CHECK(clicks == 2, "cache: click executed on both runs");
}

static void testMidPlanRules() {
    Orchestrator orch;
    UiSnapshot s = baseSnap();
    s.nodes.push_back(node(7, "button", "Submit form"));  // ambiguous at step 0
    MemoryOsAgent os(s);
    os.setHook([](MemoryOsAgent& m, const std::string& rec) {
        if (rec.rfind("open_url", 0) == 0) m.setSnapshot(baseSnap());  // now unique
    });
    MockBrain brain({Action::openUrl("https://billing.example"), Action::done("submitted")});
    auto rep = orch.run("click submit", brain, os);
    CHECK(rep.completed, "mid-plan rule completes task");
    CHECK(brain.callCount() == 2, "mid-plan rule saved the click brain call");
    CHECK(notesContain(rep, "mid-plan local rule"), "mid-plan rule noted");
    CHECK(callsContain(os, "click#3"), "mid-plan rule clicked unique Submit");
}

static void testRetryAfterWaits() {
    {   // 429 + Retry-After: 2 within max wait -> sleeper(2000) then success
        Config cfg;
        cfg.useRuleEngine = false;
        Orchestrator orch(cfg);
        std::vector<uint64_t> sleeps;
        orch.setSleeper([&](uint64_t ms) { sleeps.push_back(ms); });
        MemoryOsAgent os(baseSnap());
        RateLimitOnceBrain brain{"groq HTTP 429 retry-after: 2s"};
        auto rep = orch.run("frobnicate widget", brain, os);
        CHECK(rep.completed && brain.callCount() == 2, "retry-after: recovered after wait");
        CHECK(sleeps.size() == 1 && sleeps[0] == 2000, "retry-after: slept exactly 2000ms");
    }
    {   // Retry-After beyond max wait -> abort, no sleep, no hang
        Config cfg;
        cfg.useRuleEngine = false;
        cfg.maxRateLimitWaitMs = 3000;
        Orchestrator orch(cfg);
        std::vector<uint64_t> sleeps;
        orch.setSleeper([&](uint64_t ms) { sleeps.push_back(ms); });
        MemoryOsAgent os(baseSnap());
        ThrowBrain brain{"groq HTTP 429 retry-after: 60s"};
        auto rep = orch.run("frobnicate widget", brain, os);
        CHECK(!rep.completed && sleeps.empty(), "retry-after too long: abort without waiting");
        CHECK(notesContain(rep, "rate limited"), "retry-after abort explained");
    }
}

static void testDailyBudget() {
    Config cfg;
    cfg.useRuleEngine = false;
    cfg.requestsPerDay = 1;
    Orchestrator orch(cfg);
    MemoryOsAgent os(baseSnap());
    MockBrain brain({Action::done("one"), Action::done("two")});
    auto r1 = orch.run("frobnicate widget", brain, os);
    CHECK(r1.completed, "daily: first run within RPD");
    auto r2 = orch.run("frobnicate widget", brain, os);
    CHECK(!r2.completed && r2.brainCalls == 0, "daily: second run blocked before brain");
    CHECK(notesContain(r2, "daily request budget"), "daily block explained");
}

static void testExtraRules() {
    Orchestrator orch;
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("go back", brain, os);
        CHECK(rep.completed && callsContain(os, "shortcut:alt+left"), "rule: go back");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("scroll page down", brain, os);
        CHECK(rep.completed && callsContain(os, "scroll:down:10"), "rule: page down scroll");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("reload the page", brain, os);
        CHECK(rep.completed && callsContain(os, "shortcut:f5"), "rule: reload");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("undo that", brain, os);
#if defined(__APPLE__)
        CHECK(rep.completed && callsContain(os, "shortcut:cmd+z"), "rule: undo (mac mod)");
#else
        CHECK(rep.completed && callsContain(os, "shortcut:ctrl+z"), "rule: undo (non-mac mod)");
#endif
    }
}


struct CapturingBrain : IBrain {
    std::vector<Action> script;
    size_t idx = 0;
    std::vector<size_t> screenTokens;
    int calls = 0;
    std::vector<Action> nextActions(const BrainRequest& req) override {
        ++calls;
        screenTokens.push_back(estimateTokens(req.screen));
        if (idx >= script.size()) return {Action::done("end")};
        return {script[idx++]};
    }
    Action nextAction(const BrainRequest& req) override {
        auto v = nextActions(req);
        return v.empty() ? Action::done("") : v[0];
    }
    int callCount() const override { return calls; }
};

struct BatchBrain : IBrain {
    int calls = 0;
    std::vector<Action> nextActions(const BrainRequest&) override {
        if (++calls == 1)
            return {Action::click(3), Action::scroll(ScrollDir::Down, 2)};
        return {Action::done("batched")};
    }
    Action nextAction(const BrainRequest& req) override {
        auto v = nextActions(req);
        return v.empty() ? Action::done("") : v[0];
    }
    int callCount() const override { return calls; }
};

static void testLearnedRules() {
    Config cfg;
    cfg.useRuleEngine = false;  // isolate learned layer
    Orchestrator orch(cfg);
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({Action::click(3), Action::done("clicked")});
        auto r1 = orch.run("press the main action", brain, os);
        CHECK(r1.completed && brain.callCount() == 2, "learned: first run via brain + learned");
    }
    {
        UiSnapshot renum = baseSnap();
        for (auto& n : renum.nodes) if (n.id == 3) n.id = 13;  // same fp, new id
        MemoryOsAgent os2(renum);
        MockBrain brain2({});  // throws if consulted
        auto r2 = orch.run("press the main action", brain2, os2);
        CHECK(r2.completed && brain2.callCount() == 0, "learned: replay needs no brain");
        CHECK(callsContain(os2, "click#13"), "learned: replay resolved fresh id by fingerprint");
        CHECK(notesContain(r2, "learned rule replay"), "learned: replay noted");
    }
    {   // learned destructive replay is still confirmation-gated
        Config c2; c2.useRuleEngine = false;
        Orchestrator o2(c2);
        MemoryOsAgent os(baseSnap());
        MockBrain b1({Action::click(4), Action::done("deleted")});
        auto r1 = o2.run("delete right now please", b1, os,
                        [](const Action&) { return true; });
        CHECK(r1.completed, "learned: destructive learned with confirmation");
        MemoryOsAgent os3(baseSnap());
        MockBrain b2({});
        auto r2 = o2.run("delete right now please", b2, os3,
                        [](const Action&) { return false; });
        CHECK(r2.declined && os3.calls().empty(),
              "learned: replay without confirmation is declined");
    }
}

static void testLearnedPersistence() {
    const char* path = "/tmp/galileo_learned_test.json";
    std::remove(path);
    Config cfg;
    cfg.useRuleEngine = false;
    cfg.learnedRulesPath = path;
    {
        Orchestrator o1(cfg);
        MemoryOsAgent os(baseSnap());
        MockBrain brain({Action::click(3), Action::done("clicked")});
        auto r = o1.run("press the main action", brain, os);
        CHECK(r.completed, "learned persist: first run completes and saves");
    }
    {
        Orchestrator o2(cfg);  // loads from disk in ctor
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto r = o2.run("press the main action", brain, os);
        CHECK(r.completed && brain.callCount() == 0 && callsContain(os, "click#3"),
              "learned persist: replayed after restart with no brain");
    }
    std::remove(path);
}

static void testDelegateMemo() {
    Config cfg;
    cfg.useRuleEngine = false;
    Orchestrator orch(cfg);
    MemoryOsAgent os(baseSnap());
    MockBrain brain({Action::delegate("complex"), Action::done("one"),
                     Action::done("two")});
    auto r1 = orch.run("frobnicate widget", brain, os);
    CHECK(r1.completed && r1.brainCalls == 2 && r1.plannerUsed, "delegate memo: first run routes via fast");
    MemoryOsAgent os2(baseSnap());
    auto r2 = orch.run("frobnicate widget", brain, os2);
    CHECK(r2.completed && r2.brainCalls == 1 && r2.plannerUsed,
          "delegate memo: repeat goes straight to planner (1 call)");
    CHECK(notesContain(r2, "delegate memo hit"), "delegate memo: hit noted");
}

static void testAdaptiveCompression() {
    Config cfg;
    cfg.useRuleEngine = false;
    cfg.useLearnedRules = false;
    Orchestrator orch(cfg);
    NoWriteOs os;
    UiSnapshot big;
    big.app = "Big"; big.windowTitle = "W"; big.generation = 3;
    big.nodes.push_back(node(1, "textbox", "Email"));
    for (int i = 2; i <= 300; i++)
        big.nodes.push_back(node((uint32_t)i, "button",
                                 ("Element invoice total submit long label " +
                                  std::to_string(i)).c_str()));
    os.snap = big;
    CapturingBrain brain;
    brain.script = {Action::typeText(1, "hello"), Action::done("recovered")};
    auto rep = orch.run("frobnicate widget", brain, os);
    CHECK(rep.completed, "adaptive: recovers after verify failure");
    CHECK(brain.screenTokens.size() == 2 && brain.screenTokens[0] <= 240,
          "adaptive: first screen uses the tight budget");
    CHECK(brain.screenTokens[1] > brain.screenTokens[0],
          "adaptive: failure escalates to the full budget");
    CHECK(notesContain(rep, "escalating to planner"), "adaptive: failure escalates tier");
    CHECK(rep.plannerUsed, "adaptive: planner used after failure");
}

static void testDeltaScreen() {
    UiSnapshot prev;
    prev.app = "App"; prev.windowTitle = "W"; prev.generation = 1;
    prev.nodes = {node(1, "button", "Alpha"), node(2, "textbox", "Email")};
    UiSnapshot cur = prev;
    cur.generation = 2;
    cur.nodes[1].value = "x@y.z";
    cur.nodes.push_back(node(3, "button", "Invoice total"));
    Compressor c;
    auto r = c.compressDelta(cur, prev, "invoice", 400, 40);
    CHECK(r.prompt.find("Invoice total") != std::string::npos, "delta: new node shown");
    CHECK(r.prompt.find("x@y.z") != std::string::npos, "delta: changed value shown");
    CHECK(r.prompt.find("Alpha") == std::string::npos, "delta: unchanged detail elided");
    CHECK(r.prompt.find("[all interactive ids:") != std::string::npos, "delta: id index present");
    CHECK(r.tokens <= 400, "delta: within token budget");
}

static void testBatchActions() {
    Config cfg;
    cfg.useRuleEngine = false;
    Orchestrator orch(cfg);
    MemoryOsAgent os(baseSnap());
    BatchBrain brain;
    auto rep = orch.run("frobnicate widget", brain, os);
    CHECK(rep.completed && rep.brainCalls == 2, "batch: 1 batched call + done call");
    CHECK(callsContain(os, "click#3") && callsContain(os, "scroll:down:2"),
          "batch: both independent actions executed from one reply");
}

static void testNegativeMemo() {
    Config cfg;
    cfg.useRuleEngine = false;
    cfg.useLearnedRules = false;
    Orchestrator orch(cfg);
    NoWriteOs os;
    os.snap = baseSnap();
    MockBrain brain({Action::typeText(1, "hello"), Action::typeText(1, "hello"),
                     Action::done("gave up gracefully")});
    auto rep = orch.run("write something somewhere", brain, os);
    CHECK(rep.completed, "negative memo: run still completes via done");
    CHECK(os.typeCalls == 1, "negative memo: known-failing action not re-executed");
    CHECK(notesContain(rep, "negative memo"), "negative memo: skip noted");
    CHECK(rep.plannerUsed, "negative memo: failure escalated to planner");
}

static void testRuleExpansion() {
    Orchestrator orch;
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("hit submit", brain, os);
        CHECK(rep.completed && callsContain(os, "click#3"), "rules: 'hit' verb");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("click submitt", brain, os);
        CHECK(rep.completed && callsContain(os, "click#3"), "rules: one-typo fuzzy match");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("the submit button", brain, os);
        CHECK(rep.completed && callsContain(os, "click#3"), "rules: noun-only click");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("write hello into email", brain, os);
        CHECK(rep.completed && callsContain(os, "type#1:hello"), "rules: 'write into' verb");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("scroll down three", brain, os);
        CHECK(rep.completed && callsContain(os, "scroll:down:3"), "rules: number word amount");
    }
    {
        MemoryOsAgent os(baseSnap());
        MockBrain brain({});
        auto rep = orch.run("open https://example.com and click submit", brain, os);
        CHECK(rep.completed && brain.callCount() == 0, "rules: clause composition, zero brain");
        CHECK(callsContain(os, "open_url:https://example.com") &&
                  callsContain(os, "click#3"),
              "rules: composed clauses executed in order");
    }
}


static void setEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}
static void unsetEnvVar(const char* name) {
#if defined(_WIN32)
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

static void testSha256() {
    CHECK(sha256HexOf("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "sha256 empty vector");
    CHECK(sha256HexOf("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "sha256 abc vector");
    CHECK(sha256HexOf("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "sha256 56-byte FIPS vector (padding edge)");
}

static void testModelDownload() {
    namespace fs = std::filesystem;
    fs::path base = fs::temp_directory_path() / "galileo_test_models";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base / "src");
    std::string content = "fake-onnx-bytes-for-setup-test\x00\x01\x02 more";
    fs::path src = base / "src" / "model.onnx";
    { std::ofstream out(src, std::ios::binary); out << content; }
    std::string expected = sha256HexOf(content);

    ModelManager mm(base / "models");  // not created yet on purpose
    ModelManager::DownloadOptions opts;
    opts.url = "file://" + src.string();
    opts.sha256Hex = expected;
    int progressCalls = 0;
    auto res = mm.download(opts, [&](double, uint64_t, uint64_t) { ++progressCalls; });
    CHECK(res.ok && res.verified, "model download: installs via file://");
    CHECK(mm.isInstalled() && mm.isVerified(expected), "model download: verified installed");
    CHECK(mm.installedSize() == content.size(), "model download: size matches");
    CHECK(progressCalls >= 1, "model download: progress reported");
    { std::ifstream in(mm.modelPath(), std::ios::binary);
      std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      CHECK(got == content, "model download: installed bytes identical"); }

    auto res2 = mm.download(opts);
    CHECK(res2.ok && res2.alreadyInstalled, "model download: second run skips existing");

    ModelManager mm2(base / "models2");
    ModelManager::DownloadOptions bad = opts;
    bad.sha256Hex = std::string(64, '0');
    auto res3 = mm2.download(bad);
    CHECK(!res3.ok && !mm2.isInstalled(), "model download: checksum mismatch rejected");
    CHECK(!fs::exists(mm2.modelPath().string() + ".part"),
          "model download: corrupt download cleaned up");
    fs::remove_all(base, ec);
}

static void testGroqKeyStore() {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / "galileo_test_key";
    std::error_code ec;
    fs::remove_all(dir, ec);
    GroqKeyStore store(dir / "groq.key");
    CHECK(!store.load().has_value(), "keystore: empty initially");
    std::string err;
    CHECK(!store.save("not-a-key", err) && !err.empty(), "keystore: bad format rejected");
    const std::string key = "gsk_test1234567890abcdefghijXYZ";
    CHECK(store.save(key, err), "keystore: valid key saves (creates dirs)");
    CHECK(store.load() && *store.load() == key, "keystore: load roundtrip");
    std::string masked = GroqKeyStore::mask(key);
    CHECK(masked.find(key) == std::string::npos && masked.find("jXYZ") != std::string::npos,
          "keystore: mask shows only last 4");
#ifndef _WIN32
    auto perms = fs::status(store.filePath()).permissions();
    CHECK((perms & fs::perms::owner_read) != fs::perms::none &&
              (perms & fs::perms::owner_write) != fs::perms::none &&
              (perms & fs::perms::group_all) == fs::perms::none &&
              (perms & fs::perms::others_all) == fs::perms::none,
          "keystore: file is owner-only (0600)");
#endif
    // Env wins over file; empty env falls back to file.
    const char* orig = std::getenv("GROQ_API_KEY");
    std::string origCopy = orig ? orig : "";
    setEnvVar("GROQ_API_KEY", "gsk_env override key 1234567890");
    auto resolved = resolveGroqApiKey(store);
    CHECK(resolved && *resolved == "gsk_env override key 1234567890", "keystore: env wins");
    setEnvVar("GROQ_API_KEY", "");
    resolved = resolveGroqApiKey(store);
    CHECK(resolved && *resolved == key, "keystore: empty env falls back to file");
    if (!origCopy.empty()) setEnvVar("GROQ_API_KEY", origCopy.c_str());
    else unsetEnvVar("GROQ_API_KEY");

    CHECK(store.remove() && !store.exists() && !store.load(), "keystore: remove works");
    fs::remove_all(dir, ec);
}

static void testAppPaths() {
    const char* orig = std::getenv("GALILEO_HOME");
    std::string origCopy = orig ? orig : "";
    std::filesystem::path fake =
        std::filesystem::temp_directory_path() / "galileo_home_override";
    setEnvVar("GALILEO_HOME", fake.string().c_str());
    auto home = app_paths::galileoHome();
    CHECK(home == fake, "paths: GALILEO_HOME override wins");
    CHECK(app_paths::modelsDir() == fake / "models", "paths: models dir under home");
    CHECK(app_paths::groqKeyPath() == fake / "groq.key", "paths: key file under home");
    if (!origCopy.empty()) setEnvVar("GALILEO_HOME", origCopy.c_str());
    else unsetEnvVar("GALILEO_HOME");
}

static void testCohereTranscriberErrors() {
    namespace fs = std::filesystem;
    fs::path p = fs::temp_directory_path() / "galileo_no_such_model.onnx";
    std::error_code ec;
    fs::remove(p, ec);
    CohereNanoTranscriber t(p);
    float dummy[4] = {};
    std::string msg;
    bool threw = false;
    try { t.transcribe(dummy, 4, 16000); } catch (const std::exception& e) { threw = true; msg = e.what(); }
    CHECK(threw && msg.find("download-model") != std::string::npos,
          "cohere: missing model points at setup command");
    { std::ofstream out(p); out << "x"; }
    msg.clear(); threw = false;
    try { t.transcribe(dummy, 4, 16000); } catch (const std::exception& e) { threw = true; msg = e.what(); }
    CHECK(threw && msg.find("ONNX") != std::string::npos,
          "cohere: present model without ONNX build explains itself");
    fs::remove(p, ec);
}




static void testAudioCaptureGraceful() {
    // No microphone in CI/sandbox: enumeration must not crash/hang, and
    // a bounded capture attempt must fail loudly (never fake success).
    auto devices = AudioCapture::listInputDevices();
    (void)devices;
    AudioCapture ac;
    EnergyVad vad;
    auto r = ac.captureUntilSilence(vad, 1);
    CHECK(!r.ok && !r.error.empty(),
          "capture: no-device/silence fails loudly with a reason");
}

static void testCohereOnnxIfAvailable() {
#if defined(GALILEO_HAVE_ONNX) || defined(GALILEO_HAVE_ONNX_DYNAMIC)
    const char* p = std::getenv("GALILEO_TEST_ONNX");
    if (p && *p) {
        CohereNanoTranscriber t(p);
        float two[4] = {2.f, 2.f, 2.f, 2.f};
        float one[4] = {1.f, 1.f, 1.f, 1.f};
        std::string a = t.transcribe(two, 4, 16000);
        std::string m1 = "onnx: mean=2 -> token id 2 -> 'submit' (got: " + a + ")";
        CHECK(a == "submit", m1.c_str());
        std::string b = t.transcribe(one, 4, 16000);
        std::string m2 = "onnx: mean=1 -> token id 1 -> 'click' (got: " + b + ")";
        CHECK(b == "click", m2.c_str());
    }
#endif
}

static void testEmbeddedDemo() {
    std::string out = runEmbeddedDemo();
    CHECK(out.find("local rule, no brain") != std::string::npos,
          "demo: rule scenario present");
    CHECK(out.find("confirmation denied") != std::string::npos,
          "demo: destructive-denied scenario present");
    CHECK(out.find("brain calls: 0") != std::string::npos,
          "demo: rule path uses zero brain calls");
}

static void testModelDiscovery() {
    namespace fs = std::filesystem;
    fs::path root = fs::temp_directory_path() / "galileo_test_discovery";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::path home = root / "galileo_home";
    fs::path profile = root / "profile";
    fs::path dlDir = profile / "Downloads";
    fs::path hfDir = profile / ".cache" / "huggingface" / "hub" /
                     "models--gn64--cohere-transcribe-2-nano-onnx-int8" /
                     "snapshots" / "rev123";
    fs::create_directories(dlDir);
    fs::create_directories(hfDir);
    const std::string fname = ModelManager::defaultFileName();
    fs::path dlFile = dlDir / fname;
    fs::path hfFile = hfDir / fname;
    { std::ofstream out(dlFile); out << "downloads-copy"; }
    { std::ofstream out(hfFile); out << "hf-cache-copy"; }
    // A non-Cohere repo's onnx must NOT be picked up.
    fs::path otherDir = profile / ".cache" / "huggingface" / "hub" /
                        "models--someone--other-model" / "snapshots" / "r1";
    fs::create_directories(otherDir);
    { std::ofstream out(otherDir / "something-else.onnx"); out << "nope"; }

    // Save + override envs (discovery reads them on every call).
    struct EnvGuard {
        const char* name; std::string orig; bool had;
        EnvGuard(const char* n) : name(n), had(std::getenv(n) != nullptr) {
            if (had) orig = std::getenv(n);
        }
        ~EnvGuard() { if (had) setEnvVar(name, orig.c_str()); else unsetEnvVar(name); }
    };
    EnvGuard g1("GALILEO_HOME"), g2("HOME"), g3("USERPROFILE"),
        g4("GALILEO_MODEL_PATH"), g5("LOCALAPPDATA");
    setEnvVar("GALILEO_HOME", home.string().c_str());
    setEnvVar("HOME", profile.string().c_str());
    setEnvVar("USERPROFILE", profile.string().c_str());
    unsetEnvVar("LOCALAPPDATA");
    // Env points at the Downloads copy: dedup must keep exactly one entry.
    setEnvVar("GALILEO_MODEL_PATH", dlFile.string().c_str());

    ModelManager mm(home / "models");
    auto found = mm.discover();
    int dlCount = 0;
    bool sawHf = false, sawOther = false, sawStandard = false;
    for (auto& d : found) {
        if (d.path == dlFile) ++dlCount;
        if (d.path == hfFile && d.source == "Hugging Face cache") sawHf = true;
        if (d.path.filename() == "something-else.onnx") sawOther = true;
        if (d.standardLocation) sawStandard = true;
    }
    CHECK(dlCount == 1, "discovery: env/Downloads duplicate deduped to one");
    CHECK(sawHf, "discovery: Hugging Face cache copy found");
    CHECK(!sawOther, "discovery: unrelated HF repo ignored");
    CHECK(!sawStandard, "discovery: standard folder empty -> not listed");

    fs::create_directories(home / "models");
    { std::ofstream out(home / "models" / fname); out << "installed"; }
    found = mm.discover();
    sawStandard = false;
    for (auto& d : found)
        if (d.standardLocation && d.path == home / "models" / fname)
            sawStandard = true;
    CHECK(sawStandard, "discovery: installed standard copy flagged standard");
    fs::remove_all(root, ec);
}

static void testPrewarm() {
    Orchestrator orch;
    UiSnapshot snap = baseSnap();
    orch.prewarm(snap, "xyzzy widget");
    MemoryOsAgent os(snap);
    MockBrain brain({Action::done("prewarmed")});
    auto rep = orch.run("xyzzy widget please", brain, os);
    bool cached = false;
    for (auto& t : rep.timings) if (t.stage == "screen_cached") cached = true;
    CHECK(rep.completed && cached, "prewarmed screen reused on final transcript");
}

int main() {
    testJson();
    testCompression();
    testRulePaths();
    testBrainPaths();
    testStaleRecovery();
    testVerifyFailure();
    testGuards();
    testAudioAndStt();
    testRateLimitHelpers();
    testLadder();
    testGroqFactory();
    testOrchestratorLadder();
    testDecisionCache();
    testMidPlanRules();
    testRetryAfterWaits();
    testDailyBudget();
    testExtraRules();
    testLearnedRules();
    testLearnedPersistence();
    testDelegateMemo();
    testAdaptiveCompression();
    testDeltaScreen();
    testBatchActions();
    testNegativeMemo();
    testRuleExpansion();
    testSha256();
    testModelDownload();
    testGroqKeyStore();
    testAppPaths();
    testCohereTranscriberErrors();
    testModelDiscovery();
    testEmbeddedDemo();
    testAudioCaptureGraceful();
    testCohereOnnxIfAvailable();
    testPrewarm();
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
