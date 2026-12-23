#include "interp.h"
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace Interp {
namespace {

// ---- GTA SA 1.0 US layout ---------------------------------------------------------------
constexpr uintptr_t ADDR_PedPool = 0xB74490, ADDR_VehPool = 0xB74494, ADDR_ObjPool = 0xB7449C;
constexpr uintptr_t STRIDE_Ped = 0x7C4, STRIDE_Veh = 0xA18, STRIDE_Obj = 0x19C;
constexpr uintptr_t OFF_PoolObjects = 0, OFF_PoolFlags = 4, OFF_PoolSize = 8;   // CPool
constexpr uintptr_t OFF_EntMatrix = 0x14;       // CPlaceable::m_pMatrix (CMatrix*)
constexpr uintptr_t OFF_EntRwObject = 0x18;     // CEntity::m_pRwObject
constexpr uintptr_t OFF_FrameChild = 0x98, OFF_FrameNext = 0x9C;   // RwFrame::child / ::next
constexpr uintptr_t ADDR_SceneCam = 0xC1703C;   // RwCamera* Scene.m_pRwCamera
constexpr uintptr_t ADDR_CutsceneRunning = 0xB5F851;   // bool CCutsceneMgr::ms_running
constexpr uintptr_t VT_CutsceneObject = 0x868A64;      // CCutsceneObject vtable
constexpr uintptr_t OFF_CsAttachTo = 0x17C, OFF_CsAttachObj = 0x180;   // bone index (or RwFrame*) / holder object
constexpr uintptr_t ADDR_UpdateRwMatrix = 0x59AD70;      // void CMatrix::UpdateRwMatrix(RwMatrix*)  thiscall
constexpr uintptr_t ADDR_RwFrameUpdateObjects = 0x7F0910; // RwBool RwFrameUpdateObjects(RwFrame*)   cdecl
constexpr uintptr_t ADDR_RwFrameGetLTM = 0x7F0990;        // RwMatrix* RwFrameGetLTM(RwFrame*)        cdecl
constexpr uintptr_t ADDR_GetAnimHierarchyFromSkinClump = 0x734A40;   // RpHAnimHierarchy* (RpClump*)  cdecl
constexpr float TeleportDist = 20.0f;

using UpdateRwMatrixFn = void(__thiscall*)(void* cmatrix, void* rwMatrix);
using FrameUpdateFn = int(__cdecl*)(void* frame);
using FrameLtmFn = const uint8_t*(__cdecl*)(uintptr_t frame);

struct Pose { float r[3], u[3], a[3], p[3]; };   // right, up, at, pos

struct Slot {
    bool valid = false, applied = false;
    uintptr_t ent = 0;
    uint8_t gen = 0;
    Pose prev{}, curr{};
    Pose shown{};   // the blended pose last written
};

// One slot per place in the game's pool, made as large as the pool (limit adjusters go up to tens of thousands). `live`
// lists the places in use at the last tick, in order: only those are gone through, the others are never valid.
struct Table {
    Slot* slots = nullptr;
    int* live = nullptr;
    int cap = 0, n = 0;
    Slot& operator[](int i) { return slots[i]; }
    const int* begin() const { return live; }
    const int* end() const { return live + n; }
};
constexpr int MinPed = 512, MinVeh = 512, MinObj = 1024;   // enough for the original game
bool g_poolOverflow = false;   // a pool is larger than its table: no memory for it
Table g_ped, g_veh, g_obj;

// Child frames of a clump (wheels, doors, parts of cutscene objects): animated by the game once per tick.
constexpr int MaxBones = 160;   // cars have many parts (doors, bonnet, boot, bumpers, ok/damaged variants)
struct BoneSet {
    int n = 0;
    void* f[MaxBones];
    Pose prev[MaxBones], curr[MaxBones];
    bool moved = false, applied = false;
    bool wheels = false;                    // a car: wheelAngle holds its wheels' angles at the last tick
    float wheelAngle[4], spin[MaxBones];    // spin: how much this part, a wheel, turned during the tick (0: another part)
};
BoneSet* g_vehBones = nullptr;
bool g_pedSkeleton = true;
bool g_vehParts = true;
bool g_csSkeleton = true;

struct CamState { bool valid = false, applied = false; Pose prev{}, curr{}; } g_cam;
bool g_shotCut = false;   // the last tick moved the camera to another shot: nothing is blended across it
bool g_camNeedCapture = false;   // a tick ran: read the game's new camera once (ApplyCamera runs twice per frame)

// ---- helpers (no C++ objects with destructors: they use SEH) -----------------------------
void ReadPose(const uint8_t* m, Pose& o) {   // m points at a CMatrix or RwMatrix
    std::memcpy(o.r, m + 0x00, 12); std::memcpy(o.u, m + 0x10, 12);
    std::memcpy(o.a, m + 0x20, 12); std::memcpy(o.p, m + 0x30, 12);
}
void WritePose(uint8_t* m, const Pose& o) {
    std::memcpy(m + 0x00, o.r, 12); std::memcpy(m + 0x10, o.u, 12);
    std::memcpy(m + 0x20, o.a, 12); std::memcpy(m + 0x30, o.p, 12);
}

float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void Cross(const float* a, const float* b, float* o) {
    o[0] = a[1] * b[2] - a[2] * b[1]; o[1] = a[2] * b[0] - a[0] * b[2]; o[2] = a[0] * b[1] - a[1] * b[0];
}
float AxisLen(const float* v) { return std::sqrt(Dot(v, v)); }
void Norm(float* v) {
    const float l = AxisLen(v);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}

// The angle between two axes is wider than the one of this cosine. Their length is left out: the axes of a car that follows
// a recorded path (missions) are up to 15% short.
bool Turned(const float* a, const float* b, float cosine) { return Dot(a, b) < cosine * std::sqrt(Dot(a, a) * Dot(b, b)); }

bool Teleported(const Pose& a, const Pose& b) {
    const float d[3] = {b.p[0] - a.p[0], b.p[1] - a.p[1], b.p[2] - a.p[2]};
    return Dot(d, d) > TeleportDist * TeleportDist || Turned(a.a, b.a, 0.5f) || Turned(a.u, b.u, 0.5f);
}

bool Same(const Pose& a, const Pose& b) { return std::memcmp(&a, &b, sizeof(Pose)) == 0; }

// Another mod (CheatMenu teleport, trainers...) may move an entity between two ticks. A pose that is not the one we wrote
// (moved > 0.5 m or turned) is taken as the new real state, otherwise the blend put the old place back.
bool MovedByOther(const Pose& expected, const Pose& found) {
    const float d[3] = {found.p[0] - expected.p[0], found.p[1] - expected.p[1], found.p[2] - expected.p[2]};
    return Dot(d, d) > 0.25f || Turned(expected.a, found.a, 0.95f) || Turned(expected.u, found.u, 0.95f);
}

// Entity / camera blend: linear, then re-orthonormalised (right-handed: right x up = at).
bool BlendBone(const Pose& a, const Pose& b, float t, Pose& o);
void Blend(const Pose& a, const Pose& b, float t, Pose& o) {
    // Turning fast (more than 15 degrees in the step: a car rolling over, a thrown object): the straight blend below is
    // late, then early, so the real rotation is used.
    if ((Turned(a.u, b.u, 0.966f) || Turned(a.a, b.a, 0.966f)) && AxisLen(a.r) > 0.5f && AxisLen(b.r) > 0.5f && BlendBone(a, b, t, o)) return;
    for (int i = 0; i < 3; ++i) {
        o.p[i] = a.p[i] + (b.p[i] - a.p[i]) * t;
        o.u[i] = a.u[i] + (b.u[i] - a.u[i]) * t;
        o.a[i] = a.a[i] + (b.a[i] - a.a[i]) * t;
    }
    Norm(o.a); Norm(o.u);
    Cross(o.u, o.a, o.r); Norm(o.r);
    Cross(o.a, o.r, o.u);
}

bool CutsceneRunning() { return *reinterpret_cast<const uint8_t*>(ADDR_CutsceneRunning) != 0; }

// In a cutscene the actors may be moved with the camera: not blended across a cut either.
bool CutInScene() { return g_shotCut && CutsceneRunning(); }

// ---- guarded game access -------------------------------------------------------------------
struct EntPtrs { uint8_t* cmat; void* rwMat; void* frame; };

bool GetEntity(uintptr_t ent, EntPtrs& e) {
    __try {
        e.cmat = *reinterpret_cast<uint8_t**>(ent + OFF_EntMatrix);
        void* rwObj = *reinterpret_cast<void**>(ent + OFF_EntRwObject);
        if (!e.cmat || !rwObj) return false;
        e.frame = *reinterpret_cast<void**>(static_cast<uint8_t*>(rwObj) + 4);   // RwObject::parent
        if (!e.frame) return false;
        // The CMatrix is copied into the frame's own modelling matrix, like CEntity::UpdateRW does.
        e.rwMat = static_cast<uint8_t*>(e.frame) + 0x10;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool PushPose(uintptr_t ent, const Pose& pose) {   // write CMatrix, copy to the RwFrame, mark dirty
    EntPtrs e{};
    if (!GetEntity(ent, e)) return false;
    __try {
        WritePose(e.cmat, pose);
        reinterpret_cast<UpdateRwMatrixFn>(ADDR_UpdateRwMatrix)(e.cmat, e.rwMat);
        reinterpret_cast<FrameUpdateFn>(ADDR_RwFrameUpdateObjects)(e.frame);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void UpdateFrame(void* frame) {
    __try { reinterpret_cast<FrameUpdateFn>(ADDR_RwFrameUpdateObjects)(frame); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool ReadEntityPose(uintptr_t ent, Pose& pose) {   // the CMatrix
    EntPtrs e{};
    if (!GetEntity(ent, e)) return false;
    __try { ReadPose(e.cmat, pose); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool EntityMatrix(uintptr_t ent, Pose& M) {   // the RwFrame's modelling matrix
    EntPtrs e{};
    if (!GetEntity(ent, e)) return false;
    __try { ReadPose(static_cast<const uint8_t*>(e.rwMat), M); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool IsCutsceneObject(uintptr_t ent) {
    __try { return *reinterpret_cast<const uintptr_t*>(ent) == VT_CutsceneObject; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// An object that plays an animation (the basketball, animated props): a clump whose animation data is set up
// (RpAnimBlendClumpIsInitialized). It moves child frames of the clump once per tick.
bool IsAnimatedClump(uintptr_t ent) {
    __try {
        void* clump = *reinterpret_cast<void**>(ent + OFF_EntRwObject);
        if (!clump || *static_cast<const uint8_t*>(clump) != 2) return false;   // RwObject::type, rpCLUMP = 2
        return reinterpret_cast<int(__cdecl*)(void*)>(0x4D6760)(clump) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---- bones (child frames) ------------------------------------------------------------------
// Depth-first walk of the frame tree below `root` (the root itself is handled through the CMatrix).
bool CollectBones(void* root, void** frames, Pose* poses, int& n) {
    n = 0;
    __try {
        void* stack[64]; int sp = 0;
        uint8_t* f = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(root) + OFF_FrameChild);
        while (f && n < MaxBones) {
            frames[n] = f; ReadPose(f + 0x10, poses[n]); ++n;
            uint8_t* c = *reinterpret_cast<uint8_t**>(f + OFF_FrameChild);
            uint8_t* nx = *reinterpret_cast<uint8_t**>(f + OFF_FrameNext);
            if (c) { if (nx && sp < 64) stack[sp++] = nx; f = c; }
            else if (nx) f = nx;
            else if (sp) f = static_cast<uint8_t*>(stack[--sp]);
            else f = nullptr;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { n = 0; return false; }
}

// Rotation as a quaternion (x, y, z, w) from three orthonormal axes (rows r, u, a of an RW matrix).
struct Quat { float x, y, z, w; };
void AxesToQuat(const float* r, const float* u, const float* a, Quat& q) {
    // RW matrices are row vectors (rows r, u, a): standard conversion on the transpose.
    const float m00 = r[0], m01 = u[0], m02 = a[0], m10 = r[1], m11 = u[1], m12 = a[1], m20 = r[2], m21 = u[2], m22 = a[2];
    const float tr = m00 + m11 + m22;
    if (tr > 0.0f) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q = {(m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s, 0.25f * s};
    } else if (m00 > m11 && m00 > m22) {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q = {0.25f * s, (m01 + m10) / s, (m02 + m20) / s, (m21 - m12) / s};
    } else if (m11 > m22) {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q = {(m01 + m10) / s, 0.25f * s, (m12 + m21) / s, (m02 - m20) / s};
    } else {
        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q = {(m02 + m20) / s, (m12 + m21) / s, 0.25f * s, (m10 - m01) / s};
    }
}
void UnitQuat(Quat& q) {
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    q = {q.x / n, q.y / n, q.z / n, q.w / n};
}
void QuatToAxes(const Quat& q, float* r, float* u, float* a) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    r[0] = 1 - 2 * (y * y + z * z); u[0] = 2 * (x * y - z * w);     a[0] = 2 * (x * z + y * w);
    r[1] = 2 * (x * y + z * w);     u[1] = 1 - 2 * (x * x + z * z); a[1] = 2 * (y * z - x * w);
    r[2] = 2 * (x * z - y * w);     u[2] = 2 * (y * z + x * w);     a[2] = 1 - 2 * (x * x + y * y);
}

// Blend of two bone poses: the rotation by quaternion slerp (doors, fast limbs); the rest (position, scale, and the skew the
// game gives the suspension arms of the Bandito and the Hotknife, 0x6ACADE) linearly. Returns false when the rotation
// changed too much in one tick to tell its direction (> ~150 degrees) or can't be blended: the caller keeps the real pose.
bool BlendBone(const Pose& a, const Pose& b, float t, Pose& o) {
    float la[3] = {AxisLen(a.r), AxisLen(a.u), AxisLen(a.a)}, lb[3] = {AxisLen(b.r), AxisLen(b.u), AxisLen(b.a)};
    // a bone shrunk to nothing (a head shot off) has no rotation: it takes its current state, only its place is blended
    for (int i = 0; i < 3; ++i) if (la[i] < 1e-6f || lb[i] < 1e-6f) {
        o = b;
        for (int k = 0; k < 3; ++k) o.p[k] = a.p[k] + (b.p[k] - a.p[k]) * t;
        return true;
    }
    float ar[3], au[3], aa[3], br[3], bu[3], ba[3];
    for (int i = 0; i < 3; ++i) {
        ar[i] = a.r[i] / la[0]; au[i] = a.u[i] / la[1]; aa[i] = a.a[i] / la[2];
        br[i] = b.r[i] / lb[0]; bu[i] = b.u[i] / lb[1]; ba[i] = b.a[i] / lb[2];
    }
    // mirrored (scaled -1) matrices can't be expressed as a rotation: blend only if both have the same handedness
    float c[3]; Cross(ar, au, c); const bool ha = Dot(c, aa) > 0.0f;
    Cross(br, bu, c); const bool hb = Dot(c, ba) > 0.0f;
    if (ha != hb) return false;
    if (!ha) { for (int i = 0; i < 3; ++i) { aa[i] = -aa[i]; ba[i] = -ba[i]; } }
    Quat qa, qb; AxesToQuat(ar, au, aa, qa); AxesToQuat(br, bu, ba, qb);
    UnitQuat(qa); UnitQuat(qb);                                         // a skewed matrix does not give a unit one
    float d = qa.x * qb.x + qa.y * qb.y + qa.z * qb.z + qa.w * qb.w;
    if (d < 0.0f) { qb = {-qb.x, -qb.y, -qb.z, -qb.w}; d = -d; }
    if (!(d >= 0.26f)) return false;                                        // > ~150 degrees per tick
    Quat q;
    if (d > 0.9995f) {
        q = {qa.x + (qb.x - qa.x) * t, qa.y + (qb.y - qa.y) * t, qa.z + (qb.z - qa.z) * t, qa.w + (qb.w - qa.w) * t};
    } else {
        const float th = std::acos(d), s = std::sin(th);
        const float wa = std::sin((1.0f - t) * th) / s, wb = std::sin(t * th) / s;
        q = {qa.x * wa + qb.x * wb, qa.y * wa + qb.y * wb, qa.z * wa + qb.z * wb, qa.w * wa + qb.w * wb};
    }
    UnitQuat(q);
    // Each pose is its shape (its axes measured along those of its rotation) turned by its rotation. The shapes are
    // blended and turned by the blended rotation: exact at both ends whatever the matrix.
    float ra[3][3], rb[3][3], ro[3][3];
    QuatToAxes(qa, ra[0], ra[1], ra[2]); QuatToAxes(qb, rb[0], rb[1], rb[2]); QuatToAxes(q, ro[0], ro[1], ro[2]);
    const float *from[3] = {a.r, a.u, a.a}, *to[3] = {b.r, b.u, b.a};
    float* out[3] = {o.r, o.u, o.a};
    for (int i = 0; i < 3; ++i) {
        float s[3];
        for (int k = 0; k < 3; ++k) { const float s0 = Dot(from[i], ra[k]); s[k] = s0 + (Dot(to[i], rb[k]) - s0) * t; }
        for (int k = 0; k < 3; ++k) out[i][k] = s[0] * ro[0][k] + s[1] * ro[1][k] + s[2] * ro[2][k];
        o.p[i] = a.p[i] + (b.p[i] - a.p[i]) * t;
    }
    return true;
}

bool WriteBone(void* frame, const Pose& p) {
    __try { WritePose(static_cast<uint8_t*>(frame) + 0x10, p); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool ReadFrame(void* frame, Pose& p) {
    __try { ReadPose(static_cast<const uint8_t*>(frame) + 0x10, p); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Tick frames: shift curr to prev and read the new poses. A different frame list (new model, part added or removed)
// starts again without blending.
void SnapBones(BoneSet& b, void* root, bool fresh) {
    void* f2[MaxBones]; Pose p2[MaxBones]; int n2 = 0;
    b.moved = false;
    if (!CollectBones(root, f2, p2, n2)) { b.n = 0; return; }
    const bool same = !fresh && n2 == b.n && std::memcmp(f2, b.f, n2 * sizeof(void*)) == 0;
    if (!same) {
        b.n = n2;
        std::memcpy(b.f, f2, n2 * sizeof(void*));
        for (int i = 0; i < n2; ++i) { b.prev[i] = p2[i]; b.curr[i] = p2[i]; }
        return;
    }
    for (int i = 0; i < n2; ++i) {
        b.prev[i] = b.curr[i];
        b.curr[i] = p2[i];
        if (!Same(b.prev[i], b.curr[i])) b.moved = true;
    }
}

// A car's wheels (nodes 2 to 7 at +0x648: right front, middle, rear, then left) turn by the angles at +0x828 (left front,
// left rear, right front, right rear). From about 95 km/h a wheel turns by more than 150 degrees per tick, too much to be
// told from two poses: the angles give the turn.
void TurnX(Pose& p, float angle) {
    const float s = std::sin(angle), c = std::cos(angle);
    for (int k = 0; k < 3; ++k) {
        const float u = p.u[k], a = p.a[k];
        p.u[k] = u * c + a * s;
        p.a[k] = a * c - u * s;
    }
}
void ReadWheels(BoneSet& b, uintptr_t car, bool follows) {
    static const int angleOf[6] = {2, 3, 3, 0, 1, 1};
    std::memset(b.spin, 0, sizeof b.spin);
    const bool have = b.wheels && follows;
    b.wheels = false;
    __try {
        if (*reinterpret_cast<const int*>(car + 0x590) != 0 || *reinterpret_cast<const int*>(car + 0x594) != 0) return;   // cars only
        const float* angle = reinterpret_cast<const float*>(car + 0x828);
        void* const* nodes = reinterpret_cast<void* const*>(car + 0x648);
        if (have) for (int j = 0; j < 6; ++j) {
            const float turn = (angle[angleOf[j]] - b.wheelAngle[angleOf[j]]) * (j < 3 ? 1.0f : -1.0f);
            if (!nodes[j + 2] || !(std::fabs(turn) > 1e-4f && std::fabs(turn) < 64.0f)) continue;
            for (int k = 0; k < b.n; ++k) {
                if (b.f[k] != nodes[j + 2]) continue;
                Pose still = b.curr[k];
                TurnX(still, -turn);   // must give the last pose back: a wheel made otherwise is left to the usual blend
                const float l = Dot(still.u, still.u);
                if (l > 1e-6f && Dot(still.u, b.prev[k].u) > 0.7f * l && Dot(still.a, b.prev[k].a) > 0.7f * l) { b.spin[k] = turn; b.moved = true; }
                break;
            }
        }
        std::memcpy(b.wheelAngle, angle, sizeof b.wheelAngle);
        b.wheels = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// again: PreRender ran once more since the tick and may have moved a part that did not move during it.
bool ApplyBones(BoneSet& b, float t, bool again) {
    bool changed = false;
    for (int i = 0; i < b.n; ++i) {
        const Pose& p0 = b.prev[i];
        const Pose& p1 = b.curr[i];
        Pose o{};
        if (b.wheels && b.spin[i] != 0.0f) {
            Pose still = p1;
            TurnX(still, -b.spin[i]);
            if (!BlendBone(p0, still, t, o)) o = still;
            TurnX(o, b.spin[i] * t);
        } else if (Same(p0, p1)) {
            Pose now{};
            if (!again || !ReadFrame(b.f[i], now) || Same(now, p1)) continue;
            o = p1;
        } else if (!BlendBone(p0, p1, t, o)) o = p1;                   // keep the real pose
        WriteBone(b.f[i], o);
        changed = true;
    }
    b.applied |= changed;
    return changed;
}

void RestoreBones(BoneSet& b) {
    if (!b.applied) return;
    for (int i = 0; i < b.n; ++i) WriteBone(b.f[i], b.curr[i]);
    b.applied = false;
}

// Tick frames capture the parts after PreRender (which rewrites some of them from the simulated state); every frame shows
// them blended, the tick frame included.
void StepBones(BoneSet& b, void* root, bool tickFrame, bool fresh, float alpha, uintptr_t vehicle = 0) {
    if (tickFrame) {
        void* const first = b.n ? b.f[0] : nullptr;
        b.applied = false;
        SnapBones(b, root, fresh);
        if (vehicle) ReadWheels(b, vehicle, !fresh && b.n && b.f[0] == first);
    }
    if ((b.moved || (vehicle && !tickFrame)) && ApplyBones(b, alpha, vehicle && !tickFrame)) UpdateFrame(root);
}

// ---- entity pools ------------------------------------------------------------------------------
struct PoolView { uint8_t* base; uint8_t* flags; int size; };
bool GetPool(uintptr_t poolAddr, PoolView& v) {
    __try {
        auto* pool = *reinterpret_cast<uint8_t**>(poolAddr);
        if (!pool) return false;
        v.base = *reinterpret_cast<uint8_t**>(pool + OFF_PoolObjects);
        v.flags = *reinterpret_cast<uint8_t**>(pool + OFF_PoolFlags);
        v.size = *reinterpret_cast<int*>(pool + OFF_PoolSize);
        return v.base && v.flags && v.size > 0 && v.size < 1000000;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The steps of an escalator (CEscalator::Update: objects of type 5, CObject +0x13C) move up by one step, then all jump
// back by one, each taking the place of the next: blended, that was a move backwards. The step comes from one tick's
// move behind its new place instead.
constexpr uintptr_t OFF_ObjType = 0x13C;
bool EscalatorWrap(const Slot& s, const Pose& now, Pose& from) {
    __try { if (*reinterpret_cast<const uint8_t*>(s.ent + OFF_ObjType) != 5) return false; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    const float d[3] = {now.p[0] - s.curr.p[0], now.p[1] - s.curr.p[1], now.p[2] - s.curr.p[2]};
    const float m[3] = {s.curr.p[0] - s.prev.p[0], s.curr.p[1] - s.prev.p[1], s.curr.p[2] - s.prev.p[2]};
    const float moved = Dot(m, m);
    if (moved < 1e-6f || Dot(d, d) < 9.0f * moved || Dot(d, m) >= 0.0f) return false;   // not a jump backwards
    from = now;
    for (int k = 0; k < 3; ++k) from.p[k] -= m[k];
    return true;
}

int UsedPlaces(const PoolView& v, int n, int* out) {
    int used = 0;
    __try { for (int i = 0; i < n; ++i) if (!(v.flags[i] & 0x80)) out[used++] = i; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return used;
}
uint8_t PlaceFlag(const PoolView& v, int i) {
    __try { return v.flags[i]; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0x80; }
}
bool FitTable(Table& t, int size);
void ForgetSlot(Table& t, int i);

void SnapshotPool(uintptr_t poolAddr, uintptr_t stride, Table& t) {
    PoolView v{};
    if (!GetPool(poolAddr, v)) { for (int i : t) ForgetSlot(t, i); t.n = 0; return; }
    if (!FitTable(t, v.size)) g_poolOverflow = true;
    const int n = v.size < t.cap ? v.size : t.cap;
    for (int i : t) if (i >= n || (PlaceFlag(v, i) & 0x80)) ForgetSlot(t, i);
    t.n = UsedPlaces(v, n, t.live);
    for (int i : t) {
        Slot& s = t[i];
        const uint8_t flag = PlaceFlag(v, i);
        s.applied = false;
        const uintptr_t ent = reinterpret_cast<uintptr_t>(v.base) + stride * i;
        Pose now{};
        if (!ReadEntityPose(ent, now)) { ForgetSlot(t, i); continue; }
        const bool fresh = !s.valid || s.ent != ent || s.gen != flag || CutInScene();   // new entity: nothing to blend from
        Pose from;
        if (!fresh && poolAddr == ADDR_ObjPool && EscalatorWrap(s, now, from)) s.prev = from;
        else s.prev = fresh ? now : s.curr;
        s.curr = now;
        if (Teleported(s.prev, s.curr)) s.prev = s.curr;      // teleport / camera cut: snap
        s.ent = ent; s.gen = flag; s.valid = true;
        s.shown = s.curr;
    }
}

void ApplyPool(Table& t, float alpha) {
    for (int i : t) {
        Slot& s = t[i];
        if (!s.valid) continue;
        Pose now{};
        if (ReadEntityPose(s.ent, now) && MovedByOther(s.shown, now)) {   // moved by another mod: keep it there
            s.prev = s.curr = s.shown = now;
            s.applied = false;
            continue;
        }
        if (Same(s.prev, s.curr)) continue;
        Pose p{}; Blend(s.prev, s.curr, alpha, p);
        s.applied = PushPose(s.ent, p);
        if (s.applied) ReadEntityPose(s.ent, s.shown);
    }
}

void RestorePool(Table& t) {
    for (int i : t) {
        Slot& s = t[i];
        if (!s.applied) continue;
        s.applied = false;
        Pose now{};
        if (ReadEntityPose(s.ent, now) && MovedByOther(s.shown, now)) { s.prev = s.curr = s.shown = now; continue; }
        PushPose(s.ent, s.curr);
        s.shown = s.curr;
    }
}

// ---- skeletons: RpHAnim hierarchy matrices ---------------------------------------------------
// The bones of skinned models are not RwFrames: their pose is in the hierarchy's pMatrixArray (numNodes x RwMatrix, world
// space), recomputed every time the game updates the hierarchy.
constexpr int MaxHier = 64;
struct HierSet {
    bool valid = false, moved = false, applied = false;
    void* hier = nullptr;
    uint8_t* mats = nullptr;
    int n = 0;
    Pose prev[MaxHier], curr[MaxHier];
};
HierSet* g_pedHier = nullptr;

bool GetHier(uintptr_t ent, void*& hier, uint8_t*& mats, int& n) {
    __try {
        void* clump = *reinterpret_cast<void**>(ent + OFF_EntRwObject);
        // only a clump has a skeleton: on a single atomic the lookup walks random memory
        if (!clump || *static_cast<const uint8_t*>(clump) != 2) return false;   // RwObject::type, rpCLUMP = 2
        hier = reinterpret_cast<void*(__cdecl*)(void*)>(ADDR_GetAnimHierarchyFromSkinClump)(clump);
        if (!hier) return false;
        n = *reinterpret_cast<int*>(static_cast<uint8_t*>(hier) + 4);          // numNodes
        mats = *reinterpret_cast<uint8_t**>(static_cast<uint8_t*>(hier) + 8);   // pMatrixArray
        return n > 0 && n <= MaxHier && mats;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool ReadHier(uint8_t* mats, int n, Pose* out) {
    __try { for (int i = 0; i < n; ++i) ReadPose(mats + 0x40 * i, out[i]); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool WriteHier(uint8_t* mats, int n, const Pose* in) {
    __try { for (int i = 0; i < n; ++i) WritePose(mats + 0x40 * i, in[i]); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The hierarchy matrices are rebuilt by the game from the entity frame, so they are kept relative to it:
// world = local * M.
void AxisToLocal(const Pose& M, const float* w, float* l) {
    const float rr = Dot(M.r, M.r), uu = Dot(M.u, M.u), aa = Dot(M.a, M.a);
    l[0] = Dot(w, M.r) / (rr > 1e-9f ? rr : 1.f); l[1] = Dot(w, M.u) / (uu > 1e-9f ? uu : 1.f); l[2] = Dot(w, M.a) / (aa > 1e-9f ? aa : 1.f);
}
void AxisToWorld(const Pose& M, const float* l, float* w) {
    for (int i = 0; i < 3; ++i) w[i] = l[0] * M.r[i] + l[1] * M.u[i] + l[2] * M.a[i];
}
void PoseToLocal(const Pose& M, const Pose& w, Pose& l) {
    AxisToLocal(M, w.r, l.r); AxisToLocal(M, w.u, l.u); AxisToLocal(M, w.a, l.a);
    const float d[3] = {w.p[0] - M.p[0], w.p[1] - M.p[1], w.p[2] - M.p[2]};
    AxisToLocal(M, d, l.p);
}
void PoseToWorld(const Pose& M, const Pose& l, Pose& w) {
    AxisToWorld(M, l.r, w.r); AxisToWorld(M, l.u, w.u); AxisToWorld(M, l.a, w.a);
    AxisToWorld(M, l.p, w.p);
    for (int i = 0; i < 3; ++i) w.p[i] += M.p[i];
}

// The ped frame as it was right before CRenderer::PreRender, which shifts the frame of some peds (lying / dead ones) a bit
// more on every call. The skeleton is anchored to this pose and the frame is put back.
Pose* g_pedPre = nullptr;
bool* g_pedPreOk = nullptr;
bool PedAnchor(int i, uintptr_t ent, Pose& M) {
    if (g_pedPreOk[i]) { M = g_pedPre[i]; return true; }
    return EntityMatrix(ent, M);
}
void ResetPedFrame(int i) {
    if (!g_pedPreOk[i] || !g_ped[i].valid) return;
    EntPtrs e{};
    if (!GetEntity(g_ped[i].ent, e)) return;
    __try {
        Pose now; ReadPose(static_cast<const uint8_t*>(e.rwMat), now);
        if (Same(now, g_pedPre[i])) return;
        WritePose(static_cast<uint8_t*>(e.rwMat), g_pedPre[i]);
        reinterpret_cast<FrameUpdateFn>(ADDR_RwFrameUpdateObjects)(e.frame);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// The game only poses the skeleton of a ped it is about to draw (0x400 of +0x474, cleared by each tick). Until then the
// matrices are those of another time, or were never written.
bool Posed(uintptr_t ped) {
    __try { return (*reinterpret_cast<const uint32_t*>(ped + 0x474) & 0x400u) != 0; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// One skeleton: captured (relative to its anchor) on tick frames, blended on every frame. pedIdx < 0 = an object
// (cutscene characters are skinned objects, not peds), anchored to its frame.
void HierStep(Slot& s, HierSet& h, int pedIdx, bool tickFrame, float alpha) {
    if (pedIdx >= 0 && (tickFrame || !h.valid) && !Posed(s.ent)) { h.valid = false; h.applied = false; return; }
    auto anchor = [&](Pose& M) { return pedIdx >= 0 ? PedAnchor(pedIdx, s.ent, M) : EntityMatrix(s.ent, M); };
    void* hier = nullptr; uint8_t* mats = nullptr; int n = 0;
    if (!GetHier(s.ent, hier, mats, n)) { h.valid = false; h.applied = false; return; }
    const bool sameSet = h.valid && h.hier == hier && h.mats == mats && h.n == n;
    if (tickFrame || !sameSet) {
        Pose now[MaxHier], M;
        if (!ReadHier(mats, n, now) || !anchor(M)) { h.valid = false; return; }
        for (int k = 0; k < n; ++k) { Pose l; PoseToLocal(M, now[k], l); now[k] = l; }
        h.moved = false;
        for (int k = 0; k < n; ++k) {
            h.prev[k] = sameSet && !(pedIdx < 0 && CutInScene()) ? h.curr[k] : now[k];
            h.curr[k] = now[k];
            if (!Same(h.prev[k], h.curr[k])) h.moved = true;
        }
        h.valid = true; h.hier = hier; h.mats = mats; h.n = n;
    }
    // a still skeleton is left alone on tick frames; on render-only frames PreRender may have moved a ped with its frame
    if (!h.moved && (tickFrame || pedIdx < 0 || !g_pedPreOk[pedIdx])) return;
    Pose out[MaxHier], M;
    if (!anchor(M)) return;
    if (!tickFrame && pedIdx >= 0) ResetPedFrame(pedIdx);
    // one bone that can't be blended would jump alone and stretch the skin: the whole skeleton then shows the real pose
    bool all = true;
    for (int k = 0; k < n && all; ++k) {
        Pose b;
        if (!BlendBone(h.prev[k], h.curr[k], alpha, b)) all = false;
        else PoseToWorld(M, b, out[k]);
    }
    if (!all) for (int k = 0; k < n; ++k) PoseToWorld(M, h.curr[k], out[k]);
    if (WriteHier(mats, n, out)) h.applied = true;
}

void RestoreHier(HierSet& h, const Slot& s) {
    if (!h.applied) return;
    Pose M, out[MaxHier];
    // only into the very same skeleton: it may have been rebuilt or freed since (clothes change, loading a save)
    void* hier = nullptr; uint8_t* mats = nullptr; int n = 0;
    const bool same = s.valid && GetHier(s.ent, hier, mats, n) && hier == h.hier && mats == h.mats && n == h.n;
    if (same && EntityMatrix(s.ent, M)) {
        for (int k = 0; k < h.n; ++k) PoseToWorld(M, h.curr[k], out[k]);
        WriteHier(h.mats, h.n, out);
    }
    h.applied = false;
}

void UpdatePedHierarchies(bool tickFrame, float alpha) {
    if (!g_pedSkeleton) return;
    for (int i : g_ped) {
        Slot& s = g_ped[i];
        HierSet& h = g_pedHier[i];
        if (!s.valid) { h.valid = false; h.applied = false; continue; }
        HierStep(s, h, i, tickFrame, alpha);
    }
}

// ---- cutscenes ---------------------------------------------------------------------------------
// Objects with a skeleton (cutscene characters) and animated ones without (cutscene props, the basketball...): a few of
// them, found again on each tick.
constexpr int MaxCs = 48;
struct CsEntry { bool used; int slot; uintptr_t ent; bool skinned; HierSet h; BoneSet b; };   // all zero at start: kept out of the .asi file
CsEntry g_cs[MaxCs];

void ClearCutscene() {
    for (auto& c : g_cs) { c.used = false; c.h.valid = false; c.h.applied = false; c.b.n = 0; c.b.moved = false; c.b.applied = false; }
}

void FindCutsceneObjects() {
    for (auto& c : g_cs) {   // keep the ones still there
        if (!c.used) continue;
        if (!g_obj[c.slot].valid || g_obj[c.slot].ent != c.ent) { c.used = false; c.h.valid = false; c.b.n = 0; c.b.moved = false; }
    }
    auto taken = [](int i) { for (const auto& c : g_cs) if (c.used && c.slot == i) return true; return false; };
    for (int i : g_obj) {
        if (!g_obj[i].valid || taken(i)) continue;
        void* h = nullptr; uint8_t* m = nullptr; int n = 0;
        const bool skinned = GetHier(g_obj[i].ent, h, m, n);
        if (!skinned && !IsCutsceneObject(g_obj[i].ent) && !IsAnimatedClump(g_obj[i].ent)) continue;
        CsEntry* free = nullptr;
        for (auto& c : g_cs) if (!c.used) { free = &c; break; }
        if (!free) break;
        free->used = true; free->slot = i; free->ent = g_obj[i].ent; free->skinned = skinned;
        free->h.valid = free->h.applied = false;
        free->b.n = 0; free->b.moved = free->b.applied = false;
    }
}

// Props attached to a bone or a frame (CCutsceneObject::PreRender, 0x5B1E00): PreRender copies the bone's matrix
// before the skeletons are blended, so they are put on the blended bone again.
void FixAttachedProps() {
    for (const auto& c : g_cs) {
        if (!c.used) continue;
        __try {
            const uintptr_t to = *reinterpret_cast<uintptr_t*>(c.ent + OFF_CsAttachTo);
            if (!to) continue;
            const uintptr_t holder = *reinterpret_cast<uintptr_t*>(c.ent + OFF_CsAttachObj);
            const uint8_t* m = nullptr;
            if (holder) {
                void* h = nullptr; uint8_t* mats = nullptr; int n = 0;
                if (!GetHier(holder, h, mats, n) || to >= uintptr_t(n)) continue;
                m = mats + 0x40 * to;
            } else {
                m = reinterpret_cast<FrameLtmFn>(ADDR_RwFrameGetLTM)(to);
            }
            if (!m) continue;
            Pose p; ReadPose(m, p);
            PushPose(c.ent, p);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

void UpdateCutscene(bool tickFrame, float alpha) {
    if (!g_csSkeleton) { ClearCutscene(); return; }
    if (tickFrame) FindCutsceneObjects();
    for (auto& c : g_cs) {
        if (!c.used) continue;
        if (c.skinned) { HierStep(g_obj[c.slot], c.h, -1, tickFrame, alpha); continue; }
        EntPtrs e{};
        if (GetEntity(c.ent, e)) StepBones(c.b, e.frame, tickFrame, c.b.n == 0 || CutInScene(), alpha);
    }
    FixAttachedProps();
}

void RestoreCutscene() {
    for (auto& c : g_cs) {
        if (!c.used) continue;
        RestoreHier(c.h, g_obj[c.slot]);
        RestoreBones(c.b);
    }
}

// ---- vehicle parts ---------------------------------------------------------------------------
// Wheels, doors, forks... are child frames that PreRender rewrites on every frame from the last simulated state: handled
// after it, like the skeletons.
uintptr_t* g_vehPartsEnt = nullptr;
void UpdateVehicleParts(bool tickFrame, float alpha) {
    for (int i : g_veh) {
        Slot& s = g_veh[i];
        BoneSet& b = g_vehBones[i];
        if (!g_vehParts || !s.valid) { b.n = 0; b.moved = false; g_vehPartsEnt[i] = 0; continue; }
        EntPtrs e{};
        if (!GetEntity(s.ent, e)) { b.n = 0; b.moved = false; continue; }
        const bool fresh = g_vehPartsEnt[i] != s.ent;
        if (fresh && !tickFrame) continue;   // a new vehicle starts at its first tick
        StepBones(b, e.frame, tickFrame, fresh, alpha, s.ent);
        g_vehPartsEnt[i] = s.ent;
    }
}

// ---- camera: the RwFrame of Scene.m_pRwCamera (modelling at +0x10, ltm at +0x50) ----------------
uint8_t* CameraFrame() {
    __try {
        auto* cam = *reinterpret_cast<uint8_t**>(ADDR_SceneCam);
        if (!cam) return nullptr;
        return *reinterpret_cast<uint8_t**>(cam + 4);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
// A cut to another shot can be only a few metres, or on the spot: a sudden step, or a turn of more than 30 degrees.
void FindShotCut() {
    static Pose last{};
    static float lastStep = 0.0f;
    static bool have = false;
    Pose now{};
    g_shotCut = false;
    uint8_t* f = CameraFrame();
    if (!f || !ReadFrame(f, now)) { have = false; return; }
    if (have) {
        const float d[3] = {now.p[0] - last.p[0], now.p[1] - last.p[1], now.p[2] - last.p[2]};
        const float step = AxisLen(d), l = AxisLen(now.a) * AxisLen(last.a), least = CutsceneRunning() ? 1.0f : 2.0f;
        g_shotCut = (step > least && step > 4.0f * lastStep + 0.25f) || (l > 1e-6f && Dot(now.a, last.a) < 0.87f * l);
        lastStep = step;
    }
    last = now;
    have = true;
}

// ---- physics guard around CRenderer::PreRender on render-only frames ----------------------------
// PreRender changes vehicle and ped members (suspension, wheel state...) on every call: called several times per tick, it
// changed the physics. The raw objects are saved before and their plain data put back at the end of the frame.
// Pointers (lists, sub-objects created or freed in the meantime) are left alone: putting those back crashes the game.
bool LooksLikePointer(uint32_t v) { return v >= 0x10000u && v < 0x3A000000u; }

// Above 0x3A000000 (reached with DXVK, limit adjusters, big mod packs...) the bits of a pointer are also those of an
// ordinary float. So the fields are learned per class (vtable): a value that could be an address is left alone until its
// field has held something no address can be.
constexpr int MaxFields = STRIDE_Veh / 4, MaxClasses = 24;
constexpr size_t FIELD_Shadow = 0x134 / 4;   // CPhysical::m_pShadowData: given and handed back while the frame is drawn
// The other way round, a very small number (a speed, a lean) has the bits of a low address. A field seen several times with
// the bits of an ordinary number that no address can have (not a multiple of 4, between 0.0001 and 8 million) holds
// numbers: always put back.
constexpr uint8_t NumberLooks = 8;
bool NumberShaped(uint32_t v) { const uint32_t m = v & 0x7FFFFFFFu; return (v & 3u) != 0 && m >= 0x38D1B717u && m < 0x4B000000u; }
struct FieldTypes { uintptr_t vt; bool data[MaxFields]; uint8_t numLooks[MaxFields]; };
FieldTypes g_fieldTypes[MaxClasses];   // all zero at start
FieldTypes* TypesFor(uintptr_t vt, bool add) {
    if (!vt) return nullptr;
    for (auto& t : g_fieldTypes) {
        if (t.vt == vt) return &t;
        if (!t.vt) { if (!add) return nullptr; t.vt = vt; return &t; }
    }
    return nullptr;
}
// Up to 4 GB (exe with the large address flag); round numbers such as 1.0f end with 16 zero bits.
bool AddressShaped(uint32_t v) { return v >= 0x10000u && (v & 3u) == 0 && (v & 0xFFFFu) != 0; }
void LearnFields(const uint8_t* saved, size_t size) {
    const auto* s = reinterpret_cast<const uint32_t*>(saved);
    FieldTypes* t = TypesFor(s[0], true);
    if (!t) return;
    for (size_t i = 1; i < size / 4 && i < size_t(MaxFields); ++i) {
        const uint32_t v = s[i];
        if (t->numLooks[i] < NumberLooks && NumberShaped(v)) ++t->numLooks[i];
        if (v && !AddressShaped(v)) t->data[i] = true;
    }
}
void RestoreScalars(void* dst, const uint8_t* saved, size_t size) {
    auto* d = static_cast<uint32_t*>(dst);
    const auto* s = reinterpret_cast<const uint32_t*>(saved);
    const FieldTypes* t = TypesFor(s[0], false);
    for (size_t i = 0; i < size / 4; ++i) {
        const uint32_t now = d[i], old = s[i];
        if (now == old || i == FIELD_Shadow) continue;
        if (t && i < size_t(MaxFields) && t->numLooks[i] >= NumberLooks) { d[i] = old; continue; }   // a field of numbers
        if (LooksLikePointer(now) || LooksLikePointer(old)) continue;
        if ((!t || i >= size_t(MaxFields) || !t->data[i]) && (AddressShaped(now) || AddressShaped(old))) continue;
        d[i] = old;
    }
}

uint8_t (*g_vehSave)[STRIDE_Veh] = nullptr;
bool* g_vehSaved = nullptr;
uint8_t (*g_pedSave)[STRIDE_Ped] = nullptr;
bool* g_pedSaved = nullptr;
// The entity's CMatrix is a separate object: PreRender can move it too (lying peds).
uint8_t (*g_pedMat)[0x40] = nullptr, (*g_vehMat)[0x40] = nullptr;
uint8_t** g_pedMatPtr = nullptr;
uint8_t** g_vehMatPtr = nullptr;
void SaveMat(uintptr_t ent, uint8_t* dst, uint8_t*& ptr) {
    ptr = nullptr;
    __try {
        uint8_t* m = *reinterpret_cast<uint8_t**>(ent + OFF_EntMatrix);
        if (m) { std::memcpy(dst, m, 0x40); ptr = m; }
    } __except (EXCEPTION_EXECUTE_HANDLER) { ptr = nullptr; }
}
bool MatMovedByOther(uintptr_t ent, const uint8_t* saved, uint8_t* ptr) {
    if (!ptr) return false;
    __try {
        uint8_t* m = *reinterpret_cast<uint8_t**>(ent + OFF_EntMatrix);
        if (m != ptr) return false;
        Pose a{}, b{}; ReadPose(saved, a); ReadPose(m, b);
        const float d[3] = {b.p[0] - a.p[0], b.p[1] - a.p[1], b.p[2] - a.p[2]};
        return Dot(d, d) > 1.0f;   // PreRender itself only nudges things (lying peds): this is a teleport
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void RestoreMat(uintptr_t ent, const uint8_t* src, uint8_t* ptr) {
    if (!ptr) return;
    __try {
        uint8_t* m = *reinterpret_cast<uint8_t**>(ent + OFF_EntMatrix);
        if (m == ptr) std::memcpy(m, src, 0x40);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
template <size_t Size>
void SaveAll(Table& slots, uint8_t (*save)[Size], bool* saved, uint8_t (*mat)[0x40], uint8_t** matPtr) {
    static unsigned calls = 0;
    const bool learn = (++calls % 6) == 0;   // about once per tick is enough
    for (int i : slots) {
        saved[i] = false;
        if (!slots[i].valid) continue;
        SaveMat(slots[i].ent, mat[i], matPtr[i]);
        __try { std::memcpy(save[i], reinterpret_cast<void*>(slots[i].ent), Size); saved[i] = true; }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (saved[i] && learn) LearnFields(save[i], Size);
    }
}
template <size_t Size>
void RestoreAll(Table& slots, uint8_t (*save)[Size], bool* saved, uint8_t (*mat)[0x40], uint8_t** matPtr) {
    for (int i : slots) {
        if (!saved[i]) continue;
        if (MatMovedByOther(slots[i].ent, mat[i], matPtr[i])) { saved[i] = false; continue; }   // keep what the other mod did
        RestoreMat(slots[i].ent, mat[i], matPtr[i]);
        __try { RestoreScalars(reinterpret_cast<void*>(slots[i].ent), save[i], Size); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        saved[i] = false;
    }
}

// ---- size of the tables ------------------------------------------------------------------------
// The place is free (or its entity cannot be read): nothing of the last one may reach the next.
void ForgetSlot(Table& t, int i) {
    t[i].valid = t[i].applied = false;
    if (&t == &g_ped) { g_pedHier[i].valid = g_pedHier[i].applied = false; g_pedSaved[i] = false; g_pedPreOk[i] = false; }
    else if (&t == &g_veh) { BoneSet& b = g_vehBones[i]; b.n = 0; b.moved = b.applied = false; g_vehSaved[i] = false; g_vehPartsEnt[i] = 0; }
}
// Hands out the arrays of a table one after the other. Run twice: without a block to count the bytes, then on the block.
struct Block {
    uint8_t* at; size_t used; int n;
    template <class T> void Take(T*& p) { if (at) p = reinterpret_cast<T*>(at + used); used += (sizeof(T) * size_t(n) + 63) & ~size_t(63); }
};
void LayOut(Table& t, Block& b) {
    b.Take(t.slots); b.Take(t.live);
    if (&t == &g_ped) {
        b.Take(g_pedHier); b.Take(g_pedPre); b.Take(g_pedPreOk); b.Take(g_pedSaved); b.Take(g_pedSave); b.Take(g_pedMat); b.Take(g_pedMatPtr);
    } else if (&t == &g_veh) {
        b.Take(g_vehBones); b.Take(g_vehPartsEnt); b.Take(g_vehSaved); b.Take(g_vehSave); b.Take(g_vehMat); b.Take(g_vehMatPtr);
    }
}
// One zeroed block per table, only made again when the game's pool is larger: what it held is then forgotten.
bool FitTable(Table& t, int size) {
    const int least = &t == &g_ped ? MinPed : &t == &g_veh ? MinVeh : MinObj;
    if (size <= t.cap) return true;
    if (size < least) size = least;
    Block b{nullptr, 0, size};
    LayOut(t, b);
    b.at = static_cast<uint8_t*>(VirtualAlloc(nullptr, b.used, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!b.at) {
        if (!t.cap && size > least) FitTable(t, least);   // better a part of the entities than none
        return false;
    }
    if (&t == &g_obj) ClearCutscene();   // its entries point into the old table
    void* const old = t.slots;
    b.used = 0;
    LayOut(t, b);
    t.cap = size; t.n = 0;
    if (old) VirtualFree(old, 0, MEM_RELEASE);
    return true;
}

}  // namespace

Timing g_timing{};
double NowUs() {
    static LARGE_INTEGER fq;
    if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    return double(q.QuadPart) * 1e6 / double(fq.QuadPart);
}

bool PoolOverflow() { return g_poolOverflow; }
bool LargerPools(int& peds, int& vehicles, int& objects) {
    peds = g_ped.cap; vehicles = g_veh.cap; objects = g_obj.cap;
    return peds > MinPed || vehicles > MinVeh || objects > MinObj;
}
void ForgetCamera() { g_cam.valid = g_cam.applied = false; }

// The camera run on every frame turns the player to where it aims, far from the heading of the simulation when he runs one
// way and aims another: that pose is noted as the one shown, or MovedByOther would take it for another mod's.
void NoteShownByCamera(uintptr_t ent) {
    for (int i : g_ped) {
        Slot& s = g_ped[i];
        if (!s.valid || s.ent != ent) continue;
        Pose now{};
        if (ReadEntityPose(s.ent, now)) s.shown = now;
        return;
    }
}

bool RealVehicleMatrix(uintptr_t veh, uint8_t* cmat) {
    for (int i : g_veh) {
        const Slot& s = g_veh[i];
        if (!s.valid || s.ent != veh) continue;
        if (!s.applied) return false;
        WritePose(cmat, s.curr);
        return true;
    }
    return false;
}

bool RealPosition(uintptr_t ped, float* pos) {
    for (int i : g_ped) {
        const Slot& s = g_ped[i];
        if (!s.valid || s.ent != ped) continue;
        std::memcpy(pos, s.curr.p, 12);
        return true;
    }
    return false;
}

// The aiming camera poses the player's skeleton again and, with a locked target, points at a bone of that ped (player
// +0x71C). On the frame of a tick the game has just posed them one tick ahead: the view shook. The skeletons shown on the
// last frame before the tick are kept, and the camera of the tick frame reads those.
struct ShownSkel {
    uint8_t kept[MaxHier * 0x40];
    void* hier; uint8_t* mats; int n;
    uintptr_t ped; uint32_t flags; bool in;
};
ShownSkel g_shownSkel[2];   // the player, the ped he is locked on
uintptr_t ShownPed(int i) {
    const uintptr_t player = *reinterpret_cast<const uintptr_t*>(0xB7CD98);   // CWorld::Players[0].m_pPed
    if (!player || i == 0) return player;
    const uintptr_t target = *reinterpret_cast<const uintptr_t*>(player + 0x71C);
    return target && (*reinterpret_cast<const uint8_t*>(target + 0x36) & 7) == 3 ? target : 0;   // peds only
}
void KeepShownSkeletons() {
    for (int i = 0; i < 2; ++i) {
        ShownSkel& s = g_shownSkel[i];
        s.hier = nullptr; s.in = false;
        __try {
            const uintptr_t ped = ShownPed(i);
            void* h = nullptr; uint8_t* m = nullptr; int n = 0;
            if (!ped || !GetHier(ped, h, m, n)) continue;
            std::memcpy(s.kept, m, n * 0x40);
            s.hier = h; s.mats = m; s.n = n;
        } __except (EXCEPTION_EXECUTE_HANDLER) { s.hier = nullptr; }
    }
}
bool SwapSkeleton(ShownSkel& s, uintptr_t ped) {
    __try {
        void* h = nullptr; uint8_t* m = nullptr; int n = 0;
        if (!ped || !GetHier(ped, h, m, n) || h != s.hier || m != s.mats || n != s.n) { s.hier = nullptr; return false; }
        // CPed::GetBonePosition poses the skeleton again when the ped's "posed this frame" flag (0x400 of +0x474) is
        // clear, as it is right after a tick: the flag is raised while the kept skeleton is in, and put back with it.
        uint32_t& flags = *reinterpret_cast<uint32_t*>(ped + 0x474);
        if (!s.in) { s.flags = flags; flags |= 0x400u; }
        else flags = s.flags;
        s.in = !s.in; s.ped = ped;
        uint8_t tmp[0x40];
        for (int i = 0; i < n; ++i) {
            std::memcpy(tmp, m + i * 0x40, 0x40);
            std::memcpy(m + i * 0x40, s.kept + i * 0x40, 0x40);
            std::memcpy(s.kept + i * 0x40, tmp, 0x40);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { s.hier = nullptr; return false; }
}
void ShowKeptSkeletons(bool on) {
    for (int i = 0; i < 2; ++i) {
        ShownSkel& s = g_shownSkel[i];
        if (on ? s.hier && !s.in : s.hier && s.in) SwapSkeleton(s, on ? ShownPed(i) : s.ped);   // out: the one put in
    }
}
void SetVehicleParts(bool on) { g_vehParts = on; }
bool VehicleParts() { return g_vehParts; }
void SetPedSkeleton(bool on) { g_pedSkeleton = on; }
bool PedSkeleton() { return g_pedSkeleton; }
void SetCutsceneSkeleton(bool on) { g_csSkeleton = on; }
bool CutsceneSkeleton() { return g_csSkeleton; }

// The game can delete entities outside the tick (new game, save loaded). A slot whose entity is gone is forgotten before
// anything is written back: its matrix, skeleton and part frames are freed memory.
void DropDeadPool(uintptr_t poolAddr, uintptr_t stride, Table& t, HierSet* hier, BoneSet* bones) {
    PoolView v{};
    const bool ok = GetPool(poolAddr, v);
    for (int i : t) {
        Slot& s = t[i];
        if (!s.valid) continue;
        bool alive = false;
        if (ok && i < v.size) {
            __try { alive = v.flags[i] == s.gen && s.ent == reinterpret_cast<uintptr_t>(v.base) + stride * i; }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (alive) continue;
        s.valid = false; s.applied = false;
        if (hier) { hier[i].applied = false; hier[i].valid = false; }
        if (bones) { bones[i].applied = false; bones[i].moved = false; bones[i].n = 0; }
    }
}
void DropDead() {
    DropDeadPool(ADDR_PedPool, STRIDE_Ped, g_ped, g_pedHier, nullptr);
    DropDeadPool(ADDR_VehPool, STRIDE_Veh, g_veh, nullptr, g_vehBones);
    DropDeadPool(ADDR_ObjPool, STRIDE_Obj, g_obj, nullptr, nullptr);
    for (auto& c : g_cs) {
        if (c.used && !g_obj[c.slot].valid) { c.used = false; c.h.applied = false; c.b.applied = false; }
    }
}

bool CameraCut() { return g_shotCut; }

// ---- boats -------------------------------------------------------------------------------------
// CBoat::PreRender moves the boat's frame to its propeller to place the spray, and leaves it there without telling
// RenderWare. Blending the parts updates the frame: the whole boat was drawn metres away.
constexpr uintptr_t VT_Boat = 0x8721A0;
void PutBoatsBack() {
    PoolView v{};
    if (!GetPool(ADDR_VehPool, v)) return;
    for (int i = 0; i < v.size; ++i) {
        if (PlaceFlag(v, i) & 0x80) continue;
        const uintptr_t ent = reinterpret_cast<uintptr_t>(v.base + size_t(STRIDE_Veh) * i);
        __try { if (*reinterpret_cast<const uintptr_t*>(ent) != VT_Boat) continue; } __except (EXCEPTION_EXECUTE_HANDLER) { continue; }
        EntPtrs e{};
        if (!GetEntity(ent, e)) continue;
        __try { std::memcpy(static_cast<uint8_t*>(e.rwMat) + 0x30, e.cmat + 0x30, 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

void OnTick() {
    g_camNeedCapture = true;
    FindShotCut();
    SnapshotPool(ADDR_PedPool, STRIDE_Ped, g_ped);
    SnapshotPool(ADDR_VehPool, STRIDE_Veh, g_veh);   // parts: see UpdateVehicleParts
    SnapshotPool(ADDR_ObjPool, STRIDE_Obj, g_obj);
}

void ApplyEntities(float alpha) {
    DropDead();
    ApplyPool(g_ped, alpha);
    ApplyPool(g_veh, alpha);
    ApplyPool(g_obj, alpha);
}

void ApplyHierarchies(bool tickFrame, float alpha) {
    DropDead();
    UpdateVehicleParts(tickFrame, alpha);
    UpdatePedHierarchies(tickFrame, alpha);
    UpdateCutscene(tickFrame, alpha);
    for (int i : g_ped) g_pedPreOk[i] = false;
}

// The ped frames right before PreRender (see g_pedPre). On render-only frames a frame that a previous PreRender moved is
// put back first, so it does not drift further.
void CapturePedFrames(bool tickFrame) {
    DropDead();
    for (int i : g_ped) {
        g_pedPreOk[i] = g_ped[i].valid && ReadEntityPose(g_ped[i].ent, g_pedPre[i]);
        if (!g_pedPreOk[i] || tickFrame) continue;
        Pose f{};
        if (EntityMatrix(g_ped[i].ent, f) && !Same(f, g_pedPre[i])) PushPose(g_ped[i].ent, g_pedPre[i]);
    }
}

void ApplyCamera(bool tickFrame, float alpha) {
    uint8_t* f = CameraFrame();
    if (!f) return;
    __try {
        if ((tickFrame && g_camNeedCapture) || !g_cam.valid) {
            g_camNeedCapture = false;
            Pose now{}; ReadPose(f + 0x10, now);   // modelling matrix: what the game writes
            if (!g_cam.valid) g_cam.prev = g_cam.curr = now;
            else {
                g_cam.prev = g_cam.curr; g_cam.curr = now;
                if (Teleported(g_cam.prev, g_cam.curr) || g_shotCut) g_cam.prev = g_cam.curr;
            }
            g_cam.valid = true;
        }
        if (Same(g_cam.prev, g_cam.curr)) { g_cam.applied = false; return; }   // unchanged: nothing to blend
        Pose p{}; Blend(g_cam.prev, g_cam.curr, alpha, p);
        WritePose(f + 0x10, p);   // modelling
        WritePose(f + 0x50, p);   // ltm (root frame: identical)
        g_cam.applied = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { g_cam.applied = false; }
}

void SavePeds() { SaveAll<STRIDE_Ped>(g_ped, g_pedSave, g_pedSaved, g_pedMat, g_pedMatPtr); }
void RestorePeds() { RestoreAll<STRIDE_Ped>(g_ped, g_pedSave, g_pedSaved, g_pedMat, g_pedMatPtr); }
void SaveVehicles() { SaveAll<STRIDE_Veh>(g_veh, g_vehSave, g_vehSaved, g_vehMat, g_vehMatPtr); }
void RestoreVehicles() { RestoreAll<STRIDE_Veh>(g_veh, g_vehSave, g_vehSaved, g_vehMat, g_vehMatPtr); }

// Loading a save (or a new game) from the menu frees and rebuilds every entity, and the pools come back with the same slot
// markers. Nothing is simulated nor blended while the menu is open: all blend state is forgotten.
void Reset() {
    Table* const all[3] = {&g_ped, &g_veh, &g_obj};
    for (Table* t : all) { for (int i : *t) ForgetSlot(*t, i); t->n = 0; }
    ClearCutscene();
    g_cam.valid = g_cam.applied = false;
}

void Restore() {
    DropDead();
    RestorePool(g_ped);
    for (int i : g_ped) RestoreHier(g_pedHier[i], g_ped[i]);
    for (int i : g_veh) RestoreBones(g_vehBones[i]);
    RestorePool(g_veh);
    RestoreCutscene();
    RestorePool(g_obj);
    if (g_cam.applied) {
        uint8_t* f = CameraFrame();
        if (f) { __try { WritePose(f + 0x10, g_cam.curr); WritePose(f + 0x50, g_cam.curr); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
        g_cam.applied = false;
    }
}

}  // namespace Interp

