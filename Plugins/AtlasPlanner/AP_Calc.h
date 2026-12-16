// AP_Calc.h — offline Rite-of-the-Nameless reward prediction.
//
// The game's foretold reward for a Rite-line map is a pure function of
// (lineSeed, a3, a4) over the 67-row RitualAtlasLineMods pool and the live
// eligibility weights (AtlasService::Weights). This is a standalone port of
// the WELL512-style calculator used by the POEFixer reference plugin
// ForetoldRewards; the row labels/default planner weights come from the
// Atlas2 ritual pool so the reward-weight table stays compatible with Atlas2.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AtlasPlanner {

struct CalcPoolRow {
    int32_t weight;
    int32_t condKey;
    int32_t rewardStatRid;
    const char* id;
    const char* label;
};

#include "AP_CalcRows.inc"

constexpr int kWeightCapKey = 26245;    // map_ritual_rite_additional_maps (row + 1)
constexpr int kCompoundKey  = 26246;    // map_ritual_rite_additional_modifier_chance_%
constexpr uint32_t kGateSeed4 = 0x91DA3AD9u;

inline size_t PoolCount() { return sizeof(kPool) / sizeof(kPool[0]); }

// 4-word WELL512-style state. Unsigned wrapping matches the game.
struct CalcWell {
    uint32_t w[4];
    uint32_t step() {
        uint32_t s1 = w[0], s2 = w[1], s3 = w[2], s4 = w[3];
        w[0] = s2;
        uint32_t v9  = s3 ^ s2 ^ (s1 & 0x7FFFFFFFu);
        uint32_t v10 = (s4 << 1) ^ s4;
        uint32_t v11 = v10 ^ v9 ^ (v9 >> 1);
        w[3] = v11;
        uint32_t v12 = (v11 & 1u) ? 0xFFFFFFFFu : 0u;
        w[1] = s3 ^ (v12 & 0x8F7011EEu);
        uint32_t v13 = v10 ^ (v11 << 10) ^ (v12 & 0xFC78FF1Fu);
        w[2] = v13;
        uint32_t sum  = s2 + (v13 >> 8);
        uint32_t term = (sum & 1u) ? 0x3793FDFFu : 0u;
        return v11 ^ sum ^ term;
    }
};

inline CalcWell CalcSeedInit(uint32_t lineSeed, uint32_t a3, uint32_t a4, uint32_t count) {
    const uint32_t seed[4] = { lineSeed, a3, a4, count };
    uint32_t W[4] = { 0x40336052u, 0xCFA3723Cu, 0x3CAC5F71u, 0x3793FDFFu };
    int k = 1;
    for (int it = 0; it < 7; ++it) {
        int m1 = (k + 1) & 3, m2 = (k + 2) & 3, m3 = (k + 3) & 3;
        uint32_t v8 = W[m1];
        uint32_t tmp = W[k] ^ W[m3] ^ v8;
        uint32_t v10 = 1664525u * (tmp ^ (tmp >> 27));
        W[m1] = v8 + v10;
        uint32_t t = (uint32_t)k + ((it < 4) ? seed[it] : 0u) + v10;
        W[m2] += t;
        W[k] = t;
        k = m1;
    }
    for (int it = 0; it < 4; ++it) {
        int m1 = (k + 1) & 3, m2 = (k + 2) & 3, m3 = (k + 3) & 3;
        uint32_t v19 = W[m1];
        uint32_t s = W[k] + v19 + W[m3];
        uint32_t p = 1566083941u * (s ^ (s >> 27));
        uint32_t v22 = p - (uint32_t)k;
        W[m1] = p ^ v19;
        W[m2] ^= v22;
        W[k] = v22;
        k = m1;
    }
    CalcWell wl{ { W[0], W[1], W[2], W[3] } };
    for (int i = 0; i < 8; ++i) wl.step();
    return wl;
}

inline uint32_t CalcDrawB(CalcWell& W, uint32_t range) {
    if (range <= 1) return 0;
    const uint32_t q = 0xFFFFFFFFu / range;
    const uint32_t rem = 0xFFFFFFFFu % range;
    for (;;) {
        uint32_t v = W.step();
        if (rem == range - 1 || v < q * range) return v % range;
    }
}

class RewardCalc {
public:
    void SetWeights(std::map<int32_t, int32_t> v57) { m_v57 = std::move(v57); }

    int32_t Lookup(int32_t key) const {
        auto it = m_v57.find(key);
        return it == m_v57.end() ? 0 : it->second;
    }

    // Reward labels for (lineSeed, a3, a4): 1 entry, or 2 when the compound
    // gate fires. Labels are the Atlas2 ritual-row texts, so the reward-weight
    // table and route sorting agree with the old Atlas2 planner.
    std::vector<std::string> ComputeLabels(uint32_t lineSeed, int a3, int a4) const {
        std::vector<std::string> out;
        const CalcPoolRow* pool = kPool;
        int r0 = PickRow(pool, lineSeed, (uint32_t)a3, (uint32_t)a4, 0u, -1);
        if (r0 < 0) return out;
        out.emplace_back(pool[r0].label);

        int32_t chance = Lookup(kCompoundKey);
        if (chance > 0) {
            bool second = (chance >= 100);
            if (!second) {
                CalcWell g = CalcSeedInit(lineSeed, (uint32_t)a3, (uint32_t)a4, kGateSeed4);
                second = ((int32_t)CalcDrawB(g, 100) < chance);
            }
            if (second) {
                int r1 = PickRow(pool, lineSeed, (uint32_t)a3, (uint32_t)a4, 1u,
                                 pool[r0].rewardStatRid);
                if (r1 >= 0) out.emplace_back(pool[r1].label);
            }
        }
        return out;
    }

private:
    int PickRow(const CalcPoolRow* pool, uint32_t lineSeed, uint32_t a3, uint32_t a4,
                uint32_t count, int32_t excludedStatRid) const {
        CalcWell W = CalcSeedInit(lineSeed, a3, a4, count);
        uint32_t total = 0;
        int sel = -1;
        for (size_t i = 0; i < PoolCount(); ++i) {
            const CalcPoolRow& r = pool[i];
            if (excludedStatRid >= 0 && r.rewardStatRid == excludedStatRid) continue;
            if (r.weight <= 0) continue;
            bool eligible = (r.condKey == 0) || (Lookup(r.condKey) != 0);
            if (!eligible) continue;
            total += (uint32_t)r.weight;
            if (CalcDrawB(W, total) < (uint32_t)r.weight) sel = (int)i;
        }
        return sel;
    }

    std::map<int32_t, int32_t> m_v57;
};

// A plan step: labels of the primary and optional compound reward.
struct StepRewards {
    std::string first;
    std::string second;
    bool empty() const { return first.empty(); }
    std::string combined() const {
        return second.empty() ? first : first + " + " + second;
    }
};

} // namespace AtlasPlanner
