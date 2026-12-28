// GalileoX1 local-workload benchmark — C++ (g++ -O3).
//
// One iteration = one "complex local step" of the agent pipeline:
//   1. Energy-VAD scan of 5 s @ 16 kHz audio (80 000 samples, 500 frames)
//   2. Rank + compress a 2 000-node UI tree (filter interactive/enabled/
//      on-screen, keyword-score, sort, top-40 prompt build, token estimate)
//   3. Keyword fuzzy-match over all node names (6 keywords x 2 000 nodes)
//   4. Parse a canned Groq-style action JSON, expand macro -> primitive steps
//   5. Snapshot verification diff (2 000 name compares vs mutated copy)
// Identical spec: bench/node/bench.mjs, bench/python/bench.py.
// Excluded (identical in every language, hardware/network-bound): ONNX STT
// inference, Groq round-trip, real UIA/AX tree walk, OS input injection.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

struct Lcg {
    uint32_t s;
    explicit Lcg(uint32_t seed) : s(seed) {}
    uint32_t next() { s = (s * 1103515245u + 12345u) & 0x7fffffffu; return s; }
};

struct Node {
    int id, role;
    std::string name;
    bool enabled, offscreen;
};

static const char* kRoles[10] = {"button","textbox","link","text","image",
                                 "checkbox","combobox","menuitem","pane","group"};
static const bool kInteractive[10] = {true,true,true,false,false,true,true,true,false,false};
static const char* kWords[20] = {"invoice","total","pay","submit","email","download",
                                 "settings","profile","search","home","billing",
                                 "report","export","delete","cancel","save",
                                 "user","password","file","folder"};
static const char* kKeywords[6] = {"invoice","total","pay","submit","email","download"};
static const char* kActionJson =
    "{\"tool\":\"click\",\"id\":17,\"text\":\"Invoice total $4,200 pay now\"}";

int main(int argc, char** argv) {
    const int iters = argc > 1 ? std::atoi(argv[1]) : 5000;
    const int nNodes = 2000, nSamples = 80000, frameLen = 160;

    // --- prebuild tree (identical LCG consumption in all 3 ports) ---
    std::vector<Node> nodes;
    nodes.reserve(nNodes);
    Lcg rng(12345);
    for (int i = 0; i < nNodes; i++) {
        int role = (int)(rng.next() % 10);
        std::string name = std::string(kWords[rng.next() % 20]) + " " +
                           kWords[rng.next() % 20] + " " + std::to_string(i % 97);
        bool enabled = (rng.next() % 7) != 0;
        bool offscreen = (rng.next() % 11) == 0;
        nodes.push_back({i + 1, role, name, enabled, offscreen});
    }
    std::vector<std::string> mutated;
    mutated.reserve(nNodes);
    for (auto& n : nodes) mutated.push_back(n.name);
    mutated[1777] = "changed1777"; // one node changed between observations

    // --- prebuild 5 s audio: speech bursts 25 frames on / 25 off ---
    std::vector<float> audio(nSamples);
    Lcg arng(999);
    for (int i = 0; i < nSamples; i++) {
        float v = (arng.next() % 1000) / 1000.0f;
        audio[i] = ((i / frameLen) % 50) < 25 ? 0.4f * v : 0.002f * v;
    }

    long long sink = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < iters; it++) {
        // 1. VAD scan
        int lastSpeech = -1;
        for (int f = 0; f < nSamples / frameLen; f++) {
            double sum = 0;
            const float* p = &audio[f * frameLen];
            for (int j = 0; j < frameLen; j++) sum += (double)p[j] * p[j];
            if (std::sqrt(sum / frameLen) > 0.02) lastSpeech = f;
        }

        // 2. Rank + compress
        std::vector<std::pair<int,int>> scored; // (score, node index)
        scored.reserve(nodes.size());
        for (int i = 0; i < nNodes; i++) {
            const Node& n = nodes[i];
            if (!n.enabled || n.offscreen || !kInteractive[n.role]) continue;
            int score = 0;
            for (auto kw : kKeywords)
                if (n.name.find(kw) != std::string::npos) score++;
            scored.emplace_back(score, i);
        }
        std::sort(scored.begin(), scored.end(), [&](const auto& a, const auto& b){
            return a.first != b.first ? a.first > b.first
                                      : nodes[a.second].id < nodes[b.second].id;
        });
        std::string prompt;
        prompt.reserve(1024);
        int take = std::min<int>(40, (int)scored.size());
        for (int k = 0; k < take; k++) {
            const Node& n = nodes[scored[k].second];
            prompt += "#" + std::to_string(n.id) + " [" + kRoles[n.role] + "] " +
                      n.name.substr(0, 40) + "\n";
        }
        long long tokens = ((long long)prompt.size() + 3) / 4;

        // 3. Fuzzy match: first node naming each keyword
        long long fuzzy = 0;
        for (auto kw : kKeywords)
            for (auto& n : nodes)
                if (n.name.find(kw) != std::string::npos) { fuzzy += n.id; break; }

        // 4. Parse action JSON (hand scan — no JSON lib in stdlib) + macro expand
        std::string js = kActionJson;
        size_t tp = js.find("\"tool\":\"") + 8;
        std::string tool = js.substr(tp, js.find('"', tp) - tp);
        long parsedId = std::stol(js.substr(js.find("\"id\":") + 5));
        size_t xp = js.find("\"text\":\"") + 8;
        long textLen = (long)(js.find('"', xp) - xp);
        int steps = (tool == "click") ? 3 : (tool == "open_url") ? 4 : 1;

        // 5. Verification diff
        int diff = 0;
        for (int i = 0; i < nNodes; i++)
            if (nodes[i].name != mutated[i]) diff++;

        sink += lastSpeech + tokens + fuzzy + parsedId + textLen + steps +
                diff * 1000 + (long long)prompt.size();
    }
    double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
    std::printf("cpp    iters=%d total=%.2fms per_iter=%.3fms/%.1fus sink=%lld\n",
                iters, ms, ms / iters, ms * 1000.0 / iters, sink);
    return 0;
}
