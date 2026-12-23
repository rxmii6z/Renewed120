// Included by main.cpp. Small things that only moved on the simulation's ticks, or did something once per drawn frame.
template <class T> T& Mem(uintptr_t a) { return *reinterpret_cast<T*>(a); }
bool Playing() {
    return Mem<const int>(ADDR_GameState) == 9 && !Mem<const uint8_t>(ADDR_MenuActive) && !Mem<const uint8_t>(0xB7CB48) && !Mem<const uint8_t>(0xB7CB49);
}
bool Between() { return g_logicHz > 0 && g_interpolate && g_tickStep > 0.001f && Playing(); }

// ---- screen fades ------------------------------------------------------------------------------------------------
// The opacity drawn (0xC3EFAB) is set by the camera's update from its level (TheCamera +0xBFC): moved on by the elapsed
// share of the tick when the camera only runs on ticks. Direction +0xC30: 0 = to black, 1 = back.
constexpr uintptr_t SITE_Fade = 0x53EB9D, EXPECT_Fade = 0x53E600;
VoidFn g_origFade = nullptr;
void __cdecl HookedFade() {
    uint8_t& alpha = Mem<uint8_t>(0xC3EFAB);
    const uint8_t real = alpha;
    const float level = Mem<const float>(ADDR_TheCamera + 0xBFC), secs = Mem<const float>(ADDR_TheCamera + 0xC04);
    const int dir = Mem<const uint16_t>(ADDR_TheCamera + 0xC30);
    if (Between() && !g_camLive && Mem<const uint8_t>(ADDR_TheCamera + 0x51) == 1 && secs > 0.0f && dir <= 1 &&
        std::fabs(level - real) <= 1.0f && !Mem<const uint8_t>(0xC6E97C) && !Mem<const uint8_t>(0xC16EDC) && !Mem<const uint8_t>(0xC16EDD)) {
        const float move = 255.0f * TickAlpha() * g_tickStep * 0.02f / secs;
        const float shown = dir ? level - move : level + move;
        alpha = uint8_t(shown < 0.0f ? 0.0f : (shown > 255.0f ? 255.0f : shown));
    }
    g_origFade();
    alpha = real;
}

// ---- lights in the sky --------------------------------------------------------------------------------------------
// The three planes far away (0xC713A8: 16 points, then their 16 times): the head of the trail and its blinking light
// (coronas 101 to 103) are blended between the last two ticks. So is the brightness of every corona that fades in or out.
constexpr uintptr_t SITE_SkyTrail = 0x7174A3, EXPECT_SkyTrail = 0x717180, ADDR_SkyTrails = 0xC713A8;
constexpr uintptr_t SITE_Coronas = 0x53E18E, EXPECT_Coronas = 0x6FAEC0;
constexpr int CoronaStride = 0x3C;
struct PointBlend {
    float prev[3], curr[3]; unsigned tick; bool have;
    void Show(const float* now, float* out) {
        if (!have || tick != g_ticks) {
            const float d[3] = {now[0] - curr[0], now[1] - curr[1], now[2] - curr[2]};
            const bool follows = have && g_ticks - tick == 1 && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 900.0f;
            std::memcpy(prev, follows ? curr : now, 12);
            std::memcpy(curr, now, 12);
            tick = g_ticks; have = true;
        }
        const float t = TickAlpha();
        for (int k = 0; k < 3; ++k) out[k] = prev[k] + (curr[k] - prev[k]) * t;
    }
};
using SkyTrailFn = void(__fastcall*)(float*, void*, float);
SkyTrailFn g_origSkyTrail = nullptr;
PointBlend g_skyHead[3];
void __fastcall HookedSkyTrail(float* trail, void* edx, float strength) {
    const uintptr_t i = (reinterpret_cast<uintptr_t>(trail) - ADDR_SkyTrails) / 0x100;
    if (!Between() || i > 2 || !reinterpret_cast<const uint32_t*>(trail)[48]) { g_origSkyTrail(trail, edx, strength); return; }
    float real[3];
    std::memcpy(real, trail, 12);
    g_skyHead[i].Show(real, trail);
    g_origSkyTrail(trail, edx, strength);
    std::memcpy(trail, real, 12);
}
VoidFn g_origCoronas = nullptr;
struct CoronaGlow { uint32_t id; uintptr_t owner; unsigned tick; uint8_t prev, curr; };
std::vector<CoronaGlow> g_glow;
// Limit adjusters move the list and change its size, even during the game: both are read each time in the game's own
// drawing loop. Only its first part is ever in use, up to the last light found on the tick.
struct { uint8_t* first; int room, used; unsigned tick; } g_coronas;
void FindCoronas() {
    const uintptr_t list = AddressIn(0x6FAF41, {0xBF}), room = AddressIn(0x6FAF46, {0xC7, 0x44, 0x24, 0x58});
    g_coronas.first = reinterpret_cast<uint8_t*>(list - 0x38);
    g_coronas.room = list && room <= 65536 ? int(room) : 0;
    if (g_coronas.tick != g_ticks) {
        g_coronas.tick = g_ticks;
        g_coronas.used = 0;
        for (int i = 0; i < g_coronas.room; ++i)
            if (*reinterpret_cast<const uint32_t*>(g_coronas.first + CoronaStride * i + 0xC)) g_coronas.used = i + 1;
    }
    if (g_coronas.used > g_coronas.room) g_coronas.used = g_coronas.room;
    if (g_glow.size() < size_t(g_coronas.used)) g_glow.resize(g_coronas.used + 64);
}
void __cdecl HookedCoronas() {
    if (!Between()) { g_origCoronas(); return; }
    FindCoronas();
    const int used = g_coronas.used;
    static std::vector<uint8_t> real;
    if (real.size() < size_t(used)) real.resize(used + 64);
    float place[3][3];
    int planeAt[3] = {-1, -1, -1};
    const float t = TickAlpha();
    for (int i = 0; i < used; ++i) {
        uint8_t* c = g_coronas.first + CoronaStride * i;
        const uint32_t id = *reinterpret_cast<const uint32_t*>(c + 0xC);
        const uintptr_t owner = *reinterpret_cast<const uintptr_t*>(c + 0x38);
        CoronaGlow& g = g_glow[i];
        real[i] = c[0x30];
        if (g.id != id || g.owner != owner || g_ticks - g.tick > 1) { g.id = id; g.owner = owner; g.prev = g.curr = real[i]; g.tick = g_ticks; }
        else if (g.tick != g_ticks) {
            // a change larger than the light's own fade is a switch: not blended
            const float most = *reinterpret_cast<const float*>(c + 0x28) * g_tickStep + 1.0f;
            g.prev = std::fabs(float(real[i]) - float(g.curr)) <= most ? g.curr : real[i];
            g.curr = real[i];
            g.tick = g_ticks;
        }
        if (!id) continue;
        if (g.prev != g.curr && g.curr == real[i]) c[0x30] = uint8_t(float(g.prev) + (float(g.curr) - float(g.prev)) * t + 0.5f);
        if (id >= 101 && id <= 103 && !owner && planeAt[id - 101] < 0) {
            planeAt[id - 101] = i;
            std::memcpy(place[id - 101], c, 12);
            const PointBlend& head = g_skyHead[id - 101];   // the light goes with its trail
            if (head.have && head.tick == g_ticks)
                for (int k = 0; k < 3; ++k) reinterpret_cast<float*>(c)[k] += (head.curr[k] - head.prev[k]) * (t - 1.0f);
        }
    }
    g_origCoronas();
    FindCoronas();
    if (used > g_coronas.room) return;
    for (int k = 0; k < 3; ++k) if (planeAt[k] >= 0) std::memcpy(g_coronas.first + CoronaStride * planeAt[k], place[k], 12);
    for (int i = 0; i < used; ++i) {
        uint8_t* c = g_coronas.first + CoronaStride * i;
        if (*reinterpret_cast<const uint32_t*>(c + 0xC) == g_glow[i].id) c[0x30] = real[i];
    }
}
// The shooting star moves with the game clock (read at 0x714410).
uint32_t g_starMs = 0;

// ---- glow of a motorcycle's headlight ----------------------------------------------------------------------------
// It is placed from the bike's lean matrix (+0x5CC), which leans on ticks only while the bike drawn is blended: made here
// from the chassis as drawn (node +0x5A4). The game lowers the chassis by 0.9 of the matrix's own drop.
constexpr uintptr_t SITE_CoronaPlace = 0x6FAF92, EXPECT_CoronaPlace = 0x59C890;
using TransformFn = void*(__cdecl*)(void*, const float*, const void*);
TransformFn g_origCoronaPlace = nullptr;
void* __cdecl HookedCoronaPlace(void* out, const float* matrix, const void* point) {
    const auto* bike = reinterpret_cast<const uint8_t*>(matrix) - 0x5CC;
    if (!Between() || !VehicleAlive(bike)) return g_origCoronaPlace(out, matrix, point);
    const auto* body = *reinterpret_cast<const float* const*>(bike + 0x14);
    const auto* chassis = *reinterpret_cast<const float* const*>(bike + 0x5A4);
    if (!chassis) return g_origCoronaPlace(out, matrix, point);
    chassis += 4;   // RwFrame::modelling
    float lean[16] = {};
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) lean[4 * i + k] = chassis[4 * i] * body[k] + chassis[4 * i + 1] * body[4 + k] + chassis[4 * i + 2] * body[8 + k];
    for (int k = 0; k < 3; ++k) lean[12 + k] = body[12 + k] + body[8 + k] * chassis[14] / 0.9f;
    return g_origCoronaPlace(out, lean, point);
}

// ---- grass and scenery --------------------------------------------------------------------------------------------
// The grass fades with the distance to a camera position kept by the tick's plant update (0xC02DDC): the shown one is
// put there while it is drawn. Its bending in the wind (0xC02DB8) comes from the game clock at that update: worked out again.
constexpr uintptr_t SITE_Grass = 0x53E103, EXPECT_Grass = 0x5DBAE0, ADDR_PlantCam = 0xC02DDC, ADDR_WindBending = 0x5DB3D0, ADDR_GrassBend = 0xC02DB8;
VoidFn g_origGrass = nullptr;
const float* ShownCameraPos() { const float* m = Mem<const float*>(0xB6F03C); return m ? m + 12 : nullptr; }
void __cdecl HookedGrass() {
    const float* cam = ShownCameraPos();
    if (Playing()) { ClockShift shift; Mem<float>(ADDR_GrassBend) = reinterpret_cast<float(__cdecl*)()>(ADDR_WindBending)(); }
    if (!Between() || !cam) { g_origGrass(); return; }
    float real[3];
    std::memcpy(real, reinterpret_cast<const void*>(ADDR_PlantCam), 12);
    std::memcpy(reinterpret_cast<void*>(ADDR_PlantCam), cam, 12);
    g_origGrass();
    std::memcpy(reinterpret_cast<void*>(ADDR_PlantCam), real, 12);
}
// The radar zooms out with the player's speed, which only changes on ticks: it gets the blend of the last two.
constexpr uintptr_t SITE_RadarSpeed = 0x586C0A, EXPECT_RadarSpeed = 0x56E090;
using RadarSpeedFn = const float*(__cdecl*)(int);
RadarSpeedFn g_origRadarSpeed = nullptr;
const float* __cdecl HookedRadarSpeed(int player) {
    static float prev[3], curr[3], shown[3];
    static unsigned tick = 0;
    const float* now = g_origRadarSpeed(player);
    if (!Between()) return now;
    if (tick != g_ticks) {
        std::memcpy(prev, g_ticks - tick == 1 ? curr : now, sizeof prev);
        std::memcpy(curr, now, sizeof curr);
        tick = g_ticks;
    }
    const float t = TickAlpha();
    for (int k = 0; k < 3; ++k) shown[k] = prev[k] + (curr[k] - prev[k]) * t;
    return shown;
}
// Leaving an interior, the grass around grew back in patches: the tick that ends the door transition (entry in use at
// 0x96A7D4, state 0x96A7CC = 3 once arrived) makes all of it at once, like the game does when it moves the player.
constexpr uintptr_t SITE_Plants = 0x53C159, EXPECT_Plants = 0x5DCFA0, ADDR_AllPlants = 0x5DCF30;
using PlantsFn = uint8_t(__cdecl*)(const float*);
PlantsFn g_origPlants = nullptr;
bool g_doorUsed = false;   // when the tick started
uint8_t __cdecl HookedPlants(const float* cam) {
    const bool out = g_doorUsed && Playing() && !Mem<const uintptr_t>(0x96A7D4) && Mem<const int>(0x96A7CC) == 3 &&
                     Mem<const int>(0xB72914) == 0 && !Mem<const uint8_t>(0xB5F851) && Mem<const uint8_t>(0xA43088) != 1;
    g_doorUsed = false;
    return out ? reinterpret_cast<PlantsFn>(ADDR_AllPlants)(cam) : g_origPlants(cam);
}
// StreamEveryFrame loads the models asked for by the tick (nearby ones, or the far ones when flying high), but the tick
// may also empty that list: the same request is made again on the first frame after it, then each metre the camera moves.
constexpr uintptr_t SITE_Request[2] = {0x40E6FB, 0x40E71A}, EXPECT_Request[2] = {0x40D3F0, 0x40C520};
using RequestFn = void(__cdecl*)(const float*, int);
RequestFn g_origRequest[2] = {};
struct { int kind = -1, area = 0; bool again = false; float at[3] = {}; } g_request;
template <int I> void __cdecl HookedRequest(const float* pos, int flags) {
    g_origRequest[I](pos, flags);
    if (!g_inTick || flags != 0) return;
    g_request.kind = I;
    g_request.area = Mem<const int>(0xB72914);
    g_request.again = Mem<const uint8_t>(0x8E4CA4) != 0;   // CStreaming::ms_bEnableRequestListPurge
    std::memcpy(g_request.at, pos, 12);
}
void RequestScenery() {   // frames without a tick
    const float* cam = ShownCameraPos();
    if (g_request.kind < 0 || !cam || Mem<const uint8_t>(0x9654B0) || Mem<const uint8_t>(0xB76850) || Mem<const int>(0xB72914) != g_request.area ||
        (g_request.kind == 0 && !Mem<const uint8_t>(0xB745C1))) return;
    const float x = cam[0] - g_request.at[0], y = cam[1] - g_request.at[1];
    if (!g_request.again && x * x + y * y < 1.0f) return;
    g_request.again = false;
    std::memcpy(g_request.at, cam, 12);
    g_origRequest[g_request.kind](g_request.at, 0);
}

// ---- rain and heat haze --------------------------------------------------------------------------------------------
// The drops are kept in whole metres and fall by one per tick: between two ticks the lines are lowered by its share.
constexpr uintptr_t SITE_RainDraw = 0x72B5A4, EXPECT_RainDraw = 0x7EF450, ADDR_ImVertices = 0xC4D958;
using ImTransformFn = void*(__cdecl*)(uint8_t*, uint32_t, void*, uint32_t);
ImTransformFn g_origRainDraw = nullptr;
void* __cdecl HookedRainDraw(uint8_t* v, uint32_t n, void* matrix, uint32_t flags) {
    if (Between() && g_effectTiming && reinterpret_cast<uintptr_t>(v) == ADDR_ImVertices)
        for (uint32_t i = 0; i < n; ++i) *reinterpret_cast<float*>(v + 0x24 * i + 8) -= TickAlpha();
    return g_origRainDraw(v, n, matrix, flags);
}

// ---- animated signs --------------------------------------------------------------------------------------------------
// Some casino signs change picture by moving their texture within one original frame (1/30 s): more frames showed it
// sliding. The sign waits at the start of such a frame, then takes the next one. Interpolator (material plugin 0xC9B8D0): clip +0, time +4;
// clip: keys +4 (count), +0xC (duration), +0x10 (32 bytes each: previous, time, angle, scales, skew, u, v).
constexpr uintptr_t SITE_SignTime = 0x532D93, EXPECT_SignTime = 0x7CC4B0;
using SignTimeFn = void*(__cdecl*)(uint8_t*, float);
SignTimeFn g_origSignTime = nullptr;
struct SignKey { const SignKey* prev; float time, angle, sx, sy, skew, u, v; };
struct SignWait { uintptr_t sign; float time, owed; } g_signWait[64];
// A sign that scrolls without end, but stops partway through its picture (last key), jumped back to the start of it: the
// loop goes on from the moment of its first keys that shows the same part.
float SignRestart(const SignKey* k, int n) {
    const bool sideways = std::fabs(k[n - 1].u) > std::fabs(k[n - 1].v);
    if (k[0].time != 0.0f || std::fabs(sideways ? k[n - 1].v : k[n - 1].u) > 1e-4f) return 0.0f;
    const auto at = [&](int i) { return sideways ? k[i].u : k[i].v; };
    if (std::fabs(at(0)) > 1e-4f) return 0.0f;
    for (int i = 1; i < n; ++i)
        if (at(i) < at(i - 1) || k[i].time < k[i - 1].time || std::fabs(k[i].angle - k[0].angle) + std::fabs(k[i].sx - k[0].sx) + std::fabs(k[i].sy - k[0].sy) > 1e-4f)
            return 0.0f;
    const float part = at(n - 1) - std::floor(at(n - 1));
    if (at(n - 1) < 1.5f || part < 0.01f || part > 0.99f) return 0.0f;
    for (int i = 1; i < n; ++i)
        if (at(i) >= part && at(i) > at(i - 1)) return k[i - 1].time + (k[i].time - k[i - 1].time) * (part - at(i - 1)) / (at(i) - at(i - 1));
    return 0.0f;
}
float SignStep(uint8_t* material, float dt) {
    __try {
        const int plugin = Mem<const int>(0xC9B8D0);
        if (plugin <= 0) return dt;
        const uintptr_t* slots = reinterpret_cast<const uintptr_t*>(material + plugin + 8);
        const uintptr_t sign = slots[0];
        if (!sign || slots[1] || Mem<const int>(sign + 0x28) != int(sizeof(SignKey)) || Mem<const int>(sign + 0x2C) != 1) return dt;
        const uintptr_t clip = Mem<const uintptr_t>(sign);
        const float time = Mem<const float>(sign + 4), length = Mem<const float>(clip + 0xC);
        const int n = Mem<const int>(clip + 4);
        const SignKey* k = Mem<const SignKey*>(clip + 0x10);
        if (!k || n < 2 || n > 1024) return dt;
        SignWait& w = g_signWait[(sign >> 4) & 63];
        if (w.sign != sign || std::fabs(w.time - time) > 1e-4f) { w.sign = sign; w.owed = 0.0f; }
        const float real = time + w.owed + dt;
        float to = real;
        if (real < length) {
            const float from = std::floor(real * 30.0f + 1e-3f) / 30.0f, end = from + 1.0f / 30.0f;   // the original frame being shown
            for (int i = 1; i < n; ++i) {
                if (k[i - 1].time < from - 4e-4f || k[i].time > end + 4e-4f || k[i].time - k[i - 1].time < 5e-4f) continue;
                if (std::fabs(k[i].u - k[i - 1].u) > 0.2f || std::fabs(k[i].v - k[i - 1].v) > 0.2f) { to = from; break; }
            }
        } else to += SignRestart(k, n);
        if (to < time) to = time;
        w.owed = to < real ? real - to : 0.0f;
        w.time = to;
        return to - time;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return dt; }
}
void* __cdecl HookedSignTime(uint8_t* material, float dt) {
    return g_origSignTime(material, g_logicHz > 0 && dt > 0.0f && dt < 0.03f ? SignStep(material, dt) : dt);
}

// ---- jetpack nozzles -----------------------------------------------------------------------------------------------
// They lean with the pilot's commands (task +0x10, +0x14) and by how much he turned since the last draw (heading kept at
// +0x3C): only the frame of a tick saw him turn, so they twitched. Every frame gets the tick's turn, all three blended.
struct { uintptr_t task; unsigned tick; float heading, prev[3], curr[3]; } g_nozzle;
void DrawJetPack(uint8_t* task, void* edx, uint8_t* ped) {
    float* side = reinterpret_cast<float*>(task + 0x10); float* pitch = side + 1; float* last = reinterpret_cast<float*>(task + 0x3C);
    auto& z = g_nozzle;
    if (!Between()) { z.task = 0; g_origJetPackDraw(task, edx, ped); return; }
    const float heading = *reinterpret_cast<const float*>(ped + 0x55C);
    if (z.task != reinterpret_cast<uintptr_t>(task) || z.tick != g_ticks) {
        const bool follows = z.task == reinterpret_cast<uintptr_t>(task) && g_ticks - z.tick == 1;
        const float turn = std::remainder(heading - (follows ? z.heading : *last), 6.2831853f);
        const float now[3] = {*side, *pitch, turn};
        std::memcpy(z.prev, follows ? z.curr : now, sizeof z.prev);
        std::memcpy(z.curr, now, sizeof z.curr);
        z.task = reinterpret_cast<uintptr_t>(task); z.tick = g_ticks; z.heading = heading;
    }
    const float t = TickAlpha(), real[2] = {*side, *pitch};
    *side = z.prev[0] + (z.curr[0] - z.prev[0]) * t;
    *pitch = z.prev[1] + (z.curr[1] - z.prev[1]) * t;
    *last = heading - (z.prev[2] + (z.curr[2] - z.prev[2]) * t);
    { ClockShift shift; g_origJetPackDraw(task, edx, ped); }
    *side = real[0]; *pitch = real[1];
}

// ---- scope view while moving -----------------------------------------------------------------------------------------
// The first person views look from the player's head, whose animation moves on ticks: its place in his body is blended.
constexpr uintptr_t SITE_ScopeHead = 0x5115FD, EXPECT_BonePos = 0x5E4280;
using BonePosFn = void(__fastcall*)(uint8_t*, void*, float*, int, bool);
BonePosFn g_origScopeHead = nullptr;
struct { uint8_t* ped; PointBlend at; } g_scopeHead;
void __fastcall HookedScopeHead(uint8_t* ped, void* edx, float* eye, int bone, bool update) {
    g_origScopeHead(ped, edx, eye, bone, update);
    const float* m = ped ? *reinterpret_cast<const float* const*>(ped + 0x14) : nullptr;
    if (!Between() || !g_camLive || !m) { g_scopeHead.at.have = false; return; }
    if (g_scopeHead.ped != ped) { g_scopeHead.ped = ped; g_scopeHead.at.have = false; }
    const float d[3] = {eye[0] - m[12], eye[1] - m[13], eye[2] - m[14]};
    float local[3], shown[3];
    for (int i = 0; i < 3; ++i) local[i] = d[0] * m[4 * i] + d[1] * m[4 * i + 1] + d[2] * m[4 * i + 2];
    g_scopeHead.at.Show(local, shown);
    for (int k = 0; k < 3; ++k) eye[k] = m[12 + k] + shown[0] * m[k] + shown[1] * m[4 + k] + shown[2] * m[8 + k];
}

// ---- blur of the fast cars ------------------------------------------------------------------------------------------
// Some views switch it off for the next picture only (0x8D5109 = 0): kept off until the camera runs again.
void KeepSpeedFxOff() {
    static bool off = false;
    uint8_t& on = Mem<uint8_t>(0x8D5109);
    if (!Between()) { off = false; return; }
    if (!g_renderOnly || g_camLive) off = !on;
    else if (off) on = 0;
}

// ---- pitch of the sounds that move ------------------------------------------------------------------------------------
// The sound engine gets it from how much a distance changed between its two last passes, taken as one tick apart
// (CAudioEngine, 0x4D7E40). The distances are those of the pictures shown, whose real interval is used instead. The game
// ignores a camera that turned by more than 0.3 rad since the last pass: with more frames each turn is smaller, so the
// turn is counted from one pass to the next.
constexpr uintptr_t SITE_Doppler[3] = {0x4F06DB, 0x4F0936, 0x4F09DD}, EXPECT_Doppler = 0x4D7E40, ADDR_CamJumped = 0xB6F052;
using DopplerFn = float(__cdecl*)(float, float, uint32_t, uint32_t, float);
DopplerFn g_origDoppler[3] = {};
double g_shownAt = 0.0, g_heardAt = 0.0;   // time shown (in ticks) by the last picture, and by the one of the last pass
float g_soundGap = 1.0f;                   // ticks between the pictures of the last two passes
bool g_camJumped = false;                  // the camera jumped since the last pass
template <int I> float __cdecl HookedDoppler(float before, float now, uint32_t t0, uint32_t t1, float strength) {
    if (g_soundGap > 0.5f && g_soundGap < 2.0f) now = before + (now - before) / g_soundGap;
    return g_origDoppler[I](before, now, t0, t1, strength);
}
void NoteShownFrame() {   // once the camera of this frame is known
    g_shownAt = double(g_ticks) + TickAlpha();
    g_camJumped |= Mem<const uint8_t>(ADDR_CamJumped) != 0;
}
void ServeAudio(void* self, void* edx) {
    static float seen[2] = {};
    const float* m = Mem<const float*>(0xB6F03C);
    uint8_t& jumped = Mem<uint8_t>(ADDR_CamJumped);
    const uint8_t real = jumped;
    if (Between() && m) {
        const float l = std::sqrt(m[4] * m[4] + m[5] * m[5]);
        const float x = l > 1e-4f ? m[4] / l : 0.0f, y = l > 1e-4f ? m[5] / l : 0.0f;
        if (g_camJumped || x * seen[0] + y * seen[1] < 0.955f) jumped = 1;   // cos 0.3
        seen[0] = x; seen[1] = y;
        g_soundGap = float(g_shownAt - g_heardAt);
    } else g_soundGap = 1.0f;
    g_heardAt = g_shownAt;
    g_camJumped = false;
    g_origAudio(self, edx);
    jumped = real;
}

// ---- menus and loading screens -----------------------------------------------------------------------------------------
// "Scan user tracks": its bar moves by one step per picture while bit 2 of the frame counter is set. It reads this
// instead, set on 30 pictures a second at most.
uint8_t g_scanGate = 4;
void StepScanBar() {
    static LONGLONG next = 0;
    static uint32_t steps = 0;
    const LONGLONG now = FrameQpc(), period = QpcPer30th();
    g_scanGate = 0;
    if (now < next) return;
    next = now - next > period ? now + period : next + period;
    g_scanGate = uint8_t(++steps & 4);
}
// Windows marks the game "not responding" after 5 s without a look at its messages, as in long loadings. Looking at them
// is enough: nothing is taken or run, so the game still gets every message afterwards.
void StayResponsive() {
    static LONGLONG last = 0;
    const LONGLONG now = QpcNow();
    if (now - g_frameQpc < QpcFreq() / 2 || now - last < QpcFreq() / 4) return;   // the main loop does it
    last = now;
    MSG m;
    // the input flag is needed (Windows does not count the look otherwise); no PM_QS_SENDMESSAGE: it would run the window procedure here
    PeekMessageA(&m, nullptr, 0, 0, PM_NOREMOVE | PM_QS_INPUT | PM_QS_POSTMESSAGE | PM_QS_PAINT);
}

// Group button held 1200 ms: the group is sent away when the count is exactly 1200 (0x60D3B2), which steps of 33 ms jump
// over. The count stops there once.
__declspec(naked) void GroupHoldStub() {
    __asm {
        add ax, word ptr [edi + 8Ah]
        cmp word ptr [edi + 8Ah], 1200
        jae store
        cmp ax, 1200
        jb store
        mov ax, 1200
    store:
        mov word ptr [edi + 8Ah], ax
        ret
    }
}

// Searchlights of helicopters: room for 4, not checked by the game (0x6C45B0).
constexpr uintptr_t SITE_HeliLight = 0x6C54F7, EXPECT_HeliLight = 0x6C45B0;
using HeliLightFn = void(__cdecl*)(const float*, const float*, float, float, uint32_t, uint32_t, uint32_t);
HeliLightFn g_origHeliLight = nullptr;
void __cdecl HookedHeliLight(const float* from, const float* to, float radius, float power, uint32_t id, uint32_t clip, uint32_t ground) {
    if (Mem<const uint32_t>(ADDR_NumHeliSearchLights) < 4 || Mem<const uint32_t>(0x6C45C9) != 0xC1C990) g_origHeliLight(from, to, radius, power, id, clip, ground);
}

// ---- called by main.cpp ------------------------------------------------------------------------------------------------
float g_sprayStep = 50.0f / 30.0f;
void DetailsTickStart() { g_doorUsed = Mem<const uintptr_t>(0x96A7D4) != 0; g_request.kind = -1; }
void DetailsFrame() {   // before the scene is drawn
    KeepSpeedFxOff();
    NoteShownFrame();
    g_starMs = Mem<const uint32_t>(ADDR_TimeMs) + ClockAheadMs();
    g_sprayStep = g_tickStep > 0.1f ? g_tickStep : 50.0f / 30.0f;
}
void ForgetDetails() {
    for (auto& p : g_skyHead) p.have = false;
    for (auto& g : g_glow) g = CoronaGlow{};
    for (auto& w : g_signWait) w = SignWait{};
    g_nozzle.task = 0;
    g_scopeHead.at.have = false;
    g_request.kind = -1;
    g_doorUsed = false;
}
template <class F> bool Hook(uintptr_t site, F* hook, F*& orig, uintptr_t expected) {
    return HookCall(site, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(&orig), expected);
}
void InstallDetails() {
    if (g_logicHz <= 0 || !g_effectTiming) return;
    int n = 0;
    n += Hook(SITE_Fade, &HookedFade, g_origFade, EXPECT_Fade);
    n += Hook(SITE_SkyTrail, &HookedSkyTrail, g_origSkyTrail, EXPECT_SkyTrail);
    n += Hook(SITE_Coronas, &HookedCoronas, g_origCoronas, EXPECT_Coronas);
    n += Mem<const uint16_t>(0x714410) == 0x358B && PatchOperand("shooting star", 0x714412, ADDR_TimeMs, reinterpret_cast<float*>(&g_starMs));
    n += Hook(SITE_CoronaPlace, &HookedCoronaPlace, g_origCoronaPlace, EXPECT_CoronaPlace);
    n += Hook(SITE_Grass, &HookedGrass, g_origGrass, EXPECT_Grass);
    n += Hook(SITE_RadarSpeed, &HookedRadarSpeed, g_origRadarSpeed, EXPECT_RadarSpeed);
    n += Hook(SITE_Plants, &HookedPlants, g_origPlants, EXPECT_Plants);
    n += Hook(SITE_Request[0], &HookedRequest<0>, g_origRequest[0], EXPECT_Request[0]) && Hook(SITE_Request[1], &HookedRequest<1>, g_origRequest[1], EXPECT_Request[1]);
    n += Hook(SITE_RainDraw, &HookedRainDraw, g_origRainDraw, EXPECT_RainDraw);
    n += Hook(SITE_SignTime, &HookedSignTime, g_origSignTime, EXPECT_SignTime);
    n += Hook(SITE_ScopeHead, &HookedScopeHead, g_origScopeHead, EXPECT_BonePos);
    n += Hook(SITE_HeliLight, &HookedHeliLight, g_origHeliLight, EXPECT_HeliLight);
    n += PatchOperand("water cannon", 0x729442, ADDR_TimeStepF, &g_sprayStep);
    n += Mem<const uint16_t>(0x57BC96) == 0x05F6 && PatchOperand("track scan bar", 0x57BC98, ADDR_FrameCtrW, reinterpret_cast<float*>(&g_scanGate));
    // The statistics scroll, and the message at the bottom fades, each time the clock has moved by more than 40 and 10 ms:
    // every 66 and 33 ms at 30 fps, but sooner at higher rates. The waits are set just below those.
    n += PatchByte("statistics", 0x5749D9, 0x28, 0x3F) && PatchByte("menu message", 0x57E2FA, 0x0A, 0x1F);
    static const uint8_t hold[7] = {0x66, 0x01, 0x87, 0x8A, 0x00, 0x00, 0x00};
    n += PatchCode("group button", 0x60D3B2, hold, sizeof hold, &GroupHoldStub);
    n += Hook(SITE_Doppler[0], &HookedDoppler<0>, g_origDoppler[0], EXPECT_Doppler) && Hook(SITE_Doppler[1], &HookedDoppler<1>, g_origDoppler[1], EXPECT_Doppler) &&
         Hook(SITE_Doppler[2], &HookedDoppler<2>, g_origDoppler[2], EXPECT_Doppler);
    Log("details drawn between ticks: %d of 18", n);
}
