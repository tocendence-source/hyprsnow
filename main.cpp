// hyprsnow — фотореалистичный интерактивный снег поверх окон Hyprland (New Year Edition).
// C++20, Wayland (layer-shell overlay), EGL + GLES 3.0. Без XWayland, без UI-фреймворков.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#define namespace namespace_
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ============================================================ utils
static double nowSec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
static std::mt19937 rng{std::random_device{}()};
static float frand(float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); }
static float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static std::string envs(const char* k, const char* d = "") { const char* v = getenv(k); return v ? v : d; }

// ============================================================ config (hot reload via inotify)
struct Config {
    std::vector<std::string> ignoredLayers;
    float rate = 190;        // снежинок/сек на мегапиксель
    float wind = 14;         // базовый ветер, px/s
    float gust = 30;         // амплитуда порывов
    float turbulence = 1.0f; // сила curl-шума
    float reposeDeg = 33;    // угол естественного откоса
    float cohesion = 0.55f;  // сцепление (0..1): кромка, устойчивость к сдуванию
    float flakeSize = 1.0f;
    float maxCap = 24;       // макс. высота сугроба, px
    float topMargin = -1.f;  // < 0 => auto по каждому монитору (reserved + верхний bar из j/layers)
    int maxParticles = 12000;
    int fps = 60;
    bool mouse = true;
    bool holiday2027 = true;    // short, date-gated New Year animation (no input capture)
    bool holidayFireworks = true;
    bool holidayInteraction = true;
    // Новогодние и физические опции
    bool icicles = true;       // полупрозрачные сосульки вдоль скруглённых краёв окон
    float icicleMaxLen = 22.f; // макс. длина сосульки, px
    float drift = 1.0f;        // сила позёмки (поверхностный дрейф при порывах ветра)
    float tintWarmth = 0.15f;  // -1..1: холодный арктический .. тёплый праздничный свет
    float crestGlint = 0.65f;  // 0..2: мягкий перелив/блик на гребнях сугробов
    float top[3] = {1.f, 0.914f, 0.953f};    // #FFE9F3
    float mid[3] = {1.f, 1.f, 1.f};          // #FFFFFF
    float shadow[3] = {0.863f, 0.933f, 1.f}; // #DCEEFF
};
static Config cfg;
static std::string cfgDir() {
    std::string x = envs("XDG_CONFIG_HOME");
    if (x.empty()) x = envs("HOME") + "/.config";
    return x + "/hyprsnow";
}
static bool parseHex(const std::string& s, float out[3]) {
    std::string h = s;
    if (!h.empty() && h[0] == '#') h = h.substr(1);
    if (h.size() != 6) return false;
    unsigned v = 0;
    if (sscanf(h.c_str(), "%x", &v) != 1) return false;
    out[0] = ((v >> 16) & 255) / 255.f; out[1] = ((v >> 8) & 255) / 255.f; out[2] = (v & 255) / 255.f;
    return true;
}
static bool parseBool(const std::string& v) {
    return v == "true" || v == "1" || v == "yes" || v == "on";
}
static Config parseConfig(std::istream& f) {
    Config c;
    std::string line;
    while (std::getline(f, line)) {
        auto semi = line.find_first_of(";");
        if (semi != std::string::npos) line = line.substr(0, semi);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        auto trim = [](std::string s) {
            size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) return std::string{};
            size_t b = s.find_last_not_of(" \t\r\n");
            return s.substr(a, b - a + 1);
        };
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k.empty() || v.empty()) continue;
        if (k == "ignore_layers") {
            std::istringstream list(v);
            std::string rule;
            while (std::getline(list, rule, ',')) {
                rule = trim(rule);
                if (rule.empty() || rule == "*") continue;
                if (rule.find('*') != std::string::npos && rule.find('*') != rule.size() - 1) continue;
                c.ignoredLayers.push_back(rule);
            }
            continue;
        }
        float fv = (float)atof(v.c_str());
        if (k == "rate") c.rate = clampf(fv, 0, 2000);
        else if (k == "wind") c.wind = clampf(fv, -300, 300);
        else if (k == "gust") c.gust = clampf(fv, 0, 300);
        else if (k == "turbulence") c.turbulence = clampf(fv, 0, 4);
        else if (k == "repose_deg") c.reposeDeg = clampf(fv, 10, 60);
        else if (k == "cohesion") c.cohesion = clampf(fv, 0, 1);
        else if (k == "flake_size") c.flakeSize = clampf(fv, 0.3f, 4);
        else if (k == "max_cap") c.maxCap = clampf(fv, 4, 300);
        else if (k == "top_margin") c.topMargin = (v == "auto" || fv < 0.f) ? -1.f : clampf(fv, 0, 300);
        else if (k == "max_particles") c.maxParticles = std::clamp(atoi(v.c_str()), 200, 50000);
        else if (k == "fps") c.fps = std::clamp(atoi(v.c_str()), 30, 240);
        else if (k == "mouse") c.mouse = parseBool(v);
        else if (k == "holiday_2027") c.holiday2027 = parseBool(v);
        else if (k == "holiday_fireworks") c.holidayFireworks = parseBool(v);
        else if (k == "holiday_interaction") c.holidayInteraction = parseBool(v);
        else if (k == "icicles") c.icicles = parseBool(v);
        else if (k == "icicle_max_len") c.icicleMaxLen = clampf(fv, 6, 60);
        else if (k == "drift") c.drift = clampf(fv, 0, 2.5f);
        else if (k == "tint_warmth") c.tintWarmth = clampf(fv, -1.f, 1.f);
        else if (k == "crest_glint") c.crestGlint = clampf(fv, 0.f, 2.f);
        else if (k == "color_top") parseHex(v, c.top);
        else if (k == "color_mid") parseHex(v, c.mid);
        else if (k == "color_shadow") parseHex(v, c.shadow);
    }
    return c;
}

static void loadConfig() {
    std::ifstream file(cfgDir() + "/hyprsnow.conf");
    cfg = parseConfig(file);
}

// ============================================================ minimal JSON
struct J {
    enum T { Nul, Bool, Num, Str, Arr, Obj } t = Nul;
    double d = 0; bool b = false; std::string s;
    std::vector<J> a; std::vector<std::pair<std::string, J>> o;
    const J& operator[](const char* k) const {
        static const J nil;
        for (auto& p : o) if (p.first == k) return p.second;
        return nil;
    }
    const J& operator[](size_t i) const { static const J nil; return i < a.size() ? a[i] : nil; }
    const J& operator[](int i) const { return (*this)[static_cast<size_t>(i)]; }
    double num() const { return t == Num ? d : (t == Bool ? (b ? 1 : 0) : 0); }
    bool truthy() const { return t == Bool ? b : num() != 0; }
};
struct JP {
    const char *p, *e; int depth = 0;
    void ws() { while (p < e && (unsigned char)*p <= ' ') ++p; }
    std::string str() {
        std::string s;
        if (p >= e || *p != '"') return s;
        ++p;
        while (p < e && *p != '"') {
            if (*p == '\\' && p + 1 < e) {
                ++p;
                char c = *p;
                if (c == 'u') { s += '?'; p += std::min<ptrdiff_t>(4, e - p - 1); }
                else s += c == 'n' ? '\n' : c == 't' ? '\t' : c;
            } else s += *p;
            ++p;
        }
        if (p < e) ++p;
        return s;
    }
    J parse() {
        J j; ws();
        if (p >= e || ++depth > 64) { --depth; return j; }
        char c = *p;
        if (c == '{') {
            ++p; j.t = J::Obj;
            while (true) {
                ws(); if (p >= e) break;
                if (*p == '}') { ++p; break; }
                if (*p == ',') { ++p; continue; }
                std::string k = str(); ws();
                if (p < e && *p == ':') ++p;
                j.o.emplace_back(std::move(k), parse());
            }
        } else if (c == '[') {
            ++p; j.t = J::Arr;
            while (true) {
                ws(); if (p >= e) break;
                if (*p == ']') { ++p; break; }
                if (*p == ',') { ++p; continue; }
                j.a.push_back(parse());
            }
        } else if (c == '"') { j.t = J::Str; j.s = str(); }
        else if (c == 't') { j.t = J::Bool; j.b = true; p += 4; }
        else if (c == 'f') { j.t = J::Bool; p += 5; }
        else if (c == 'n') { p += 4; }
        else { j.t = J::Num; char* end = nullptr; j.d = strtod(p, &end); p = (end && end > p) ? end : p + 1; }
        if (p > e) p = e;
        --depth;
        return j;
    }
};
static J parseJson(const std::string& s) { JP jp{s.data(), s.data() + s.size()}; return jp.parse(); }

// ============================================================ Hyprland IPC
static std::string hyprDir() {
    std::string sig = envs("HYPRLAND_INSTANCE_SIGNATURE");
    std::string rt = envs("XDG_RUNTIME_DIR", "/tmp");
    std::string d = rt + "/hypr/" + sig;
    struct stat st{};
    if (stat(d.c_str(), &st) != 0) d = "/tmp/hypr/" + sig; // старые версии
    return d;
}
static std::string g_hyprDir;
static int connectUnix(const std::string& path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un a{}; a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
    if (connect(fd, (sockaddr*)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}
// A stale NIRI_SOCKET inherited from an old graphical session must not
// override the compositor we can actually use. Do not wait on a full backlog.
static bool niriSocketReachable(const std::string& path) {
    sockaddr_un addr{};
    if (path.empty() || path.size() >= sizeof(addr.sun_path)) return false;
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const int result = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    const int error = errno;
    close(fd);
    return result == 0 || error == EAGAIN || error == EINPROGRESS;
}
static std::string hyprReq(const std::string& cmd) {
    int fd = connectUnix(g_hyprDir + "/.socket.sock");
    if (fd < 0) return {};
    if (write(fd, cmd.data(), cmd.size()) < 0) { close(fd); return {}; }
    std::string out; char buf[16384]; ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) out.append(buf, (size_t)n);
    close(fd);
    return out;
}

// ============================================================ noise / wind field
static float hash2(int x, int y) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)(h ^ (h >> 16)) * (1.f / 4294967295.f);
}
static float vnoise(float x, float y) {
    float fx0 = std::floor(x), fy0 = std::floor(y);
    int ix = (int)fx0, iy = (int)fy0;
    float fx = x - fx0, fy = y - fy0;
    float ux = fx * fx * (3 - 2 * fx), uy = fy * fy * (3 - 2 * fy);
    float a = hash2(ix, iy), b = hash2(ix + 1, iy), c = hash2(ix, iy + 1), d = hash2(ix + 1, iy + 1);
    return (a + (b - a) * ux) + ((c + (d - c) * ux) - (a + (b - a) * ux)) * uy;
}
// дивергенция-свободное поле: v = curl(psi)
static void curlWind(float x, float y, float t, float& vx, float& vy) {
    const float s = 0.0035f, e = 1.0f;
    auto P = [&](float a, float b) {
        return vnoise(a * s + t * 0.05f, b * s - t * 0.031f) + 0.5f * vnoise(a * s * 2.3f - t * 0.09f, b * s * 2.3f + 11.f);
    };
    vx = (P(x, y + e) - P(x, y - e)) / (2 * e * s);
    vy = -(P(x + e, y) - P(x - e, y)) / (2 * e * s);
}

// ============================================================ simulation state
constexpr float CELL = 2.0f; // ширина столбца сугроба (мировые px)

struct Mon {
    std::string name;
    float x = 0, y = 0, w = 0, h = 0, scale = 1;
    float reservedTop = 0; // из j/monitors reserved[1]
    float topBarH = 0;     // макс. высота верхнего бара из j/layers на этом мониторе
    float topMargin = 0;   // итоговый умный отступ сверху для этого монитора
    std::string ws, sws;
    bool fullscreen = false, dpms = true;
    bool active() const { return !fullscreen && dpms; }
};
struct LayerRect {
    float x = 0, y = 0, w = 0, h = 0;
    int level = 2; // 2=top, 3=overlay
    std::string ns;
};
struct Icicle {
    float relX = 0;     // смещение от левого (fromRight=false) или правого (fromRight=true) края окна
    bool fromRight = false;
    float len = 0;      // текущая длина, px
    float maxLen = 14;  // предел намерзания для этой сосульки, px
    float width = 2.2f; // полуширина у основания, px
    float seed = 0;
};
struct Win {
    std::string addr;
    float x = 0, y = 0, w = 0, h = 0;
    std::string ws;
    int focus = 0;
    bool floating = false, fullscreen = false, mapped = true, hidden = false, visible = true, pinned = false;
    bool inGroup = false;
    std::vector<std::string> grouped;
    bool active = false, wasActive = false, seen = false, hasGeom = false;
    float vx = 0, vy = 0; double tGeom = 0;
    float origin = 0;            // мировой X столбца 0
    std::vector<float> h_, base; // высоты снега; базовый (скруглённый) профиль
    std::vector<Icicle> icicles; // сосульки вдоль скруглённых краёв
    float shedL = 0, shedR = 0;
    float seed = 0;
    float z() const { return (floating ? 1e6f : 0.f) - (float)focus; }
};
enum PT : uint8_t { FLAKE = 0, CLUMP = 1, DUST = 2, SHARD = 3 };
struct Particle {
    float x, y, vx, vy, r, m, ph, life;
    uint8_t type, layer;
    float ignore = 0;
    float spin = 0;      // угловая скорость (для вращения комков/осколков)
    float breakIn = 0;   // > 0: пласт распадётся в воздухе на более мелкие куски + пыль
    bool seasonalCap = false; // only weighted V4 cap packets
};

struct Sim {
    std::vector<Mon> mons;
    std::vector<LayerRect> layers; // активные перекрывающие layer-surface (top/overlay)
    std::unordered_map<std::string, std::unique_ptr<Win>> wins;
    std::vector<Win*> ztop;        // активные окна, сверху вниз
    std::vector<Particle> ps;
    float rounding = 22;
    float curWind = 14;
    float worldMinX = -4000.f, worldMaxX = 8000.f, worldMaxY = 4000.f;
    double t = 0;
    double geomActiveUntil = 0;
    float cx = -1e9f, cy = -1e9f, mvx = 0, mvy = 0; double tCursor = 0; bool cursorValid = false;
    float tanRepose() const { return std::tan(cfg.reposeDeg * 3.14159265f / 180.f); }
};
static Sim S;

// A small, temporary group drawn with the same premultiplied snowfall shader.
// Own the flakes independently while they are guided; their original mass,
// radius, phase and layer are retained. Never keep indices into S.ps across a
// simulation step: normal physics swaps/erases particles and may reallocate.
struct HolidayVec { float x = 0, y = 0; };
struct HolidayRect { float x = 0, y = 0, w = 0, h = 0; };
constexpr float HOLIDAY_LIFT_END = .7f, HOLIDAY_FORM_END = 4.1f;
constexpr float HOLIDAY_HOLD_END = 8.1f, HOLIDAY_END = 11.6f;
struct HolidayFlake {
    Particle p;
    HolidayVec from, lift, c1, c2, target, release, releaseV, drift, driftV;
    float delay = 0, phase = 0, sn = 0, cs = 0, peelDelay = 0, lastImpulse = -10;
    float targetSize = 4, targetAlpha = .8f, targetTint = .5f;
    bool hero = false;
    int capPacket = -1;
    bool land = false;
    HolidayVec landing;
    bool releaseStarted = false;
};
struct HolidaySpark { HolidayVec from, v; float born, life, radius, phase, tint; };
struct HolidayComet { HolidayVec from, to; HolidayRect envelope; float born, tint; };
struct HolidayCapDebit { float localX, mass; };
struct HolidayCapPacket {
    std::string window;
    HolidayVec source;
    float sourceLocalX = 0.f;
    float sourceOrigin = 0.f, sourceY = 0.f, sourceWidth = 0.f;
    size_t sourceCells = 0;
    std::vector<HolidayCapDebit> debits;
};
struct HolidaySeed { Particle p; int capPacket = -1; };
struct HolidayCapVisual { float origin,y,w; std::vector<float> heights; };
constexpr float HOLIDAY_COMET_TIME = .22f;
constexpr float HOLIDAY_BLOOM_TIME = .98f;
constexpr int HOLIDAY_SPARK_MAX = 96;
constexpr int HOLIDAY_FIREWORK_VERTEX_MAX = HOLIDAY_SPARK_MAX * 3 + 15;
struct HolidayScene {
    bool allowed = false, preview = false, played = false;
    int bursts = 0, gestureCount = 0;
    float lastGesture = -10;
    double nextTry = 0, nextDateCheck = 0, eligibleSince = -1;
    bool dateActive = false;
    float age = 0;
    int startBudget = 0;
    size_t startCount = 0, releasedCount = 0;
    size_t airborneCount = 0, capPacketCount = 0;
    double capLiftedMass = 0, capLandedMass = 0, capRefundedMass = 0;
    std::string output, window, workspace, specialWorkspace;
    HolidayRect monitor, box, anchor;
    std::vector<std::string> originalOverlaps;
    std::vector<HolidayFlake> flakes;
    std::vector<HolidaySpark> sparks;
    std::vector<HolidayComet> comets;
    std::vector<HolidayCapPacket> capPackets;
    std::unordered_map<std::string,HolidayCapVisual> capVisuals;
    bool running() const { return !flakes.empty(); }
    int reserved() const { return (int)flakes.size(); }
};
static HolidayScene H27;

static void recomputeWorldBounds() {
    if (S.mons.empty()) return;
    float minX = 1e9f, maxX = -1e9f, maxY = -1e9f;
    bool anyBar = false;
    for (const auto& m : S.mons) {
        minX = std::min(minX, m.x);
        maxX = std::max(maxX, m.x + m.w);
        maxY = std::max(maxY, m.y + m.h);
        if (m.reservedTop > 0.5f || m.topBarH > 0.5f) anyBar = true;
    }
    S.worldMinX = minX; S.worldMaxX = maxX; S.worldMaxY = maxY;
    for (auto& m : S.mons) {
        float detected = std::max(m.reservedTop, m.topBarH);
        if (cfg.topMargin < 0.f) {
            m.topMargin = detected; // auto: 0 на мониторе без верхнего бара
        } else if (cfg.topMargin == 0.f) {
            m.topMargin = 0.f;
        } else {
            // Если явно задано число (например, 40), не режем сугробы на втором мониторе без бара,
            // если хотя бы на одном мониторе бар/reserved обнаружен.
            m.topMargin = (detected > 0.5f || !anyBar) ? cfg.topMargin : 0.f;
        }
    }
}
static float topLimitAt(float wx) {
    for (const auto& m : S.mons) {
        if (wx >= m.x && wx < m.x + m.w) return m.y + m.topMargin;
    }
    return cfg.topMargin > 0.f ? cfg.topMargin : 0.f;
}

static float baseProfile(const Win& w, float wx) {
    float R = std::min({S.rounding, w.w * 0.5f, w.h * 0.5f});
    float l = wx - w.x, r = w.x + w.w - wx;
    float d = l < R ? R - l : (r < R ? R - r : 0.f);
    if (d <= 0) return w.y;
    return w.y + R - std::sqrt(std::max(0.f, R * R - d * d));
}
static void rebuildBase(Win& w) {
    w.base.resize(w.h_.size());
    for (size_t i = 0; i < w.h_.size(); ++i) w.base[i] = baseProfile(w, w.origin + (i + 0.5f) * CELL);
}
static void initIcicleSlots(Win& w) {
    w.icicles.clear();
    if (w.w < 60.f) return;
    float R = std::min({S.rounding, w.w * 0.5f, w.h * 0.5f});
    float span = std::min(w.w * 0.35f, std::max(18.f, R + 22.f));
    int perSide = std::clamp((int)(span / 12.f), 2, 5);
    auto addSide = [&](bool fromRight) {
        for (int k = 0; k < perSide; ++k) {
            float t = (k + 0.35f + frand(-0.18f, 0.18f)) / (float)perSide;
            float rx = clampf(4.f + t * (span - 6.f), 3.f, w.w * 0.45f);
            Icicle ic;
            ic.relX = rx;
            ic.fromRight = fromRight;
            ic.len = 0.f;
            ic.maxLen = frand(0.45f, 1.0f) * cfg.icicleMaxLen;
            ic.width = frand(1.5f, 3.0f);
            ic.seed = frand(0.f, 100.f);
            w.icicles.push_back(ic);
        }
    };
    addSide(false);
    addSide(true);
}
static float icicleWorldX(const Win& w, const Icicle& ic) {
    return ic.fromRight ? (w.x + w.w - ic.relX) : (w.x + ic.relX);
}

static void pushParticle(const Particle& p, bool priority = false) {
    // Guided flakes still count against the same particle budget.
    int available = std::max(0, cfg.maxParticles - H27.reserved());
    if ((int)S.ps.size() < available) { S.ps.push_back(p); return; }
    if (!priority || S.ps.empty()) return;
    // Приоритетная вставка (обрушение/рывок окна): сначала вытесняем дальние хлопья, затем пыль/любые хлопья
    for (int tries = 0; tries < 24; ++tries) {
        size_t idx = rng() % S.ps.size();
        if (!S.ps[idx].seasonalCap && S.ps[idx].type == FLAKE && S.ps[idx].layer == 0) { S.ps[idx] = p; return; }
    }
    for (int tries = 0; tries < 24; ++tries) {
        size_t idx = rng() % S.ps.size();
        if (!S.ps[idx].seasonalCap && (S.ps[idx].type == FLAKE || S.ps[idx].type == DUST)) { S.ps[idx] = p; return; }
    }
    // Временный запас для широких окон при закрытии — гарантированно без обрезки правого края
    if ((int)S.ps.size() < std::max(0,cfg.maxParticles+1500-H27.reserved())) S.ps.push_back(p);
}

static void emitDustPuff(float x, float y, float vx, float vy, int count, float spread, float ignore = 0.f) {
    for (int k = 0; k < count; ++k) {
        pushParticle({x + frand(-spread, spread), y + frand(-spread * 0.6f, 0.5f),
                      vx + frand(-65.f, 65.f), vy - frand(12.f, 68.f),
                      frand(0.7f, 1.8f) * cfg.flakeSize, 0.08f, frand(0, 6.283f),
                      frand(0.35f, 0.9f), DUST, 1, ignore, frand(-2.f, 2.f), 0.f}, true);
    }
}

static void emitMass(float x, float y, float mass, float vx, float vy, float spread, float ignore = 0.f, bool priority = true) {
    // масса снега -> рваные комки + пыль
    int guard = 0;
    while (mass > 0.35f && guard++ < 28) {
        float r = frand(1.5f, 3.8f) * cfg.flakeSize;
        float m = std::min(mass, 3.14159f * r * r * 0.55f);
        mass -= m;
        float pr = std::sqrt(m / (3.14159f * 0.55f));
        pushParticle({x + frand(-spread, spread), y + frand(-spread, 0),
                      vx + frand(-35, 35), vy + frand(-40, 20),
                      pr, m, frand(0, 6.283f), 1.f, CLUMP, 1, ignore, frand(-5.5f, 5.5f), 0.f}, priority);
        if (frand(0, 1) < 0.55f)
            pushParticle({x + frand(-spread, spread), y - frand(0, spread),
                          vx * 0.6f + frand(-60, 60), vy * 0.5f - frand(10, 80),
                          frand(0.6f, 1.3f) * cfg.flakeSize, 0.12f, frand(0, 6.283f),
                          frand(0.55f, 1.25f), DUST, 1, ignore, frand(-2.f, 2.f), 0.f}, priority);
    }
}

static void dropIcicles(Win& w, float baseVx, float baseVy, float fraction = 1.f) {
    if (w.icicles.empty()) return;
    for (auto& ic : w.icicles) {
        if (ic.len < 2.8f) continue;
        if (fraction < 0.99f && frand(0.f, 1.f) > fraction) continue;
        float wx = icicleWorldX(w, ic);
        float wy = baseProfile(w, wx);
        int pieces = ic.len > 13.f ? 2 : 1;
        for (int p = 0; p < pieces; ++p) {
            float py = wy + (p + 0.5f) * (ic.len / (float)pieces);
            pushParticle({wx + frand(-1.5f, 1.5f), py,
                          baseVx * 0.5f + frand(-28.f, 28.f) + S.curWind * 0.15f,
                          baseVy * 0.35f + frand(-15.f, 35.f),
                          clampf(ic.len * (pieces == 2 ? 0.28f : 0.42f), 2.2f, 7.5f),
                          0.2f, frand(-0.4f, 0.4f), frand(1.2f, 2.4f),
                          SHARD, 1, 0.25f, frand(-7.f, 7.f), 0.f}, true);
        }
        emitDustPuff(wx, wy + ic.len * 0.3f, baseVx * 0.3f, baseVy * 0.2f, 2, 2.5f, 0.2f);
        ic.len = 0.f;
    }
}

static bool occludedByLayer(float x, float y) {
    for (const auto& lr : S.layers) {
        if (x >= lr.x && x < lr.x + lr.w && y >= lr.y && y < lr.y + lr.h) return true;
    }
    return false;
}
static bool occluded(const Win* w, float x, float y) {
    if (occludedByLayer(x, y)) return true;
    for (Win* o : S.ztop) {
        if (o == w) return false;
        if (x >= o->x && x < o->x + o->w && y >= o->y - 0.5f && y < o->y + o->h) return true;
    }
    return false;
}

// ============================================================ New Year 2027
// The calendar is local civil time, not simulation time or a yearly recurrence.
static bool holidayDate(int year, int month, int day) {
    return (year == 2026 && month == 12 && day == 31) ||
           (year == 2027 && month == 1 && day >= 1 && day <= 7);
}
static bool holidayDateNow() {
    std::time_t t = std::time(nullptr);
    std::tm local{};
    return localtime_r(&t, &local) && holidayDate(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
}
static HolidayRect holidayMonitorRect(const Mon& m) { return {m.x, m.y, m.w, m.h}; }
static bool holidayContains(const HolidayRect& r, float x, float y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}
static bool holidayIntersects(const HolidayRect& a, const HolidayRect& b) {
    return a.x < b.x + b.w && a.x + a.w > b.x && a.y < b.y + b.h && a.y + a.h > b.y;
}
static bool holidayClearBox(const HolidayRect& b) {
    for (const auto& l : S.layers)
        if (holidayIntersects(b, {l.x, l.y, l.w, l.h})) return false;
    return true;
}
static float holidayCapGap(const Win& w) {
    // Keep clear of the actual (and potential next few seconds') bright cap.
    float peak = 0.f;
    for (float h : w.h_) peak = std::max(peak, h);
    return std::max(24.f, std::min(cfg.maxCap + 11.f, std::max(38.f, peak + 22.f)));
}
static bool holidayCapClearBox(const HolidayRect& b) {
    for (const auto* w : S.ztop) if (w->active) {
        // Include rounded corner descent, but keep the content beneath it
        // available instead of throwing a giant numeral across a bright cap.
        float upper = holidayCapGap(*w), lower = std::min(S.rounding, w->h * .5f) + 9.f;
        if (holidayIntersects(b, {w->x, w->y-upper, w->w, upper+lower})) return false;
    }
    return true;
}
static const Mon* holidayFindMonitor(const std::string& name) {
    for (const auto& m : S.mons) if (m.name == name) return &m;
    return nullptr;
}
static const Mon* holidayChooseMonitor() {
    // Unlike some legacy snowfall helpers, test both axes: vertically stacked
    // and negative-coordinate outputs must not share a festive region.
    if (cfg.mouse && S.cursorValid) for (const auto& m : S.mons)
        if (m.active() && holidayContains(holidayMonitorRect(m), S.cx, S.cy)) return &m;
    for (const Win* w : S.ztop) for (const auto& m : S.mons)
        if (w->active && m.active() && holidayContains(holidayMonitorRect(m), w->x + w->w * 0.5f, w->y + w->h * 0.5f)) return &m;
    for (const auto& m : S.mons) if (m.active()) return &m;
    return nullptr;
}
static HolidayRect holidayTargetBox(const Mon& m, const Win*& anchor) {
    anchor = nullptr;
    constexpr float aspect = 4.85f;
    const float left = m.x + 20, right = m.x + m.w - 20;
    const float top = m.y + m.topMargin + 20, bottom = m.y + m.h - 20;
    const float anchorTop = m.y + m.topMargin + 10;
    float width = std::min({1050.f, m.w * 0.62f, m.h * .23f * aspect, (bottom - top) * .36f * aspect});
    if (width < 104.f) return {};
    const HolidayRect screen = holidayMonitorRect(m);
    // Place above a visible window when possible. Prefer a genuinely open
    // strip above the window, rather than laying a banner across its content.
    for (auto* w : S.ztop) {
        if (!w->active || !holidayContains(screen, w->x + w->w * 0.5f, w->y + w->h * 0.5f)) continue;
        float x0 = std::max(left, w->x), x1 = std::min(right, w->x + w->w);
        // Prefer a broad, slightly shallower title in the clean strip over
        // a window. The existing bright cap is never allowed to strike through
        // the digits just to maximize their size.
        float gap = holidayCapGap(*w) + 1.f;
        float y1 = std::min(bottom, w->y - gap);
        float ww = std::min({width, x1 - x0, (y1 - anchorTop) * 6.15f});
        if (ww < width * .68f) continue;
        float hh = std::min(ww / aspect, y1 - anchorTop);
        HolidayRect b{x0 + (x1 - x0 - ww) * 0.5f, y1 - hh, ww, hh};
        if (!holidayClearBox(b) || !holidayCapClearBox(b)) continue;
        bool occupied = false;
        for (const auto* other : S.ztop) {
            if (other != w && other->active && holidayIntersects(b, {other->x, other->y, other->w, other->h})) { occupied = true; break; }
        }
        if (occupied) continue;
        anchor = w;
        return b;
    }
    // Tiled windows often leave no gap: the modest transparent numeral group
    // sits near the top, not screen center, and never covers a shell layer.
    for (float factor : {1.f, .86f, .72f, .60f}) {
        float ww = width * factor, height = ww / aspect;
        if (ww < 104.f || height > bottom-top) continue;
        std::vector<float> rows;
        for (float fy : {.025f,.10f,.22f,.34f}) rows.push_back(top + (bottom-top-height)*fy);
        // A near-fullscreen/top-tiled window may have no free strip above
        // it: explicitly try the upper content area below its titlebar cap.
        for (const auto* w : S.ztop) if (w->active) {
            if (w->x + w->w < left || w->x > right) continue;
            float y = w->y + std::min(S.rounding, w->h*.5f) + 12.f;
            if (y >= top && y + height <= bottom && y < m.y + m.h*.43f) rows.push_back(y);
        }
        std::sort(rows.begin(), rows.end());
        for (float y : rows) for (float fx : {.5f,.28f,.72f}) {
            HolidayRect b{clampf(m.x + m.w*fx - ww*.5f,left,right-ww), y, ww, height};
            if (holidayClearBox(b) && holidayCapClearBox(b)) return b;
        }
    }
    return {};
}
static HolidayVec holidayMix(HolidayVec a, HolidayVec b, float u) {
    return {a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u};
}
static void holidayCubic(std::vector<HolidayVec>& path, HolidayVec a, HolidayVec b, HolidayVec c, HolidayVec d) {
    if (path.empty()) path.push_back(a);
    for (int i = 1; i <= 24; ++i) {
        float u = i / 24.f;
        path.push_back(holidayMix(holidayMix(holidayMix(a, b, u), holidayMix(b, c, u), u),
                                  holidayMix(holidayMix(b, c, u), holidayMix(c, d, u), u), u));
    }
}
struct HolidaySegment { HolidayVec a, b; float length; };
struct HolidayTarget { float x, y, light, grain; bool hero; };
static std::vector<HolidayTarget> holidayTargets(const HolidayRect& b, int count) {
    // Hand-drawn rounded monoline digits. Sample real stroke arc length (not
    // just uniform Bezier t or a block font); no connecting segments between
    // glyphs. The same existing flakes then form a legible, airy numerogram.
    std::vector<HolidaySegment> segments;
    float total = 0;
    for (int digit = 0; digit < 4; ++digit) {
        std::vector<HolidayVec> p;
        if (digit == 1) { // 0
            holidayCubic(p, {.50f,.06f}, {.91f,.06f}, {.94f,.30f}, {.94f,.50f});
            holidayCubic(p, {.94f,.50f}, {.94f,.77f}, {.86f,.94f}, {.50f,.94f});
            holidayCubic(p, {.50f,.94f}, {.13f,.94f}, {.06f,.77f}, {.06f,.50f});
            holidayCubic(p, {.06f,.50f}, {.06f,.23f}, {.14f,.06f}, {.50f,.06f});
        } else if (digit == 3) { // 7
            p = {{.05f,.08f}, {.94f,.08f}, {.40f,.94f}};
        } else { // 2
            holidayCubic(p, {.08f,.26f}, {.15f,-.02f}, {.91f,-.03f}, {.91f,.28f});
            holidayCubic(p, {.91f,.28f}, {.91f,.54f}, {.26f,.62f}, {.10f,.93f});
            p.push_back({.94f,.93f});
        }
        float step = b.w / 4.f;
        auto world = [&](HolidayVec v) { return HolidayVec{b.x + step * (digit + .12f + .76f * v.x), b.y + b.h * (.10f + .80f * v.y)}; };
        for (size_t j = 1; j < p.size(); ++j) {
            HolidayVec a = world(p[j - 1]), z = world(p[j]);
            float len = std::hypot(z.x - a.x, z.y - a.y);
            if (len > 0.001f) { segments.push_back({a, z, len}); total += len; }
        }
    }
    std::vector<HolidayTarget> out;
    if (count <= 0 || segments.empty()) return out;
    out.reserve(count);
    size_t j = 0;
    float at = 0;
    const float halfStroke = clampf(std::sqrt(count / 400.f) * .047f * b.h, .024f * b.h, .10f * b.h);
    for (int i = 0; i < count; ++i) {
        float d = (i + 0.5f) * total / count;
        while (j + 1 < segments.size() && at + segments[j].length < d) at += segments[j++].length;
        const auto& s = segments[j];
        float u = clampf((d - at) / s.length, 0.f, 1.f);
        HolidayVec v = holidayMix(s.a, s.b, u);
        // Golden-angle stratification gives dense, rounded snow strokes with
        // lighter ragged edges. Every original flake gets a target; density
        // changes stroke thickness rather than stacking excess on one pixel.
        float cross = std::sin(i * 2.39996323f);
        float grain = std::copysign(std::pow(std::fabs(cross), 1.45f), cross) * halfStroke;
        float along = std::cos(i * 1.32471796f) * std::min(2.2f, halfStroke * .14f);
        v.x += ((s.b.x - s.a.x) * along - (s.b.y - s.a.y) * grain) / s.length;
        v.y += ((s.b.y - s.a.y) * along + (s.b.x - s.a.x) * grain) / s.length;
        v.x = clampf(v.x, b.x + 1.f, b.x + b.w - 1.f);
        v.y = clampf(v.y, b.y + 1.f, b.y + b.h - 1.f);
        // Cross-normal daylight: the raised upper-left edge catches a
        // continuous key light along the curves; the lower-right edge has
        // frosted blue depth. Reserve a few evenly spaced larger crystals.
        float ox = -(s.b.y-s.a.y)*grain/s.length, oy = (s.b.x-s.a.x)*grain/s.length;
        float light = .5f - (.58f*ox+.82f*oy)/std::max(2.f,halfStroke)*.45f;
        float edge = std::fabs(grain)/std::max(halfStroke,.001f);
        int heroCount = std::min(28,std::max(4,count/75));
        bool hero = (int)((i+1LL)*heroCount/count) != (int)(i*(long long)heroCount/count);
        out.push_back({v.x,v.y,clampf(light,0.f,1.f),edge,hero});
    }
    return out;
}
static bool holidayVisibleFlake(const Particle& p, const HolidayRect& rect) {
    // Identical center-based visibility criterion to the normal renderer on
    // this output, including uncovered top-strip gaps.
    return p.type == FLAKE && p.life > 0.f && std::isfinite(p.x) && std::isfinite(p.y) &&
           holidayContains(rect, p.x, p.y) && !occludedByLayer(p.x, p.y);
}
static HolidayVec holidayClampPoint(HolidayVec p, const HolidayRect& m) {
    return {clampf(p.x, m.x + 2.f, m.x + m.w - 2.f), clampf(p.y, m.y + 2.f, m.y + m.h - 2.f)};
}
// Heightfield mass is area (logical px²). Each packet represents the
// actual exposed cap columns that were removed, never a synthetic snow mass.
static bool holidayCapCell(const Win& w, size_t i, const Mon& m) {
    if (i>=w.h_.size() || i>=w.base.size() || !std::isfinite(w.h_[i]) || w.h_[i]<=.05f) return false;
    float x=w.origin+(i+.5f)*CELL,y=w.base[i]-w.h_[i];
    return holidayContains(holidayMonitorRect(m),x,y) && !occluded(&w,x,y) && !occludedByLayer(x,y);
}
static size_t holidayCapCellCount(const Mon& m) {
    size_t cells=0;
    for(const auto* w:S.ztop) if(w->active) for(size_t i=0;i<w->h_.size();++i)
        if(holidayCapCell(*w,i,m))++cells;
    return cells;
}
static void holidayHarvestCaps(const Mon& m, int slots, std::vector<HolidaySeed>& seeds) {
    if(slots<=0)return;
    size_t cells=holidayCapCellCount(m);
    if(!cells)return;
    // Coalesce neighboring visible columns to stay within the existing
    // priority allocation. Complete exposed columns are lifted, hidden and
    // neighboring-display cells untouched. Gaps don't create artificial mass.
    size_t remainingWindows=0;
    for(const auto* w:S.ztop) if(w->active) {
        for(size_t i=0;i<w->h_.size();++i) if(holidayCapCell(*w,i,m)){++remainingWindows;break;}
    }
    for(auto* w:S.ztop) if(w->active) {
        std::vector<size_t> exposed;
        for(size_t i=0;i<w->h_.size();++i) if(holidayCapCell(*w,i,m))exposed.push_back(i);
        if(exposed.empty())continue;
        int keep=(int)std::min<size_t>(remainingWindows-1,std::max(0,slots-1));
        int allot=std::min(slots-keep,std::max(1,(int)((size_t)slots*exposed.size()/cells)));
        allot=std::min(allot,(int)exposed.size());
        auto& visual=H27.capVisuals[w->addr];
        visual={w->origin,w->y,w->w,std::vector<float>(w->h_.size(),0.f)};
        for(int group=0;group<allot;++group,--slots) {
            size_t at=exposed.size()*group/allot,end=exposed.size()*(group+1)/allot;
            const size_t rep=exposed[at+(end-at)/2];
            float x=w->origin+(rep+.5f)*CELL,y=w->base[rep]-w->h_[rep];
            HolidayCapPacket packet; packet.window=w->addr;packet.source={x,y};packet.sourceLocalX=x-w->origin;
            packet.sourceOrigin=w->origin;packet.sourceY=w->y;packet.sourceWidth=w->w;packet.sourceCells=w->h_.size();
            float mass=0.f;
            for(size_t j=at;j<end;++j) {
                size_t i=exposed[j]; float before=w->h_[i];
                // The full visible height moves as weighted flakes. The
                // minimum omitted .05px is an imperceptible numerical residue.
                w->h_[i]=0.f;
                visual.heights[i]=before;
                float take=before*CELL; mass+=take;
                packet.debits.push_back({(i+.5f)*CELL,take});
            }
            if(mass<=0.f)continue;
            float phase=std::fmod((float)H27.capPackets.size()*2.39996323f+1.1f,6.2831853f);
            float radius=clampf(std::sqrt(mass/3.14159f)*.68f,1.15f,3.2f);
            Particle p{x,y,0.f,28.f,radius,mass,phase,1.f,FLAKE,1};p.seasonalCap=true;
            seeds.push_back({p,(int)H27.capPackets.size()});
            H27.capLiftedMass+=mass;H27.capPackets.push_back(std::move(packet));
        }
        cells-=exposed.size();--remainingWindows;
        if(slots<=0||!cells)break;
    }
}
static Win* holidayPacketWindow(const HolidayCapPacket& packet) {
    auto it=S.wins.find(packet.window);
    if(it!=S.wins.end())return it->second.get();
    for(auto* w:S.ztop)if(w->addr==packet.window)return w;
    return nullptr;
}
static bool holidayCapSurface(const Win& w,size_t i,const Mon& m,float& x,float& y,bool exposed) {
    if(i>=w.h_.size()||i>=w.base.size())return false;
    x=w.origin+(i+.5f)*CELL;y=w.base[i]-w.h_[i];
    if(!std::isfinite(y)||!holidayContains(holidayMonitorRect(m),x,y))return false;
    return !exposed || (w.active&&!occluded(&w,x,y));
}
// Return exactly the accepted heightfield area; never use the ordinary
// deposit() here, whose saturation deliberately discards overflow.
static float holidayDepositArea(Win& w,size_t i,const Mon& m,float mass,bool exposed) {
    float x,y;
    if(!holidayCapSurface(w,i,m,x,y,exposed)||mass<=0.f)return 0.f;
    float limit=std::min(cfg.maxCap,std::max(0.f,w.base[i]-(m.y+m.topMargin)));
    float add=std::min(mass/CELL,std::max(0.f,limit-w.h_[i]));
    float old=w.h_[i];w.h_[i]+=add;
    return (w.h_[i]-old)*CELL;
}
static float holidayRefundCap(HolidayFlake& f) {
    if(f.capPacket<0||f.capPacket>=(int)H27.capPackets.size())return 0.f;
    const Mon* m=holidayFindMonitor(H27.output);
    if(!m)return 0.f;
    const auto& packet=H27.capPackets[f.capPacket];
    Win* w=holidayPacketWindow(packet);if(!w)return 0.f;
    if(std::fabs(w->origin-packet.sourceOrigin)>.1f||std::fabs(w->y-packet.sourceY)>.1f||
       std::fabs(w->w-packet.sourceWidth)>.1f||w->h_.size()!=packet.sourceCells)return 0.f;
    float restored=0.f;
    for(const auto& debit:packet.debits) {
        size_t i=(size_t)(debit.localX/CELL);
        restored+=holidayDepositArea(*w,i,*m,std::min(debit.mass,std::max(0.f,f.p.m-restored)),false);
    }
    f.p.m=std::max(0.f,f.p.m-restored);H27.capRefundedMass+=restored;
    return restored;
}
static bool holidayFindLanding(const HolidayFlake& f,HolidayVec& destination) {
    if(f.capPacket<0||f.capPacket>=(int)H27.capPackets.size()||f.capPacket%5>=3)return false;
    const Mon* m=holidayFindMonitor(H27.output);
    if(!m||!m->active())return false;
    const auto& packet=H27.capPackets[f.capPacket];
    Win* w=holidayPacketWindow(packet);if(!w||!w->active)return false;
    const int center=(int)(packet.sourceLocalX/CELL);
    for(int delta:{0,-1,1,-2,2,-3,3}) {
        int i=center+delta;float x,y;
        if(i<0||!holidayCapSurface(*w,(size_t)i,*m,x,y,true))continue;
        if(y<f.release.y+8.f||y>f.release.y+320.f||std::fabs(x-f.release.x)>330.f)continue;
        if(w->h_[i]>=cfg.maxCap-.2f)continue;
        destination={x,y};return true;
    }
    return false;
}
static float holidayLandCap(HolidayFlake& f,float prevX,float prevY) {
    if(f.capPacket<0||f.capPacket>=(int)H27.capPackets.size()||f.p.vy<=0.f||f.p.y<prevY)return 0.f;
    const Mon* m=holidayFindMonitor(H27.output);if(!m||!m->active())return 0.f;
    // Swept downward crossing: whichever exposed roof is encountered first
    // catches the packet, even if it was not its original window.
    Win* hit=nullptr;int column=-1;float hitY=f.p.y+2.f,hitX=f.p.x;
    for(auto* w:S.ztop)if(w->active) {
        int i=(int)((f.p.x-w->origin)/CELL);float x,y;
        if(i<0||!holidayCapSurface(*w,(size_t)i,*m,x,y,true))continue;
        float a=clampf((y-prevY)/std::max(.001f,f.p.y-prevY),0.f,1.f);
        float crossX=prevX+(f.p.x-prevX)*a;
        i=(int)std::floor((crossX-w->origin)/CELL);
        if(i<0||!holidayCapSurface(*w,(size_t)i,*m,x,y,true))continue;
        if(prevY>y+1.f||f.p.y<y-1.f||y>=hitY)continue;
        hit=w;column=i;hitY=y;hitX=crossX;
    }
    if(!hit)return 0.f;
    float landed=0.f;
    for(int d:{0,-1,1,-2,2,-3,3,-4,4,-5,5}) {
        if(column+d<0)continue;
        landed+=holidayDepositArea(*hit,(size_t)(column+d),*m,std::max(0.f,f.p.m-landed),true);
    }
    f.p.m=std::max(0.f,f.p.m-landed);H27.capLandedMass+=landed;
    if(landed>0.f){f.p.x=hitX;f.p.y=hitY-1.f;}
    return landed;
}
static bool holidayStart() {
    if (!H27.preview && !holidayDateNow()) return false;
    const Mon* m = holidayChooseMonitor();
    if (!m) return false;
    const Win* anchor = nullptr;
    HolidayRect box = holidayTargetBox(*m, anchor);
    if (box.w <= 0) return false;
    HolidayRect monitor = holidayMonitorRect(*m);
    int count = 0;
    std::vector<uint8_t> extracted(S.ps.size(), 0);
    for (size_t i = 0; i < S.ps.size(); ++i)
        if (holidayVisibleFlake(S.ps[i], monitor)) { extracted[i] = 1; ++count; }
    // Stage the full visible field, never a sample of it. Sparse settings wait
    // for enough existing flakes and use a smaller composition instead of
    // synthesizing replacements. Exposed same-output cap mass transfers to
    // real weighted packets; hidden caps, debris, off-screen and other-output
    // particles remain owned by the ordinary simulation.
    int capSlots=std::min({768,cfg.maxParticles/3,std::max(0,cfg.maxParticles+1500-(int)S.ps.size())});
    int estimate=count+(int)std::min<size_t>(holidayCapCellCount(*m),capSlots);
    int required = std::max(60, std::min({180, cfg.maxParticles / 3, (int)(box.w * .30f)}));
    if (estimate < required) return false;
    float densityWidth = std::max(90.f, box.w * .64f);
    if (estimate < densityWidth) {
        float factor = std::max(.45f, std::sqrt(estimate / densityWidth));
        box.x += box.w * (1.f - factor) * .5f;
        box.y += box.h * (1.f - factor) * .5f;
        box.w *= factor; box.h *= factor;
    }
    std::vector<HolidaySeed> guided;
    guided.reserve(count);
    H27.capPackets.clear();H27.capVisuals.clear();H27.capLiftedMass=H27.capLandedMass=H27.capRefundedMass=0;
    H27.airborneCount=count;
    holidayHarvestCaps(*m,capSlots,guided);
    H27.capPacketCount=H27.capPackets.size();
    size_t k = 0;
    for (size_t i = 0; i < S.ps.size(); ++i) {
        if (extracted[i]) guided.push_back({S.ps[i],-1});
        else S.ps[k++] = S.ps[i];
    }
    S.ps.resize(k);
    count=(int)guided.size();
    auto targets = holidayTargets(box, count);
    auto byX = [](auto& a, auto& b) { return a.x == b.x ? a.y < b.y : a.x < b.x; };
    std::sort(guided.begin(),guided.end(),[&](const HolidaySeed& a,const HolidaySeed& b){return byX(a.p,b.p);});
    std::sort(targets.begin(), targets.end(), byX);
    const HolidayVec c{box.x + box.w * .5f, box.y + box.h * .5f};
    // Scale visual coverage, not identity or mass. At max_particles=50000
    // the small crystals remain individually nuanced and the counter of 0
    // remains open; the same originals regain normal radius/opacity on exit.
    const float density = std::min(1.f, std::max(420.f, box.w * 1.15f) / count);
    const float sizeScale = std::pow(density, .20f);
    const float alphaScale = std::pow(density, .60f);
    H27.flakes.reserve(guided.size());
    for (int i = 0; i < count; ++i) {
        HolidayFlake f{};
        f.p = guided[i].p; f.capPacket=guided[i].capPacket; f.from = {f.p.x, f.p.y}; f.target = {targets[i].x, targets[i].y};
        f.hero = targets[i].hero;
        f.phase = f.p.ph; f.sn = std::sin(f.phase); f.cs = std::cos(f.phase);
        float dx = f.from.x - c.x, dy = f.from.y - c.y, distance = std::hypot(dx, dy);
        HolidayVec tangent{-dy / std::max(distance, 1.f), dx / std::max(distance, 1.f)};
        float arc = clampf(distance * .42f, 40.f, std::min(m->w, m->h) * .31f);
        // All source positions participate, including those initially above
        // the numerals. Bounded Bezier controls give a coherent upward curl
        // with no screen-edge teleport or frame-dependent velocity spikes.
        f.lift = holidayClampPoint({f.from.x + tangent.x * (12.f + 10.f * f.sn),
                                   f.from.y - (20.f + 14.f * (f.cs + 1.f))}, monitor);
        f.c1 = holidayClampPoint({f.lift.x + tangent.x * arc, f.lift.y + tangent.y * arc - arc * .24f}, monitor);
        f.c2 = holidayClampPoint({f.target.x - tangent.x * arc * .5f, f.target.y - tangent.y * arc * .5f - arc * .25f}, monitor);
        f.delay = clampf(.58f * distance / std::max(m->w * .68f, 1.f) + .19f * (f.sn + 1.f) * .5f, 0.f, .79f);
        f.peelDelay = 2.f * (float)i / std::max(1, count - 1);
        float rawSize = f.p.r * (f.p.layer == 2 ? 3.3f : f.p.layer == 0 ? 2.6f : 2.5f);
        const auto& t = targets[i];
        const float core = 1.f - t.grain;
        const float tier = f.hero ? 1.28f : t.grain > .80f ? .93f : .99f + core*.12f;
        f.targetSize = std::max(2.f, clampf(rawSize * 1.23f * tier, 5.6f, 12.f) * sizeScale);
        f.targetAlpha = 1.f - std::pow(1.f - (.79f + .055f * f.sn + .065f*core + (f.hero?.025f:0.f)), alphaScale * 1.16f);
        f.targetTint = clampf(.12f + .66f*t.light + .13f*core + .025f*f.cs, .05f, .91f);
        if (t.light > .72f && t.grain > .72f && f.sn > .64f) f.targetTint = .96f;
        H27.flakes.push_back(f);
    }
    H27.age = 0; H27.played = true; H27.startBudget = cfg.maxParticles;
    H27.bursts = H27.gestureCount = 0; H27.lastGesture = -10.f;
    H27.startCount = H27.flakes.size(); H27.releasedCount = 0;
    H27.sparks.clear(); H27.comets.clear(); H27.output = m->name;
    H27.monitor = monitor; H27.box = box; H27.workspace = m->ws; H27.specialWorkspace = m->sws;
    H27.window = anchor ? anchor->addr : "";
    if (anchor) H27.anchor = {anchor->x, anchor->y, anchor->w, anchor->h};
    H27.originalOverlaps.clear();
    for (const auto* w : S.ztop)
        if (w->active && holidayIntersects(box, {w->x, w->y, w->w, w->h})) H27.originalOverlaps.push_back(w->addr);
    return true;
}
static bool holidayNear(float a, float b, float eps = 1.f) { return std::fabs(a - b) <= eps; }
static bool holidayPlacementValid() {
    const auto* m = holidayFindMonitor(H27.output);
    if (!m || !m->active() || H27.workspace != m->ws || H27.specialWorkspace != m->sws ||
        !holidayNear(H27.monitor.x, m->x) || !holidayNear(H27.monitor.y, m->y) ||
        !holidayNear(H27.monitor.w, m->w) || !holidayNear(H27.monitor.h, m->h) ||
        H27.box.y < m->y + m->topMargin || !holidayClearBox(H27.box) || !holidayCapClearBox(H27.box)) return false;
    if (!H27.window.empty()) {
        const Win* anchor = nullptr;
        for (auto* w : S.ztop) if (w->addr == H27.window && w->active) { anchor = w; break; }
        if (!anchor || !holidayNear(anchor->x, H27.anchor.x, 20.f) || !holidayNear(anchor->y, H27.anchor.y, 20.f) ||
            !holidayNear(anchor->w, H27.anchor.w, 20.f)) return false;
    }
    for (const auto* w : S.ztop) if (w->active && holidayIntersects(H27.box, {w->x, w->y, w->w, w->h}) &&
        std::find(H27.originalOverlaps.begin(), H27.originalOverlaps.end(), w->addr) == H27.originalOverlaps.end()) return false;
    return true;
}
static bool holidayReturnFlake(HolidayFlake& f) {
    if(f.p.m<=.0001f){++H27.releasedCount;return true;}
    // Keep the legacy priority-particle ceiling when the quota did not change.
    // If the user reduced it during the scene, do not append past the new
    // ordinary limit (any already-existing priority headroom is left intact).
    size_t ceiling = (size_t)(cfg.maxParticles + (cfg.maxParticles < H27.startBudget ? 0 : 1500));
    const Mon* m = holidayFindMonitor(H27.output);
    if (!m || !m->active() || !holidayContains(holidayMonitorRect(*m), f.p.x, f.p.y) ||
        !std::isfinite(f.p.x) || !std::isfinite(f.p.y) || S.ps.size() >= ceiling) return false;
    f.p.vx = clampf(f.p.vx, -100.f, 100.f);
    f.p.vy = clampf(f.p.vy, 12.f, 140.f);
    // The originals remain in the same budget throughout guidance. Release
    // them to ordinary physics directly, never to another display.
    S.ps.push_back(f.p); ++H27.releasedCount;
    return true;
}
static void holidayFinish(bool returnFlakes = true) {
    for (auto& f : H27.flakes) {
        // On cancellation (including all outputs paused), refund the actual
        // cap mass to its surviving source first, then ordinary fall if safe.
        if(f.capPacket>=0)holidayRefundCap(f);
        if(returnFlakes)holidayReturnFlake(f);
    }
    // One celebration per process: release the large temporary guidance
    // buffers, even if the user keeps the snow running for the rest of winter.
    std::vector<HolidayFlake>().swap(H27.flakes);
    std::vector<HolidaySpark>().swap(H27.sparks);
    std::vector<HolidayComet>().swap(H27.comets);
    std::vector<HolidayCapPacket>().swap(H27.capPackets);
    H27.capVisuals.clear();
    H27.age = 0;
}
static float holidayEase(float u) { u = clampf(u, 0.f, 1.f); return u * u * u * (u * (u * 6.f - 15.f) + 10.f); }
static HolidayVec holidayCurve(const HolidayFlake& f, float u) {
    float v = 1.f - u, a = v*v*v, b = 3.f*v*v*u, c = 3.f*v*u*u, d = u*u*u;
    return {a*f.lift.x + b*f.c1.x + c*f.c2.x + d*f.target.x,
            a*f.lift.y + b*f.c1.y + c*f.c2.y + d*f.target.y};
}
struct HolidayBloomPlan { HolidayVec origin; HolidayRect envelope; float radius = 0; };
static HolidayBloomPlan holidayBloomPlan(int index) {
    const auto& b = H27.box;
    const auto& m = H27.monitor;
    const Mon* mon = holidayFindMonitor(H27.output);
    if (!mon) return {};
    const float desired = clampf(b.h*.54f, 42.f, 62.f);
    // Whole bloom + streak/launch margin must fit; skip rather than draw over
    // the lettering, a bright titlebar cap, a dock, or a neighbor's screen.
    for (float factor : {1.f,.86f,.71f,.60f}) {
        const float r = desired*factor, pad = r+11.f;
        if (r < 30.f) continue;
        for (int flip : {0,1}) {
            bool right = (index==1) != (flip==1);
            float x = right ? b.x+b.w+pad+12.f : b.x-pad-12.f;
            for (float fy : {.48f,.59f,.35f,.72f}) {
                float y = clampf(b.y+b.h*fy,m.y+mon->topMargin+pad+2.f,m.y+m.h-pad-2.f);
                HolidayRect rect{x-pad,y-pad,2.f*pad,2.f*pad};
                if (rect.x < m.x+2.f || rect.x+rect.w > m.x+m.w-2.f ||
                    rect.y < m.y+mon->topMargin+2.f || rect.y+rect.h > m.y+m.h-2.f ||
                    holidayIntersects(rect,b) || !holidayClearBox(rect) || !holidayCapClearBox({rect.x-6.f, rect.y-6.f,rect.w+12.f,rect.h+12.f})) continue;
                return {{x,y},rect,r};
            }
        }
    }
    return {};
}
static HolidayVec holidaySparkAt(const HolidaySpark& s, float t) {
    float u = clampf(t/s.life,0.f,1.f), v = 1.f-u;
    float reach = 1.f-v*v*v; // quick coherent radial bloom, decelerating
    return {s.from.x+s.v.x*reach,s.from.y+s.v.y*reach+4.f*u*u};
}
static void holidayBurst(int index) {
    if (H27.sparks.size()+24 > HOLIDAY_SPARK_MAX) return;
    const auto plan = holidayBloomPlan(index);
    if (plan.radius <= 0.f) return;
    float tint = index==0 ? .10f : index==1 ? .53f : .94f;
    H27.comets.push_back({{plan.origin.x+(index==1?-7.f:7.f),plan.origin.y+std::min(30.f,plan.radius*.63f)},
                          plan.origin,plan.envelope,H27.age,tint});
    float birth = H27.age+HOLIDAY_COMET_TIME;
    for (int i=0;i<24;++i) {
        bool main = i<16;
        float a = ((i%8)+(i<8?0.f:i<16?.16f:.53f))*6.2831853f/8.f+(.12f*index);
        float reach = plan.radius*(i<8?.99f:i<16?.75f:.53f)*( .93f + .07f*(i%3)/2.f);
        float life = HOLIDAY_BLOOM_TIME-(i%3)*.025f;
        H27.sparks.push_back({plan.origin,{std::cos(a)*reach,std::sin(a)*reach},birth,life,
                               main?1.75f+(i%3)*.13f:1.16f,a,tint});
    }
}
static void holidayBrush() {
    if (!cfg.holidayInteraction || !cfg.mouse || !S.cursorValid || H27.gestureCount >= 6 ||
        H27.age - H27.lastGesture < .57f || H27.age >= HOLIDAY_HOLD_END - .9f) return;
    float speed2 = S.mvx*S.mvx + S.mvy*S.mvy;
    if (speed2 < 110.f * 110.f || !std::isfinite(speed2)) return;
    const auto& b = H27.box;
    float speed = std::sqrt(speed2), ux = S.mvx / speed, uy = S.mvy / speed;
    float sweep = std::min(76.f, speed * .085f);
    HolidayVec a{S.cx - ux*sweep, S.cy - uy*sweep};
    // Only a purposeful, moving stroke around the numerals enters this path.
    // The existing Hyprland cursor poll is reused; no input focus or overlay
    // event handler is installed, and idle hover has no effect.
    HolidayRect brushBox{std::min(a.x, S.cx) - 104.f, std::min(a.y, S.cy) - 104.f,
                         std::fabs(a.x-S.cx) + 208.f, std::fabs(a.y-S.cy) + 208.f};
    if (!holidayIntersects(brushBox, b)) return;
    bool hit = false;
    for (auto& f : H27.flakes) {
        if (H27.age - f.lastImpulse < .58f) continue;
        float px = f.target.x - a.x, py = f.target.y - a.y;
        float projection = clampf(px*ux + py*uy, 0.f, sweep);
        float dx = px - ux*projection, dy = py - uy*projection;
        float d2 = dx*dx + dy*dy;
        if (d2 >= 102.f * 102.f) continue;
        float distance = std::sqrt(d2), side = ux*dy - uy*dx;
        float falloff = 1.f - distance / 102.f;
        float force = (1170.f + std::min(150.f, speed * .12f)) * std::sqrt(falloff);
        float sign = side > 0.f ? 1.f : side < 0.f ? -1.f : (f.sn >= 0.f ? 1.f : -1.f);
        // The gap opens along the swipe and curls away on both sides; each
        // individual crystal subsequently springs back to its exact stroke.
        f.driftV.x += force * (ux*.79f - uy*sign*.61f);
        f.driftV.y += force * (uy*.79f + ux*sign*.61f);
        float v = std::hypot(f.driftV.x, f.driftV.y);
        if (v > 1320.f) { f.driftV.x *= 1320.f / v; f.driftV.y *= 1320.f / v; }
        f.lastImpulse = H27.age; hit = true;
    }
    if (hit) { H27.lastGesture = H27.age; ++H27.gestureCount; }
}
static void holidayUpdate(float dt) {
    if (!H27.allowed || !cfg.holiday2027) { if (H27.running()) holidayFinish(); return; }
    if (H27.played && !H27.running()) return;
    if (S.t >= H27.nextDateCheck) { H27.dateActive = H27.preview || holidayDateNow(); H27.nextDateCheck = S.t + 1.0; }
    if (!H27.dateActive) { H27.eligibleSince = -1; if (H27.running()) holidayFinish(); return; }
    if (H27.eligibleSince < 0) H27.eligibleSince = S.t;
    if (!H27.running()) {
        if (S.t - H27.eligibleSince > 20.0) { H27.played = true; return; }
        bool hasRoof=false;
        if(const Mon* m=holidayChooseMonitor())for(const Win* w:S.ztop)if(w->active && w->h_.size()>1 &&
            holidayContains(holidayMonitorRect(*m),w->x+w->w*.5f,w->y)){hasRoof=true;break;}
        if (S.t >= H27.nextTry && S.t >= (hasRoof?9.0:4.0)) { H27.nextTry = S.t + .55; holidayStart(); }
        if (!H27.running()) return;
    }
    if (!holidayPlacementValid() || cfg.maxParticles < H27.startBudget) { holidayFinish(); return; }
    H27.age += dt;
    if (!cfg.holidayFireworks) { H27.sparks.clear(); H27.comets.clear(); }
    constexpr float burstAt[] = {4.45f, 5.61f, 6.77f};
    while (H27.bursts < 3 && H27.age >= burstAt[H27.bursts]) {
        int index = H27.bursts++;
        if (cfg.holidayFireworks) holidayBurst(index);
    }
    H27.sparks.erase(std::remove_if(H27.sparks.begin(), H27.sparks.end(), [](const HolidaySpark& s) { return H27.age >= s.born + s.life; }), H27.sparks.end());
    H27.comets.erase(std::remove_if(H27.comets.begin(), H27.comets.end(), [](const HolidayComet& c) { return H27.age >= c.born+HOLIDAY_COMET_TIME+HOLIDAY_BLOOM_TIME; }), H27.comets.end());
    const auto& m = H27.monitor;
    if (H27.age >= HOLIDAY_FORM_END && H27.age < HOLIDAY_HOLD_END) holidayBrush();
    float sway = holidayEase((H27.age - HOLIDAY_FORM_END) / .25f);
    const float sinT = std::sin(H27.age * 1.9f), cosT = std::cos(H27.age * 1.9f);
    for (size_t i = 0; i < H27.flakes.size();) {
        auto& f = H27.flakes[i];
        float prevX=f.p.x,prevY=f.p.y;
        float peel = H27.age - HOLIDAY_HOLD_END - f.peelDelay;
        if (H27.age < HOLIDAY_LIFT_END) {
            auto p = holidayMix(f.from, f.lift, holidayEase(H27.age / HOLIDAY_LIFT_END));
            f.p.x = p.x; f.p.y = p.y;
        } else if (H27.age < HOLIDAY_FORM_END) {
            float u = holidayEase((H27.age - HOLIDAY_LIFT_END - f.delay) / (HOLIDAY_FORM_END - HOLIDAY_LIFT_END - f.delay));
            auto p = holidayCurve(f, u);
            f.p.x = p.x; f.p.y = p.y;
        } else if (peel < 0.f) {
            // Damped elastic fracture, recovery within approximately one
            // second. Idle particles simply twinkle (no continuous force).
            f.driftV.x += (-88.f*f.drift.x - 16.5f*f.driftV.x)*dt;
            f.driftV.y += (-88.f*f.drift.y - 16.5f*f.driftV.y)*dt;
            f.drift.x += f.driftV.x*dt; f.drift.y += f.driftV.y*dt;
            float d2 = f.drift.x*f.drift.x + f.drift.y*f.drift.y;
            if (d2 > 52.f*52.f) { float s = 52.f/std::sqrt(d2); f.drift.x *= s; f.drift.y *= s; f.driftV.x *= .35f; f.driftV.y *= .35f; }
            f.p.x = f.target.x + f.drift.x + sway * 1.15f * (f.sn*cosT + f.cs*sinT);
            f.p.y = f.target.y + f.drift.y + sway * 1.15f * (f.cs*cosT - f.sn*sinT);
        } else {
            if (!f.releaseStarted) {
                f.releaseStarted = true;
                f.release = {f.p.x, f.p.y};
                float side = f.target.x < H27.box.x + H27.box.w*.5f ? -1.f : 1.f;
                // Reopen the field, not a concentrated white veil drifting
                // across the window. Depth and original source direction
                // spread the peeling crystals at different speeds.
                float spread = clampf((f.from.x - f.target.x) * .24f, -105.f, 105.f);
                f.releaseV = {60.f*f.sn + spread + S.curWind*.42f + side*27.f,
                              16.f + 20.f*(f.cs+1.f) + f.p.layer*14.f};
                f.land=holidayFindLanding(f,f.landing);
            }
            float u = clampf(peel, 0.f, 1.5f), s = u / 1.5f;
            float bow = 4.f*s*(1.f-s);
            f.p.x = f.release.x + f.releaseV.x*u + bow*18.f*f.sn;
            f.p.y = f.release.y + f.releaseV.y*u + 22.f*u*u - bow*10.f;
            f.p.vx = f.releaseV.x + (4.f/1.5f)*(1.f-2.f*s)*18.f*f.sn;
            f.p.vy = f.releaseV.y + 44.f*u - (4.f/1.5f)*(1.f-2.f*s)*10.f;
            if(f.land) {
                // Short, accelerating downward arc to a real roof; it is
                // not attached to stale geometry and must collide to land.
                float q=s*s;
                f.p.x=f.release.x+(f.landing.x-f.release.x)*holidayEase(s)+bow*13.f*f.sn;
                f.p.y=f.release.y+(f.landing.y+4.f-f.release.y)*q-bow*7.f;
                f.p.vx=(f.landing.x-f.release.x)/1.5f;
                f.p.vy=std::max(12.f,(f.landing.y-f.release.y)*2.f*s/1.5f);
            }
        }
        auto p = holidayClampPoint({f.p.x, f.p.y}, m); f.p.x = p.x; f.p.y = p.y;
        // Peel the text into real normal snow progressively, left to right.
        // The reinserted flakes immediately regain ordinary collision physics.
        bool settled=peel>=0.f&&holidayLandCap(f,prevX,prevY)>0.f;
        if(settled||peel>=1.5f) {
            if(settled&&f.p.m>.0001f){f.p.ignore=.16f;f.p.vx=45.f*f.sn;}
            holidayReturnFlake(f);
            if (i + 1 < H27.flakes.size()) H27.flakes[i] = H27.flakes.back();
            H27.flakes.pop_back();
            continue;
        }
        ++i;
    }
    if (H27.age >= HOLIDAY_END || H27.flakes.empty()) holidayFinish();
}

// перенос сугроба при изменении геометрии (мировые координаты, без растяжения)
static void applyGeometry(Win& w, float nx, float ny, float nw, float nh, bool emit, double tnow) {
    if (!w.hasGeom) {
        w.x = nx; w.y = ny; w.w = nw; w.h = nh; w.origin = nx; w.hasGeom = true; w.tGeom = tnow;
        w.h_.assign((size_t)std::max(1.f, std::floor(nw / CELL)), 0.f);
        rebuildBase(w);
        initIcicleSlots(w);
        return;
    }
    float dx = nx - w.x, dy = ny - w.y;
    bool resized = std::fabs(nw - w.w) > 0.5f;
    double dt = std::max(1e-3, tnow - w.tGeom);
    float nvx = resized ? 0.f : dx / (float)dt, nvy = (resized && std::fabs(dy) < 1) ? 0.f : dy / (float)dt;
    if (std::fabs(dx) < 0.01f && std::fabs(dy) < 0.01f && !resized && std::fabs(nh - w.h) < 0.5f) {
        w.vx *= 0.5f; w.vy *= 0.5f; w.tGeom = tnow; return;
    }
    S.geomActiveUntil = std::max(S.geomActiveUntil, tnow + 0.6);
    // инерция, быстрое сдвижение и отрыв при опускании окна вниз
    float ax = (nvx - w.vx) / (float)dt, ay = (nvy - w.vy) / (float)dt;
    float acc = std::sqrt(ax * ax + ay * ay);
    float coh = 1.1f - cfg.cohesion * 0.5f;
    float frac = 0.f;
    if (acc > 1400.f) frac = std::max(frac, clampf((acc - 1400.f) / 10000.f, 0.f, 0.7f) * coh);
    if (nvy > 260.f) frac = std::max(frac, clampf((nvy - 260.f) * (float)dt * 0.0022f, 0.f, 0.55f));
    if (std::fabs(nvx) > 420.f) frac = std::max(frac, clampf((std::fabs(nvx) - 420.f) * (float)dt * 0.0016f, 0.f, 0.35f) * coh);
    if (emit && frac > 0.005f) {
        float accM = 0.f, accX = 0.f, accY = 0.f;
        for (size_t i = 0; i < w.h_.size(); i += 2) {
            float take = w.h_[i] * frac;
            if (i + 1 < w.h_.size()) { float t2 = w.h_[i + 1] * frac; w.h_[i + 1] -= t2; take += t2; }
            w.h_[i] -= w.h_[i] * frac;
            if (take <= 0.01f) continue;
            float cm = take * CELL;
            accM += cm;
            accX += (w.origin + (i + 1) * CELL) * cm;
            accY += (w.base[i] - w.h_[i]) * cm;
            if (accM >= 1.0f) {
                emitMass(accX / accM, accY / accM, accM,
                         clampf(nvx * 0.45f, -450.f, 450.f) + frand(-45, 45),
                         std::min(nvy * 0.3f, 0.f) - frand(45, 130), 2.5f, 0.35f);
                accM = accX = accY = 0.f;
            }
        }
        if (accM > 0.2f) {
            emitMass(accX / accM, accY / accM, std::max(0.45f, accM),
                     clampf(nvx * 0.45f, -450.f, 450.f), std::min(nvy * 0.3f, 0.f) - 60.f, 2.5f, 0.35f);
        }
        if (acc > 2200.f || nvy > 360.f || std::fabs(nvx) > 580.f) {
            dropIcicles(w, nvx, nvy, clampf(frac * 2.2f, 0.25f, 1.f));
        }
    }
    w.vx = nvx; w.vy = nvy; w.tGeom = tnow;

    if (!resized) {
        w.origin += dx; // перенос вместе с окном
        w.x = nx; w.y = ny; w.h = nh;
        rebuildBase(w);
        return;
    }
    // ресайз: столбцы зафиксированы в мире; то, что ушло из-под окна, обрушивается
    size_t nn = (size_t)std::max(1.f, std::floor(nw / CELL));
    std::vector<float> nh_(nn, 0.f);
    std::vector<uint8_t> used(w.h_.size(), 0);
    for (size_t i = 0; i < nn; ++i) {
        float cxw = nx + (i + 0.5f) * CELL;
        long j = (long)std::floor((cxw - w.origin) / CELL);
        if (j >= 0 && j < (long)w.h_.size() && !used[j]) { nh_[i] = w.h_[j]; used[j] = 1; }
    }
    if (emit) {
        float acc2 = 0, ax0 = 0, ay0 = 0; int cnt = 0;
        for (size_t j = 0; j < w.h_.size(); ++j) {
            if (used[j] || w.h_[j] < 0.05f) continue;
            float cxw = w.origin + (j + 0.5f) * CELL;
            acc2 += w.h_[j] * CELL; ax0 += cxw; ay0 += w.base[j] - w.h_[j] * 0.5f; ++cnt;
            if (cnt >= 3) { emitMass(ax0 / cnt, ay0 / cnt, acc2, frand(-25, 25), frand(-35, 10), 3.f, 0.25f); acc2 = ax0 = ay0 = 0; cnt = 0; }
        }
        if (cnt) emitMass(ax0 / cnt, ay0 / cnt, acc2, 0, -10, 3.f, 0.25f);
        if (nw < w.w - 16.f) dropIcicles(w, 0.f, 0.f, 0.65f);
    }
    w.h_.swap(nh_);
    w.x = nx; w.y = ny; w.w = nw; w.h = nh; w.origin = nx;
    rebuildBase(w);
    if (w.icicles.empty()) initIcicleSlots(w);
}

// Естественный распад сугроба при закрытии окна:
// пласты и куски разного размера с разной скоростью, вращением, каскадным распадом в воздухе и без обрезки правого края.
static void dropAll(Win& w) {
    dropIcicles(w, w.vx, w.vy, 1.f);
    size_t n = w.h_.size();
    if (n == 0) return;

    struct Slice { size_t a, b; float mass, cx, cy, avgH; };
    std::vector<Slice> slices;
    slices.reserve(n / 5 + 4);

    // Адаптивный размер пластов для широких окон, чтобы покрыть 100% ширины без обрезки правого края
    size_t minSpan = n > 600 ? 6 : 4;
    size_t maxSpan = n > 600 ? 18 : 13;
    size_t i = 0;
    while (i < n) {
        size_t span = minSpan + (rng() % (maxSpan - minSpan + 1));
        size_t j = std::min(n, i + span);
        float m = 0.f, sumX = 0.f, sumY = 0.f, maxH = 0.f;
        for (size_t k = i; k < j; ++k) {
            if (w.h_[k] <= 0.03f) continue;
            float cm = w.h_[k] * CELL;
            float cxw = w.origin + (k + 0.5f) * CELL;
            m += cm;
            sumX += cxw * cm;
            sumY += (w.base[k] - w.h_[k] * 0.5f) * cm;
            maxH = std::max(maxH, w.h_[k]);
        }
        if (m > 0.25f) {
            slices.push_back({i, j, m, sumX / m, sumY / m, maxH});
        }
        i = j;
    }

    // Перемешиваем порядок вставки, чтобы при экстремальной нагрузке бюджет распределялся равномерно по всей ширине
    std::shuffle(slices.begin(), slices.end(), rng);
    float centerX = w.x + w.w * 0.5f;
    float halfW = std::max(20.f, w.w * 0.5f);
    float windBias = clampf(S.curWind * 0.35f, -45.f, 45.f);

    for (const auto& sl : slices) {
        // Нормированная позиция от центра (-1..1): центр проваливается чуть раньше, края разваливаются веером и ветром
        float rel = (sl.cx - centerX) / halfW;
        float distC = std::fabs(rel);
        float cascade = distC * 0.16f + frand(0.02f, 0.10f); // каскадная задержка вторичного распада в воздухе

        // Начальный разлёт: центр чуть быстрее вниз, края слегка расходятся в стороны + подхват ветром
        float baseVx = rel * frand(16.f, 52.f) + windBias + w.vx * 0.3f + frand(-18.f, 18.f);
        float baseVy = frand(-38.f, 22.f) + (1.f - distC) * 42.f + w.vy * 0.25f;

        // 1) Основной крупный пласт (если массы достаточно) — падает, вращается и распадается каскадно через breakIn сек
        float rem = sl.mass;
        if (rem > 5.5f) {
            float slabM = std::min(rem * frand(0.45f, 0.72f), 42.f);
            rem -= slabM;
            float slabR = clampf(std::sqrt(slabM / (3.14159f * 0.52f)), 2.6f, 6.2f) * cfg.flakeSize;
            pushParticle({sl.cx + frand(-3.f, 3.f), sl.cy + frand(-2.f, 2.f),
                          baseVx * frand(0.75f, 1.15f), baseVy * frand(0.7f, 1.1f),
                          slabR, slabM, frand(0, 6.283f), 1.f,
                          CLUMP, 1, 0.22f, (rel >= 0 ? 1.f : -1.f) * frand(1.8f, 6.5f), cascade}, true);
        }

        // 2) Средние и мелкие куски по ширине пласта
        float spanPx = (float)(sl.b - sl.a) * CELL * 0.45f;
        int subGuard = 0;
        while (rem > 0.4f && subGuard++ < 6) {
            float r = frand(1.3f, 3.4f) * cfg.flakeSize;
            float m = std::min(rem, 3.14159f * r * r * 0.55f);
            rem -= m;
            float pr = std::sqrt(m / (3.14159f * 0.55f));
            pushParticle({sl.cx + frand(-spanPx, spanPx), sl.cy + frand(-sl.avgH * 0.4f, 2.f),
                          baseVx + frand(-38.f, 38.f), baseVy + frand(-32.f, 38.f),
                          pr, m, frand(0, 6.283f), 1.f,
                          CLUMP, 1, 0.22f, frand(-7.f, 7.f), 0.f}, true);
        }

        // 3) Лёгкое облачко снежной пудры при разломе пласта
        if (sl.avgH > 1.5f) {
            int dustN = sl.avgH > 8.f ? 2 : 1;
            emitDustPuff(sl.cx, sl.cy - sl.avgH * 0.25f, baseVx * 0.55f, baseVy * 0.35f, dustN, spanPx * 0.6f, 0.2f);
        }
    }
    w.h_.assign(n, 0.f);
}

static void deposit(Win& w, int i, float mass, float r) {
    int k = std::max(1, (int)std::ceil(r / CELL));
    float wsum = 0;
    for (int d = -k; d <= k; ++d) wsum += 1.f - std::fabs((float)d) / (k + 1);
    for (int d = -k; d <= k; ++d) {
        int j = i + d;
        if (j < 0 || j >= (int)w.h_.size()) continue;
        float cxw = w.origin + (j + 0.5f) * CELL;
        float capLimit = std::min(cfg.maxCap, std::max(0.f, w.base[j] - topLimitAt(cxw)));
        float add = mass * (1.f - std::fabs((float)d) / (k + 1)) / wsum / CELL;
        w.h_[j] = std::min(capLimit, w.h_[j] + add);
    }
}
static bool collide(Particle& p, float oy) {
    for (Win* w : S.ztop) {
        if (p.x < w->x || p.x >= w->x + w->w) continue;
        int i = (int)((p.x - w->origin) / CELL);
        if (i < 0 || i >= (int)w->h_.size()) continue;
        float s = w->base[i] - w->h_[i];
        if (oy <= s + 1.f && p.y >= s - p.r * 0.3f) {
            if (occluded(w, p.x, s)) continue;
            if(p.seasonalCap) {
                const Mon* m=nullptr;
                for(const auto& mon:S.mons)if(mon.active()&&holidayContains(holidayMonitorRect(mon),p.x,s)){m=&mon;break;}
                if(!m)continue;
                float accepted=0.f;
                for(int d:{0,-1,1,-2,2,-3,3,-4,4,-5,5})if(i+d>=0)
                    accepted+=holidayDepositArea(*w,(size_t)(i+d),*m,std::max(0.f,p.m-accepted),true);
                p.m=std::max(0.f,p.m-accepted);H27.capLandedMass+=accepted;
                if(p.m<=.0001f)return true;
                p.ignore=.16f; // Overflow continues falling rather than silently disappearing.
                return false;
            }
            float sp = std::sqrt(p.vx * p.vx + p.vy * p.vy);
            if (p.type == CLUMP) {
                if (sp > 200.f) {
                    // быстрый удар комка: 55% вминается, 45% — брызги пыли
                    deposit(*w, i, p.m * 0.55f, p.r);
                    int n = std::clamp(3 + (int)(p.m / 2.2f), 3, 10);
                    for (int k = 0; k < n; ++k)
                        pushParticle({p.x + frand(-2.f, 2.f), s - 1.f,
                                      p.vx * 0.35f + frand(-115, 115), -frand(0.15f, 0.45f) * sp,
                                      frand(0.65f, 1.5f) * cfg.flakeSize, p.m * 0.45f / n,
                                      frand(0, 6.283f), frand(0.45f, 1.15f), DUST, 1, 0.1f, frand(-2, 2), 0.f});
                } else {
                    // мягкое падение комка: вминается + лёгкий «пух» снежной пыли
                    deposit(*w, i, p.m * 0.85f, p.r);
                    if (sp > 55.f || p.m > 1.8f) {
                        int n = std::clamp(2 + (int)(p.m / 3.5f), 2, 5);
                        emitDustPuff(p.x, s - 1.f, p.vx * 0.25f, -std::min(sp * 0.18f, 40.f), n, p.r * 0.9f, 0.1f);
                    }
                }
            } else if (p.type == SHARD) {
                // осколок сосульки разбивается в искристую пыль
                emitDustPuff(p.x, s - 1.f, p.vx * 0.2f, -25.f, 3, 2.5f, 0.1f);
            } else {
                deposit(*w, i, p.m, p.r);
            }
            return true;
        }
    }
    return false;
}

static void relax(Win& w, float dt) {
    size_t n = w.h_.size();
    if (n < 2) return;
    float tanR = S.tanRepose() * CELL;
    static std::vector<float> dlt;
    // Нормируем интенсивность релаксации на реальный dt (эквивалентно 2 итерациям при 1/120)
    int iters = (dt > 1.f / 80.f) ? 2 : 1;
    float factor = clampf(0.25f * (dt * 240.f / (float)iters), 0.08f, 0.42f);
    float big = 0;
    for (int it = 0; it < iters; ++it) {
        dlt.assign(n, 0.f);
        for (size_t i = 0; i + 1 < n; ++i) {
            float si = w.base[i] - w.h_[i], sj = w.base[i + 1] - w.h_[i + 1];
            float diff = sj - si; // >0: i выше
            if (diff > tanR && w.h_[i] > 0) {
                float m = std::min(w.h_[i] * 0.5f, (diff - tanR) * factor);
                dlt[i] -= m; dlt[i + 1] += m; big = std::max(big, m);
            } else if (-diff > tanR && w.h_[i + 1] > 0) {
                float m = std::min(w.h_[i + 1] * 0.5f, (-diff - tanR) * factor);
                dlt[i + 1] -= m; dlt[i] += m; big = std::max(big, m);
            }
        }
        for (size_t i = 0; i < n; ++i) w.h_[i] = std::max(0.f, w.h_[i] + dlt[i]);
    }
    // кромка: на крайнем столбце дуга вертикальна — удерживается лишь кромка от сцепления
    float lip = 0.6f + cfg.cohesion * 1.6f;
    auto edge = [&](size_t i, float& acc, float dir) {
        if (w.h_[i] > lip) { acc += (w.h_[i] - lip) * CELL; w.h_[i] = lip; }
        float thr = 3.f * cfg.flakeSize;
        if (acc > thr) {
            if (!occluded(&w, w.origin + (i + 0.5f) * CELL, w.base[i]))
                emitMass(w.origin + (i + 0.5f) * CELL + dir * 2, w.base[i] - 1, acc,
                         dir * frand(10, 35) + w.vx * 0.3f + S.curWind * 0.25f, frand(-5, 15), 1.5f, 0.15f);
            acc = 0;
        }
    };
    edge(0, w.shedL, -1); edge(n - 1, w.shedR, 1);
    // лавинная пыль при больших сходах
    if (big > 0.6f && frand(0, 1) < 0.3f) {
        size_t i = (size_t)frand(0, (float)n - 1);
        pushParticle({w.origin + i * CELL, w.base[i] - w.h_[i] - 1, frand(-40, 40), -frand(10, 50),
                      frand(0.5f, 1.1f), 0.05f, frand(0, 6.283f), 0.8f, DUST, 1});
    }
}

// Поверхностный дрейф (позёмка) при сильном порыве ветра gx
static void applySurfaceDrift(Win& w, float gx, float dt) {
    if (cfg.drift <= 0.01f || w.h_.size() < 4) return;
    float windMag = std::fabs(gx);
    float thresh = 15.f + cfg.cohesion * 18.f;
    if (windMag <= thresh) return;

    float excess = (windMag - thresh) * cfg.drift;
    int dir = gx >= 0.f ? 1 : -1;
    size_t n = w.h_.size();
    float moveFrac = clampf(excess * (0.0085f + 0.012f * (1.f - cfg.cohesion)) * dt, 0.f, 0.22f);

    // Идём против ветра, чтобы снег плавно перетекал по крыше в сторону ветра
    auto stepCol = [&](size_t i) {
        float h = w.h_[i];
        if (h <= 1.2f) return;
        float cxw = w.origin + (i + 0.5f) * CELL;
        float s = w.base[i] - h;
        if (occluded(&w, cxw, s)) return;

        float loose = h - 1.0f;
        float take = std::min(loose * 0.35f, loose * moveFrac);
        if (take <= 1e-4f) return;
        w.h_[i] -= take;

        int j = (int)i + dir;
        if (j >= 0 && j < (int)n) {
            float nxw = w.origin + (j + 0.5f) * CELL;
            float capLim = std::min(cfg.maxCap, std::max(0.f, w.base[j] - topLimitAt(nxw)));
            float added = std::min(take, std::max(0.f, capLim - w.h_[j]));
            w.h_[j] += added;
            float overflow = take - added;
            if (overflow > 0.f) (dir > 0 ? w.shedR : w.shedL) += overflow * CELL;
        } else {
            // Срыв с подветренного угла
            (dir > 0 ? w.shedR : w.shedL) += take * CELL * 1.15f;
        }
    };
    if (dir > 0) {
        for (size_t k = n; k-- > 0;) stepCol(k);
    } else {
        for (size_t k = 0; k < n; ++k) stepCol(k);
    }

    // Визуальные струйки позёмки, скользящие по гребню и срывающиеся с подветренного угла
    float wispProb = clampf(excess * dt * (w.w / 170.f) * 0.14f, 0.f, 1.5f);
    int wisps = (int)wispProb + (frand(0.f, 1.f) < (wispProb - (int)wispProb) ? 1 : 0);
    for (int k = 0; k < wisps; ++k) {
        // 45% шанс сорваться прямо с подветренного края, 55% — потянуться по крыше
        size_t i;
        bool atEdge = frand(0.f, 1.f) < 0.45f;
        if (atEdge) {
            size_t edgeSpan = std::min<size_t>(n - 1, 10);
            i = (dir > 0) ? (n - 1 - (rng() % (edgeSpan + 1))) : (rng() % (edgeSpan + 1));
        } else {
            i = rng() % n;
        }
        if (w.h_[i] < 1.3f) continue;
        float cxw = w.origin + (i + 0.5f) * CELL;
        float s = w.base[i] - w.h_[i];
        if (occluded(&w, cxw, s)) continue;
        w.h_[i] = std::max(0.f, w.h_[i] - 0.08f);
        pushParticle({cxw + dir * (atEdge ? 2.5f : 0.f), s - frand(0.5f, 2.2f),
                      gx * frand(1.15f, 1.95f), frand(-18.f, 8.f),
                      frand(0.65f, 1.55f) * cfg.flakeSize, 0.09f, frand(0, 6.283f),
                      frand(0.32f, 0.85f), DUST, 1, 0.12f, frand(-2.f, 2.f), 0.f});
        if (atEdge && frand(0.f, 1.f) < 0.35f) {
            float r = frand(0.9f, 1.8f) * cfg.flakeSize;
            pushParticle({cxw + dir * 3.f, s - 1.f,
                          gx * frand(0.9f, 1.5f), frand(-12.f, 14.f),
                          r, 3.14159f * r * r * 0.35f, frand(0, 6.283f), 1.f,
                          CLUMP, 1, 0.18f, frand(-5.f, 5.f), 0.f});
        }
    }
}

static void updateIcicles(Win& w, float dt) {
    if (!cfg.icicles) return;
    if (w.icicles.empty()) initIcicleSlots(w);
    if (w.h_.empty()) return;
    for (auto& ic : w.icicles) {
        float wx = icicleWorldX(w, ic);
        int col = (int)((wx - w.origin) / CELL);
        if (col < 0 || col >= (int)w.h_.size()) continue;
        // Берём локальную толщину сугроба рядом с сосулькой (в пределах ±3 столбцов)
        float localH = 0.f;
        int c0 = std::max(0, col - 3), c1 = std::min((int)w.h_.size() - 1, col + 3);
        for (int c = c0; c <= c1; ++c) localH = std::max(localH, w.h_[c]);
        float wy = w.base[col];
        if (localH > 5.2f && !occluded(&w, wx, wy + 2.f)) {
            float target = std::min(ic.maxLen, cfg.icicleMaxLen * clampf((localH - 4.0f) / 14.f, 0.2f, 1.f));
            if (ic.len < target) {
                ic.len = std::min(target, ic.len + (0.28f + 0.22f * (localH / std::max(cfg.maxCap, 1.f))) * dt);
            }
        } else if (localH < 1.5f && ic.len > 0.f) {
            ic.len = std::max(0.f, ic.len - 0.55f * dt);
        }
    }
}

static void monBottomAt(float x, float& top, float& bottom, bool& inside) {
    inside = false; top = 1e9f; bottom = -1e9f;
    for (auto& m : S.mons) {
        if (x >= m.x && x < m.x + m.w && m.active()) {
            inside = true; top = std::min(top, m.y); bottom = std::max(bottom, m.y + m.h);
        }
    }
}

static void spawnFlakes(float dt) {
    if (S.mons.empty()) return;
    double totalArea = 0;
    for (auto& m : S.mons) if (m.active()) totalArea += (double)m.w * m.h;
    if (totalArea <= 0) return;

    int flakeBudget = std::max(100, (int)(cfg.maxParticles * 0.85f));
    std::vector<int> live(S.mons.size(), 0);
    for (const auto& p : S.ps) {
        if (p.type != FLAKE) continue;
        if (H27.running()) {
            // During the selected-output pause, do not assign vertically
            // stacked neighbors' visible flakes by x alone. First prefer an
            // actual output rectangle, then the nearest top spawn strip.
            bool assigned = false;
            for (size_t i = 0; i < S.mons.size(); ++i) {
                const auto& m = S.mons[i];
                if (m.active() && holidayContains(holidayMonitorRect(m), p.x, p.y)) { ++live[i]; assigned = true; break; }
            }
            if (!assigned) for (size_t i = 0; i < S.mons.size(); ++i) {
                const auto& m = S.mons[i];
                if (m.active() && p.x >= m.x - 60.f && p.x < m.x + m.w + 60.f && p.y >= m.y - 40.f && p.y < m.y) { ++live[i]; break; }
            }
            continue;
        }
        for (size_t i = 0; i < S.mons.size(); ++i) {
            const auto& m = S.mons[i];
            if (m.active() && p.x >= m.x && p.x < m.x + m.w) { ++live[i]; break; }
        }
    }
    // The guided originals have left S.ps temporarily, but they still belong
    // to the same output. Do not inflate its regular spawn quota during the
    // animation or starve the other active displays at a tight global limit.
    if (H27.running()) for (size_t i = 0; i < S.mons.size(); ++i)
        if (S.mons[i].active() && S.mons[i].name == H27.output) { live[i] += H27.reserved(); break; }

    for (size_t i = 0; i < S.mons.size(); ++i) {
        auto& m = S.mons[i];
        if (!m.active()) continue;
        if (H27.running() && m.name == H27.output) continue;
        int quota = std::max(50, (int)std::lround(flakeBudget * ((double)m.w * m.h / totalArea)));
        if (live[i] >= quota) continue;
        float x0 = m.x - 60.f, x1 = m.x + m.w + 60.f;
        for (size_t j = 0; j < S.mons.size(); ++j) {
            if (i == j || !S.mons[j].active()) continue;
            if (std::fabs((S.mons[j].x + S.mons[j].w) - m.x) < 2.f) x0 = m.x;
            if (std::fabs(S.mons[j].x - (m.x + m.w)) < 2.f) x1 = m.x + m.w;
        }
        float expect = cfg.rate * (m.w * m.h / 1e6f) * dt * 2.2f; // поток сверху
        int n = (int)expect + (frand(0, 1) < expect - (int)expect ? 1 : 0);
        n = std::min(n, quota - live[i]);
        for (int k = 0; k < n; ++k) {
            float u = frand(0, 1); uint8_t layer = u < 0.32f ? 0 : (u < 0.84f ? 1 : 2);
            float r = cfg.flakeSize * (layer == 0 ? frand(0.6f, 1.2f) : layer == 1 ? frand(1.2f, 2.6f) : frand(3.5f, 7.5f));
            float x = frand(x0, x1), y = m.y - frand(5, 40);
            pushParticle({x, y, 0, 30, r, 3.14159f * r * r * 0.4f, frand(0, 6.283f), 1.f,
                          FLAKE, layer, 0.f, (layer == 2 ? frand(-0.8f, 0.8f) : 0.f), 0.f});
        }
    }
}

static void step(float dt) {
    S.t += dt;
    float t = (float)S.t;
    spawnFlakes(dt);
    float gx = cfg.wind + cfg.gust * (0.6f * std::sin(t * 0.21f) + 0.4f * std::sin(t * 0.073f + 1.3f));
    S.curWind = gx;
    float mspeed = std::sqrt(S.mvx * S.mvx + S.mvy * S.mvy);
    bool mouseOn = cfg.mouse && S.cursorValid;

    // Запомним начальный размер, чтобы новые осколки от breakIn не итерировались лишний раз в этом же шаге
    size_t count = S.ps.size();
    for (size_t idx = 0; idx < count;) {
        Particle& p = S.ps[idx];
        float oy = p.y;
        float ax, ay; curlWind(p.x, p.y, t, ax, ay);
        float depth = p.layer == 0 ? 0.55f : (p.layer == 1 ? 1.f : 1.5f);
        float airx = (gx + ax * 28.f * cfg.turbulence) * depth, airy = ay * 20.f * cfg.turbulence * depth;
        if (mouseOn && mspeed > 30.f) { // турбулентный след курсора
            float dx = p.x - S.cx, dy = p.y - S.cy, d2 = dx * dx + dy * dy, R = 95.f;
            if (d2 < R * R) {
                float d = std::sqrt(d2) + 1e-3f, f = (1 - d / R) * (1 - d / R);
                float sgn = (S.mvx * dy - S.mvy * dx) > 0 ? -1.f : 1.f;
                float tx = -dy / d * sgn, ty = dx / d * sgn;
                airx += (S.mvx * 0.55f + tx * mspeed * 0.4f) * f;
                airy += (S.mvy * 0.55f + ty * mspeed * 0.4f) * f;
                p.vx += (S.mvx * 0.3f) * f * dt * 6; p.vy += (S.mvy * 0.3f) * f * dt * 6;
            }
        }
        bool broke = false;
        if (p.type == FLAKE) {
            float vt = (p.layer == 0 ? 28.f : p.layer == 1 ? 48.f : 95.f) + p.r * 6.f;
            float k = std::min(1.f, 2.2f * dt);
            p.vx += (airx - p.vx) * k;
            p.vy += (vt + airy - p.vy) * k;
            p.x += (p.vx + std::sin(p.ph + t * 1.6f) * 9.f * depth) * dt;
            p.y += p.vy * dt;
            if (p.layer == 2) p.ph += (p.spin + gx * 0.008f) * dt;
        } else if (p.type == CLUMP) {
            p.vy += 980.f * dt;
            p.vx += (airx - p.vx) * std::min(1.f, 0.5f * dt);
            p.vy -= p.vy * std::min(1.f, 0.25f * dt);
            p.x += p.vx * dt; p.y += p.vy * dt;
            p.ph += p.spin * dt;
            if (p.breakIn > 0.f) {
                p.breakIn -= dt;
                if (p.breakIn <= 0.f) {
                    // Каскадный распад пласта в воздухе на 2..4 разнокалиберных куска + пух пыли
                    Particle orig = p;
                    int pieces = orig.m > 14.f ? 4 : (orig.m > 7.f ? 3 : 2);
                    float rem = orig.m;
                    for (int k = 0; k < pieces && rem > 0.3f; ++k) {
                        float share = (k == pieces - 1) ? rem : rem * frand(0.28f, 0.52f);
                        rem -= share;
                        float pr = clampf(std::sqrt(share / (3.14159f * 0.55f)), 1.1f, 3.6f * cfg.flakeSize);
                        pushParticle({orig.x + frand(-orig.r, orig.r), orig.y + frand(-orig.r * 0.6f, orig.r * 0.6f),
                                      orig.vx + frand(-48.f, 48.f), orig.vy + frand(-28.f, 24.f),
                                      pr, share, frand(0, 6.283f), 1.f,
                                      CLUMP, 1, std::max(0.f, orig.ignore), frand(-7.5f, 7.5f), 0.f}, true);
                    }
                    emitDustPuff(orig.x, orig.y, orig.vx * 0.45f, orig.vy * 0.25f, 2, orig.r, 0.1f);
                    broke = true;
                }
            }
        } else if (p.type == SHARD) {
            p.vy += 1150.f * dt;
            p.vx += (airx - p.vx) * std::min(1.f, 0.2f * dt);
            p.x += p.vx * dt; p.y += p.vy * dt;
            p.ph += p.spin * dt;
            p.life -= dt * 0.6f;
        } else {
            p.vy += 240.f * dt;
            p.vx += (airx - p.vx) * std::min(1.f, 2.8f * dt);
            p.vy += (airy + 32.f - p.vy) * std::min(1.f, 1.6f * dt);
            p.x += p.vx * dt; p.y += p.vy * dt;
            p.ph += p.spin * dt;
            p.life -= dt * 0.75f;
        }
        auto killAt = [&](size_t i) {
            --count;
            if (i < count) S.ps[i] = S.ps[count];
            if (count < S.ps.size() - 1) S.ps[count] = S.ps.back();
            S.ps.pop_back();
        };
        if (broke) { killAt(idx); continue; }
        // После возможного pushParticle внутри breakIn ссылка p могла инвалидироваться, но при broke мы уже сделали continue
        if (p.ignore > 0.f) p.ignore -= dt;
        bool dead = p.life <= 0.f;
        if (!dead && p.layer == 1 && p.ignore <= 0.f && p.vy > -5.f && collide(p, oy)) dead = true;
        if (!dead) {
            float px = p.x, py = p.y;
            uint8_t ptype = p.type;
            float top, bottom; bool in; monBottomAt(px, top, bottom, in);
            if (!in) {
                if (px < S.worldMinX - 200.f || px > S.worldMaxX + 200.f || py > S.worldMaxY + 60.f) dead = true;
            } else if (py >= bottom - 1.5f) {
                // При ударе комка или осколка о дно экрана — лёгкий «пух» снежной пыли
                if (ptype == CLUMP && !occludedByLayer(px, bottom - 2.f)) {
                    Particle hit = p;
                    int n = std::clamp(2 + (int)(hit.m / 3.2f), 2, 6);
                    emitDustPuff(hit.x, bottom - 2.f, hit.vx * 0.25f, -std::min(std::fabs(hit.vy) * 0.14f, 45.f), n, hit.r * 1.1f, 0.1f);
                } else if (ptype == SHARD && !occludedByLayer(px, bottom - 2.f)) {
                    Particle hit = p;
                    emitDustPuff(hit.x, bottom - 2.f, hit.vx * 0.2f, -25.f, 3, 2.5f, 0.1f);
                }
                dead = (ptype == CLUMP || ptype == SHARD) ? true : (py > bottom + 20.f);
            }
        }
        if (dead) killAt(idx);
        else ++idx;
    }

    // сугробы: мышь + позёмка + релаксация + сосульки
    for (Win* w : S.ztop) {
        size_t n = w->h_.size();
        float maxCorner = std::min(S.rounding, w->h * 0.5f);
        if (mouseOn && mspeed > 25.f && S.cx > w->x - 30 && S.cx < w->x + w->w + 30 && S.cy > w->y - cfg.maxCap - 30 && S.cy < w->y + maxCorner + 12.f) {
            const float R = 26.f;
            int i0 = std::max(0, (int)((S.cx - R - w->origin) / CELL)), i1 = std::min((int)n - 1, (int)((S.cx + R - w->origin) / CELL));
            int dir = S.mvx >= 0 ? 1 : -1;
            float sprayM = 0.f, sprayX = 0.f, sprayY = 0.f;
            float spillM = 0.f, spillX = 0.f, spillY = 0.f;
            float plowM = 0.f;
            // Идём против направления сгребания, чтобы не толкать одну порцию дважды за кадр
            for (int stepIdx = i0; stepIdx <= i1; ++stepIdx) {
                int i = dir > 0 ? (i1 - (stepIdx - i0)) : stepIdx;
                float cxw = w->origin + (i + 0.5f) * CELL;
                float s = w->base[i] - w->h_[i];
                if (w->h_[i] < 0.05f || S.cy < s - 12.f || occluded(w, cxw, s)) continue;
                float f = 1.f - std::fabs(cxw - S.cx) / R;
                float resist = 0.45f + cfg.cohesion * 0.8f;
                if (mspeed > 850.f) { // выбивание снопа: копим массу, чтобы не терять мелкие столбцы < 0.35
                    float take = std::min(w->h_[i], f * std::min(mspeed, 2400.f) * dt * 0.024f / resist);
                    w->h_[i] -= take;
                    float cm = take * CELL;
                    sprayM += cm; sprayX += cxw * cm; sprayY += s * cm;
                } else { // сгребание верхушки без исчезновения при упоре в потолок
                    float depthIn = std::max(0.f, S.cy - s + 6.f);
                    float take = std::min(w->h_[i], depthIn * f * std::min(1.f, std::fabs(S.mvx) * dt * 0.07f) / resist);
                    int j = i + dir * (2 + (int)(std::fabs(S.mvx) / 320.f));
                    w->h_[i] -= take;
                    plowM += take * CELL;
                    if (j >= 0 && j < (int)n) {
                        float jxw = w->origin + (j + 0.5f) * CELL;
                        float capLim = std::min(cfg.maxCap, std::max(0.f, w->base[j] - topLimitAt(jxw)));
                        float space = std::max(0.f, capLim - w->h_[j]);
                        float add = std::min(take, space);
                        w->h_[j] += add;
                        float over = (take - add) * CELL;
                        if (over > 0.f) { spillM += over; spillX += jxw * over; spillY += (w->base[j] - w->h_[j]) * over; }
                    } else {
                        (dir < 0 ? w->shedL : w->shedR) += take * CELL; // сметено с края
                    }
                }
            }
            if (sprayM > 0.05f) {
                float sx = sprayX / sprayM, sy = sprayY / sprayM;
                float lvx = clampf(S.mvx * 0.40f, -440.f, 440.f);
                float lvy = clampf(S.mvy * 0.22f, -160.f, 30.f) - frand(65.f, 195.f);
                emitMass(sx, sy, std::max(0.45f, sprayM), lvx, lvy, 5.f, 0.25f);
                emitDustPuff(sx, sy - 1.f, lvx * 0.55f, lvy * 0.45f, std::clamp(2 + (int)(sprayM * 0.4f), 2, 7), 8.f, 0.2f);
            }
            if (spillM > 0.15f) {
                float sx = spillX / spillM, sy = spillY / spillM;
                float lvx = clampf(S.mvx * 0.35f, -260.f, 260.f) + dir * 25.f;
                emitMass(sx, sy, std::max(0.45f, spillM), lvx, -frand(35.f, 105.f), 4.f, 0.22f);
            } else if (plowM > 0.15f && frand(0.f, 1.f) < std::min(0.85f, plowM * 0.35f)) {
                emitDustPuff(S.cx, S.cy - 2.f, clampf(S.mvx * 0.35f, -220.f, 220.f), -frand(18.f, 65.f), 2, 6.f, 0.15f);
            }
        }
        // Сбивание сосулек резким взмахом мыши
        if (mouseOn && cfg.icicles && mspeed > 420.f && S.cx > w->x - 16 && S.cx < w->x + w->w + 16 &&
            S.cy > w->y - 8 && S.cy < w->y + maxCorner + cfg.icicleMaxLen + 10.f) {
            for (auto& ic : w->icicles) {
                if (ic.len < 2.8f) continue;
                float wx = icicleWorldX(*w, ic), wy = baseProfile(*w, wx);
                if (std::fabs(S.cx - wx) < 16.f && S.cy >= wy - 6.f && S.cy <= wy + ic.len + 8.f) {
                    pushParticle({wx, wy + ic.len * 0.5f, clampf(S.mvx * 0.35f, -320.f, 320.f),
                                  clampf(S.mvy * 0.2f, -80.f, 80.f), clampf(ic.len * 0.4f, 2.2f, 7.f),
                                  0.2f, frand(-0.4f, 0.4f), frand(1.2f, 2.4f), SHARD, 1, 0.25f, frand(-8.f, 8.f), 0.f}, true);
                    emitDustPuff(wx, wy + ic.len * 0.4f, clampf(S.mvx * 0.25f, -200.f, 200.f), -25.f, 3, 4.f, 0.15f);
                    ic.len = 0.f;
                }
            }
        }
        applySurfaceDrift(*w, gx, dt);
        relax(*w, dt);
        updateIcicles(*w, dt);
    }
}

// ============================================================ Hyprland state sync
static bool isIgnoredLayerNs(const std::string& ns) {
    if (ns == "caelestia-drawers" || ns == "caelestia-border-exclusion") return true;
    for (const auto& rule : cfg.ignoredLayers) {
        if (rule.back() == '*') {
            if (ns.compare(0, rule.size() - 1, rule, 0, rule.size() - 1) == 0) return true;
        } else if (ns == rule) return true;
    }
    if (ns == "hyprsnow" || ns == "quickshell" || ns == "quickshell:background" ||
        ns == "quickshell:dock" || ns == "quickshell:companion" || ns == "quickshell:bar") return true;
    if (ns.find("screenframe") != std::string::npos) return true;
    if (ns.find(":background") != std::string::npos) return true;
    if (ns.find("wallpaper") != std::string::npos) return true;
    if (ns.find("screenCorners") != std::string::npos || ns.find("screencorners") != std::string::npos) return true;
    return false;
}

static void syncMonitors() {
    J m = parseJson(hyprReq("j/monitors"));
    if (m.t != J::Arr) return;
    std::unordered_map<std::string, std::pair<bool, float>> prev;
    for (const auto& mo : S.mons) prev[mo.name] = {mo.fullscreen, mo.topBarH};
    std::vector<Mon> mons;
    for (auto& e : m.a) {
        Mon mo; mo.name = e["name"].s;
        mo.scale = std::max(0.25f, (float)e["scale"].num());
        int tr = (int)e["transform"].num();
        float pw = (float)e["width"].num(), ph = (float)e["height"].num();
        if (tr % 2 == 1) std::swap(pw, ph);
        mo.x = (float)e["x"].num(); mo.y = (float)e["y"].num();
        mo.w = std::round(pw / mo.scale); mo.h = std::round(ph / mo.scale);
        mo.ws = e["activeWorkspace"]["name"].s; mo.sws = e["specialWorkspace"]["name"].s;
        mo.dpms = e["dpmsStatus"].t == J::Bool ? e["dpmsStatus"].b : true;
        // reserved = [left, top, right, bottom] в логических px
        if (e["reserved"].t == J::Arr && e["reserved"].a.size() >= 2) {
            mo.reservedTop = std::max(0.f, (float)e["reserved"][1].num());
        }
        auto it = prev.find(mo.name);
        if (it != prev.end()) {
            mo.fullscreen = it->second.first;
            mo.topBarH = it->second.second;
        }
        mons.push_back(mo);
    }
    if (!mons.empty()) {
        if(H27.running()&&!H27.capPackets.empty()) {
            auto next=std::find_if(mons.begin(),mons.end(),[](const Mon& n){return n.name==H27.output;});
            const Mon* old=holidayFindMonitor(H27.output);
            if(next==mons.end()||!old||!next->dpms||old->ws!=next->ws||old->sws!=next->sws||
               std::fabs(old->x-next->x)>.1f||std::fabs(old->y-next->y)>.1f||std::fabs(old->w-next->w)>.1f||
               std::fabs(old->h-next->h)>.1f)holidayFinish();
        }
        S.mons = std::move(mons);
        recomputeWorldBounds();
    }
}

static void applyLayers(const J& jl, bool report = false) {
    if (jl.t != J::Obj) return;
    S.layers.clear();
    for (auto& mo : S.mons) mo.topBarH = 0.f;

    for (const auto& [monName, monObj] : jl.o) {
        Mon* mon = nullptr;
        for (auto& mo : S.mons) if (mo.name == monName) { mon = &mo; break; }
        const J& levels = monObj["levels"];
        if (levels.t != J::Obj) continue;
        for (const auto& [lvlStr, arr] : levels.o) {
            int lvl = atoi(lvlStr.c_str());
            if (lvl < 2) continue; // игнорируем background (0) и bottom (1)
            if (arr.t != J::Arr) continue;
            for (const auto& e : arr.a) {
                std::string ns = e["namespace"].s;

                float lx = (float)e["x"].num(), ly = (float)e["y"].num();
                float lw = (float)e["w"].num(), lh = (float)e["h"].num();
                bool ignored = isIgnoredLayerNs(ns) || lw <= 1.f || lh <= 1.f;
                if (mon && lw >= mon->w - 2.f && lh >= mon->h - 2.f &&
                    (ns.find("corner") != std::string::npos || ns.find("effect") != std::string::npos ||
                     ns.find("bg") != std::string::npos)) ignored = true;
                if (report) {
                    std::printf("%s  %s  %.0fx%.0f at %.0f,%.0f  %s\n", monName.c_str(),
                                ignored ? "ignored" : "blocks ", lw, lh, lx, ly, ns.c_str());
                }
                if (ignored) continue;

                if (mon) {
                    // Детекция верхнего бара на конкретном мониторе
                    if (ly <= mon->y + 4.f && lh < mon->h * 0.25f && lw > mon->w * 0.3f) {
                        mon->topBarH = std::max(mon->topBarH, (ly + lh) - mon->y);
                    }
                }
                S.layers.push_back({lx, ly, lw, lh, lvl, std::move(ns)});
            }
        }
    }
    recomputeWorldBounds();
}

static void syncLayers() {
    applyLayers(parseJson(hyprReq("j/layers")));
}

static void syncClients() {
    J c = parseJson(hyprReq("j/clients"));
    if (c.t != J::Arr) return;
    double tn = nowSec();
    for (auto& [k, w] : S.wins) w->seen = false;
    std::unordered_set<std::string> visibleWs;
    for (auto& mo : S.mons) {
        if (!mo.ws.empty()) visibleWs.insert(mo.ws);
        if (!mo.sws.empty()) visibleWs.insert(mo.sws);
        mo.fullscreen = false;
    }

    if(H27.running()&&!H27.capVisuals.empty()) {
        bool changed=false;
        for(const auto& [addr,visual]:H27.capVisuals) {
            auto prev=S.wins.find(addr);
            auto next=std::find_if(c.a.begin(),c.a.end(),[&](const J& e){return e["address"].s==addr;});
            if(prev==S.wins.end()||next==c.a.end()){changed=true;break;}
            const auto& e=*next;const Win& w=*prev->second;
            bool mapped=e["mapped"].t==J::Nul?true:e["mapped"].truthy();
            bool visible=e["visible"].t==J::Bool?e["visible"].b:true;
            bool active=mapped&&!e["hidden"].truthy()&&visible&&
                (e["pinned"].truthy()||visibleWs.count(e["workspace"]["name"].s))&&
                std::max(e["fullscreen"].num(),e["fullscreenClient"].num())<2.;
            if(!active||std::fabs(w.x-e["at"][0].num())>.1||std::fabs(w.y-e["at"][1].num())>.1||
                std::fabs(w.w-e["size"][0].num())>.1||std::fabs(w.h-e["size"][1].num())>.1){changed=true;break;}
        }
        if(changed)holidayFinish(); // restore old, still valid source before any mutation
    }
    for (auto& e : c.a) {
        std::string addr = e["address"].s;
        if (addr.empty()) continue;
        auto& up = S.wins[addr];
        if (!up) { up = std::make_unique<Win>(); up->addr = addr; up->seed = frand(0, 1000); }
        Win& w = *up;
        w.seen = true;
        w.mapped = e["mapped"].t == J::Nul ? true : e["mapped"].truthy();
        w.hidden = e["hidden"].truthy();
        w.visible = e["visible"].t == J::Bool ? e["visible"].b : true;
        w.floating = e["floating"].truthy();
        w.pinned = e["pinned"].truthy();
        w.fullscreen = std::max(e["fullscreen"].num(), e["fullscreenClient"].num()) >= 2.0;
        w.ws = e["workspace"]["name"].s;
        w.focus = (int)e["focusHistoryID"].num();
        w.grouped.clear();
        if (e["grouped"].t == J::Arr) {
            for (const auto& ga : e["grouped"].a) {
                if (ga.t == J::Str && !ga.s.empty()) w.grouped.push_back(ga.s);
            }
        }
        w.inGroup = w.grouped.size() > 1;
        float nx = (float)e["at"][0].num(), ny = (float)e["at"][1].num();
        float nw = (float)e["size"][0].num(), nh = (float)e["size"][1].num();
        bool vis = w.mapped && !w.hidden && w.visible && (w.pinned || (!w.ws.empty() && visibleWs.count(w.ws)));
        if (vis && w.fullscreen) {
            for (auto& mo : S.mons)
                if ((!mo.ws.empty() && mo.ws == w.ws) || (!mo.sws.empty() && mo.sws == w.ws)) mo.fullscreen = true;
        }
        w.active = vis && !w.fullscreen && nw>2 && nh>2;
        if (!w.active && w.wasActive && (!w.mapped || (w.hidden && !w.inGroup))) dropAll(w);
        // неактивные окна (другой воркспейс / фоновая вкладка группы) хранят снег; геометрия догоняется без сброса
        applyGeometry(w, nx, ny, nw, nh, w.active && w.wasActive, tn);
        w.wasActive = w.active;
    }

    // Дедупликация вкладок grouped: если Hyprland пометил несколько вкладок одной группы видимыми,
    // оставляем активной только вкладку с минимальным focusHistoryID (самую свежую).
    for (auto& [k, up] : S.wins) {
        Win& w = *up;
        if (!w.active || !w.inGroup) continue;
        for (const auto& peerAddr : w.grouped) {
            if (peerAddr == w.addr) continue;
            auto it = S.wins.find(peerAddr);
            if (it != S.wins.end() && it->second->active && it->second->focus < w.focus) {
                w.active = false;
                break;
            }
        }
    }

    for (auto it = S.wins.begin(); it != S.wins.end();) {
        if (!it->second->seen) {
            if (it->second->active || it->second->wasActive) dropAll(*it->second);
            it = S.wins.erase(it);
        } else {
            ++it;
        }
    }

    // окна на неактивном (fullscreen / dpms off) мониторе не симулируются
    S.ztop.clear();
    for (auto& [k, w] : S.wins) {
        if (!w->active) continue;
        bool onPaused = false;
        for (auto& mo : S.mons)
            if (!mo.active() && w->x + w->w * 0.5f >= mo.x && w->x + w->w * 0.5f < mo.x + mo.w) onPaused = true;
        if (!onPaused) S.ztop.push_back(w.get());
    }
    std::sort(S.ztop.begin(), S.ztop.end(), [](Win* a, Win* b) { return a->z() > b->z(); });
}

static void syncState(bool mons, bool clients, bool layers) {
    if (mons) syncMonitors();
    if (layers) syncLayers();
    if (clients) syncClients();
}
static void syncRounding() {
    J j = parseJson(hyprReq("j/getoption decoration:rounding"));
    if (j["int"].t == J::Num) S.rounding = (float)j["int"].num();
}
static void pollCursor() {
    J j = parseJson(hyprReq("j/cursorpos"));
    if (j["x"].t != J::Num) { S.cursorValid = false; return; }
    double tn = nowSec();
    float x = (float)j["x"].num(), y = (float)j["y"].num();
    if (S.cursorValid) {
        float dt = (float)std::max(1e-3, tn - S.tCursor);
        float jump = std::hypot(x - S.cx, y - S.cy);
        if (dt > 0.1f || jump > 450.f) {
            S.mvx = 0; S.mvy = 0; // телепорт курсора между мониторами не должен срывать сугроб
        } else {
            float ivx = (x - S.cx) / dt, ivy = (y - S.cy) / dt;
            float a = 0.45f;
            S.mvx = S.mvx * (1 - a) + ivx * a; S.mvy = S.mvy * (1 - a) + ivy * a;
        }
    }
    S.cx = x; S.cy = y; S.tCursor = tn; S.cursorValid = true;
}

// ============================================================ Wayland / EGL
struct Output {
    uint32_t gname = 0; wl_output* wo = nullptr; std::string name;
    wl_surface* surf = nullptr; zwlr_layer_surface_v1* ls = nullptr;
    wp_fractional_scale_v1* fs = nullptr; wp_viewport* vp = nullptr;
    wl_egl_window* ew = nullptr; EGLSurface es = EGL_NO_SURFACE;
    int lw = 0, lh = 0; float scale = 1; int intScale = 1; bool configured = false, paused = false, cleared = false;
};
struct WL {
    wl_display* dpy = nullptr; wl_registry* reg = nullptr; wl_compositor* comp = nullptr;
    zwlr_layer_shell_v1* layer = nullptr; wp_fractional_scale_manager_v1* fsm = nullptr; wp_viewporter* vpr = nullptr;
    std::vector<std::unique_ptr<Output>> outs;
    EGLDisplay edpy = EGL_NO_DISPLAY; EGLConfig ecfg = nullptr; EGLContext ectx = EGL_NO_CONTEXT;
    bool glReady = false; bool running = true;
} W;

static void resizeBuffer(Output& o) {
    if (!o.configured || o.lw <= 0) return;
    float sc = W.fsm ? o.scale : (float)o.intScale;
    int bw = std::max(1, (int)std::lround(o.lw * sc)), bh = std::max(1, (int)std::lround(o.lh * sc));
    if (!o.ew) {
        o.ew = wl_egl_window_create(o.surf, bw, bh);
        o.es = eglCreateWindowSurface(W.edpy, W.ecfg, (EGLNativeWindowType)o.ew, nullptr);
    } else wl_egl_window_resize(o.ew, bw, bh, 0, 0);
    if (o.vp) wp_viewport_set_destination(o.vp, o.lw, o.lh);
    else wl_surface_set_buffer_scale(o.surf, o.intScale);
    o.cleared = false;
}
static bool outputsChanged = true;
static void lsConfigure(void* d, zwlr_layer_surface_v1* ls, uint32_t serial, uint32_t w, uint32_t h) {
    auto* o = (Output*)d;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    outputsChanged = true;
    o->lw = (int)w; o->lh = (int)h; o->configured = true;
    resizeBuffer(*o);
}
static void lsClosed(void* d, zwlr_layer_surface_v1*) { outputsChanged = true; ((Output*)d)->configured = false; }
static const zwlr_layer_surface_v1_listener lsL = {lsConfigure, lsClosed};
static void fsPreferred(void* d, wp_fractional_scale_v1*, uint32_t s) {
    auto* o = (Output*)d; o->scale = s / 120.f; resizeBuffer(*o);
}
static const wp_fractional_scale_v1_listener fsL = {fsPreferred};

static void createSurface(Output& o) {
    if (o.surf || !W.comp || !W.layer) return;
    o.surf = wl_compositor_create_surface(W.comp);
    wl_region* empty = wl_compositor_create_region(W.comp); // полный click-through
    wl_surface_set_input_region(o.surf, empty);
    wl_region_destroy(empty);
    if (W.fsm) { o.fs = wp_fractional_scale_manager_v1_get_fractional_scale(W.fsm, o.surf); wp_fractional_scale_v1_add_listener(o.fs, &fsL, &o); }
    if (W.vpr) o.vp = wp_viewporter_get_viewport(W.vpr, o.surf);
    o.ls = zwlr_layer_shell_v1_get_layer_surface(W.layer, o.surf, o.wo, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "hyprsnow");
    zwlr_layer_surface_v1_set_anchor(o.ls, 15);
    zwlr_layer_surface_v1_set_size(o.ls, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(o.ls, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(o.ls, 0);
    zwlr_layer_surface_v1_add_listener(o.ls, &lsL, &o);
    wl_surface_commit(o.surf);
}
static void destroyOutput(Output& o) {
    if (o.es != EGL_NO_SURFACE) { eglMakeCurrent(W.edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); eglDestroySurface(W.edpy, o.es); }
    if (o.ew) wl_egl_window_destroy(o.ew);
    if (o.vp) wp_viewport_destroy(o.vp);
    if (o.fs) wp_fractional_scale_v1_destroy(o.fs);
    if (o.ls) zwlr_layer_surface_v1_destroy(o.ls);
    if (o.surf) wl_surface_destroy(o.surf);
    if (o.wo) { if (wl_output_get_version(o.wo) >= 3) wl_output_release(o.wo); else wl_output_destroy(o.wo); }
    o = Output{};
}
static void oGeom(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {}
static void oMode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
static void oDone(void* d, wl_output*) { if (W.glReady) createSurface(*(Output*)d); }
static void oScale(void* d, wl_output*, int32_t s) { auto* o = (Output*)d; o->intScale = s; if (!W.fsm) { o->scale = (float)s; resizeBuffer(*o); } }
static void oName(void* d, wl_output*, const char* n) { ((Output*)d)->name = n; }
static void oDesc(void*, wl_output*, const char*) {}
static const wl_output_listener oL = {oGeom, oMode, oDone, oScale, oName, oDesc};

static void regGlobal(void*, wl_registry* r, uint32_t name, const char* iface, uint32_t ver) {
    if (!strcmp(iface, wl_compositor_interface.name)) W.comp = (wl_compositor*)wl_registry_bind(r, name, &wl_compositor_interface, std::min(ver, 4u));
    else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) W.layer = (zwlr_layer_shell_v1*)wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, std::min(ver, 4u));
    else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name)) W.fsm = (wp_fractional_scale_manager_v1*)wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1);
    else if (!strcmp(iface, wp_viewporter_interface.name)) W.vpr = (wp_viewporter*)wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    else if (!strcmp(iface, wl_output_interface.name)) {
        auto o = std::make_unique<Output>();
        o->gname = name;
        o->wo = (wl_output*)wl_registry_bind(r, name, &wl_output_interface, std::min(ver, 4u));
        wl_output_add_listener(o->wo, &oL, o.get());
        W.outs.push_back(std::move(o));
    }
}
static void regRemove(void*, wl_registry*, uint32_t name) {
    for (auto it = W.outs.begin(); it != W.outs.end(); ++it)
        if ((*it)->gname == name) { outputsChanged = true; destroyOutput(**it); W.outs.erase(it); return; }
}
static const wl_registry_listener regL = {regGlobal, regRemove};

// ============================================================ GL Shaders
// Частицы: разделены по vMeta.x (0=дальний/средний снег, 1=передний боке-кристалл, 2=рваный комок, 3=пыль, 4=осколок льда)
static const char* VS_P = R"(#version 300 es
layout(location=0) in vec2 aPos;
layout(location=1) in vec4 aP;
layout(location=2) in vec2 aMeta;
uniform vec2 uOff, uSize;
uniform float uScale;
out vec4 vP;
out vec2 vMeta;
void main(){
    vec2 p = (aPos - uOff) / uSize;
    gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    gl_PointSize = max(1.0, aP.x * uScale);
    vP = aP;
    vMeta = aMeta;
})";

static const char* FS_P = R"(#version 300 es
precision highp float;
in vec4 vP;
in vec2 vMeta;
uniform vec3 uTop, uMid, uShadow;
uniform float uTime, uWind, uWarmth;
out vec4 o;

float h21(vec2 p){ p = fract(p * vec2(123.34, 456.21)); p += dot(p, p + 45.32); return fract(p.x * p.y); }
float vn(vec2 p){
    vec2 i = floor(p), f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(h21(i), h21(i + vec2(1.0, 0.0)), u.x),
               mix(h21(i + vec2(0.0, 1.0)), h21(i + 1.0), u.x), u.y);
}
vec2 rot2(vec2 p, float a){ float c = cos(a), s = sin(a); return vec2(c * p.x - s * p.y, s * p.x + c * p.y); }

void main(){
    vec2 q = gl_PointCoord * 2.0 - 1.0;
    float d = length(q);
    float kind = vMeta.x;
    float ph = vMeta.y;
    vec3 warmTint = uWarmth >= 0.0 ? mix(vec3(1.0), vec3(1.0, 0.95, 0.87), uWarmth * 0.45)
                                   : mix(vec3(1.0), vec3(0.87, 0.96, 1.0), -uWarmth * 0.45);
    vec3 baseCol = mix(uMid, vP.w < 0.5 ? uShadow : uTop, abs(vP.w - 0.5) * 2.0) * warmTint;
    float a = 0.0;
    vec3 c = baseCol;

    if (kind < 0.5) {
        // Дальний и средний мягкий снег (лёгкая живая форма вместо идеального круга)
        float ang = atan(q.y, q.x);
        float rad = d + 0.06 * sin(ang * 3.0 + ph) + 0.03 * cos(ang * 5.0 - ph);
        a = 1.0 - smoothstep(1.0 - vP.z, 1.0, rad);
        float shade = 1.0 - 0.14 * q.y - 0.08 * d;
        c = baseCol * shade;
    } else if (kind < 1.5) {
        // Крупные передние (layer == 2): мягкий боке-диск + звёздчатая/кристальная фактура с переливом от ветра
        vec2 rq = rot2(q, ph);
        float ang = atan(rq.y, rq.x);
        float bokeh = 1.0 - smoothstep(1.0 - vP.z, 1.0, d);
        float ring = 0.78 + 0.28 * smoothstep(0.28, 0.88, d);
        float star = pow(abs(cos(ang * 3.0)), 8.0) * smoothstep(0.95, 0.12, d) * smoothstep(0.04, 0.32, d);
        float core = smoothstep(0.45, 0.0, d) * 0.35;
        float shimmer = 0.78 + 0.22 * sin(uTime * 2.4 + ph * 4.0 + uWind * 0.035);
        a = clamp(bokeh + star * 0.42 * shimmer, 0.0, 1.0);
        c = baseCol * ring + (star * 0.55 + core * 0.25) * shimmer * mix(vec3(1.0), uTop * warmTint, 0.5);
    } else if (kind < 2.5) {
        // Осыпавшиеся комки (CLUMP): рваные снежные комочки (процедурный шум + микротень)
        vec2 rq = rot2(q, ph);
        vec2 seed = vec2(fract(ph * 1.73) * 19.0, fract(ph * 3.11) * 19.0);
        float n1 = vn(rq * 2.4 + seed);
        float n2 = vn(rq * 5.2 - seed * 0.7);
        float edge = 0.74 + 0.28 * (n1 - 0.5) + 0.16 * (n2 - 0.5);
        a = 1.0 - smoothstep(edge - 0.18, edge + 0.05, d);
        // Микротень в мировых координатах (верх светлый, низ в прохладной тени)
        float lit = clamp(0.62 - 0.44 * q.y - 0.14 * q.x + 0.28 * (n1 - 0.5), 0.0, 1.0);
        c = mix(uShadow * 0.86, baseCol * (0.94 + 0.12 * n2), lit);
    } else if (kind < 3.5) {
        // Снежная пыль (DUST): мягкий воздушный пух
        float n = vn(q * 2.2 + vec2(ph * 3.1, ph * 1.7));
        a = pow(clamp(1.0 - d, 0.0, 1.0), 1.75) * (0.72 + 0.28 * n);
        c = mix(uMid, uTop, 0.35) * warmTint;
    } else if (kind < 4.5) {
        // Осколок упавшей сосульки (SHARD): полупрозрачный стеклянно-ледяной клин
        vec2 rq = rot2(q, ph);
        float sx = abs(rq.x) * 3.4;
        float sy = abs(rq.y) * 1.05;
        float shard = 1.0 - smoothstep(0.65, 1.0, sx + sy * 0.45);
        float spec = smoothstep(0.0, 0.35, rq.x) * (1.0 - smoothstep(0.15, 0.6, abs(rq.x - 0.1)));
        a = shard * 0.78;
        c = mix(vec3(0.76, 0.92, 1.0), vec3(1.0), 0.35 + spec * 0.65) * warmTint;
    } else if (kind >= 9.0) {
        // A compact oriented comet sprite, using the existing point batch.
        // The far tail narrows and fades; the ivory head has a soft, small
        // colored fringe. No additive bloom, background wash or new texture.
        vec2 rq = rot2(q,-ph);
        float lengthAlong = clamp((rq.x+.92)/1.38,0.0,1.0);
        float w = mix(.035,.19,lengthAlong);
        float streak = (1.0-smoothstep(w*.48,w,abs(rq.y)))*
                       smoothstep(-.97,-.75,rq.x)*(1.0-smoothstep(.27,.50,rq.x))*
                       pow(lengthAlong,1.65);
        float headD = length((rq-vec2(.36,0.0))*vec2(1.0,1.08));
        float head = 1.0-smoothstep(.06,.29,headD);
        float halo = (1.0-smoothstep(.18,.47,headD))*.20;
        vec3 ice = vec3(.35,.76,1.0), gold = vec3(.99,.70,.27), rose = vec3(.99,.52,.72);
        vec3 jewel = vP.w<.34 ? ice : vP.w<.76 ? gold : rose;
        a = clamp(max(head,streak*.68)+halo,0.0,1.0);
        c = mix(jewel,vec3(1.0,.98,.95),.28+.64*head);
    } else {
        // Festive crystals share this shader/vertex format. A fractional tag
        // morphs from the original layer's flake into a frosted six-ray crystal
        // and back; the physical flake's radius, mass, and layer never change.
        float morph = clamp(fract(kind) / 0.8, 0.0, 1.0);
        float layer = floor(kind) - 5.0;
        bool spark = kind >= 8.0;
        vec2 rq = rot2(q, ph);
        float ang = atan(rq.y, rq.x);
        float normalA = 0.0;
        vec3 normalC = baseCol;
        if (layer > 1.5 && !spark) {
            float bokeh = 1.0 - smoothstep(1.0 - vP.z, 1.0, d);
            float ring = 0.78 + 0.28 * smoothstep(0.28, 0.88, d);
            float star = pow(abs(cos(ang * 3.0)), 8.0) * (1.0-smoothstep(0.12,0.95,d)) * smoothstep(0.04,0.32,d);
            float core = (1.0-smoothstep(0.0,0.45,d)) * 0.35;
            float shimmer = 0.78 + 0.22 * sin(uTime * 2.4 + ph * 4.0 + uWind * 0.035);
            normalA = clamp(bokeh + star * 0.42 * shimmer, 0.0, 1.0);
            normalC = baseCol * ring + (star * 0.55 + core * 0.25) * shimmer * mix(vec3(1.0), uTop * warmTint, 0.5);
        } else {
            float qang = atan(q.y, q.x);
            float rad = d + 0.06 * sin(qang * 3.0 + ph) + 0.03 * cos(qang * 5.0 - ph);
            normalA = 1.0 - smoothstep(1.0-vP.z, 1.0, rad);
            normalC = baseCol * (1.0 - 0.14*q.y - 0.08*d);
        }
        float ray = pow(abs(cos(ang * 3.0)),12.0)*(1.0-smoothstep(.18,.97,d));
        float facet = max(abs(rq.x),abs(rq.x*.5+rq.y*.866));
        facet = max(facet,abs(rq.x*.5-rq.y*.866));
        float core = 1.0-smoothstep(.16,.67,facet);
        float rim = (1.0-smoothstep(.60,.81,facet))*smoothstep(.32,.57,facet);
        float haze = .12*(1.0-smoothstep(.25,1.0,d));
        float glint = .92+.08*sin(uTime*1.48+ph*3.4);
        float crystalA = clamp(max(max(core*.90,ray*.94),rim*.66)*glint+haze,0.0,1.0);
        // Different faces reveal blue frost in their fine lower/right edge and
        // catch a continuous, directional light across the digit's stroke.
        float key = clamp(.55-.34*q.x-.44*q.y,0.0,1.0);
        vec3 iceShadow = mix(vec3(.19,.42,.66),vec3(.43,.72,.89),vP.w);
        vec3 iceLight = mix(vec3(.67,.91,.99),vec3(1.0,.985,.95),smoothstep(.29,.82,vP.w));
        iceLight = mix(iceLight, vec3(1.0,.86,.88),smoothstep(.90,.98,vP.w)*.62);
        vec3 ice = mix(iceShadow,iceLight,clamp(.19+.64*core+.32*ray+.28*key-.32*rim,0.0,1.0));
        vec3 crystalC = mix(baseCol,ice,.86);
        if (spark) {
            vec3 jewel = vP.w<.34 ? vec3(.45,.82,1.0) : vP.w<.76 ? vec3(1.0,.77,.38) : vec3(1.0,.56,.76);
            crystalC = mix(jewel,vec3(1.0),core*.69);
        }
        a = mix(normalA, crystalA, morph);
        c = mix(normalC, crystalC, morph);
    }

    a *= vP.y;
    if (a <= 0.002) discard;
    o = vec4(c * a, a);
})";

// Сугробы: микрорельеф, тёплый/холодный баланс, мягкий glint на гребнях + искры
static const char* VS_C = R"(#version 300 es
layout(location=0) in vec2 aPos;
layout(location=1) in vec2 aDH;
uniform vec2 uOff, uSize;
out float vD;
out float vH;
out vec2 vW;
void main(){
    vec2 p = (aPos - uOff) / uSize;
    gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    vD = aDH.x; vH = aDH.y; vW = aPos;
})";

static const char* FS_C = R"(#version 300 es
precision highp float;
in float vD;
in float vH;
in vec2 vW;
uniform vec3 uTop, uMid, uShadow;
uniform float uTime, uWarmth, uGlint;
out vec4 o;

float h21(vec2 p){ p = fract(p * vec2(123.34, 456.21)); p += dot(p, p + 45.32); return fract(p.x * p.y); }
float vn(vec2 p){
    vec2 i = floor(p), f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(h21(i), h21(i + vec2(1.0, 0.0)), u.x),
               mix(h21(i + vec2(0.0, 1.0)), h21(i + 1.0), u.x), u.y);
}
void main(){
    float t = clamp(vD / max(vH, 1.0), 0.0, 1.0);
    float n = vn(vW * 0.16) * 0.55 + vn(vW * 0.5) * 0.3 + vn(vW * 1.3) * 0.15; // микрорельеф
    vec3 topCol = uWarmth >= 0.0 ? mix(uTop, vec3(1.0, 0.94, 0.84), uWarmth * 0.55)
                                 : mix(uTop, vec3(0.84, 0.95, 1.0), -uWarmth * 0.55);
    vec3 shCol  = uWarmth >= 0.0 ? mix(uShadow, vec3(0.84, 0.89, 0.98), uWarmth * 0.25)
                                 : mix(uShadow, vec3(0.75, 0.88, 1.0), -uWarmth * 0.35);
    vec3 c = mix(topCol, uMid, smoothstep(0.0, 0.32, t));         // тёплый верх
    c = mix(c, shCol * 0.93, smoothstep(0.3, 1.0, t) * 0.9);     // холодная полутень
    c *= 0.92 + 0.11 * n;

    // Подсвеченный край + мягкий перелив (glint) вдоль гребней сугроба
    float rim = exp(-max(vD, 0.0) * 0.78);
    float wave = 0.5 + 0.5 * sin(vW.x * 0.035 - uTime * 1.15 + n * 2.5);
    float glint = rim * (0.20 + 0.26 * pow(wave, 3.0) * uGlint) * smoothstep(1.2, 4.0, vH);
    vec3 glintCol = uWarmth >= 0.0 ? mix(vec3(1.0, 0.98, 0.99), vec3(1.0, 0.94, 0.82), uWarmth * 0.65)
                                   : mix(vec3(1.0, 0.98, 0.99), vec3(0.86, 0.97, 1.0), -uWarmth * 0.65);
    c += glint * glintCol;

    // Тонкие кристаллические искорки на поверхности
    vec2 cell = floor(vW * 0.5);
    float sp = step(0.987, h21(cell)) * (0.5 + 0.5 * sin(uTime * 3.0 + h21(cell + 7.0) * 40.0)) * (1.0 - t);
    c += sp * (0.35 + 0.22 * uGlint) * glintCol;

    float a = smoothstep(-1.4, 0.5, vD) * smoothstep(0.15, 1.2, vH) * (0.98 - 0.1 * t);
    o = vec4(c * a, a);
})";

// Сосульки: полупрозрачный стеклянно-ледяной градиент + блик
static const char* VS_I = R"(#version 300 es
layout(location=0) in vec2 aPos;
layout(location=1) in vec2 aUV;
layout(location=2) in float aSeed;
uniform vec2 uOff, uSize;
out vec2 vUV;
out float vSeed;
out vec2 vW;
void main(){
    vec2 p = (aPos - uOff) / uSize;
    gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    vUV = aUV; vSeed = aSeed; vW = aPos;
})";

static const char* FS_I = R"(#version 300 es
precision highp float;
in vec2 vUV;
in float vSeed;
in vec2 vW;
uniform vec3 uTop, uShadow;
uniform float uTime, uWarmth, uGlint;
out vec4 o;
void main(){
    float u = vUV.x; // -1..1 по ширине сосульки
    float v = vUV.y; // 0 (основание) .. 1 (кончик)
    float ripple = 1.0 + 0.11 * sin(v * 15.0 + vSeed * 6.28);
    float edge = clamp(abs(u) * ripple, 0.0, 1.5);
    float shape = 1.0 - smoothstep(0.72, 1.02, edge);
    // Стеклянный Френель + тонкий световой блик сбоку
    float fresnel = smoothstep(0.25, 0.92, abs(u));
    float spec = exp(-pow((u + 0.34) * 4.8, 2.0)) * (1.0 - v * 0.45);
    float shimmer = 0.65 + 0.35 * sin(uTime * 1.9 + vSeed * 12.0 + v * 5.0);
    vec3 iceCore = mix(vec3(0.76, 0.91, 1.0), uShadow, 0.35);
    vec3 iceRim  = mix(vec3(0.96, 0.99, 1.0), uTop, clamp(0.25 + uWarmth * 0.35, 0.0, 0.7));
    vec3 c = mix(iceCore, iceRim, fresnel * 0.72 + spec * 0.85);
    c += spec * 0.32 * shimmer * (0.4 + 0.6 * uGlint);
    float rootFade = smoothstep(0.0, 0.14, v);
    float tipFade = 1.0 - smoothstep(0.84, 1.0, v);
    float a = shape * rootFade * (0.36 + 0.36 * fresnel + 0.24 * spec) * mix(0.65, 1.0, tipFade);
    if (a <= 0.003) discard;
    o = vec4(c * a, a);
})";

struct Prog {
    GLuint id = 0;
    GLint uOff = -1, uSize = -1, uScale = -1, uTime = -1, uWind = -1, uWarmth = -1, uGlint = -1;
    GLint uTop = -1, uMid = -1, uShadow = -1;
};
struct GL { Prog pP, pC, pI; GLuint vao = 0, vbo = 0; } G;

static Prog compileProg(const char* vs, const char* fs) {
    auto sh = [](GLenum t, const char* s) {
        GLuint h = glCreateShader(t); glShaderSource(h, 1, &s, nullptr); glCompileShader(h);
        GLint ok = 0; glGetShaderiv(h, GL_COMPILE_STATUS, &ok);
        if (!ok) { char log[1024]; glGetShaderInfoLog(h, 1024, nullptr, log); fprintf(stderr, "shader: %s\n", log); }
        return h;
    };
    Prog pr;
    pr.id = glCreateProgram();
    GLuint v = sh(GL_VERTEX_SHADER, vs), f = sh(GL_FRAGMENT_SHADER, fs);
    glAttachShader(pr.id, v); glAttachShader(pr.id, f); glLinkProgram(pr.id);
    glDeleteShader(v); glDeleteShader(f);
    pr.uOff = glGetUniformLocation(pr.id, "uOff");
    pr.uSize = glGetUniformLocation(pr.id, "uSize");
    pr.uScale = glGetUniformLocation(pr.id, "uScale");
    pr.uTime = glGetUniformLocation(pr.id, "uTime");
    pr.uWind = glGetUniformLocation(pr.id, "uWind");
    pr.uWarmth = glGetUniformLocation(pr.id, "uWarmth");
    pr.uGlint = glGetUniformLocation(pr.id, "uGlint");
    pr.uTop = glGetUniformLocation(pr.id, "uTop");
    pr.uMid = glGetUniformLocation(pr.id, "uMid");
    pr.uShadow = glGetUniformLocation(pr.id, "uShadow");
    return pr;
}
static bool initEGL() {
    W.edpy = eglGetDisplay((EGLNativeDisplayType)W.dpy);
    if (W.edpy == EGL_NO_DISPLAY || !eglInitialize(W.edpy, nullptr, nullptr)) return false;
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint attr[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                     EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(W.edpy, attr, &W.ecfg, 1, &n) || n < 1) return false;
    EGLint cattr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    W.ectx = eglCreateContext(W.edpy, W.ecfg, EGL_NO_CONTEXT, cattr);
    return W.ectx != EGL_NO_CONTEXT;
}
static void initGLObjects() {
    if (G.pP.id) return;
    G.pP = compileProg(VS_P, FS_P);
    G.pC = compileProg(VS_C, FS_C);
    G.pI = compileProg(VS_I, FS_I);
    glGenVertexArrays(1, &G.vao); glGenBuffers(1, &G.vbo);
}

static std::vector<float> vbP[3], vbC, vbI;
static void buildParticleBuffers() {
    for (auto& v : vbP) v.clear();
    const bool staged = H27.running();
    const float normalGain = staged ? std::max(1.f-holidayEase(H27.age/HOLIDAY_LIFT_END),
                                               holidayEase((H27.age-HOLIDAY_HOLD_END)/.86f)) : 1.f;
    for (const auto& p : S.ps) {
        // Не рисуем снег поверх всплывающих меню / лаунчеров / доков / оверлеев из j/layers
        if (occludedByLayer(p.x, p.y)) continue;
        float soft, alpha, size, tint, kind;
        if (p.type == CLUMP) {
            soft = 0.35f; alpha = 0.96f; size = p.r * 2.6f; tint = 0.35f; kind = 2.0f;
        } else if (p.type == DUST) {
            soft = 0.8f; alpha = 0.62f * clampf(p.life, 0.f, 1.f); size = p.r * 3.1f; tint = 0.55f; kind = 3.0f;
        } else if (p.type == SHARD) {
            soft = 0.25f; alpha = 0.85f * clampf(p.life, 0.f, 1.f); size = p.r * 2.5f; tint = 0.5f; kind = 4.0f;
        } else if (p.layer == 0) {
            soft = 0.6f; alpha = 0.45f; size = p.r * 2.6f; tint = 0.2f; kind = 0.0f;
        } else if (p.layer == 2) {
            soft = 0.85f; alpha = 0.26f; size = p.r * 3.3f; tint = 0.85f; kind = 1.0f;
        } else {
            soft = 0.55f; alpha = 0.9f; size = p.r * 2.5f; tint = 0.6f + 0.3f * std::sin(p.ph); kind = 0.0f;
        }
        // No new free-falling curtain through the lettering. A flake that
        // naturally enters from an offscreen strip or neighboring display is
        // still simulated normally, and only its focal-output vertex fades.
        if (staged && p.type == FLAKE && holidayContains(H27.monitor, p.x, p.y)) {
            alpha *= normalGain;
            if (alpha <= .002f) continue;
        }
        auto& v = vbP[p.layer];
        v.insert(v.end(), {p.x, p.y, size, alpha, soft, tint, kind, p.ph});
    }
    // Reuse the point buffers and shader: no new window, font, texture, blend
    // mode or input surface. Shape refinement fades in and out with guidance.
    if (!H27.running()) return;
    const Mon* m = holidayFindMonitor(H27.output);
    if (!m || !m->active()) return;
    auto visible = [&](float x, float y) {
        return holidayContains(H27.monitor, x, y) && !occludedByLayer(x, y);
    };
    float formStyle = holidayEase((H27.age - HOLIDAY_LIFT_END * .5f) / (HOLIDAY_FORM_END - HOLIDAY_LIFT_END*.5f));
    float densityStyle = holidayEase((H27.age - 2.0f) / (HOLIDAY_FORM_END - 2.0f));
    for (const auto& f : H27.flakes) {
        const Particle& p = f.p;
        if (!visible(p.x, p.y)) continue;
        float size = p.r * (p.layer == 0 ? 2.6f : p.layer == 2 ? 3.3f : 2.5f);
        float alpha = p.layer == 0 ? .45f : p.layer == 2 ? .26f : .90f;
        float soft = p.layer == 0 ? .60f : p.layer == 2 ? .85f : .55f;
        float tint = p.layer == 0 ? .20f : p.layer == 2 ? .85f : .6f + .3f * f.sn;
        float peel = H27.age - HOLIDAY_HOLD_END - f.peelDelay;
        float release = holidayEase(peel / 1.5f);
        float disperse = holidayEase((peel-.28f)/1.22f);
        float shape = formStyle * (1.f-release), coverage = densityStyle * (1.f-disperse);
        size += (f.targetSize - size) * coverage;
        alpha += (f.targetAlpha - alpha) * coverage;
        tint += (f.targetTint - tint) * shape;
        // Single low-amplitude settling glint follows the word horizontally.
        float sweep = (H27.age-4.05f)/.75f;
        if (sweep>=-.14f && sweep<=1.14f) {
            float x = (f.target.x-H27.box.x)/H27.box.w;
            float highlight = holidayEase(1.f-std::fabs(x-sweep)/.14f);
            alpha = std::min(1.f,alpha*(1.f+.10f*highlight*shape));
            tint = std::min(.98f,tint+.07f*highlight*shape);
        }
        if(f.capPacket>=0)alpha*=holidayEase(H27.age/HOLIDAY_LIFT_END);
        float kind = 5.f + p.layer + .8f * shape;
        vbP[p.layer].insert(vbP[p.layer].end(), {p.x, p.y, size, alpha, soft, tint, kind, p.ph});
    }
    if (cfg.holidayFireworks) {
        int decorative = 0;
        auto sparkle = [&](HolidayVec p,float size,float alpha,float tint,float kind,float angle) {
            if (decorative>=HOLIDAY_FIREWORK_VERTEX_MAX || alpha<=.002f ||
                !visible(p.x,p.y) || p.y < m->y+m->topMargin) return;
            vbP[1].insert(vbP[1].end(),{p.x,p.y,size,alpha,.68f,tint,kind,angle});
            ++decorative;
        };
        auto streak = [&](HolidayVec p,float size,float alpha,float tint,float angle) {
            // Shift the sprite center so its ivory tip is exactly at p.
            sparkle({p.x-std::cos(angle)*size*.18f,p.y-std::sin(angle)*size*.18f},
                    size,alpha,tint,9.8f,angle);
        };
        for (const auto& c : H27.comets) {
            // A cap/layer may move while a burst is alive; do not paint
            // through the changed geometry, even outside the title box.
            if (!holidayClearBox(c.envelope) || !holidayCapClearBox(c.envelope)) continue;
            float elapsed = H27.age-c.born;
            if (elapsed<HOLIDAY_COMET_TIME) {
                float a = std::atan2(c.to.y-c.from.y,c.to.x-c.from.x);
                for (int tail=4;tail>=0;--tail) {
                    float u = (elapsed-tail*.022f)/HOLIDAY_COMET_TIME;
                    if (u<=0.f) continue;
                    float k = 1.f-(1.f-u)*(1.f-u);
                    HolidayVec p = holidayMix(c.from,c.to,k);
                    float alpha = .71f*holidayEase(u/.20f)*(1.f-.14f*holidayEase((u-.78f)/.22f));
                    if (tail) sparkle(p,4.4f-tail*.59f,alpha*(.31f-tail*.054f),c.tint,8.8f,a);
                    else streak(p,18.f,alpha,c.tint,a);
                }
                continue;
            }
            for (const auto& s : H27.sparks) {
                if (std::fabs(s.born-(c.born+HOLIDAY_COMET_TIME))>.001f) continue;
                float t = H27.age-s.born, u = clampf(t/s.life,0.f,1.f);
                if (t<0.f||u>=1.f) continue;
                float alpha = .73f*holidayEase(u/.14f)*(1.f-holidayEase((u-.32f)/.68f));
                HolidayVec p = holidaySparkAt(s,t), past = holidaySparkAt(s,std::max(0.f,t-.085f));
                float dx = p.x-past.x,dy = p.y-past.y;
                float theta = (std::fabs(dx)+std::fabs(dy)>.0001f)?std::atan2(dy,dx):s.phase;
                if (s.radius>1.5f) {
                    // Tapered historical beads add a fine radial filament,
                    // not another physical particle or a full-screen glow.
                    for (int k=2;k>=1;--k) if(t>k*.037f)
                        sparkle(holidaySparkAt(s,t-k*.037f),s.radius*(k==1?2.65f:1.8f),alpha*(k==1?.31f:.13f),s.tint,8.8f,theta);
                    float size = 15.f + s.radius*2.8f;
                    streak(p,size,alpha,s.tint,theta);
                } else sparkle(p,s.radius*4.4f,alpha*.61f,s.tint,8.8f,theta);
            }
        }
    }
}

static void buildCapAndIcicleBuffers(float ox, float oy, float ow, float oh) {
    vbC.clear();
    vbI.clear();
    // снизу вверх по z, чтобы верхние шапки и сосульки ложились поверх
    for (auto it = S.ztop.rbegin(); it != S.ztop.rend(); ++it) {
        Win& w = **it;
        if (w.x > ox + ow || w.x + w.w < ox || w.y - cfg.maxCap > oy + oh || w.y + cfg.icicleMaxLen < oy - 2) continue;
        size_t n = w.h_.size();
        if (n < 2) continue;
        static std::vector<float> top, hs;
        static std::vector<uint8_t> occ;
        static std::vector<int> distOcc;
        top.resize(n); hs.resize(n); occ.resize(n); distOcc.resize(n);

        const HolidayCapVisual* borrowed=nullptr;
        float residual=0.f;
        if(H27.running()&&H27.age<HOLIDAY_LIFT_END) {
            auto cv=H27.capVisuals.find(w.addr);
            if(cv!=H27.capVisuals.end()&&cv->second.heights.size()==n&&
               std::fabs(cv->second.origin-w.origin)<.1f&&std::fabs(cv->second.y-w.y)<.1f&&std::fabs(cv->second.w-w.w)<.1f) {
                borrowed=&cv->second;residual=1.f-holidayEase(H27.age/HOLIDAY_LIFT_END);
            }
        }
        auto height=[&](size_t i){return w.h_[i]+(borrowed?borrowed->heights[i]*residual:0.f);};
        for (size_t i = 0; i < n; ++i) {
            float a = height(i > 0 ? i - 1 : i), b = height(i), c = height(i + 1 < n ? i + 1 : i);
            float h = (a + 2 * b + c) * 0.25f;
            float cxw = w.origin + (i + 0.5f) * CELL;
            float relief = (vnoise(cxw * 0.09f, w.seed) - 0.5f) * std::min(h, 4.f) * 0.7f
                         + (vnoise(cxw * 0.33f, w.seed + 9) - 0.5f) * std::min(h, 2.f) * 0.4f;
            float capLim = std::max(0.f, w.base[i] - topLimitAt(cxw));
            hs[i] = std::min(capLim, std::max(0.f, h + relief));
            float tY = w.base[i] - hs[i];
            occ[i] = occluded(&w, cxw, tY + 0.5f) ? 1 : 0;
        }

        // Расстояние в столбцах до ближайшего перекрытого столбца (2 прохода O(n))
        // для плавного скоса края сугроба вместо резкой вертикальной ступеньки.
        constexpr int TAPER = 7; // 14 px плавного скоса
        int d = TAPER + 2;
        for (size_t i = 0; i < n; ++i) {
            d = occ[i] ? 0 : std::min(TAPER + 2, d + 1);
            distOcc[i] = d;
        }
        d = TAPER + 2;
        for (size_t i = n; i-- > 0;) {
            d = occ[i] ? 0 : std::min(TAPER + 2, d + 1);
            distOcc[i] = std::min(distOcc[i], d);
        }

        for (size_t i = 0; i < n; ++i) {
            if (occ[i]) {
                hs[i] = 0.f;
            } else if (distOcc[i] <= TAPER) {
                float u = (float)distOcc[i] / (float)(TAPER + 1);
                hs[i] *= u * u * (3.f - 2.f * u);
            }
            top[i] = w.base[i] - hs[i];
        }

        for (size_t i = 0; i + 1 < n; ++i) {
            if (occ[i] && occ[i + 1]) continue;
            if (hs[i] <= 0.04f && hs[i + 1] <= 0.04f) continue;
            float x0 = w.origin + (i + 0.5f) * CELL, x1 = x0 + CELL;
            float t0 = top[i] - 1.4f, t1 = top[i + 1] - 1.4f;
            float b0 = w.base[i], b1 = w.base[i + 1], h0 = hs[i], h1 = hs[i + 1];
            float q[6][4] = {{x0, t0, -1.4f, h0}, {x1, t1, -1.4f, h1}, {x0, b0, h0, h0},
                             {x1, t1, -1.4f, h1}, {x1, b1, h1, h1}, {x0, b0, h0, h0}};
            for (auto& v : q) vbC.insert(vbC.end(), v, v + 4);
        }

        // Сосульки вдоль скруглённых краёв окна
        if (cfg.icicles && !w.icicles.empty()) {
            for (const auto& ic : w.icicles) {
                if (ic.len < 2.0f) continue;
                float wx = icicleWorldX(w, ic);
                float wy = baseProfile(w, wx) - 0.5f;
                if (occluded(&w, wx, wy + ic.len * 0.4f)) continue;
                float hw0 = ic.width;
                float hw1 = ic.width * 0.48f;
                float midY = wy + ic.len * 0.52f;
                float tipY = wy + ic.len;
                float tipOff = std::sin(ic.seed * 3.7f) * 0.9f;
                // Верхняя секция (квад) + нижний конус (треугольник) = 3 треугольника на сосульку
                float tris[9][5] = {
                    {wx - hw0, wy,   -1.f, 0.f,  ic.seed}, {wx + hw0, wy,    1.f, 0.f,  ic.seed}, {wx - hw1, midY, -1.f, 0.52f, ic.seed},
                    {wx + hw0, wy,    1.f, 0.f,  ic.seed}, {wx + hw1, midY,  1.f, 0.52f, ic.seed}, {wx - hw1, midY, -1.f, 0.52f, ic.seed},
                    {wx - hw1, midY, -1.f, 0.52f, ic.seed}, {wx + hw1, midY, 1.f, 0.52f, ic.seed}, {wx + tipOff, tipY, 0.f, 1.f, ic.seed}
                };
                for (auto& v : tris) vbI.insert(vbI.end(), v, v + 5);
            }
        }
    }
}

static void setUniforms(const Prog& pr, float ox, float oy, float ow, float oh, float sc) {
    glUseProgram(pr.id);
    if (pr.uOff >= 0) glUniform2f(pr.uOff, ox, oy);
    if (pr.uSize >= 0) glUniform2f(pr.uSize, ow, oh);
    if (pr.uScale >= 0) glUniform1f(pr.uScale, sc);
    if (pr.uTime >= 0) glUniform1f(pr.uTime, (float)S.t);
    if (pr.uWind >= 0) glUniform1f(pr.uWind, S.curWind);
    if (pr.uWarmth >= 0) glUniform1f(pr.uWarmth, cfg.tintWarmth);
    if (pr.uGlint >= 0) glUniform1f(pr.uGlint, cfg.crestGlint);
    if (pr.uTop >= 0) glUniform3fv(pr.uTop, 1, cfg.top);
    if (pr.uMid >= 0) glUniform3fv(pr.uMid, 1, cfg.mid);
    if (pr.uShadow >= 0) glUniform3fv(pr.uShadow, 1, cfg.shadow);
}
static void drawPoints(const std::vector<float>& v) {
    if (v.empty()) return;
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(v.size() * sizeof(float)), v.data(), GL_STREAM_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 32, (void*)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void*)8);
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 32, (void*)24);
    glDrawArrays(GL_POINTS, 0, (GLsizei)(v.size() / 8));
}
static void renderOutput(Output& o, const Mon* m) {
    if (!o.configured || o.es == EGL_NO_SURFACE) return;
    bool paused = !m || !m->active();
    if (paused && o.cleared) return; // 0% GPU
    eglMakeCurrent(W.edpy, o.es, o.es, W.ectx);
    eglSwapInterval(W.edpy, 0);
    initGLObjects();
    float sc = W.fsm ? o.scale : (float)o.intScale;
    glViewport(0, 0, (GLsizei)std::lround(o.lw * sc), (GLsizei)std::lround(o.lh * sc));
    glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
    if (!paused) {
        float ox = m->x, oy = m->y, ow = (float)o.lw, oh = (float)o.lh;
        glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glBindVertexArray(G.vao); glBindBuffer(GL_ARRAY_BUFFER, G.vbo);
        setUniforms(G.pP, ox, oy, ow, oh, sc); drawPoints(vbP[0]); // дальний план

        buildCapAndIcicleBuffers(ox, oy, ow, oh);
        if (!vbI.empty()) {
            setUniforms(G.pI, ox, oy, ow, oh, sc);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(vbI.size() * sizeof(float)), vbI.data(), GL_STREAM_DRAW);
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void*)0);
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 20, (void*)8);
            glEnableVertexAttribArray(2); glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, 20, (void*)16);
            glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(vbI.size() / 5));
        }
        if (!vbC.empty()) {
            setUniforms(G.pC, ox, oy, ow, oh, sc);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(vbC.size() * sizeof(float)), vbC.data(), GL_STREAM_DRAW);
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void*)0);
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void*)8);
            glDisableVertexAttribArray(2);
            glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(vbC.size() / 4));
        }
        setUniforms(G.pP, ox, oy, ow, oh, sc); drawPoints(vbP[1]); drawPoints(vbP[2]); // средний + боке
    }
    eglSwapBuffers(W.edpy, o.es);
    o.cleared = paused;
}

// ============================================================ PID / toggle
static std::string pidPathFor(const std::filesystem::path& runtime, const std::string& display) {
    const auto socket = (runtime / (display.empty() ? "wayland-0" : display)).lexically_normal().native();
    uint64_t key = 14695981039346656037ULL;
    for (unsigned char c : socket) {
        key ^= c;
        key *= 1099511628211ULL;
    }
    return (runtime / ("hyprsnow-" + std::to_string(key) + ".pid")).string();
}
static std::string pidPath() {
    return pidPathFor(envs("XDG_RUNTIME_DIR", "/tmp"), envs("WAYLAND_DISPLAY"));
}
static pid_t runningPid() {
    std::ifstream f(pidPath()); pid_t pid = 0; f >> pid;
    if (pid <= 0 || pid == getpid()) return 0;
    std::ifstream comm("/proc/" + std::to_string(pid) + "/comm"); std::string c; comm >> c;
    return ((c == "hyprsnow" || c == "hyprsnow-niri") && kill(pid, 0) == 0) ? pid : 0;
}
static bool toggleExisting() {
    pid_t pid = runningPid();
    return pid > 0 && kill(pid, SIGTERM) == 0;
}

// ============================================================ main
int main(int argc, char** argv) {
    bool checkLayers = false, toggle = false, generic = false, checkNiri = false, holidayPreview = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--check")) checkNiri = true;
        else if (!strcmp(argv[i], "--check-layers")) checkLayers = true;
        else if (!strcmp(argv[i], "--toggle")) toggle = true;
        else if (!strcmp(argv[i], "--generic")) generic = true;
        else if (!strcmp(argv[i], "--preview-new-year")) holidayPreview = true;
        else if (!strcmp(argv[i], "--version")) { puts("hyprsnow 0.2.1"); return 0; }
        else if (!strcmp(argv[i], "--help")) { puts("hyprsnow [--toggle] [--generic] [--check-layers] [--check] [--version] [--preview-new-year]\nconfig: ~/.config/hyprsnow/hyprsnow.conf"); return 0; }
        else { fprintf(stderr, "Unknown option: %s\n", argv[i]); return 2; }
    }
    if (holidayPreview && (toggle || checkLayers || checkNiri)) {
        fprintf(stderr, "--preview-new-year is incompatible with --toggle, --check and --check-layers\n"); return 2;
    }
    if (envs("XDG_RUNTIME_DIR").empty()) { fprintf(stderr, "Missing XDG_RUNTIME_DIR\n"); return 1; }
    std::error_code ec;
    const auto niri = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path() / "hyprsnow-niri";
    const std::string niriSocket = envs("NIRI_SOCKET");
    const bool useNiri = !generic && niriSocketReachable(niriSocket);
    const bool haveNiri = !ec && access(niri.c_str(), X_OK) == 0;
    if (checkNiri) {
        if (toggle || generic || checkLayers) {
            fprintf(stderr, "--check inspects Niri IPC only; run it without --toggle, --generic or --check-layers\n");
            return 2;
        }
        if (!useNiri) {
            fprintf(stderr, "--check could not reach NIRI_SOCKET; run it inside a Niri session\n");
            return 1;
        }
        if (!haveNiri) {
            fprintf(stderr, "--check needs the adjacent hyprsnow-niri executable (build with WITH_NIRI=1)\n");
            return 1;
        }
        execl(niri.c_str(), "hyprsnow-niri", "--check", nullptr);
        perror("hyprsnow-niri");
        return 1;
    }
    generic = generic || useNiri || envs("HYPRLAND_INSTANCE_SIGNATURE").empty();
    if (checkLayers) {
        if (generic || toggle) {
            fprintf(stderr, "--check-layers requires Hyprland and runs separately from --toggle or --generic\n");
            return 2;
        }
        loadConfig();
        g_hyprDir = hyprDir();
        syncMonitors();
        J layers = parseJson(hyprReq("j/layers"));
        if (S.mons.empty() || layers.t != J::Obj) {
            fprintf(stderr, "Cannot read Hyprland monitors or layers\n");
            return 1;
        }
        applyLayers(layers, true);
        return 0;
    }
    if (toggle && toggleExisting()) { unlink(pidPath().c_str()); return 0; }
    if (!toggle && runningPid() > 0) {
        if (holidayPreview) { fprintf(stderr, "Preview needs its own inactive Wayland session; existing overlay left unchanged\n"); return 1; }
        return 0;
    }
    if (toggle) {
        pid_t ch = fork();
        if (ch < 0) return 1;
        if (ch > 0) return 0;
        setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); close(dn); }
    }

    { std::ofstream pf(pidPath()); pf << getpid(); }
    if (useNiri && haveNiri) {
        if (holidayPreview) execl(niri.c_str(), "hyprsnow-niri", "--preview-new-year", nullptr);
        else execl(niri.c_str(), "hyprsnow-niri", nullptr);
        perror("hyprsnow-niri");
        unlink(pidPath().c_str());
        return 1;
    }
    if (useNiri) fprintf(stderr, "Niri backend unavailable, using simple snowfall (build with WITH_NIRI=1)\n");
    if (!niriSocket.empty() && !useNiri && !generic)
        fprintf(stderr, "Ignoring unreachable NIRI_SOCKET; using Hyprland IPC\n");
    if (!generic) g_hyprDir = hyprDir();
    loadConfig();

    W.dpy = wl_display_connect(nullptr);
    if (!W.dpy) { fprintf(stderr, "no wayland display\n"); return 1; }
    W.reg = wl_display_get_registry(W.dpy);
    wl_registry_add_listener(W.reg, &regL, nullptr);
    wl_display_roundtrip(W.dpy);
    if (!W.comp || !W.layer) { fprintf(stderr, "нужны wl_compositor и zwlr_layer_shell_v1\n"); return 1; }
    if (!initEGL()) { fprintf(stderr, "EGL init failed\n"); return 1; }
    W.glReady = true;
    wl_display_roundtrip(W.dpy);
    for (auto& o : W.outs) createSurface(*o);
    wl_display_roundtrip(W.dpy);

    if (!generic) {
        syncRounding();
        syncState(true, true, true);
        generic = S.mons.empty();
    }
    fprintf(stderr, "hyprsnow: %s\n", generic ? "Wayland snowfall" : "Hyprland interactive");
    H27.allowed = !generic || holidayPreview;
    H27.preview = holidayPreview;
    // Layer-shell gives logical sizes but no global layout. Use a virtual row.
    auto refreshOutputs = [] {
        S.mons.clear();
        float x = 0;
        for (auto& o : W.outs) {
            if (!o->configured || !o->lw || !o->lh) continue;
            if (o->name.empty()) o->name = "output-" + std::to_string(o->gname);
            Mon m;
            m.name = o->name;
            m.x = x;
            m.w = o->lw;
            m.h = o->lh;
            x += m.w;
            S.mons.push_back(m);
        }
        recomputeWorldBounds();
        outputsChanged = false;
    };
    if (generic) refreshOutputs();

    sigset_t ss; sigemptyset(&ss); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGHUP);
    sigprocmask(SIG_BLOCK, &ss, nullptr);
    signal(SIGPIPE, SIG_IGN);
    int sfd = signalfd(-1, &ss, SFD_CLOEXEC | SFD_NONBLOCK);
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    int efd = generic ? -1 : connectUnix(g_hyprDir + "/.socket2.sock");
    if (efd >= 0) fcntl(efd, F_SETFL, fcntl(efd, F_GETFL) | O_NONBLOCK);
    int ifd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    mkdir(cfgDir().c_str(), 0755);
    if (ifd >= 0) inotify_add_watch(ifd, cfgDir().c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);

    bool timerOn = false; int curFps = 0;
    auto armTimer = [&](bool on) {
        if (!generic && efd < 0 && W.running) on = true;
        if (on == timerOn && cfg.fps == curFps) return;
        itimerspec its{};
        if (on) { long ns = 1000000000L / cfg.fps; its.it_interval.tv_nsec = ns; its.it_value.tv_nsec = ns; }
        timerfd_settime(tfd, 0, &its, nullptr);
        timerOn = on; curFps = cfg.fps;
    };
    auto anyActive = [&] { for (auto& m : S.mons) if (m.active()) return true; return false; };
    auto renderAll = [&] {
        buildParticleBuffers();
        for (auto& o : W.outs) {
            const Mon* m = nullptr;
            for (auto& mm : S.mons) if (mm.name == o->name) m = &mm;
            renderOutput(*o, m);
        }
    };
    armTimer(anyActive());
    double boostUntil = nowSec() + 1.0, last = nowSec();
    int tick = 0;
    std::string evbuf;

    while (W.running) {
        if (generic && outputsChanged) {
            refreshOutputs();
            armTimer(anyActive());
        }
        wl_display_flush(W.dpy);
        pollfd fds[5] = {{wl_display_get_fd(W.dpy), POLLIN, 0}, {tfd, POLLIN, 0}, {efd, POLLIN, 0}, {ifd, POLLIN, 0}, {sfd, POLLIN, 0}};
        if (wl_display_prepare_read(W.dpy) != 0) { wl_display_dispatch_pending(W.dpy); continue; }
        int r = poll(fds, 5, -1);
        if (r < 0) { wl_display_cancel_read(W.dpy); if (errno == EINTR) continue; break; }
        if (fds[0].revents & POLLIN) wl_display_read_events(W.dpy); else wl_display_cancel_read(W.dpy);
        if (wl_display_dispatch_pending(W.dpy) < 0) break;
        if (fds[0].revents & (POLLERR | POLLHUP)) break;

        if (fds[4].revents & POLLIN) { signalfd_siginfo si; while (read(sfd, &si, sizeof si) > 0) {} W.running = false; }
        if (ifd >= 0 && (fds[3].revents & POLLIN)) {
            char b[4096]; while (read(ifd, b, sizeof b) > 0) {}
            loadConfig();
            if (!cfg.holiday2027 && H27.running()) holidayFinish();
            recomputeWorldBounds();
            armTimer(anyActive());
        }
        if (efd >= 0 && (fds[2].revents & (POLLIN | POLLHUP))) {
            char b[8192]; ssize_t n; bool needMons = false, needClients = false, needLayers = false, closed = false;
            while ((n = read(efd, b, sizeof b)) > 0) evbuf.append(b, (size_t)n);
            if (n == 0) closed = true;
            size_t pos;
            while ((pos = evbuf.find('\n')) != std::string::npos) {
                std::string line = evbuf.substr(0, pos);
                evbuf.erase(0, pos + 1);
                std::string ev = line.substr(0, line.find(">>"));
                if (ev == "configreloaded") { syncRounding(); needMons = needClients = needLayers = true; }
                else if (ev == "workspace" || ev == "workspacev2" || ev == "focusedmon" || ev == "monitoradded" ||
                         ev == "monitorremoved" || ev == "activespecial" || ev == "dpms") {
                    needMons = needClients = needLayers = true;
                } else if (ev == "openlayer" || ev == "closelayer") {
                    needMons = needLayers = true;
                } else if (ev == "openwindow" || ev == "closewindow" || ev == "movewindow" || ev == "movewindowv2" ||
                           ev == "fullscreen" || ev == "changefloatingmode" || ev == "activewindow" ||
                           ev == "activewindowv2" || ev == "pin" || ev == "resizewindow" ||
                           ev == "togglegroup" || ev == "moveintogroup" || ev == "moveoutofgroup" || ev == "changegroupactive") {
                    needClients = true;
                    if (ev == "fullscreen") needMons = true;
                }
            }
            if (closed) { close(efd); efd = -1; }
            if (needMons || needClients || needLayers) {
                if (needClients) boostUntil = nowSec() + 1.1; // частый опрос геометрии во время анимаций окон
                syncState(needMons, needClients, needLayers);
                bool on = anyActive();
                if (!on) { if (H27.running()) holidayFinish(false); renderAll(); } // очистить буферы перед полной остановкой
                armTimer(on);
                if (on) last = nowSec();
            }
        }
        if (fds[1].revents & POLLIN) {
            uint64_t exp; while (read(tfd, &exp, sizeof exp) > 0) {}
            double tn = nowSec();
            double dtr = std::clamp(tn - last, 0.001, 0.05);
            last = tn;
            ++tick;

            // IPC: j/monitors только по событиям (или редкий fallback если socket2 недоступен),
            // j/layers — по событиям + ~5 Гц, j/clients — во время анимаций и ~10 Гц в покое.
            bool boosted = tn < boostUntil || tn < S.geomActiveUntil;
            bool doMons = (efd < 0 && tick % (cfg.fps * 2) == 0);
            bool doLayers = (tick % std::max(1, cfg.fps / 5) == 0);
            bool doClients = boosted || (tick % std::max(1, cfg.fps / 10) == 0);
            if (!generic && (doMons || doClients || doLayers)) syncState(doMons, doClients, doLayers);
            if (!generic && cfg.mouse) pollCursor();

            // Ровный шаг физики без 1-1-2 микроджиттера: при fps >= 60 ровно 1 точный шаг dtr на кадр,
            // при низком fps (> 18 мс) делится на равные подшаги для стабильности.
            int sub = (dtr > 1.0 / 55.0) ? (int)std::ceil(dtr * 60.0) : 1;
            float subDt = (float)(dtr / (double)sub);
            for (int s = 0; s < sub; ++s) { step(subDt); holidayUpdate(subDt); }

            renderAll();
            if (!anyActive() && (generic || efd >= 0)) { if (H27.running()) holidayFinish(false); S.ps.clear(); renderAll(); armTimer(false); }
        }
    }

    // ---------- cleanup (без утечек)
    armTimer(false);
    for (auto& o : W.outs) destroyOutput(*o);
    W.outs.clear();
    if (W.ectx != EGL_NO_CONTEXT) {
        eglMakeCurrent(W.edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(W.edpy, W.ectx);
    }
    if (W.edpy != EGL_NO_DISPLAY) { eglTerminate(W.edpy); eglReleaseThread(); }
    if (W.vpr) wp_viewporter_destroy(W.vpr);
    if (W.fsm) wp_fractional_scale_manager_v1_destroy(W.fsm);
    if (W.layer) zwlr_layer_shell_v1_destroy(W.layer);
    if (W.comp) wl_compositor_destroy(W.comp);
    if (W.reg) wl_registry_destroy(W.reg);
    wl_display_flush(W.dpy);
    wl_display_disconnect(W.dpy);
    for (int fd : {tfd, sfd, efd, ifd}) if (fd >= 0) close(fd);
    unlink(pidPath().c_str());
    return 0;
}
