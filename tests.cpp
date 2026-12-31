// Run the actual parser and simulation without connecting to a compositor.
#define main hyprsnow_main
#include "main.cpp"
#undef main
#undef NDEBUG
#include <cassert>

static void layerTests() {
    Mon monitor;
    monitor.name = "DP-1";
    monitor.w = 1920;
    monitor.h = 1080;
    S.mons = {monitor};
    applyLayers(parseJson(R"({"DP-1":{"levels":{"2":[
        {"namespace":"caelestia-drawers","x":0,"y":0,"w":1920,"h":1080},
        {"namespace":"caelestia-border-exclusion","x":0,"y":540,"w":1,"h":1},
        {"namespace":"waybar","x":0,"y":0,"w":1920,"h":32}],
        "3":[{"namespace":"hyprsnow","w":1920,"h":1080},
             {"namespace":"caelestia-menu","x":50,"y":80,"w":200,"h":100}]}}})"));
    assert(!occludedByLayer(960, 540));
    assert(occludedByLayer(100, 100));
    assert(occludedByLayer(100, 10));
    assert(S.mons.front().topBarH == 32);
    std::istringstream custom("ignore_layers = foo, shell-*, , *, x*y ; comment\n");
    cfg = parseConfig(custom);
    assert(isIgnoredLayerNs("foo") && !isIgnoredLayerNs("foobar"));
    assert(isIgnoredLayerNs("shell-backdrop") && !isIgnoredLayerNs("my-shell-backdrop"));
    assert(!isIgnoredLayerNs("menu") && isIgnoredLayerNs("quickshell"));
    std::istringstream reset("ignore_layers =\n");
    cfg = parseConfig(reset);
    assert(!isIgnoredLayerNs("foo"));
    assert(isIgnoredLayerNs("caelestia-drawers"));
}

static void physicsTests() {
    rng.seed(42);
    Win w;
    applyGeometry(w, 30, 150, 500, 400, false, 0);
    for (int i = 10; i < 50; ++i) deposit(w, i, 1000, 2);
    assert(w.h_[25] == cfg.maxCap);
    applyGeometry(w, 30, 225, 500, 400, true, 0.05);
    assert(!S.ps.empty());
    S.ps.clear();
    deposit(w, 30, 300, 2);
    dropAll(w);
    assert(std::any_of(S.ps.begin(), S.ps.end(), [](const Particle& p) { return p.type == CLUMP; }));
    assert(std::all_of(w.h_.begin(), w.h_.end(), [](float h) { return h == 0; }));
    const auto count = S.ps.size();
    dropAll(w);
    assert(S.ps.size() == count);
}

static void niriSocketTests() {
    char dir[] = "/tmp/hyprsnow-ipc-test.XXXXXX";
    assert(mkdtemp(dir));
    const std::string path = std::string(dir) + "/ipc.sock";
    assert(!niriSocketReachable(""));
    assert(!niriSocketReachable(path));
    {
        std::ofstream file(path);
        assert(file.good());
    }
    assert(!niriSocketReachable(path));
    assert(unlink(path.c_str()) == 0);

    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 && (errno == EPERM || errno == EACCES)) {
        // Some restricted builders cannot create local sockets at all.
        puts("Live and stale Niri socket fixture skipped: AF_UNIX denied");
        assert(rmdir(dir) == 0);
        return;
    }
    assert(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    assert(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    assert(listen(fd, 1) == 0);
    assert(niriSocketReachable(path));
    close(fd);
    assert(!niriSocketReachable(path)); // Stale socket file still exists.
    assert(unlink(path.c_str()) == 0);
    assert(rmdir(dir) == 0);
}

static void pidPathTests() {
    const std::filesystem::path runtime("/run/user/1000");
    const auto expected = pidPathFor(runtime, "wayland-0");
    assert(pidPathFor(runtime, "") == expected);
    assert(pidPathFor(runtime, "/run/user/1000/./wayland-0") == expected);
    assert(pidPathFor(runtime, "wayland-1") != expected);
}

static void holidayDateAndGeometryTests() {
    assert(!holidayDate(2026, 12, 30));
    assert(holidayDate(2026, 12, 31));
    assert(holidayDate(2027, 1, 1));
    assert(holidayDate(2027, 1, 7));
    assert(!holidayDate(2027, 1, 8));
    assert(!holidayDate(2027, 12, 31));
    assert(!holidayDate(2028, 1, 1));
    assert(!holidayDate(2027, 1, 0));
    std::istringstream defaults("");
    assert(parseConfig(defaults).holiday2027);
    std::istringstream disabled("holiday_2027 = false\nholiday_fireworks = off\nholiday_interaction = false\n");
    Config parsed = parseConfig(disabled);
    assert(!parsed.holiday2027 && !parsed.holidayFireworks && !parsed.holidayInteraction && Config{}.holidayInteraction);

    S = Sim{}; cfg = Config{}; H27 = HolidayScene{};
    Mon low, high;
    low.name = "DP-1"; low.x = -900; low.y = 0; low.w = 900; low.h = 720;
    high = low; high.name = "DP-2"; high.y = -720; high.topMargin = 32; high.scale = 1.25f;
    S.mons = {low, high}; S.cx = -450; S.cy = -360; S.cursorValid = true;
    assert(holidayChooseMonitor()->name == "DP-2");
    S.mons[1].fullscreen = true;
    assert(holidayChooseMonitor()->name == "DP-1");
    S.mons[1].fullscreen = false;
    Win win; win.addr = "window"; win.active = true; win.x = -760; win.y = -425; win.w = 620; win.h = 400;
    S.ztop = {&win};
    const Win* anchor = nullptr;
    HolidayRect b = holidayTargetBox(S.mons[1], anchor);
    assert(anchor == &win && b.w <= 900 * .62f + .01f && b.h <= 720*.23f + .01f);
    assert(b.y >= -720 + 32 && b.y + b.h < win.y && holidayCapClearBox(b));
    auto points = holidayTargets(b, 240);
    int per[4]{};
    int heroes = 0;
    for (auto p : points) {
        assert(std::isfinite(p.x) && std::isfinite(p.y));
        assert(p.light >= 0.f && p.light <= 1.f && p.grain >= 0.f && p.grain <= 1.f);
        heroes += p.hero;
        assert(holidayContains(b, p.x, p.y));
        int i = (int)((p.x - b.x) / (b.w / 4.f));
        assert(i >= 0 && i < 4); ++per[i];
    }
    assert(points.size() == 240 && heroes >= 4 && heroes <= 28);
    for (int n : per) assert(n >= 25);
    // All upper-screen layer space blocked: no target there and no input hack.
    S.layers.push_back({-900, -720, 900, 720, 3, "menu"});
    assert(holidayTargetBox(S.mons[1], anchor).w == 0);
    S = Sim{}; H27 = HolidayScene{};
}

static void holidayFixture(int n, int cap = 300) {
    S = Sim{}; cfg = Config{}; H27 = HolidayScene{};
    cfg.maxParticles = cap;
    Mon m; m.name = "DP-1"; m.x = -800; m.y = -620; m.w = 800; m.h = 620; m.topMargin = 28;
    Mon other; other.name = "DP-2"; other.x = -800; other.y = 0; other.w = 800; other.h = 620;
    S.mons = {m, other}; S.cx = -400; S.cy = -420; S.cursorValid = true;
    for (int i = 0; i < n; ++i) {
        // Both above and below the future glyphs, on just one of two vertically
        // stacked monitors. Include the uncovered reserved top strip. Unique
        // masses make it possible to verify the transfer of actual originals.
        float x = -780.f + (i % 33) * 22.f, y = -360.f + (i % 17) * 15.f;
        if (i < 20) y = -610.f + (i % 12) * 3.f;
        S.ps.push_back({x, y, 0, 48, 1.7f, (float)(i+1), .05f * i, 1, FLAKE, 1});
    }
    for (int i = 0; i < 10; ++i) S.ps.push_back({-500.f, 250.f, 0, 48, 2, 1000.f + i, 0, 1, FLAKE, 1});
    H27.allowed = H27.preview = true; S.t = 4;
}
static double holidayMass() {
    double sum = 0;
    for (auto& p : S.ps) sum += p.m;
    for (auto& f : H27.flakes) sum += f.p.m;
    return sum;
}
static void holidayMotionTests() {
    holidayFixture(205);
    const auto originalCount = S.ps.size();
    const double mass = holidayMass();
    assert(holidayStart());
    assert(H27.output == "DP-1" && H27.played && H27.running());
    assert(H27.flakes.size() == 205 && H27.startCount == 205 && S.ps.size() == 10);
    assert(S.ps.size() + H27.flakes.size() == originalCount);
    assert(holidayMass() == mass);
    int above = 0, below = 0;
    for (const auto& f : H27.flakes) {
        assert(f.p.m <= 205.f);
        if (f.from.y < f.target.y) ++above; else ++below;
        assert(holidayContains(H27.monitor, f.from.x, f.from.y));
        assert(f.lift.y < f.from.y);
    }
    assert(above >= 10 && below > 100);
    bool seenFireworks = false, seenHold = false;
    for (int i = 0; i < 720; ++i) {
        S.t += 1.0 / 60.0;
        holidayUpdate(1.f / 60.f);
        if (H27.running()) {
            assert(H27.sparks.size() <= 96);
            assert(holidayMass() == mass);
            for (const auto& f : H27.flakes)
                assert(std::isfinite(f.p.x) && std::isfinite(f.p.y) && holidayContains(H27.monitor, f.p.x, f.p.y));
            if (H27.age > 4.4f && H27.age < 7.9f) {
                seenHold = true;
                for (const auto& f : H27.flakes) assert(std::hypot(f.p.x - f.target.x, f.p.y - f.target.y) < 15.f);
                if (!H27.sparks.empty()) seenFireworks = true;
            }
            buildParticleBuffers();
            for (const auto& v : vbP) {
                assert(v.size() % 8 == 0);
                for (float f : v) assert(std::isfinite(f));
            }
        }
    }
    assert(seenHold && seenFireworks && !H27.running());
    assert(S.ps.size() == originalCount && holidayMass() == mass && H27.releasedCount == 205);
    S.t += 3; holidayUpdate(.01f);
    assert(!H27.running() && S.ps.size() == originalCount); // once only

    holidayFixture(205);
    cfg.holidayFireworks = false;
    assert(holidayStart());
    for (int i = 0; i < 470; ++i) { S.t += 1.0 / 60.0; holidayUpdate(1.f / 60.f); assert(H27.sparks.empty() && H27.comets.empty()); }
    cfg.holiday2027 = false;
    holidayUpdate(.01f);
    assert(!H27.running() && H27.played && S.ps.size() == originalCount);

    holidayFixture(205);
    assert(holidayStart());
    S.layers.push_back({H27.box.x, H27.box.y, H27.box.w, H27.box.h, 3, "menu"});
    holidayUpdate(.01f);
    assert(!H27.running() && S.ps.size() == originalCount);

    holidayFixture(400,1000);
    Win moved; moved.addr="moving-anchor"; moved.active=true; moved.x=-760; moved.y=-420; moved.w=720; moved.h=365;
    S.ztop={&moved};
    assert(holidayStart()&&H27.window==moved.addr&&holidayCapClearBox(H27.box));
    moved.y-=10.f; // still within the legacy anchor tolerance, but not cap clearance
    assert(!holidayIntersects(H27.box,{moved.x,moved.y,moved.w,moved.h})&&!holidayCapClearBox(H27.box));
    holidayUpdate(.01f);
    assert(!H27.running()&&S.ps.size()==410&&H27.comets.empty());

    holidayFixture(285);
    assert(holidayStart());
    cfg.maxParticles = 200;
    holidayUpdate(.01f);
    assert(!H27.running() && S.ps.size() <= 200);

    holidayFixture(205);
    assert(holidayStart());
    S.mons[0].dpms = false;
    holidayUpdate(.01f);
    assert(!H27.running() && H27.sparks.empty());
    // Never redirect guided flakes to the adjacent display on cancellation.
    assert(std::all_of(S.ps.begin(), S.ps.end(), [](const Particle& p) { return p.m > 205.f || p.y < 0.f; }));
    S = Sim{}; cfg = Config{}; H27 = HolidayScene{};
}

static void holidaySnapshotAndBrushTests() {
    holidayFixture(205, 1000);
    // One visible clump, one off-screen flake in the top spawn strip and one
    // flake occluded by a menu must remain in the ordinary simulation.
    S.ps.push_back({-450.f, -390.f, 0, 48, 3.f, 9000.f, 0, 1, CLUMP, 1});
    S.ps.push_back({-450.f, -633.f, 0, 48, 2.f, 9001.f, 0, 1, FLAKE, 1});
    S.ps.push_back({-500.f, -115.f, 0, 48, 2.f, 9002.f, 0, 1, FLAKE, 1});
    S.layers.push_back({-508.f, -123.f, 16.f, 16.f, 3, "menu"});
    const double mass = holidayMass();
    assert(holidayStart());
    assert(H27.flakes.size() == 205 && S.ps.size() == 13 && holidayMass() == mass);
    // Other display continues spawning; selected output cannot produce one
    // extra flake at its own top. Stacked coordinates are deliberately shared.
    size_t before = S.ps.size();
    cfg.rate = 2000;
    rng.seed(12); spawnFlakes(.04f);
    assert(S.ps.size() > before);
    for (size_t i = before; i < S.ps.size(); ++i) assert(S.ps[i].y >= -40.f && S.ps[i].y < 0.f);
    for (int i = 0; i < 265; ++i) { S.t += 1.0/60.0; holidayUpdate(1.f/60.f); }
    assert(H27.age > HOLIDAY_FORM_END && H27.age < HOLIDAY_HOLD_END);
    HolidayVec target = H27.flakes[H27.flakes.size()/2].target;
    S.cx = target.x; S.cy = target.y;
    S.mvx = 600.f; S.mvy = -60.f;
    S.t += 1.0/60.0; holidayUpdate(1.f/60.f);
    assert(H27.gestureCount == 1);
    // Once the actual cursor stops, the tear recovers without further input.
    S.mvx = S.mvy = 0.f;
    float peak = 0.f;
    for (int i = 0; i < 24; ++i) {
        S.t += 1.0/60.0; holidayUpdate(1.f/60.f);
        for (const auto& f : H27.flakes) peak = std::max(peak, std::hypot(f.drift.x,f.drift.y));
    }
    assert(peak >= 22.f && peak <= 52.001f);
    for (int i = 0; i < 60; ++i) { S.t += 1.0/60.0; holidayUpdate(1.f/60.f); }
    for (const auto& f : H27.flakes) assert(std::hypot(f.drift.x,f.drift.y) < 2.f);
    cfg.holidayInteraction = false; S.mvx = 600;
    for (int i = 0; i < 35; ++i) { S.t += 1.0/60.0; holidayUpdate(1.f/60.f); }
    assert(H27.gestureCount == 1);
    S = Sim{}; cfg = Config{}; H27 = HolidayScene{};

    // Sparse snow cannot be silently made up; no scene with only a few
    // actual flakes, and nothing is extracted on the failed attempt.
    holidayFixture(12);
    assert(!holidayStart() && !H27.running() && !H27.played && S.ps.size() == 22);
    S = Sim{}; cfg = Config{}; H27 = HolidayScene{};
}

static void holidayJewelryTests() {
    holidayFixture(205,1000);
    assert(holidayStart());
    const auto box = H27.box;
    for (int i=0;i<3;++i) {
        auto plan = holidayBloomPlan(i);
        assert(plan.radius >=30.f && plan.radius <=62.f);
        assert(!holidayIntersects(plan.envelope, box) && holidayClearBox(plan.envelope));
        assert(holidayCapClearBox(plan.envelope));
        assert(holidayContains(H27.monitor,plan.origin.x,plan.origin.y));
        assert(plan.envelope.x+plan.envelope.w<=box.x-11.f || plan.envelope.x>=box.x+box.w+11.f);
    }
    auto plan = holidayBloomPlan(0);
    // An obstructing shell overlay or cap forces the planned bloom to the
    // other side, a compact safe spot, or no burst. Never draw through it.
    S.layers.push_back({plan.envelope.x,plan.envelope.y,plan.envelope.w,plan.envelope.h,3,"popup"});
    auto alternative = holidayBloomPlan(0);
    assert(alternative.radius<=0.f || holidayClearBox(alternative.envelope));
    S.layers.clear();
    int launches=0,blooms=0;
    bool comet=false, streak=false;
    for (int i=0;i<480;++i) {
        S.t+=1.0/60.0; holidayUpdate(1.f/60.f);
        assert(H27.sparks.size()<=HOLIDAY_SPARK_MAX && H27.comets.size()<=3);
        int active = 0;
        for(const auto& c:H27.comets) {
            assert(std::isfinite(c.from.x)&&std::isfinite(c.to.y)&&c.from.y>c.to.y);
            assert(holidayContains(c.envelope,c.from.x,c.from.y)&&holidayContains(c.envelope,c.to.x,c.to.y));
            if(H27.age-c.born< HOLIDAY_COMET_TIME) { comet=true; ++active; }
            else ++blooms;
        }
        launches+=active;
        buildParticleBuffers();
        int decorative=0;
        for(const auto& v:vbP) for(size_t j=0;j<v.size();j+=8) {
            for(size_t k=0;k<8;++k) assert(std::isfinite(v[j+k]));
            if(v[j+6]>=8.f) {
                ++decorative;
                assert(v[j+2]>0.f && v[j+2]<=25.f && v[j+3]>0.f && v[j+3]<=.74f);
                assert(v[j+5]>=0.f&&v[j+5]<=1.f);
                if(v[j+6]>=9) streak=true;
                assert(holidayContains(H27.monitor,v[j],v[j+1])&&!occludedByLayer(v[j],v[j+1]));
                assert(!holidayContains(box,v[j],v[j+1]));
            }
        }
        assert(decorative<=HOLIDAY_FIREWORK_VERTEX_MAX);
        if(i==275) {
            // Newly appearing shell layer encompassing every side prevents
            // current jewelry vertices without introducing a new surface.
            S.layers.push_back({H27.monitor.x,H27.monitor.y,box.x-H27.monitor.x,H27.monitor.h,3,"left"});
            S.layers.push_back({box.x+box.w,H27.monitor.y,H27.monitor.x+H27.monitor.w-box.x-box.w,H27.monitor.h,3,"right"});
            buildParticleBuffers();
            for (const auto& v:vbP) for(size_t j=0;j<v.size();j+=8) assert(v[j+6]<8.f);
            S.layers.clear();
        }
    }
    assert(H27.bursts==3&&comet&&streak&&launches>0&&blooms>0);
    assert(H27.sparks.empty()&&H27.comets.empty());
    S=Sim{}; cfg=Config{}; H27=HolidayScene{};
}

static double capMass(const Win& w) {
    double mass=0;for(float h:w.h_)mass+=h*CELL;return mass;
}
static void holidayRealCapTests() {
    auto fixture=[](Win& roof,Win& other) {
        holidayFixture(400,2000);
        roof.addr="roof";roof.active=true;roof.floating=true;roof.x=roof.origin=-740;roof.y=-335;roof.w=680;roof.h=250;
        roof.h_.assign(340,8.f);roof.base.assign(340,roof.y);
        other.addr="otherRoof";other.active=true;other.x=other.origin=-740;other.y=300;other.w=680;other.h=200;
        other.h_.assign(340,7.f);other.base.assign(340,other.y);
        S.ztop={&roof,&other};
        S.layers.push_back({-690,-350,60,20,3,"covered cap"});
    };
    Win roof,other;fixture(roof,other);
    const double before=holidayMass()+capMass(roof)+capMass(other), otherBefore=capMass(other);
    double eligible=0; for(size_t i=0;i<roof.h_.size();++i) if(holidayCapCell(roof,i,S.mons[0]))eligible+=roof.h_[i]*CELL;
    assert(eligible>0&&eligible<capMass(roof));
    size_t visible=0;for(const auto& p:S.ps)if(holidayVisibleFlake(p,holidayMonitorRect(S.mons[0])))++visible;
    assert(holidayStart()&&H27.airborneCount==visible&&H27.capPacketCount>0&&H27.capPacketCount<=768);
    assert(std::fabs(H27.capLiftedMass-eligible)<.001 && capMass(other)==otherBefore);
    assert(std::fabs(before-holidayMass()-capMass(roof)-capMass(other))<.01);
    int packets=0;
    for(auto& f:H27.flakes)if(f.capPacket>=0){++packets;assert(f.p.seasonalCap&&f.p.m>0&&f.from.y==roof.y-8.f);}
    assert(packets==(int)H27.capPacketCount);
    for(int i=0;i<720;++i){S.t+=1./60.;holidayUpdate(1.f/60.f);}
    assert(!H27.running()&&H27.capLandedMass>eligible*.20&&H27.capLandedMass<=eligible);
    assert(capMass(other)==otherBefore&&std::fabs(before-holidayMass()-capMass(roof)-capMass(other))<.02);
    for(float h:roof.h_)assert(h>=0&&h<=cfg.maxCap);

    // Cancel on output pause, with surviving actual source. Existing
    // airborne policy unchanged; all borrowed roof height is refunded.
    fixture(roof,other);double initial=capMass(roof);assert(holidayStart());
    S.mons[0].dpms=false;holidayFinish(false);
    assert(!H27.running()&&std::fabs(capMass(roof)-initial)<.001&&H27.capRefundedMass==eligible);
    assert(capMass(other)==otherBefore);

    // Returning to a changed source is forbidden: the borrowed area stays
    // carried by ordinary particles, rather than being resurrected at a
    // different roof/index after resize/move.
    fixture(roof,other);
    assert(holidayStart());double after=capMass(roof);
    roof.origin+=30.f;holidayFinish();
    assert(H27.capRefundedMass==0&&capMass(roof)==after);
    assert(std::any_of(S.ps.begin(),S.ps.end(),[](const Particle& p){return p.seasonalCap;}));
    // Priority insertion cannot evict weighted mass, nor exceed the legacy
    // headroom even when total guided reservation is itself above max.
    fixture(roof,other);cfg.maxParticles=200;
    H27.flakes.resize(450);S.ps.clear();
    Particle cap{-400,-300,0,35,2,22,1,1,FLAKE,1};cap.seasonalCap=true;
    S.ps.assign(1250,cap);
    Particle dust=cap;dust.seasonalCap=false;dust.type=DUST;
    for(int i=0;i<150;i++)pushParticle(dust,true);
    assert(S.ps.size()+H27.flakes.size()<=1700);
    assert(std::all_of(S.ps.begin(),S.ps.end(),[](const Particle& p){return p.seasonalCap;}));
    // A currently exposed but saturated roof accepts only capacity.
    fixture(roof,other);
    roof.h_.assign(340,cfg.maxCap-.1f);Particle p{-400,roof.y-cfg.maxCap,0,65,2,30,0,1,FLAKE,1};p.seasonalCap=true;
    assert(!collide(p,roof.y-cfg.maxCap-2.f)&&p.m>0&&p.m<30.f);
    assert(p.ignore>0.f);
    // Warm-up with real exposed window top, instead of immediately playing
    // before snow has had time to settle.
    fixture(roof,other);S.t=4;holidayUpdate(.01f);assert(!H27.running());
    S.t=9.1;holidayUpdate(.01f);assert(H27.running());
    holidayFinish();S=Sim{};cfg=Config{};H27=HolidayScene{};
}

static void holidayDenseTests() {
    holidayFixture(49990, 50000);
    const auto initial = S.ps.size();
    const double mass = holidayMass();
    assert(initial == 50000 && holidayStart());
    assert(H27.flakes.size() == 49990 && S.ps.size() == 10 && holidayMass() == mass);
    int heroes=0;
    for (const auto& f : H27.flakes) {
        heroes+=f.hero;
        assert(std::isfinite(f.target.x) && std::isfinite(f.target.y));
        assert(f.targetTint>=0.f && f.targetTint<=1.f);
        assert(holidayContains(H27.box,f.target.x,f.target.y));
        assert(f.targetAlpha > .002f && f.targetAlpha < .4f && f.targetSize >= 2.f && f.targetSize < 8.f);
    }
    assert(heroes<=28 && heroes>=20);
    H27.age = HOLIDAY_FORM_END+.15f; holidayUpdate(1.f/60.f);
    buildParticleBuffers();
    size_t n = 0;
    for (const auto& v : vbP) { assert(v.size()%8 == 0); n += v.size()/8; }
    assert(n == initial); // 49990 guided and 10 normal; zero duplicates
    H27.age = HOLIDAY_END-.01f; holidayUpdate(.02f);
    assert(!H27.running() && S.ps.size() == initial && H27.releasedCount == 49990 && holidayMass() == mass);
    assert(H27.flakes.capacity() == 0);
    S = Sim{}; cfg = Config{}; H27 = HolidayScene{};
}

int main() {
    pidPathTests();
    niriSocketTests();
    layerTests();
    physicsTests();
    holidayDateAndGeometryTests();
    holidayMotionTests();
    holidaySnapshotAndBrushTests();
    holidayJewelryTests();
    holidayRealCapTests();
    holidayDenseTests();
    puts("Niri socket, layer, config, snow physics and New Year animation tests passed");
}
