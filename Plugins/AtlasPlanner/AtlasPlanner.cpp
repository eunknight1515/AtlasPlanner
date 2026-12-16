// AtlasPlanner — POE2Fixer plugin.
//
// Extracted from the Atlas2 plugin's "Player hideouts" and "Ritual atlas routes"
// sections:
//   * Player hideouts: read the game's PlayerAtlasHideout record for loaded
//     atlas nodes, group hideouts by reward, and draw a route from the nearest
//     accessible map to a selected hideout.
//   * Ritual routes: predict Rite modifiers for the active Rite line, enumerate
//     complete Rite routes, sort them by Atlas2-style reward weights, and draw
//     the selected routes over the atlas.
//
// The ritual reward calculator is the same offline WELL512/eligibility-weight
// algorithm used by the public POEFixer ForetoldRewards reference plugin; the
// reward labels and default weights are the Atlas2 RitualAtlasLineMods rows.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PLUGIN_EXPORTS
#define PLUGIN_EXPORTS
#endif

#include "../../POEFixer/plugin_sdk/PluginSDK.h"
#include "../../POEFixer/imgui/imgui.h"
#include "../../POEFixer/plugin_sdk/PluginInfoWindow.h"
#include "AP_Calc.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace PluginSDK;
using namespace AtlasPlanner;

namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

constexpr uint32_t kMarkerNonReward = 0x47Bu;
constexpr uint32_t kFlagAccessible = 1u;
constexpr uint32_t kFlagCompleted = 2u;

// Raw Atlas-node offsets mirrored from GameHelper's GameOffsets. These are
// only used for the player-hideout record; the atlas graph itself comes from
// the host AtlasService.
constexpr uintptr_t kAtlasNodeDataOffset = 0x60;
constexpr uintptr_t kAtlasMapDataOffset = 0x2B0;
constexpr uintptr_t kAtlasPlayerHideoutOffset = 0x3D8;
constexpr uintptr_t kAtlasHideoutRewardRowOffset = 0x20;
constexpr uintptr_t kAtlasHideoutRewardKeyOffset = 0x08;
constexpr uintptr_t kAtlasHideoutRewardNameOffset = 0x1E;

struct Grid {
    int x = 0;
    int y = 0;
    bool operator==(const Grid& o) const { return x == o.x && y == o.y; }
};

inline uint64_t GridKey(int x, int y) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) |
           static_cast<uint32_t>(y);
}
inline uint64_t GridKey(const Grid& g) { return GridKey(g.x, g.y); }
inline Grid GridFromKey(uint64_t k) {
    return Grid{ static_cast<int32_t>(k >> 32), static_cast<int32_t>(k & 0xFFFFFFFFu) };
}

inline bool SameGridVec(const std::vector<Grid>& a, const std::vector<Grid>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].x != b[i].x || a[i].y != b[i].y) return false;
    return true;
}

inline int FoldByte(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
}
inline bool LessCI(const std::string& a, const std::string& b) {
    size_t n = (std::min)(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        int ca = FoldByte(static_cast<unsigned char>(a[i]));
        int cb = FoldByte(static_cast<unsigned char>(b[i]));
        if (ca != cb) return ca < cb;
    }
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
}
inline std::string AsciiLower(std::string s) {
    for (char& c : s) c = static_cast<char>(FoldByte(static_cast<unsigned char>(c)));
    return s;
}
inline bool ContainsCI(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    return AsciiLower(haystack).find(AsciiLower(needle)) != std::string::npos;
}

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                  nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                          s.data(), n, nullptr, nullptr);
    return s;
}

inline bool IsPlausibleInternalId(const std::string& s) {
    if (s.size() < 3 || s.size() > 100) return false;
    for (unsigned char c : s) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '.';
        if (!ok) return false;
    }
    return true;
}
inline bool EqualsCI(const std::string& a, const char* b) {
    if (!b) return false;
    std::string bb(b);
    return a.size() == bb.size() && AsciiLower(a) == AsciiLower(bb);
}

inline double ElapsedSeconds(TimePoint t) {
    return std::chrono::duration_cast<std::chrono::duration<double>>(
               Clock::now() - t).count();
}

inline void HashMix(uint64_t& h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
    h ^= h >> 29;
}

inline bool FitLinear(const std::vector<double>& g, const std::vector<double>& s,
                      double& m, double& c, double& maxResidual) {
    const size_t n = g.size();
    if (n < 2 || s.size() != n) return false;
    double sg = 0, ss = 0, sgg = 0, sgs = 0;
    for (size_t i = 0; i < n; ++i) {
        sg += g[i]; ss += s[i]; sgg += g[i] * g[i]; sgs += g[i] * s[i];
    }
    const double denom = static_cast<double>(n) * sgg - sg * sg;
    if (denom > -1e-9 && denom < 1e-9) return false;
    m = (static_cast<double>(n) * sgs - sg * ss) / denom;
    c = (ss - m * sg) / static_cast<double>(n);
    maxResidual = 0;
    for (size_t i = 0; i < n; ++i) {
        double r = std::fabs((m * g[i] + c) - s[i]);
        if (r > maxResidual) maxResidual = r;
    }
    return true;
}

inline std::string TimestampNow() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[64] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

struct AtlasNodeRow {
    Grid grid;
    uintptr_t ui = 0;
    uintptr_t extra = 0;
    uint32_t marker = 0;
    uint32_t flags = 0;
    int mapState = 0;
};

struct Hideout {
    Grid grid;
    std::string owner;
    std::string reward;
    std::vector<Grid> path;   // accessible map -> ... -> hideout
    int hops = -1;
};

struct Chain {
    std::string key;
    std::vector<Grid> nodes;           // start/frontier + future maps
    std::vector<StepRewards> rewards;  // one per nodes[1..]
    std::string pathLine;
    std::string modsLine;
    long long weight = 0;
};

inline ImU32 PaletteColor(int slot) {
    static const ImU32 kColors[] = {
        IM_COL32(255, 217, 51, 255),
        IM_COL32(102, 204, 255, 255),
        IM_COL32(102, 235, 128, 255),
        IM_COL32(255, 107, 214, 255),
        IM_COL32(255, 153, 51, 255),
        IM_COL32(204, 179, 255, 255),
    };
    const int n = static_cast<int>(sizeof(kColors) / sizeof(kColors[0]));
    if (slot < 0) slot = -slot;
    return kColors[slot % n];
}

inline ImVec4 PaletteColorVec(int slot) {
    ImU32 c = PaletteColor(slot);
    return ImGui::ColorConvertU32ToFloat4(c);
}

// Draw a small label chip above a map node. The chip has a one-pixel border
// and is centered horizontally on the node.
inline void DrawNodeChip(ImDrawList* dl, const ImVec2& center, const ImVec2& halfSize,
                         const std::string& text, ImU32 bg, ImU32 border, ImU32 textCol) {
    if (text.empty()) return;
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
    const float pad = 4.0f;
    ImVec2 p0(center.x - ts.x * 0.5f - pad,
              center.y - halfSize.y - ts.y - pad * 2.0f - 6.0f);
    ImVec2 p1(ts.x + pad * 2.0f, ts.y + pad * 2.0f);
    p0.y = (p0.y < 2.0f) ? (center.y + halfSize.y + 6.0f) : p0.y;
    dl->AddRectFilled(p0, ImVec2(p0.x + p1.x, p0.y + p1.y), bg, 3.0f);
    dl->AddRect(p0, ImVec2(p0.x + p1.x, p0.y + p1.y), border, 3.0f, 0, 1.0f);
    dl->AddText(ImVec2(p0.x + pad, p0.y + pad), textCol, text.c_str());
}

} // namespace

class AtlasPlannerPlugin : public PluginSDK::Plugin {
public:
    const char* GetName() const override { return "Atlas Planner"; }

    bool WantsOverlay() const override {
        return m_showHideoutWindow || m_showHideoutLabels ||
               m_showRitualPlanner || m_showRitualPrediction;
    }

    void OnEnable(bool) override {
        BuildRewardOptions();
        const bool hadSettings = LoadSettings();
        BindImGui();
        if (!hadSettings) SaveSettings();
        SyncDiag();
        DiagLine("AtlasPlanner enabled");
        ctx()->Log.Info("AtlasPlanner enabled");
    }

    void OnDisable() override {
        SaveSettings();
        CloseDiag();
        if (ctx()) ctx()->Log.Info("AtlasPlanner disabled");
    }

    void SaveSettings() override {
        std::error_code ec;
        const std::filesystem::path dir = DirectoryPath() / "config";
        std::filesystem::create_directories(dir, ec);
        std::ofstream f(dir / "settings.txt", std::ios::binary);
        if (!f.is_open()) return;

        f << "Version=1\n";
        f << "ShowHideoutWindow=" << (m_showHideoutWindow ? 1 : 0) << "\n";
        f << "ShowHideoutLabels=" << (m_showHideoutLabels ? 1 : 0) << "\n";
        f << "ShowRitualPrediction=" << (m_showRitualPrediction ? 1 : 0) << "\n";
        f << "ShowRitualPlanner=" << (m_showRitualPlanner ? 1 : 0) << "\n";
        f << "LogPlannerDiag=" << (m_logPlannerDiag ? 1 : 0) << "\n";
        f << "Filter=" << JoinTokens(m_filter, '|') << "\n";
        for (const auto& [label, value] : m_userWeights) {
            f << "Weight|" << label << "|" << value << "\n";
        }
        m_settingsDirty = false;
    }

    void DrawSettings() override {
        BindImGui();
        bool changed = false;

        ImGui::SeparatorText("玩家藏身處");
        if (ImGui::Checkbox("顯示藏身處獎勵視窗", &m_showHideoutWindow)) changed = true;
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("依獎勵分組顯示已載入的玩家藏身處。選擇一個藏身處，即可畫出從最近可進入地圖出發的路線。");
        }
        if (ImGui::Checkbox("在藏身處上顯示獎勵標籤", &m_showHideoutLabels)) changed = true;
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("在藏身處節點上方顯示獎勵名稱。");
        }

        if (ImGui::TreeNodeEx("祭祀輿圖路線", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::Checkbox("預測祭祀詞綴", &m_showRitualPrediction)) {
                changed = true;
                m_lastPredictionSignature = 0;
                m_predictionValid = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("在祭祀線模式中預測可到達節點的祭祀詞綴。");
            }
            if (ImGui::Checkbox("君王之首路線規劃器", &m_showRitualPlanner)) {
                changed = true;
                m_plannerDirty = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("列出並標示祭祀路線與預測獎勵；路線依獎勵權重排序。");
            }
            if (m_showRitualPlanner) {
                ImGui::SameLine();
                if (ImGui::Checkbox("顯示診斷（寫檔＋console）", &m_logPlannerDiag)) changed = true;
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("記錄祭祀路線狀態、藏身處掃描與規劃器重建摘要到 Plugins/AtlasPlanner/config/atlasplanner_planner_diag.log，並同步寫入 Fixer 記錄。");
                }
                if (DrawRewardWeightsTable()) changed = true;
            }
            ImGui::TreePop();
        }

        if (changed) {
            m_settingsDirty = true;
            SyncDiag();
            SaveSettings();
        } else {
            SyncDiag();
        }
    }

    void DrawUI() override {
        BindImGui();
        if (!ctx() || !ctx()->ImGuiContext) return;
        try {
            UpdateAtlas();

            if (!m_atlasOpen) {
                m_predictions.clear();
                m_lastPredictionSignature = 0;
                m_predictionValid = false;
                return;
            }

            RefreshTransform();
            UpdatePredictions();
            if (m_showRitualPlanner && m_weightsSortedVersion != m_weightsVersion) {
                SortChains();
            }

            ImDrawList* dl = ImGui::GetForegroundDrawList();
            DrawHideoutRoute(dl);
            DrawHideoutLabels(dl);
            DrawPredictionLabels(dl);
            DrawPlannerOverlay(dl);

            {
                const bool wasOpen = m_showHideoutWindow;
                if (m_showHideoutWindow) {
                    PluginSDK::InfoWindowOptions o;
                    o.id = "hideout";
                    o.title = "藏身處獎勵";
                    o.defaultPos = ImVec2(60.0f, 160.0f);
                    o.defaultSize = ImVec2(470.0f, 390.0f);
                    ImGui::SetNextWindowBgAlpha(0.93f);
                    {
                        PluginSDK::InfoWindow window(ctx()->Overlay, o, &m_showHideoutWindow);
                        if (window) DrawHideoutWindowBody();
                    }
                    if (wasOpen != m_showHideoutWindow) m_settingsDirty = true;
                }
            }

            {
                const bool wasOpen = m_showRitualPlanner;
                if (m_showRitualPlanner) {
                    PluginSDK::InfoWindowOptions o;
                    o.id = "planner";
                    o.title = "君王之首路線規劃器";
                    o.defaultPos = ImVec2(540.0f, 120.0f);
                    o.defaultSize = ImVec2(760.0f, 500.0f);
                    ImGui::SetNextWindowBgAlpha(0.93f);
                    {
                        PluginSDK::InfoWindow window(ctx()->Overlay, o, &m_showRitualPlanner);
                        if (window) DrawPlannerWindowBody();
                    }
                    if (wasOpen != m_showRitualPlanner) {
                        m_settingsDirty = true;
                        m_plannerDirty = true;
                    }
                }
            }

            if (m_settingsDirty) SaveSettings();
        } catch (const std::exception& e) {
            ctx()->Log.Error((std::string("AtlasPlanner exception: ") + e.what()).c_str());
        } catch (...) {
            ctx()->Log.Error("AtlasPlanner unknown exception");
        }
    }

private:
    // ---------------------------------------------------------------------
    // Settings helpers
    // ---------------------------------------------------------------------
    static std::string JoinTokens(const std::set<std::string>& tokens, char sep) {
        std::string out;
        bool first = true;
        for (const std::string& t : tokens) {
            if (!first) out.push_back(sep);
            out += t;
            first = false;
        }
        return out;
    }

    static std::vector<std::string> SplitTokens(const std::string& s, char sep) {
        std::vector<std::string> out;
        size_t start = 0;
        while (start <= s.size()) {
            size_t pos = s.find(sep, start);
            if (pos == std::string::npos) pos = s.size();
            std::string part = s.substr(start, pos - start);
            while (!part.empty() && (part.back() == '\r' || part.back() == '\n')) part.pop_back();
            if (!part.empty()) out.push_back(part);
            if (pos == s.size()) break;
            start = pos + 1;
        }
        return out;
    }

    std::filesystem::path ConfigDir() const {
        return DirectoryPath() / "config";
    }

    void BuildRewardOptions() {
        std::set<std::string> uniq;
        for (size_t i = 0; i < PoolCount(); ++i) {
            if (kPool[i].weight > 0 && kPool[i].label && kPool[i].label[0]) {
                uniq.insert(kPool[i].label);
            }
        }
        m_rewardOptions.assign(uniq.begin(), uniq.end());
        std::sort(m_rewardOptions.begin(), m_rewardOptions.end(), LessCI);

        m_userWeights.clear();
        m_rewardWeightOrder.clear();
        for (const auto& [label, value] : kDefaultWeights) {
            m_userWeights[label] = value;
        }
        for (const std::string& label : m_rewardOptions) {
            if (!m_userWeights.count(label)) m_userWeights[label] = 0;
        }
        // Keep a stable pool order for the weights table: one entry per unique
        // label in first-seen pool order.
        std::set<std::string> seen;
        for (size_t i = 0; i < PoolCount(); ++i) {
            if (kPool[i].weight <= 0 || !kPool[i].label) continue;
            std::string label = kPool[i].label;
            if (seen.insert(label).second) m_rewardWeightOrder.push_back(label);
        }
    }

    bool LoadSettings() {
        std::error_code ec;
        const std::filesystem::path path = ConfigDir() / "settings.txt";
        if (!std::filesystem::exists(path, ec)) return false;
        std::ifstream f(path, std::ios::binary);
        if (!f.is_open()) return false;

        std::string line;
        bool firstLine = true;
        while (std::getline(f, line)) {
            if (firstLine) {
                firstLine = false;
                if (line.size() >= 3 &&
                    static_cast<unsigned char>(line[0]) == 0xEF &&
                    static_cast<unsigned char>(line[1]) == 0xBB &&
                    static_cast<unsigned char>(line[2]) == 0xBF) {
                    line.erase(0, 3);
                }
            }
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;

            if (line.rfind("Weight|", 0) == 0) {
                size_t p1 = line.find('|');
                size_t p2 = line.rfind('|');
                if (p2 != std::string::npos && p2 > p1 + 1) {
                    std::string label = line.substr(p1 + 1, p2 - p1 - 1);
                    std::string val = line.substr(p2 + 1);
                    try {
                        m_userWeights[label] = std::stoi(val);
                    } catch (...) {}
                }
                continue;
            }

            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = line.substr(0, eq);
            const std::string val = line.substr(eq + 1);
            auto asBool = [&](const std::string& v) {
                return v == "1" || v == "true" || v == "True" || v == "TRUE";
            };
            if (key == "ShowHideoutWindow") m_showHideoutWindow = asBool(val);
            else if (key == "ShowHideoutLabels") m_showHideoutLabels = asBool(val);
            else if (key == "ShowRitualPrediction") m_showRitualPrediction = asBool(val);
            else if (key == "ShowRitualPlanner") m_showRitualPlanner = asBool(val);
            else if (key == "LogPlannerDiag") m_logPlannerDiag = asBool(val);
            else if (key == "Filter") {
                m_filter.clear();
                for (const std::string& t : SplitTokens(val, '|')) m_filter.insert(t);
            }
        }
        return true;
    }

    void BindImGui() const {
        if (ctx() && ctx()->ImGuiContext) {
            ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx()->ImGuiContext));
        }
    }

    // ---------------------------------------------------------------------
    // Diagnostics
    // ---------------------------------------------------------------------
    void DiagLine(const std::string& text) {
        if (!m_logPlannerDiag) return;
        SyncDiag();
        if (m_diag.is_open()) {
            m_diag << "[" << TimestampNow() << "] " << text << "\n";
            m_diag.flush();
        }
        if (ctx()) {
            const std::string s = "[AtlasPlanner] " + text;
            ctx()->Log.Info(s.c_str());
        }
    }

    void OpenDiag() {
        if (m_diag.is_open()) return;
        std::error_code ec;
        const std::filesystem::path dir = ConfigDir();
        std::filesystem::create_directories(dir, ec);
        const std::filesystem::path path = dir / "atlasplanner_planner_diag.log";
        const bool exists = std::filesystem::exists(path, ec);
        std::error_code fsec;
        const bool empty = !exists || std::filesystem::file_size(path, fsec) == 0;
        m_diag.open(path, std::ios::binary | std::ios::app);
        if (!m_diag.is_open()) return;
        if (empty) m_diag.write("\xEF\xBB\xBF", 3);
        m_diag << "=== AtlasPlanner " << TimestampNow() << " ===\n";
        m_diag.flush();
    }

    void CloseDiag() {
        if (m_diag.is_open()) {
            m_diag << "=== AtlasPlanner disabled " << TimestampNow() << " ===\n";
            m_diag.flush();
            m_diag.close();
        }
    }

    void SyncDiag() {
        if (m_logPlannerDiag && !m_diag.is_open()) OpenDiag();
        else if (!m_logPlannerDiag && m_diag.is_open()) CloseDiag();
    }

    // ---------------------------------------------------------------------
    // Atlas/hideout state
    // ---------------------------------------------------------------------
    const AtlasNodeRow* FindNode(const Grid& g) const {
        auto it = m_nodeIndex.find(GridKey(g));
        if (it == m_nodeIndex.end()) return nullptr;
        return &m_nodes[static_cast<size_t>(it->second)];
    }

    bool IsAccessible(const AtlasNodeRow& n) const {
        return (n.flags & kFlagAccessible) != 0;
    }
    bool IsCompleted(const AtlasNodeRow& n) const {
        return (n.flags & kFlagCompleted) != 0 || (n.mapState & 2) != 0;
    }
    bool IsBlockedForPlanner(const AtlasNodeRow& n) const {
        if (IsCompleted(n)) return true;
        if (n.marker == kMarkerNonReward) return true;
        return m_hideoutGridSet.count(GridKey(n.grid)) != 0;
    }
    bool IsBlockedGrid(const Grid& g) const {
        const AtlasNodeRow* n = FindNode(g);
        if (!n) return false;
        return IsBlockedForPlanner(*n);
    }

    std::string NodeName(const Grid& g) {
        const uint64_t key = GridKey(g);
        auto it = m_nodeNames.find(key);
        if (it != m_nodeNames.end()) return it->second;
        std::string name;
        if (const AtlasNodeRow* n = FindNode(g)) {
            if (n->ui) name = ctx()->Atlas.GetNodeName(n->ui);
        }
        if (name.empty()) {
            char buf[40] = {};
            std::snprintf(buf, sizeof(buf), "(%d,%d)", g.x, g.y);
            name = buf;
        }
        m_nodeNames[key] = name;
        return name;
    }

    const std::vector<Grid>& ConnectionsOf(const Grid& g) const {
        static const std::vector<Grid> empty;
        auto it = m_connections.find(GridKey(g));
        return it == m_connections.end() ? empty : it->second;
    }

    bool HasAtlasNode(const Grid& g) const {
        return m_nodeIndex.find(GridKey(g)) != m_nodeIndex.end();
    }

    // ---------------------------------------------------------------------
    // Atlas update
    // ---------------------------------------------------------------------
    void UpdateAtlas() {
        const double since = ElapsedSeconds(m_lastAtlasUpdate);
        if (since < 0.20) return;
        m_lastAtlasUpdate = Clock::now();

        auto* c = ctx();
        if (!c) return;
        const uintptr_t panel = c->Atlas.GetPanel();
        if (!panel) {
            m_panel = 0;
            m_atlasOpen = false;
            m_nodes.clear();
            m_nodeIndex.clear();
            m_detailByGrid.clear();
            m_connections.clear();
            m_hideouts.clear();
            m_hideoutGridSet.clear();
            m_hasSelectedHideout = false;
            m_chains.clear();
            m_selectedChains.clear();
            m_predictions.clear();
            m_predictionValid = false;
            m_plannerStartCount = 0;
            m_plannerCapped = false;
            m_plannerDirty = true;
            m_routesDirty = true;
            m_stateHashValid = false;
            m_rewardTable.clear();
            m_lineSeed = 0;
            m_pathCap = 0;
            ++m_rewardTableGeneration;
            return;
        }

        const uint32_t seed = c->Atlas.GetLineSeed();
        const std::vector<AtlasGridPoint> rawA = c->Atlas.Selection(0);
        const std::vector<AtlasGridPoint> rawB = c->Atlas.Selection(1);
        std::vector<Grid> newA, newB;
        newA.reserve(rawA.size());
        newB.reserve(rawB.size());
        for (const auto& g : rawA) newA.push_back(Grid{ g.x, g.y });
        for (const auto& g : rawB) newB.push_back(Grid{ g.x, g.y });

        const std::vector<AtlasNode> basic = c->Atlas.Nodes(PSDK_ATLAS_NODE_BASIC);
        if (basic.empty()) {
            m_atlasOpen = false;
            return;
        }

        const bool lineChanged = seed != m_lineSeed;
        const bool selBChanged = !SameGridVec(newB, m_selB);
        const bool selAChanged = !SameGridVec(newA, m_selA);
        const bool countChanged = static_cast<int>(basic.size()) != m_lastBasicCount;

        // Detail reads cost two host calls per node. Refresh them on line /
        // selection changes and every two seconds; BASIC node positions are
        // refreshed every frame, so panning stays responsive.
        bool needDetail = lineChanged || selBChanged || m_detailByGrid.empty() ||
                          ElapsedSeconds(m_lastDetail) > 2.0;
        if (needDetail) {
            std::vector<AtlasNode> det = c->Atlas.Nodes(
                PSDK_ATLAS_NODE_BASIC | PSDK_ATLAS_NODE_RECORD | PSDK_ATLAS_NODE_UISTATE);
            if (!det.empty()) {
                m_detailByGrid.clear();
                for (const auto& n : det) {
                    m_detailByGrid[GridKey(n.gridX, n.gridY)] = n;
                }
                m_lastDetail = Clock::now();
            }
        }

        m_nodes.clear();
        m_nodeIndex.clear();
        m_nodes.reserve(basic.size());
        for (const auto& b : basic) {
            AtlasNodeRow n;
            n.grid = Grid{ b.gridX, b.gridY };
            n.ui = b.uiAddress;
            n.extra = b.extraAddress;
            auto dit = m_detailByGrid.find(GridKey(n.grid));
            if (dit != m_detailByGrid.end()) {
                const AtlasNode& d = dit->second;
                n.extra = d.extraAddress;
                n.marker = d.marker;
                n.flags = d.flags;
                n.mapState = d.mapState;
            }
            m_nodeIndex[GridKey(n.grid)] = static_cast<int>(m_nodes.size());
            m_nodes.push_back(n);
        }

        if (lineChanged || ElapsedSeconds(m_lastConnections) > 1.0) {
            const auto raw = c->Atlas.Connections();
            std::map<uint64_t, std::vector<Grid>> next;
            for (const auto& e : raw) {
                std::vector<Grid> nbs;
                nbs.reserve(e.neighbors.size());
                for (const auto& nb : e.neighbors) {
                    nbs.push_back(Grid{ nb.first, nb.second });
                }
                next[GridKey(e.x, e.y)] = std::move(nbs);
            }
            m_connections.swap(next);
            m_lastConnections = Clock::now();
        }

        if (ElapsedSeconds(m_lastHideoutScan) > 4.0) {
            ScanHideouts();
            m_lastHideoutScan = Clock::now();
        }

        std::map<int, int> statWeights;
        for (const auto& w : c->Atlas.Weights()) statWeights[w.key] += w.value;
        const bool statsChanged = statWeights != m_statWeights;
        int cap = 0;
        if (seed != 0 && !statWeights.empty()) {
            int capValue = 0;
            auto it = statWeights.find(kWeightCapKey);
            if (it != statWeights.end()) capValue = it->second;
            cap = 5 + (std::max)(0, capValue);
            cap = std::clamp(cap, 1, 16);
        }

        const bool tableDirty = lineChanged || statsChanged || cap != m_pathCap ||
            (m_lineSeed == 0 && seed != 0) ||
            (m_rewardTable.empty() && seed != 0 && !statWeights.empty());
        m_lineSeed = seed;
        m_statWeights = std::move(statWeights);
        m_pathCap = cap;
        if (tableDirty) BuildRewardTable();

        m_selA = std::move(newA);
        m_selB = std::move(newB);
        m_panel = panel;
        m_atlasOpen = true;
        m_lastBasicCount = static_cast<int>(basic.size());

        const uint64_t h = ComputeStateHash();
        if (!m_stateHashValid || h != m_lastStateHash) {
            m_lastStateHash = h;
            m_stateHashValid = true;
            m_plannerDirty = true;
            m_routesDirty = true;
        }

        if (m_routesDirty) {
            RebuildHideoutRoutes();
            m_routesDirty = false;
        }

        if (!m_showRitualPlanner) {
            if (!m_chains.empty()) m_chains.clear();
            m_plannerStartCount = 0;
            m_plannerCapped = false;
            m_plannerDirty = true;
        } else if (m_plannerDirty) {
            BuildPlannerChains();
            m_plannerDirty = false;
        }

        if (lineChanged || countChanged) {
            char buf[260] = {};
            std::snprintf(buf, sizeof(buf),
                          "atlas seed=%08X nodes=%d selA=%d selB=%d stats=%d cap=%d",
                          seed, static_cast<int>(m_nodes.size()),
                          static_cast<int>(m_selA.size()), static_cast<int>(m_selB.size()),
                          static_cast<int>(m_statWeights.size()), m_pathCap);
            DiagLine(buf);
        }
        (void)selAChanged;
    }

    // ---------------------------------------------------------------------
    // Reward table
    // ---------------------------------------------------------------------
    void BuildRewardTable() {
        ++m_rewardTableGeneration;
        m_rewardTable.clear();
        if (m_lineSeed == 0 || m_statWeights.empty() || m_pathCap <= 0) {
            m_rewardTableBuilt = false;
            return;
        }
        RewardCalc calc;
        calc.SetWeights(m_statWeights);
        const size_t rows = static_cast<size_t>(m_pathCap) + 1;
        m_rewardTable.assign(rows, std::vector<StepRewards>(5));
        for (int a3 = 1; a3 <= m_pathCap; ++a3) {
            for (int a4 = 0; a4 <= 4; ++a4) {
                std::vector<std::string> labels = calc.ComputeLabels(
                    m_lineSeed, a3, a4);
                if (!labels.empty()) {
                    m_rewardTable[static_cast<size_t>(a3)][static_cast<size_t>(a4)].first = labels[0];
                    if (labels.size() > 1) {
                        m_rewardTable[static_cast<size_t>(a3)][static_cast<size_t>(a4)].second = labels[1];
                    }
                }
            }
        }
        m_rewardTableBuilt = true;
    }

    uint64_t ComputeStateHash() const {
        uint64_t h = 1469598103934665603ull;
        HashMix(h, m_lineSeed);
        HashMix(h, static_cast<uint64_t>(m_pathCap));
        HashMix(h, m_rewardTableGeneration);
        HashMix(h, m_selA.size());
        for (const Grid& g : m_selA) { HashMix(h, static_cast<uint32_t>(g.x)); HashMix(h, static_cast<uint32_t>(g.y)); }
        HashMix(h, 0xA5A5A5A5A5A5A5A5ull);
        HashMix(h, m_selB.size());
        for (const Grid& g : m_selB) { HashMix(h, static_cast<uint32_t>(g.x)); HashMix(h, static_cast<uint32_t>(g.y)); }
        HashMix(h, 0x5A5A5A5A5A5A5A5Aull);

        for (const auto& n : m_nodes) {
            HashMix(h, GridKey(n.grid));
            HashMix(h, n.flags);
            HashMix(h, n.marker);
            HashMix(h, static_cast<uint32_t>(n.mapState));
        }
        HashMix(h, static_cast<uint64_t>(m_nodes.size()));

        std::vector<uint64_t> hideouts;
        hideouts.reserve(m_hideoutGridSet.size());
        for (uint64_t k : m_hideoutGridSet) hideouts.push_back(k);
        std::sort(hideouts.begin(), hideouts.end());
        for (uint64_t k : hideouts) HashMix(h, k);
        HashMix(h, 0x1111222233334444ull);

        for (const auto& [k, nbs] : m_connections) {
            HashMix(h, k);
            HashMix(h, nbs.size());
            for (const Grid& nb : nbs) HashMix(h, GridKey(nb));
        }
        return h;
    }

    // ---------------------------------------------------------------------
    // Hideout scan
    // ---------------------------------------------------------------------
    bool TryReadMapId(uintptr_t ui, std::string& out) const {
        if (!ui) return false;
        const uintptr_t nodeData = ui + kAtlasNodeDataOffset;
        uintptr_t mapData = 0, header = 0, buffer = 0;
        if (!ctx()->Memory.Read(nodeData + kAtlasMapDataOffset, &mapData, sizeof(mapData)) || !mapData) return false;
        if (!ctx()->Memory.Read(mapData, &header, sizeof(header)) || !header) return false;
        if (!ctx()->Memory.Read(header, &buffer, sizeof(buffer)) || !buffer) return false;
        const std::wstring w = ctx()->Memory.ReadWString(buffer);
        if (w.empty() || w.size() > 128) return false;
        out = WideToUtf8(w);
        return !out.empty();
    }

    void ScanHideouts() {
        std::vector<Hideout> found;
        uint64_t previousSelectedKey = m_hasSelectedHideout ? m_hideoutSelectedKey : 0;
        bool selectionStillExists = false;
        int rewardRows = 0, mapMatches = 0, mapOther = 0, mapUnread = 0;

        for (const AtlasNodeRow& n : m_nodes) {
            if (!n.ui) continue;
            uintptr_t rewardRow = 0;
            if (!ctx()->Memory.Read(n.ui + kAtlasPlayerHideoutOffset + kAtlasHideoutRewardRowOffset,
                                    &rewardRow, sizeof(rewardRow)) || !rewardRow) {
                continue;
            }
            ++rewardRows;

            std::string mapId;
            const bool mapRead = TryReadMapId(n.ui, mapId);
            const bool mapPlausible = mapRead && IsPlausibleInternalId(mapId);
            if (mapPlausible) {
                if (EqualsCI(mapId, "PlayerAtlasHideout")) ++mapMatches;
                else { ++mapOther; continue; }
            } else {
                ++mapUnread;
            }

            const std::wstring ownerW = ctx()->Memory.ReadStdWString(n.ui + kAtlasPlayerHideoutOffset);
            if (ownerW.size() > 160) continue;
            int16_t rewardKey = 0;
            uintptr_t rewardNamePtr = 0;
            if (!ctx()->Memory.Read(rewardRow + kAtlasHideoutRewardKeyOffset,
                                    &rewardKey, sizeof(rewardKey))) {
                continue;
            }
            (void)rewardKey;
            if (!ctx()->Memory.Read(rewardRow + kAtlasHideoutRewardNameOffset,
                                    &rewardNamePtr, sizeof(rewardNamePtr)) || !rewardNamePtr) {
                continue;
            }
            const std::wstring rewardW = ctx()->Memory.ReadWString(rewardNamePtr);
            if (rewardW.empty() || rewardW.size() > 160) continue;
            if (!mapPlausible && ownerW.empty()) continue;

            Hideout h;
            h.grid = n.grid;
            h.owner = WideToUtf8(ownerW);
            h.reward = WideToUtf8(rewardW);
            if (h.reward.empty()) continue;
            found.push_back(std::move(h));
        }

        m_hideouts = std::move(found);
        m_hideoutGridSet.clear();
        for (const Hideout& h : m_hideouts) {
            m_hideoutGridSet.insert(GridKey(h.grid));
            if (m_hasSelectedHideout && GridKey(h.grid) == previousSelectedKey) {
                selectionStillExists = true;
            }
        }
        if (m_hasSelectedHideout && !selectionStillExists) {
            m_hasSelectedHideout = false;
        }
        m_routesDirty = true;

        char buf[240] = {};
        std::snprintf(buf, sizeof(buf),
                      "hideout scan: nodes=%d rewardRows=%d mapMatches=%d mapOther=%d mapUnread=%d hideouts=%d",
                      static_cast<int>(m_nodes.size()), rewardRows, mapMatches, mapOther,
                      mapUnread, static_cast<int>(m_hideouts.size()));
        DiagLine(buf);
    }

    void RebuildHideoutRoutes() {
        if (m_hideouts.empty()) return;
        std::unordered_map<uint64_t, uint64_t> parent;
        std::unordered_set<uint64_t> visited;
        std::queue<uint64_t> q;

        for (const AtlasNodeRow& n : m_nodes) {
            if (!IsAccessible(n)) continue;
            uint64_t key = GridKey(n.grid);
            if (m_connections.find(key) == m_connections.end()) continue;
            if (visited.insert(key).second) q.push(key);
        }

        while (!q.empty()) {
            const uint64_t cur = q.front();
            q.pop();
            auto cit = m_connections.find(cur);
            if (cit == m_connections.end()) continue;
            for (const Grid& nb : cit->second) {
                const uint64_t nk = GridKey(nb);
                if (!visited.insert(nk).second) continue;
                parent[nk] = cur;
                q.push(nk);
            }
        }

        for (Hideout& h : m_hideouts) {
            h.path.clear();
            h.hops = -1;
            const uint64_t target = GridKey(h.grid);
            if (visited.count(target) && parent.find(target) == parent.end()) {
                h.path.push_back(h.grid);
                h.hops = 0;
                continue;
            }
            auto pit = parent.find(target);
            if (pit == parent.end()) continue;
            std::vector<Grid> path;
            uint64_t cur = target;
            path.push_back(GridFromKey(cur));
            for (int guard = 0; guard < 100000; ++guard) {
                auto it = parent.find(cur);
                if (it == parent.end()) break;
                cur = it->second;
                path.push_back(GridFromKey(cur));
            }
            std::reverse(path.begin(), path.end());
            h.path = std::move(path);
            h.hops = static_cast<int>(h.path.size()) - 1;
        }

        int reachable = 0;
        for (const Hideout& h : m_hideouts) {
            if (h.hops >= 0) ++reachable;
        }
        char buf[160] = {};
        std::snprintf(buf, sizeof(buf), "hideout routes: %d/%d reachable",
                      reachable, static_cast<int>(m_hideouts.size()));
        DiagLine(buf);
    }

    // ---------------------------------------------------------------------
    // Screen transform and node rectangles
    // ---------------------------------------------------------------------
    void RefreshTransform() {
        if (ElapsedSeconds(m_lastTransform) < 0.20) return;
        m_lastTransform = Clock::now();
        m_xformValid = false;
        if (m_nodes.size() < 2) return;

        std::vector<int> ids;
        ids.reserve(m_nodes.size());
        for (int i = 0; i < static_cast<int>(m_nodes.size()); ++i) {
            if (m_nodes[i].ui) ids.push_back(i);
        }
        if (ids.size() < 2) return;

        std::vector<int> byX = ids, byY = ids;
        std::sort(byX.begin(), byX.end(), [&](int a, int b) {
            if (m_nodes[a].grid.x != m_nodes[b].grid.x) return m_nodes[a].grid.x < m_nodes[b].grid.x;
            return m_nodes[a].grid.y < m_nodes[b].grid.y;
        });
        std::sort(byY.begin(), byY.end(), [&](int a, int b) {
            if (m_nodes[a].grid.y != m_nodes[b].grid.y) return m_nodes[a].grid.y < m_nodes[b].grid.y;
            return m_nodes[a].grid.x < m_nodes[b].grid.x;
        });

        std::vector<int> picks;
        auto addPick = [&](int idx) {
            if (std::find(picks.begin(), picks.end(), idx) == picks.end()) picks.push_back(idx);
        };
        auto addSpread = [&](const std::vector<int>& order) {
            const size_t n = order.size();
            if (n == 0) return;
            addPick(order[0]);
            addPick(order[n / 4]);
            addPick(order[n / 2]);
            addPick(order[(3 * n) / 4]);
            addPick(order[n - 1]);
        };
        addSpread(byX);
        addSpread(byY);
        if (picks.size() < 2) return;

        std::vector<uintptr_t> addrs;
        addrs.reserve(picks.size());
        for (int idx : picks) addrs.push_back(m_nodes[idx].ui);
        std::vector<UiService::ScreenRect> rects = ctx()->Ui.ComputeScreenRects(addrs);
        if (rects.size() != addrs.size()) {
            rects.assign(addrs.size(), UiService::ScreenRect{});
            for (size_t i = 0; i < addrs.size(); ++i) {
                float x = 0, y = 0, w = 0, h = 0;
                if (ctx()->Ui.ComputeScreenRect(addrs[i], x, y, w, h)) {
                    rects[i] = UiService::ScreenRect{ x, y, w, h, true };
                }
            }
        }
        if (rects.size() != addrs.size()) return;

        std::vector<double> gx, sx, gy, sy;
        float w = 0, h = 0;
        for (size_t i = 0; i < picks.size(); ++i) {
            if (!rects[i].ok || rects[i].w <= 0.0f || rects[i].h <= 0.0f) continue;
            const AtlasNodeRow& n = m_nodes[picks[i]];
            gx.push_back(n.grid.x);
            gy.push_back(n.grid.y);
            sx.push_back(rects[i].x + rects[i].w * 0.5);
            sy.push_back(rects[i].y + rects[i].h * 0.5);
            if (w == 0) { w = rects[i].w; h = rects[i].h; }
        }
        if (gx.size() < 2) return;

        double ax = 0, bx = 0, ay = 0, by = 0, rx = 0, ry = 0;
        if (!FitLinear(gx, sx, ax, bx, rx)) return;
        if (!FitLinear(gy, sy, ay, by, ry)) return;
        if (rx > 4.0 || ry > 4.0 || w <= 0 || h <= 0) return;

        m_ax = ax; m_bx = bx; m_ay = ay; m_by = by;
        m_nodeW = w; m_nodeH = h;
        m_xformValid = true;
    }

    bool GetNodeBox(const Grid& g, ImVec2& center, ImVec2& halfSize) {
        if (m_xformValid) {
            center = ImVec2(static_cast<float>(m_ax * g.x + m_bx),
                            static_cast<float>(m_ay * g.y + m_by));
            halfSize = ImVec2(m_nodeW * 0.5f, m_nodeH * 0.5f);
            return true;
        }
        const AtlasNodeRow* n = FindNode(g);
        if (!n || !n->ui) return false;
        float x = 0, y = 0, w = 0, h = 0;
        if (!ctx()->Ui.ComputeScreenRect(n->ui, x, y, w, h) || w <= 0 || h <= 0) return false;
        center = ImVec2(x + w * 0.5f, y + h * 0.5f);
        halfSize = ImVec2(w * 0.5f, h * 0.5f);
        return true;
    }

    bool FindHoveredNode(Grid& out) {
        if (!m_xformValid) return false;
        if (ImGui::GetIO().WantCaptureMouse) return false;
        const ImVec2 mouse = ImGui::GetMousePos();
        for (const AtlasNodeRow& n : m_nodes) {
            if (!IsAccessible(n)) continue;
            if (IsCompleted(n)) continue;
            if (n.marker == kMarkerNonReward) continue;
            if (m_hideoutGridSet.count(GridKey(n.grid))) continue;
            ImVec2 center, half;
            if (!GetNodeBox(n.grid, center, half)) continue;
            if (mouse.x >= center.x - half.x && mouse.x <= center.x + half.x &&
                mouse.y >= center.y - half.y && mouse.y <= center.y + half.y) {
                out = n.grid;
                return true;
            }
        }
        return false;
    }

    // ---------------------------------------------------------------------
    // Ritual prediction (hover preview before a route is committed)
    // ---------------------------------------------------------------------
    void UpdatePredictions() {
        if (!m_showRitualPrediction || m_lineSeed == 0 ||
            !m_rewardTableBuilt || m_rewardTable.size() < 2 || !m_selB.empty()) {
            m_predictions.clear();
            m_lastPredictionSignature = 0;
            m_predictionValid = false;
            return;
        }

        Grid hover;
        if (!FindHoveredNode(hover)) {
            m_predictions.clear();
            m_lastPredictionSignature = 0;
            m_predictionValid = false;
            return;
        }
        const uint64_t sig = (m_stateHashValid ? m_lastStateHash : 0) ^ GridKey(hover);
        if (m_predictionValid && sig == m_lastPredictionSignature) return;
        m_lastPredictionSignature = sig;
        m_predictionValid = true;
        m_predictions.clear();

        const int maxDepth = (std::max)(0, m_pathCap - 1);
        if (maxDepth <= 0) return;

        struct QueueEntry {
            Grid grid;
            std::unordered_set<uint64_t> visited;
            int depth = 0;
        };
        std::queue<QueueEntry> q;
        QueueEntry first;
        first.grid = hover;
        first.depth = 0;
        first.visited.insert(GridKey(hover));
        q.push(std::move(first));
        int explored = 0;

        while (!q.empty() && explored < 4000) {
            QueueEntry cur = std::move(q.front());
            q.pop();
            ++explored;
            if (cur.depth >= maxDepth) continue;

            const std::vector<Grid>& nbs = ConnectionsOf(cur.grid);
            std::vector<Grid> sorted;
            sorted.reserve(nbs.size());
            for (const Grid& nb : nbs) {
                if (!cur.visited.count(GridKey(nb))) sorted.push_back(nb);
            }
            std::sort(sorted.begin(), sorted.end(), [](const Grid& a, const Grid& b) {
                if (a.x != b.x) return a.x < b.x;
                return a.y < b.y;
            });

            const int a3 = cur.depth + 1;
            if (a3 < 0 || a3 >= static_cast<int>(m_rewardTable.size())) continue;
            for (int ci = 0; ci < static_cast<int>(sorted.size()) && ci <= 4; ++ci) {
                const Grid& nb = sorted[static_cast<size_t>(ci)];
                if (cur.visited.count(GridKey(nb))) continue;
                if (IsBlockedGrid(nb)) continue;
                const StepRewards& sr = m_rewardTable[static_cast<size_t>(a3)][static_cast<size_t>(ci)];
                if (sr.empty()) continue;

                const uint64_t nk = GridKey(nb);
                m_predictions[nk] = sr;   // later BFS routes to the same map overwrite, like Atlas2

                if (cur.depth + 1 < maxDepth) {
                    QueueEntry next;
                    next.grid = nb;
                    next.visited = cur.visited;
                    next.visited.insert(nk);
                    next.depth = cur.depth + 1;
                    q.push(std::move(next));
                }
            }
        }

        char buf[160] = {};
        std::snprintf(buf, sizeof(buf), "predict: start=(%d,%d) predictions=%d",
                      hover.x, hover.y, static_cast<int>(m_predictions.size()));
        DiagLine(buf);
    }

    // ---------------------------------------------------------------------
    // Planner
    // ---------------------------------------------------------------------
    void BuildPlannerChains() {
        m_chains.clear();
        m_plannerStartCount = 0;
        m_plannerCapped = false;
        m_weightsSortedVersion = -1;

        if (!m_showRitualPlanner || m_lineSeed == 0 ||
            !m_rewardTableBuilt || m_rewardTable.size() < 2 || m_pathCap <= 0) {
            m_selectedChains.clear();
            return;
        }

        const bool active = !m_selB.empty();
        const int prefixCount = active ? static_cast<int>(m_selB.size()) : 1;
        const int maxDepth = m_pathCap - prefixCount;
        if (maxDepth <= 0) {
            m_selectedChains.clear();
            return;
        }

        std::vector<Grid> starts;
        if (active) starts.push_back(m_selB.back());
        else starts = m_selA;

        if (!active) {
            starts.erase(std::remove_if(starts.begin(), starts.end(),
                                        [&](const Grid& g) { return IsBlockedGrid(g); }),
                         starts.end());
        }
        std::sort(starts.begin(), starts.end(), [](const Grid& a, const Grid& b) {
            if (a.x != b.x) return a.x < b.x;
            return a.y < b.y;
        });
        starts.erase(std::unique(starts.begin(), starts.end(),
                                 [](const Grid& a, const Grid& b) {
                                     return a.x == b.x && a.y == b.y;
                                 }),
                     starts.end());
        m_plannerStartCount = static_cast<int>(starts.size());
        if (starts.empty()) {
            m_selectedChains.clear();
            DiagLine("planner: no valid starts");
            return;
        }

        const int totalCap = 8192;
        const int perStart = (std::max)(32, totalCap / (std::max)(1, static_cast<int>(starts.size())));
        int totalEmitted = 0;
        int explored = 0;
        const int exploreCap = 1000000;

        std::function<void(const Grid&, int, const std::vector<uint64_t>&,
                           std::vector<Grid>&, std::vector<StepRewards>&, int&)> dfs;

        dfs = [&](const Grid& cur, int depth, const std::vector<uint64_t>& baseVisited,
                  std::vector<Grid>& displayPath, std::vector<StepRewards>& steps,
                  int& startEmitted) {
            // Only complete routes (the full remaining path cap) are emitted, matching
            // the Atlas2 planner. Partial/dead-end branches are dropped.
            if (depth >= maxDepth) {
                if (totalEmitted >= totalCap || startEmitted >= perStart) {
                    m_plannerCapped = true;
                    return;
                }
                Chain ch;
                ch.nodes = displayPath;
                ch.rewards = steps;
                ch.key.clear();
                for (size_t i = 0; i < displayPath.size(); ++i) {
                    if (i) ch.key.push_back('|');
                    ch.key += std::to_string(displayPath[i].x) + "," +
                              std::to_string(displayPath[i].y);
                }
                ch.pathLine = NodeName(displayPath[0]);
                for (size_t i = 1; i < displayPath.size(); ++i) {
                    ch.pathLine += "  >  ";
                    ch.pathLine += NodeName(displayPath[i]);
                }
                for (size_t i = 0; i < steps.size(); ++i) {
                    if (i) ch.modsLine += "   -   ";
                    ch.modsLine += steps[i].combined();
                }
                m_chains.push_back(std::move(ch));
                ++totalEmitted;
                ++startEmitted;
                return;
            }

            if (explored++ >= exploreCap) {
                m_plannerCapped = true;
                return;
            }

            std::unordered_set<uint64_t> visited(baseVisited.begin(), baseVisited.end());
            for (const Grid& g : displayPath) visited.insert(GridKey(g));

            const std::vector<Grid>& nbs = ConnectionsOf(cur);
            std::vector<Grid> sorted;
            sorted.reserve(nbs.size());
            for (const Grid& nb : nbs) {
                if (!visited.count(GridKey(nb))) sorted.push_back(nb);
            }
            std::sort(sorted.begin(), sorted.end(), [](const Grid& a, const Grid& b) {
                if (a.x != b.x) return a.x < b.x;
                return a.y < b.y;
            });

            const int a3 = prefixCount + depth;
            if (a3 < 0 || a3 >= static_cast<int>(m_rewardTable.size())) return;

            for (int ci = 0; ci < static_cast<int>(sorted.size()) && ci <= 4; ++ci) {
                const Grid& nb = sorted[static_cast<size_t>(ci)];
                if (IsBlockedGrid(nb)) continue;
                const StepRewards& sr = m_rewardTable[static_cast<size_t>(a3)][static_cast<size_t>(ci)];
                if (sr.empty()) continue;
                if (totalEmitted >= totalCap || startEmitted >= perStart) {
                    m_plannerCapped = true;
                    return;
                }
                displayPath.push_back(nb);
                steps.push_back(sr);
                dfs(nb, depth + 1, baseVisited, displayPath, steps, startEmitted);
                steps.pop_back();
                displayPath.pop_back();
            }
        };

        for (const Grid& start : starts) {
            if (totalEmitted >= totalCap) {
                m_plannerCapped = true;
                break;
            }
            int startEmitted = 0;
            std::vector<uint64_t> baseVisited;
            if (active) {
                baseVisited.reserve(m_selB.size());
                for (const Grid& g : m_selB) baseVisited.push_back(GridKey(g));
            } else {
                baseVisited.push_back(GridKey(start));
            }
            std::vector<Grid> displayPath{ start };
            std::vector<StepRewards> steps;
            dfs(start, 0, baseVisited, displayPath, steps, startEmitted);
        }

        SortChains();
        PruneSelectedChains();

        char buf[260] = {};
        std::snprintf(buf, sizeof(buf),
                      "planner: seed=%08X selA=%d selB=%d starts=%d depth=%d chains=%d capped=%d",
                      m_lineSeed, static_cast<int>(m_selA.size()),
                      static_cast<int>(m_selB.size()), m_plannerStartCount,
                      maxDepth, static_cast<int>(m_chains.size()), m_plannerCapped ? 1 : 0);
        DiagLine(buf);
    }

    void SortChains() {
        for (Chain& ch : m_chains) {
            long long weight = 0;
            for (const StepRewards& sr : ch.rewards) {
                auto it = m_userWeights.find(sr.first);
                if (it != m_userWeights.end()) weight += it->second;
                if (!sr.second.empty()) {
                    auto it2 = m_userWeights.find(sr.second);
                    if (it2 != m_userWeights.end()) weight += it2->second;
                }
            }
            ch.weight = weight;
        }
        std::sort(m_chains.begin(), m_chains.end(), [](const Chain& a, const Chain& b) {
            if (a.weight != b.weight) return a.weight > b.weight;
            return LessCI(a.pathLine, b.pathLine);
        });
        m_weightsSortedVersion = m_weightsVersion;
    }

    void PruneSelectedChains() {
        if (m_selectedChains.empty()) return;
        std::unordered_set<std::string> alive;
        alive.reserve(m_chains.size());
        for (const Chain& ch : m_chains) alive.insert(ch.key);
        for (auto it = m_selectedChains.begin(); it != m_selectedChains.end();) {
            if (!alive.count(it->first)) it = m_selectedChains.erase(it);
            else ++it;
        }
    }

    int NextPaletteSlot() const {
        std::set<int> used;
        for (const auto& [key, slot] : m_selectedChains) used.insert(slot);
        int slot = 0;
        while (used.count(slot)) ++slot;
        return slot;
    }

    // ---------------------------------------------------------------------
    // Overlay drawing
    // ---------------------------------------------------------------------
    void DrawHideoutRoute(ImDrawList* dl) {
        if (!m_showHideoutWindow || !m_hasSelectedHideout) return;
        const Hideout* chosen = nullptr;
        for (const Hideout& h : m_hideouts) {
            if (GridKey(h.grid) == m_hideoutSelectedKey) { chosen = &h; break; }
        }
        if (!chosen || chosen->path.empty()) return;
        const ImU32 col = IM_COL32(255, 200, 50, 255);
        const float thickness = 2.5f;
        bool havePrev = false;
        ImVec2 prev;
        for (const Grid& g : chosen->path) {
            ImVec2 center, half;
            if (!GetNodeBox(g, center, half)) { havePrev = false; continue; }
            if (havePrev) dl->AddLine(prev, center, col, thickness);
            prev = center;
            havePrev = true;
        }
        ImVec2 center, half;
        if (GetNodeBox(chosen->path.front(), center, half)) {
            dl->AddCircle(center, 16.0f, col, 0, 2.5f);
            dl->AddCircle(center, 20.0f, col, 0, 1.5f);
        }
    }

    void DrawHideoutLabels(ImDrawList* dl) {
        if (!m_showHideoutLabels) return;
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        for (const Hideout& h : m_hideouts) {
            ImVec2 center, half;
            if (!GetNodeBox(h.grid, center, half)) continue;
            if (center.x < 0 || center.y < 0 || center.x > display.x || center.y > display.y) continue;
            const bool selected = m_hasSelectedHideout && GridKey(h.grid) == m_hideoutSelectedKey;
            const ImU32 bg = selected ? IM_COL32(115, 78, 0, 242) : IM_COL32(24, 19, 5, 232);
            const ImU32 border = IM_COL32(255, 204, 51, 255);
            const ImU32 textCol = selected ? IM_COL32(255, 245, 200, 255) : IM_COL32(255, 230, 150, 255);
            DrawNodeChip(dl, center, half, "★ " + h.reward, bg, border, textCol);
        }
    }

    void DrawPredictionLabels(ImDrawList* dl) {
        if (!m_showRitualPrediction || m_predictions.empty()) return;
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        for (const auto& [key, sr] : m_predictions) {
            const Grid g = GridFromKey(key);
            ImVec2 center, half;
            if (!GetNodeBox(g, center, half)) continue;
            if (center.x < 0 || center.y < 0 || center.x > display.x || center.y > display.y) continue;
            DrawNodeChip(dl, center, half, sr.combined(),
                         IM_COL32(8, 24, 12, 232),
                         IM_COL32(76, 255, 112, 255),
                         IM_COL32(170, 255, 180, 255));
        }
    }

    void DrawPlannerOverlay(ImDrawList* dl) {
        if (!m_showRitualPlanner || m_selectedChains.empty() || m_chains.empty()) return;
        const ImVec2 display = ImGui::GetIO().DisplaySize;

        for (const Chain& ch : m_chains) {
            auto sit = m_selectedChains.find(ch.key);
            if (sit == m_selectedChains.end()) continue;
            const ImU32 col = PaletteColor(sit->second);
            bool havePrev = false;
            ImVec2 prev;
            for (const Grid& g : ch.nodes) {
                ImVec2 center, half;
                if (!GetNodeBox(g, center, half)) { havePrev = false; continue; }
                if (havePrev) dl->AddLine(prev, center, col, 2.5f);
                prev = center;
                havePrev = true;
            }
            ImVec2 center, half;
            if (!ch.nodes.empty() && GetNodeBox(ch.nodes[0], center, half)) {
                dl->AddCircle(center, 16.0f, col, 0, 2.5f);
                dl->AddCircle(center, 20.0f, col, 0, 1.5f);
            }
        }

        for (const Chain& ch : m_chains) {
            auto sit = m_selectedChains.find(ch.key);
            if (sit == m_selectedChains.end()) continue;
            const ImU32 col = PaletteColor(sit->second);
            for (size_t i = 0; i < ch.rewards.size() && i + 1 < ch.nodes.size(); ++i) {
                ImVec2 center, half;
                if (!GetNodeBox(ch.nodes[i + 1], center, half)) continue;
                if (center.x < 0 || center.y < 0 || center.x > display.x || center.y > display.y) continue;
                DrawNodeChip(dl, center, half, ch.rewards[i].combined(),
                             IM_COL32(10, 10, 14, 238), col, col);
            }
        }
    }

    // ---------------------------------------------------------------------
    // Windows
    // ---------------------------------------------------------------------
    bool DrawRewardWeightsTable() {
        bool changed = false;
        ImGui::Indent();
        ImGui::TextUnformatted("獎勵權重");
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("路線依預測獎勵的權重總和排序，最高優先。0 = 中性；負數會把路線往後排。");
        }
        ImGui::BeginChild("##apRitualWeights", ImVec2(0.0f, 240.0f), ImGuiChildFlags_Borders);
        if (ImGui::BeginTable("##apRitualWeightsTable", 3,
                              ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("獎勵", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("權重", ImGuiTableColumnFlags_WidthFixed, 150.0f);
            ImGui::TableSetupColumn("##apWeightButtons", ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < m_rewardWeightOrder.size(); ++i) {
                const std::string& label = m_rewardWeightOrder[i];
                auto it = m_userWeights.find(label);
                int value = (it == m_userWeights.end()) ? 0 : it->second;
                bool rowChanged = false;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(label.c_str());
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-1.0f);
                const std::string inputId = "##apW" + std::to_string(i);
                if (ImGui::InputInt(inputId.c_str(), &value)) rowChanged = true;
                ImGui::TableNextColumn();
                const std::string minusId = "-##apWM" + std::to_string(i);
                const std::string plusId = "+##apWP" + std::to_string(i);
                if (ImGui::SmallButton(minusId.c_str())) { --value; rowChanged = true; }
                ImGui::SameLine();
                if (ImGui::SmallButton(plusId.c_str())) { ++value; rowChanged = true; }
                if (rowChanged) {
                    m_userWeights[label] = value;
                    changed = true;
                }
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
        ImGui::Unindent();
        if (changed) ++m_weightsVersion;
        return changed;
    }

    void DrawHideoutWindowBody() {
        static char filter[128] = {};
        const char* clearLabel = "清除路線";
        const float clearWidth = ImGui::CalcTextSize(clearLabel).x +
                                 ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::SetNextItemWidth((std::max)(80.0f, ImGui::GetContentRegionAvail().x -
                                                  clearWidth - ImGui::GetStyle().ItemSpacing.x));
        ImGui::InputTextWithHint("##apHideoutFilter", "依獎勵或玩家名稱篩選…", filter, sizeof(filter));
        ImGui::SameLine();
        if (ImGui::Button(clearLabel)) {
            m_hasSelectedHideout = false;
        }
        ImGui::TextDisabled("已載入區域的玩家藏身處：%d", static_cast<int>(m_hideouts.size()));

        struct GroupView {
            std::string reward;
            std::vector<const Hideout*> items;
            int bestHops = std::numeric_limits<int>::max();
        };
        std::map<std::string, GroupView> groups;
        const std::string query(filter);
        for (const Hideout& h : m_hideouts) {
            if (!query.empty() && !ContainsCI(h.reward, query) && !ContainsCI(h.owner, query)) {
                continue;
            }
            GroupView& g = groups[h.reward];
            g.reward = h.reward;
            g.items.push_back(&h);
        }
        std::vector<GroupView> ordered;
        ordered.reserve(groups.size());
        for (auto& [reward, g] : groups) {
            for (const Hideout* h : g.items) {
                if (h->hops >= 0 && h->hops < g.bestHops) g.bestHops = h->hops;
            }
            std::sort(g.items.begin(), g.items.end(), [](const Hideout* a, const Hideout* b) {
                if (a->hops != b->hops) {
                    if (a->hops < 0) return false;
                    if (b->hops < 0) return true;
                    return a->hops < b->hops;
                }
                if (a->owner != b->owner) return LessCI(a->owner, b->owner);
                return GridKey(a->grid) < GridKey(b->grid);
            });
            ordered.push_back(std::move(g));
        }
        std::sort(ordered.begin(), ordered.end(), [](const GroupView& a, const GroupView& b) {
            if (a.bestHops != b.bestHops) return a.bestHops < b.bestHops;
            return LessCI(a.reward, b.reward);
        });

        if (ordered.empty()) {
            ImGui::TextDisabled("此區域沒有載入玩家藏身處。");
            return;
        }

        if (ImGui::BeginTable("##apHideouts", 3,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                              ImGuiTableFlags_ScrollY)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("獎勵", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("藏身處", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableSetupColumn("地圖數", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableHeadersRow();
            int groupIndex = 0;
            for (const GroupView& g : ordered) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                const std::string groupLabel = g.reward + "###apHoGroup" +
                                               std::to_string(groupIndex++);
                bool open = ImGui::TreeNodeEx(groupLabel.c_str(),
                                              ImGuiTreeNodeFlags_SpanFullWidth);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(std::to_string(g.items.size()).c_str());
                ImGui::TableNextColumn();
                if (g.bestHops == std::numeric_limits<int>::max()) ImGui::TextUnformatted("—");
                else ImGui::TextUnformatted(std::to_string(g.bestHops).c_str());
                if (open) {
                    for (const Hideout* h : g.items) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        const bool selected = m_hasSelectedHideout &&
                                              GridKey(h->grid) == m_hideoutSelectedKey;
                        const std::string owner = h->owner.empty() ? "?" : h->owner;
                        const std::string label = owner + "  (" + std::to_string(h->grid.x) + ", " +
                            std::to_string(h->grid.y) + ")###apHo" +
                            std::to_string(GridKey(h->grid));
                        if (ImGui::Selectable(label.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns)) {
                            if (selected) {
                                m_hasSelectedHideout = false;
                            } else {
                                m_hasSelectedHideout = true;
                                m_hideoutSelectedKey = GridKey(h->grid);
                            }
                        }
                    }
                    ImGui::TreePop();
                }
            }
            ImGui::EndTable();
        }
    }

    void DrawPlannerWindowBody() {
        if (m_weightsSortedVersion != m_weightsVersion) SortChains();

        if (m_lineSeed == 0) {
            ImGui::TextDisabled("尚未套用祭祀路線。");
            if (!m_showRitualPrediction) return;
        }

        std::string preview;
        if (m_filter.empty()) {
            preview = "依想要的獎勵篩選（符合任一即顯示）…";
        } else {
            bool first = true;
            for (const std::string& label : m_rewardOptions) {
                if (!m_filter.count(label)) continue;
                if (!first) preview += ", ";
                preview += label;
                first = false;
            }
        }
        ImGui::SetNextItemWidth((std::max)(120.0f, ImGui::GetContentRegionAvail().x - 70.0f));
        bool filterChanged = false;
        if (ImGui::BeginCombo("##apPlannerFilter", preview.c_str(), ImGuiComboFlags_HeightLargest)) {
            for (const std::string& label : m_rewardOptions) {
                bool checked = m_filter.count(label) != 0;
                if (ImGui::Checkbox(label.c_str(), &checked)) {
                    if (checked) m_filter.insert(label);
                    else m_filter.erase(label);
                    filterChanged = true;
                }
            }
            ImGui::EndCombo();
        }
        if (filterChanged) m_settingsDirty = true;
        ImGui::SameLine();
        if (ImGui::Button("清除") && !m_filter.empty()) {
            m_filter.clear();
            m_settingsDirty = true;
        }

        if (!m_chains.empty() && !m_selB.empty()) {
            ImGui::TextUnformatted(("起點: " + NodeName(m_chains[0].nodes[0])).c_str());
        } else {
            ImGui::TextDisabled("可能起點: %d", m_plannerStartCount);
        }

        std::vector<const Chain*> visible;
        int shown = 0;
        for (const Chain& ch : m_chains) {
            const bool selected = m_selectedChains.count(ch.key) != 0;
            if (!selected && !m_filter.empty()) {
                bool match = false;
                for (const StepRewards& sr : ch.rewards) {
                    if (m_filter.count(sr.first) ||
                        (!sr.second.empty() && m_filter.count(sr.second))) {
                        match = true;
                        break;
                    }
                }
                if (!match) continue;
            }
            ++shown;
            if (visible.size() < 200 || selected) visible.push_back(&ch);
        }

        std::string counts = "顯示: " + std::to_string(visible.size());
        if (shown > static_cast<int>(visible.size())) counts += " (共 " + std::to_string(shown) + ")";
        counts += "  |  路線: " + std::to_string(m_chains.size());
        if (m_plannerCapped) counts += " (已達上限)";
        ImGui::TextDisabled("%s", counts.c_str());
        ImGui::Separator();

        ImGui::BeginChild("##apPlannerRows");
        if (visible.empty()) {
            ImGui::TextDisabled(m_plannerStartCount == 0 ? "沒有可用的起點。" : "沒有可用的完整路線。");
        } else {
            for (size_t j = 0; j < visible.size(); ++j) {
                const Chain& ch = *visible[j];
                auto sit = m_selectedChains.find(ch.key);
                bool selected = sit != m_selectedChains.end();
                if (ImGui::Checkbox(("##apPlannerSel" + std::to_string(j)).c_str(), &selected)) {
                    if (selected) m_selectedChains[ch.key] = NextPaletteSlot();
                    else m_selectedChains.erase(ch.key);
                }
                ImGui::SameLine();
                if (sit != m_selectedChains.end()) {
                    ImGui::ColorButton(("##apPlannerCol" + std::to_string(j)).c_str(),
                                       PaletteColorVec(sit->second),
                                       ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop,
                                       ImVec2(14.0f, 14.0f));
                    ImGui::SameLine();
                }
                ImGui::BeginGroup();
                ImGui::TextUnformatted(ch.pathLine.c_str());
                if (ch.weight != 0) {
                    ImGui::SameLine();
                    char wbuf[40] = {};
                    std::snprintf(wbuf, sizeof(wbuf), "[%+lld]", ch.weight);
                    ImGui::TextDisabled("%s", wbuf);
                }
                ImGui::TextColored(ImVec4(0.45f, 0.75f, 1.0f, 1.0f), "%s", ch.modsLine.c_str());
                ImGui::EndGroup();
                ImGui::Separator();
            }
        }
        ImGui::EndChild();
    }

    // ---------------------------------------------------------------------
    // Data
    // ---------------------------------------------------------------------
    bool m_showHideoutWindow = true;
    bool m_showHideoutLabels = false;
    bool m_showRitualPrediction = true;
    bool m_showRitualPlanner = true;
    bool m_logPlannerDiag = false;
    bool m_settingsDirty = false;

    std::set<std::string> m_filter;
    std::map<std::string, int> m_userWeights;
    std::vector<std::string> m_rewardOptions;
    std::vector<std::string> m_rewardWeightOrder;
    int m_weightsVersion = 0;
    int m_weightsSortedVersion = -1;

    bool m_atlasOpen = false;
    uintptr_t m_panel = 0;
    uint32_t m_lineSeed = 0;
    int m_pathCap = 0;
    std::map<int, int> m_statWeights;

    std::vector<AtlasNodeRow> m_nodes;
    std::unordered_map<uint64_t, int> m_nodeIndex;
    std::unordered_map<uint64_t, AtlasNode> m_detailByGrid;
    std::map<uint64_t, std::vector<Grid>> m_connections;
    std::vector<Grid> m_selA;
    std::vector<Grid> m_selB;
    std::unordered_map<uint64_t, std::string> m_nodeNames;

    std::vector<std::vector<StepRewards>> m_rewardTable;
    bool m_rewardTableBuilt = false;
    uint64_t m_rewardTableGeneration = 0;

    uint64_t m_stateHash = 0;
    uint64_t m_lastStateHash = 0;
    bool m_stateHashValid = false;

    std::vector<Hideout> m_hideouts;
    std::unordered_set<uint64_t> m_hideoutGridSet;
    bool m_hasSelectedHideout = false;
    uint64_t m_hideoutSelectedKey = 0;

    std::vector<Chain> m_chains;
    std::map<std::string, int> m_selectedChains;
    bool m_plannerDirty = true;
    int m_plannerStartCount = 0;
    bool m_plannerCapped = false;

    std::unordered_map<uint64_t, StepRewards> m_predictions;
    uint64_t m_lastPredictionSignature = 0;
    bool m_predictionValid = false;

    bool m_xformValid = false;
    double m_ax = 0, m_bx = 0, m_ay = 0, m_by = 0;
    float m_nodeW = 0, m_nodeH = 0;

    TimePoint m_lastAtlasUpdate{};
    TimePoint m_lastTransform{};
    TimePoint m_lastDetail{};
    TimePoint m_lastConnections{};
    TimePoint m_lastHideoutScan{};
    int m_lastBasicCount = -1;

    bool m_routesDirty = true;
    std::ofstream m_diag;
};

// ============================================================================
// Plugin exports
// ============================================================================
extern "C" PLUGIN_API PluginSDK::Plugin* CreatePlugin() {
    return new AtlasPlannerPlugin();
}

extern "C" PLUGIN_API void DestroyPlugin(PluginSDK::Plugin* plugin) {
    delete plugin;
}

POEFIXER_PLUGIN_INFO(
    "AtlasPlanner",
    "Atlas Planner",
    "1.0.0",
    "Atlas2 / POEFixer",
    "Atlas2-style player hideout rewards and Ritual atlas route planner for POE2Fixer.")
