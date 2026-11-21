// ConvictionSonar - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, 32-bit).
//   [Highlight]   stop sonar goggles from highlighting enemies (through-wall silhouettes and glow).
//   [NightVision] while sonar is on, raise exposure, tint the image green and (optionally) drop
//                 the colour, faded in and out with the goggles.
//
// Builds: retail 1.04 and Ubisoft Connect 2015. LeadD3DRender RVAs are the same in both renderer
// builds (0x4C097A39, 0x55DB6413); exe addresses below are retail, the Ubisoft ones are in the code.
//
// How the game draws sonar (LeadD3DRender.dll timestamp 0x4C097A39, addresses are RVAs):
//   Sonar state: byte [[view]+0x6198]+0x1B4 (read by +0x2C382 and copied to view+0x642C, which
//   another mod may force to 0; this mod reads the source byte, so that makes no difference).
//   Sonar overlay pass +0x2E3E7 draws its object lists through thiscall +0x2DF62
//   (list, name, a, b; ret 0x10):
//     +0x2E637 "DrawSonarVisible"     characters seen by sonar (through walls)
//     +0x2E752 "DrawGlowingNpc"       enemy glow
//     +0x2E788 "DrawGlowingCiv"       civilian glow
//     +0x2E7BE "DrawGlowingObj"       object glow
//     +0x2E90E "DrawAlwaysGlowingObj" always-glowing objects
//   Each call is redirected to a stub that skips the list when it is configured as hidden.
//   Post composite (function around +0x25400, pass object in esi, PostOptions* at pass+0xB8).
//   Its pixel shader ends with
//     if (bPost) { x += noise * c22.z; x = lerp(lum(x), x, c8.x) * c8.y + c8.z; x *= c9; }
//     out = pow(saturate(x * c25 + c26), c27)
//   so the levels (c25 scale, c26 bias, c27 gamma) always apply, while c8 / c22 / c9 only apply
//   when the level's post filters are on.
//     c8  (cMiscTerms)    = (Saturation+1, Contrast+1, 0.5-0.5*(Contrast+1), ...)  +0x25478
//     c25 / c26 / c27     = levels scale / bias / gamma                            +0x255BB/CE/E1
//     c22 (cNoiseTerms)   = (tiling x, tiling y, noise intensity, 0)              +0x25728
//   These "call dword ptr [ecx+1B4h]" are redirected to one naked stub that passes esi to a
//   wrapper; it changes the float4 while sonar is on and forwards to SetPixelShaderConstantF.
//   Bloom pass +0x274AF uploads c11 cBloomWeights (small, medium, large). Hooked through
//   scc::ChainCall6 (other hooks on the call stay chained); scales the weights while sonar is on.
//   [Sonar] HideSonarMaterial: skips the overlay pass's "DrawVisibleTransparent" call (+0x2E545 ->
//   +0x2DE4B, thiscall(list, 1, name), ret 0xC). That list redraws transparent surfaces (water,
//   glass) with the sonar view material, a flat distance-shaded sheet carrying the wave ring, on
//   top of the normal render.
//   [Sonar] SkipDecals: with HideSonarMaterial off, the same stub drops decal-only nodes from that list.
//
// The pulse (Conviction_game.exe, base 0x400000):
//   AGI_SonarGoggles (script GI_SonarGoggles, vtable 0xFC863C) Tick slot +0xA4 = 0x545F73 calls the
//   sonar FX function 0x545B40 (thiscall(float dt), ret 4) every tick while the goggles are on;
//   activation 0x545DD9 calls it once more with the timer at 0. When the previous wave is over and
//   m_fSonarFXTimer (+0x80C, reset to m_fSonarFXInterval +0x810, default 1 s) runs out, it starts a
//   new wave at the pawn (0x8490F1, drives the renderer wave ring) and plays m_sSonarWaveSound
//   (+0x820, Play_sfx_sonic_goggles_scans). While the wave grows it plays m_arSonarHitsSounds and
//   sonar-marks pawns inside the ring. [Sonar] DisablePulse redirects both calls (0x546021,
//   0x545E4D) to a stub that skips the function. The marks are game state that both co-op PCs
//   simulate (lockstep), and this mod is per-PC, so the stub never skips it in a networked session
//   ([0x142DFC4] != 0): DisablePulse only acts in single player.
//
// [Sonar] EnhancedVision.
//   Four single-caller calls in LeadD3DRender become stubs that read the setting live:
//     +0x2781A -> +0x2581C  movement distortion; skipped
//     +0x2CB8  -> +0x2C382  sonar byte read for "mov [esi+642Ch],al"; 0 returned instead
//     +0x3643  -> +0x2E3E7  sonar overlay pass; run only while the view's sonar byte (+0x2C382) is set
//     +0x2E4E1 -> +0x2DD62  "DrawVisibleOpaque" list (the opaque twin of DrawVisibleTransparent); skipped
//
// [Highlight] HideLastKnownPosition: entry hook on exe 0x57102A, thiscall(pawn, int
//   visible), ret 4, which shows / hides the LKP ghost (pawn+0xA8C bit 0x40) and sends LKP_VISIBLE /
//   LKP_HIDDEN to the controller at pawn+0xA24. On: always called with visible = 0. Those events
//   may reach game script, so the key is solo: the hook passes the call through while networked.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <share.h>
#define SCC_LOG_LOCK  // Log() serialises on g_logLock
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::g_ini;
using scc::OpenLog;
using scc::Log;
using scc::ReadFloat;
using scc::IniTime;
using scc::PatchLock;
using scc::WaitModuleReady;
using scc::WriteCodeAtomic;

namespace {

char g_dir[MAX_PATH];

bool ReadBool(const char* sec, const char* key, bool def) {
    return GetPrivateProfileIntA(sec, key, def ? 1 : 0, g_ini) != 0;
}

float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---------------------------------------------------------------------------------------------
// Settings (read by the render thread; plain values, a torn read between two of them is harmless)
// ---------------------------------------------------------------------------------------------
enum List { kSonarVisible, kGlowNpc, kGlowCiv, kGlowObj, kGlowAlways, kListCount };

struct Settings {
    bool hide[kListCount] = {};
    bool nv = false;
    float exposure = 1.0f;
    float color[3] = {1.0f, 1.0f, 1.0f};
    float gamma = 1.0f;
    float lift = 0.0f;
    float noise = 1.0f;
    float saturation = 1.0f;
    float contrast = 1.0f;
    float bloom = 1.0f;
    float bloomW[3] = {1.0f, 1.0f, 1.0f};  // small / medium / large
    float fade = 0.0f;  // seconds
    bool hideSonarMaterial = false;
    bool skipDecals = false;
    bool disablePulse = false;
    bool enhanced = false;
    bool hideLkp = false;
};
volatile Settings g_s;
FILETIME g_iniTime{};

void LoadSettings(bool log) {
    Settings s;
    if (ReadBool("Highlight", "DisableEnemyHighlight", true)) {
        s.hide[kSonarVisible] = ReadBool("Highlight", "HideSilhouettes", true);
        s.hide[kGlowNpc] = ReadBool("Highlight", "HideEnemyGlow", true);
        s.hide[kGlowCiv] = ReadBool("Highlight", "HideCivilianGlow", false);
        s.hide[kGlowObj] = ReadBool("Highlight", "HideObjectGlow", true);
        s.hide[kGlowAlways] = ReadBool("Highlight", "HideAlwaysGlowingObjects", true);
    }
    s.hideSonarMaterial = ReadBool("Sonar", "HideSonarMaterial", true);
    s.skipDecals = ReadBool("Sonar", "SkipDecals", true);
    s.disablePulse = ReadBool("Sonar", "DisablePulse", true);
    s.enhanced = ReadBool("Sonar", "EnhancedVision", false);
    s.hideLkp = ReadBool("Highlight", "HideLastKnownPosition", false);  // not under DisableEnemyHighlight
    s.nv = ReadBool("NightVision", "Enable", true);
    s.exposure = Clamp(ReadFloat("NightVision", "Exposure", 7.5f), 0.0f, 100.0f);
    s.color[0] = Clamp(ReadFloat("NightVision", "Red", 0.35f), 0.0f, 10.0f);
    s.color[1] = Clamp(ReadFloat("NightVision", "Green", 1.0f), 0.0f, 10.0f);
    s.color[2] = Clamp(ReadFloat("NightVision", "Blue", 0.35f), 0.0f, 10.0f);
    s.gamma = Clamp(ReadFloat("NightVision", "Gamma", 0.7f), 0.05f, 10.0f);
    s.lift = Clamp(ReadFloat("NightVision", "Lift", 0.0f), 0.0f, 1.0f);
    s.noise = Clamp(ReadFloat("NightVision", "Noise", 0.2f), 0.0f, 10.0f);
    s.saturation = Clamp(ReadFloat("NightVision", "Saturation", 0.0f), 0.0f, 10.0f);
    s.contrast = Clamp(ReadFloat("NightVision", "Contrast", 1.0f), 0.0f, 10.0f);
    s.bloom = Clamp(ReadFloat("NightVision", "BloomIntensity", 1.5f), 0.0f, 20.0f);
    s.bloomW[0] = Clamp(ReadFloat("NightVision", "BloomSmall", 1.0f), 0.0f, 20.0f);
    s.bloomW[1] = Clamp(ReadFloat("NightVision", "BloomMedium", 0.5f), 0.0f, 20.0f);
    s.bloomW[2] = Clamp(ReadFloat("NightVision", "BloomLarge", 0.25f), 0.0f, 20.0f);
    s.fade = Clamp(ReadFloat("NightVision", "FadeTime", 0.25f), 0.0f, 10.0f);

    for (int i = 0; i < kListCount; ++i) g_s.hide[i] = s.hide[i];
    g_s.exposure = s.exposure;
    for (int i = 0; i < 3; ++i) g_s.color[i] = s.color[i];
    g_s.gamma = s.gamma;
    g_s.lift = s.lift;
    g_s.noise = s.noise;
    g_s.saturation = s.saturation;
    g_s.contrast = s.contrast;
    g_s.bloom = s.bloom;
    for (int i = 0; i < 3; ++i) g_s.bloomW[i] = s.bloomW[i];
    g_s.fade = s.fade;
    g_s.hideSonarMaterial = s.hideSonarMaterial;
    g_s.skipDecals = s.skipDecals;
    g_s.disablePulse = s.disablePulse;
    g_s.enhanced = s.enhanced;
    g_s.hideLkp = s.hideLkp;
    g_s.nv = s.nv;
    if (!log) return;
    Log("Settings: Sonar HideSonarMaterial=%d SkipDecals=%d DisablePulse=%d EnhancedVision=%d HideLastKnownPosition=%d",
        s.hideSonarMaterial, s.skipDecals, s.disablePulse, s.enhanced, s.hideLkp);
    Log("Settings: Highlight hide SonarVisible=%d EnemyGlow=%d CivGlow=%d ObjGlow=%d AlwaysGlow=%d",
        s.hide[0], s.hide[1], s.hide[2], s.hide[3], s.hide[4]);
    Log("Settings: NightVision Enable=%d Exposure=%.3f Color=(%.3f, %.3f, %.3f) Gamma=%.3f Lift=%.3f "
        "Noise=%.3f Saturation=%.3f Contrast=%.3f Bloom=%.3f (S %.3f, M %.3f, L %.3f) FadeTime=%.3f",
        s.nv, s.exposure, s.color[0], s.color[1], s.color[2], s.gamma, s.lift, s.noise, s.saturation,
        s.contrast, s.bloom, s.bloomW[0], s.bloomW[1], s.bloomW[2], s.fade);
}

// The watcher thread and Conviction.Sync's ConvictionReload (game thread) both reload: one at a
// time, and again while the file changed during the read, so the last save always wins.
CRITICAL_SECTION g_loadLock;

void Reload(bool log) {
    EnterCriticalSection(&g_loadLock);
    for (int i = 0; i < 4; ++i) {
        FILETIME before{}, after{};
        IniTime(&before);
        LoadSettings(log);
        IniTime(&after);
        g_iniTime = after;
        if (CompareFileTime(&before, &after) == 0) break;
    }
    LeaveCriticalSection(&g_loadLock);
}

// One watcher poll: reloads once the INI time differs and has stayed the same for one poll.
void WatchIni() {
    static FILETIME s_seen{};
    FILETIME t;
    if (!IniTime(&t)) return;
    EnterCriticalSection(&g_loadLock);
    bool changed = CompareFileTime(&t, &g_iniTime) != 0;
    LeaveCriticalSection(&g_loadLock);
    if (!changed) return;
    if (CompareFileTime(&t, &s_seen) != 0) {
        s_seen = t;  // still being written, perhaps
        return;
    }
    Reload(true);
}

// ---------------------------------------------------------------------------------------------
// Sonar state and fade (render thread only)
// ---------------------------------------------------------------------------------------------
bool SonarOn(const BYTE* pass) {
    __try {
        const BYTE* view = *reinterpret_cast<BYTE* const*>(pass);
        if (!view) return false;
        const BYTE* params = *reinterpret_cast<BYTE* const*>(view + 0x6198);
        return params && params[0x1B4] != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// One fade per view. Split screen draws two views a frame through the same renderer and the same
// pass objects; what tells them apart is the view's PostOptions* (post pass +0xB8, from
// [[renderer+0x6198]+0x1A0]), which the exe fills per viewport ([[viewport+0x164]+4], 0x7896B1)
// next to the sonar byte (+0x1B4 = [[viewport+0x164]+0x1C]).
struct ViewFade {
    const void* key;  // the view's PostOptions*
    float blend;      // 0 = vanilla look, 1 = full night vision
    bool sonar;
    LARGE_INTEGER tick;
};
constexpr int kViews = 4;
ViewFade g_views[kViews] = {};
int g_viewNext = 0;
const BYTE* volatile g_postPass = nullptr;  // the post pass (a fixed member of the renderer)
unsigned g_dumpMask = 0;  // registers whose vanilla value is logged on the next upload
int g_sonarCount = 0;
LARGE_INTEGER g_freq{};

const void* ViewKey(const BYTE* pass) {
    __try {
        return pass ? *reinterpret_cast<const void* const*>(pass + 0xB8) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

ViewFade* FindView(const void* key) {
    for (ViewFade& v : g_views)
        if (v.key == key) return &v;
    return nullptr;
}

// The current view's fade; called once per view and frame (the c8 upload of its composite).
ViewFade* UpdateBlend(const BYTE* pass) {
    g_postPass = pass;
    const void* key = ViewKey(pass);
    bool on = SonarOn(pass);
    ViewFade* v = FindView(key);
    if (!v) {
        v = &g_views[g_viewNext];
        g_viewNext = (g_viewNext + 1) % kViews;
        *v = {key, 0.0f, false, {}};
    }
    if (on != v->sonar) {
        v->sonar = on;
        Log("Sonar %s (view %d)", on ? "on" : "off", static_cast<int>(v - g_views));
        // Log the level's own composite values for the first few sonar uses (tuning aid).
        if (on && g_sonarCount++ < 3) g_dumpMask = ~0u;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = v->tick.QuadPart ? float(double(now.QuadPart - v->tick.QuadPart) / double(g_freq.QuadPart)) : 0.0f;
    v->tick = now;
    dt = Clamp(dt, 0.0f, 0.1f);
    float target = (on && g_s.nv) ? 1.0f : 0.0f;
    float fade = g_s.fade, b = v->blend;
    if (fade <= 0.0f) {
        b = target;
    } else {
        float step = dt / fade;
        b = target > b ? (b + step > target ? target : b + step) : (b - step < target ? target : b - step);
    }
    v->blend = b;
    return v;
}

inline float Lerp(float a, float b, float t) { return a + (b - a) * t; }

// ---------------------------------------------------------------------------------------------
// Device stubs (naked entry: esi = post pass object at both call sites)
// ---------------------------------------------------------------------------------------------
constexpr DWORD kVfSetPixelShaderConstantF = 0x1B4;
using SetPSConstF = HRESULT(__stdcall*)(void* dev, UINT reg, const float* data, UINT count);

inline SetPSConstF RealSet(void* dev) {
    return *reinterpret_cast<SetPSConstF*>(*reinterpret_cast<BYTE**>(dev) + kVfSetPixelShaderConstantF);
}

// Same stack as the stdcall device method plus the pass object in ecx.
ViewFade* g_cur = nullptr;  // the view being composited (render thread)

HRESULT __fastcall Const_Impl(const BYTE* pass, void*, void* dev, UINT reg, const float* data, UINT count) {
    if (reg == 8) g_cur = UpdateBlend(pass);  // c8 is the first of these uploads in the composite function
    if (count != 1 || !data) return RealSet(dev)(dev, reg, data, count);
    if (g_dumpMask & (1u << reg)) {
        g_dumpMask &= ~(1u << reg);
        Log("  sonar on, level value c%u = (%.4f, %.4f, %.4f, %.4f)", reg, data[0], data[1], data[2], data[3]);
    }
    float b = g_cur ? g_cur->blend : 0.0f;
    if (b <= 0.0f) return RealSet(dev)(dev, reg, data, count);

    float v[4];
    memcpy(v, data, sizeof(v));
    switch (reg) {
    case 8:  // saturation / contrast (only applies when the level's post filters are on)
        v[0] = Lerp(v[0], v[0] * g_s.saturation, b);
        v[1] = Lerp(v[1], v[1] * g_s.contrast, b);
        v[2] = 0.5f - 0.5f * v[1];  // keep the contrast pivot at mid grey
        break;
    case 0x19:  // cLevelsScale: exposure and colour gain (always applies)
        for (int i = 0; i < 3; ++i) v[i] *= Lerp(1.0f, g_s.exposure * g_s.color[i], b);
        break;
    case 0x1A:  // cLevelsBias: lift the blacks, tinted
        for (int i = 0; i < 3; ++i) v[i] += g_s.lift * g_s.color[i] * b;
        break;
    case 0x1B:  // cLevelsGamma: < 1 brightens the shadows
        for (int i = 0; i < 3; ++i) v[i] *= Lerp(1.0f, g_s.gamma, b);
        break;
    case 0x16:  // cNoiseTerms.z: film grain intensity
        v[2] *= Lerp(1.0f, g_s.noise, b);
        break;
    }
    return RealSet(dev)(dev, reg, v, count);
}

void* g_constImpl = reinterpret_cast<void*>(&Const_Impl);

__declspec(naked) void Stub_Const() {
    __asm {
        mov ecx, esi
        jmp dword ptr [g_constImpl]
    }
}

// c11 cBloomWeights in the bloom pass, which runs in the same post pass before the composite: the
// view is the one whose PostOptions* the post pass holds now, its fade at most one frame old.
// g_bloomNext is the previous hook in the chain (scc::ChainCall6) or null for the real device call.
SetPSConstF g_bloomNext = nullptr;

HRESULT __stdcall Stub_BloomWeights(void* dev, UINT reg, const float* data, UINT count) {
    float v[4];
    const ViewFade* view = g_postPass ? FindView(ViewKey(g_postPass)) : nullptr;
    float b = view ? view->blend : 0.0f;
    if (b > 0.0f && count == 1 && data) {
        memcpy(v, data, sizeof(v));
        for (int i = 0; i < 3; ++i) v[i] *= Lerp(1.0f, g_s.bloom * g_s.bloomW[i], b);
        data = v;
    }
    return (g_bloomNext ? g_bloomNext : RealSet(dev))(dev, reg, data, count);
}

// ---------------------------------------------------------------------------------------------
// Sonar list stubs (thiscall +0x2DF62: list, name, a, b; callee pops 16 bytes)
// ---------------------------------------------------------------------------------------------
using DrawListFn = void(__fastcall*)(void* self, void* edx, void* list, const char* name, void* a, int b);
DrawListFn g_drawList = nullptr;

template <int K>
void __fastcall ListStub(void* self, void* edx, void* list, const char* name, void* a, int b) {
    if (g_s.hide[K]) return;
    g_drawList(self, edx, list, name, a, b);
}

// DrawVisibleTransparent: thiscall +0x2DE4B (list, flag, name), ret 0xC.
using DrawTransFn = void(__fastcall*)(void* self, void* edx, void* list, int flag, const char* name);
DrawTransFn g_drawTrans = nullptr;

// The list is an array of l3d::GeomNode* (+0 data, +4 count; the function reads nothing else).
// GeomNode +0x100 / +0x104: material entries (8 bytes, props pointer first) / count. Every material
// type registers "Decal" at props +0x23. Wall damage, dirt and paint decals are "glass" materials,
// so this list repaints them as bright sonar patches; nodes whose materials are all decals are left out.
struct NodeArray { void** data; int count; int cap; };
NodeArray g_kept{};  // render thread only

bool AllDecals(const BYTE* node) {
    __try {
        const BYTE* mats = *reinterpret_cast<const BYTE* const*>(node + 0x100);
        int n = *reinterpret_cast<const int*>(node + 0x104);
        if (!mats || n <= 0 || n > 256) return false;
        for (int i = 0; i < n; ++i) {
            const BYTE* props = *reinterpret_cast<const BYTE* const*>(mats + i * 8);
            if (!props || !props[0x23]) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall TransStub(void* self, void* edx, void* list, int flag, const char* name) {
    if (g_s.hideSonarMaterial) return;
    if (!g_s.skipDecals || !list) return g_drawTrans(self, edx, list, flag, name);
    const NodeArray* in = static_cast<const NodeArray*>(list);
    if (in->count <= 0 || !in->data) return g_drawTrans(self, edx, list, flag, name);
    if (in->count > g_kept.cap) {
        void** grown = static_cast<void**>(realloc(g_kept.data, in->count * sizeof(void*)));
        if (!grown) return g_drawTrans(self, edx, list, flag, name);
        g_kept.data = grown;
        g_kept.cap = in->count;
    }
    int k = 0;
    for (int i = 0; i < in->count; ++i) {
        void* node = in->data[i];
        if (node && !AllDecals(static_cast<const BYTE*>(node))) g_kept.data[k++] = node;
    }
    g_kept.count = k;
    if (k) g_drawTrans(self, edx, &g_kept, flag, name);
}

// ---------------------------------------------------------------------------------------------
// Sonar pulse (Conviction_game.exe): thiscall 0x545B40 (float dt), ret 4
// ---------------------------------------------------------------------------------------------
// (exe: retail 1.04, Ubisoft Connect 2015)
using SonarFxFn = void(__fastcall*)(void* goggles, void* edx, float dt);
const DWORD kVaSonarFx = scc::VA(0x545B40, 0x54631E);
const DWORD kPulseCalls[] = {scc::VA(0x546021, 0x5467FF), scc::VA(0x545E4D, 0x54662B)};
const DWORD kVaNetSession = scc::VA(0x0142DFC4, 0x0142F084);  // byte != 0: networked lockstep session

bool Networked() {
    __try {
        return *reinterpret_cast<volatile BYTE*>(kVaNetSession) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;  // unknown: assume co-op and leave the game's pulse alone
    }
}

// The pulse also sonar-marks pawns, which the other co-op PC simulates too: skipping it only on this
// PC would desync, so in a networked session the game's function always runs.
void __fastcall PulseStub(void* goggles, void* edx, float dt) {
    if (g_s.disablePulse && !Networked()) return;
    reinterpret_cast<SonarFxFn>(kVaSonarFx)(goggles, edx, dt);
}

// ---------------------------------------------------------------------------------------------
// Patch sites
// ---------------------------------------------------------------------------------------------
constexpr DWORD kRvaDrawList = 0x2DF62;

struct ConstSite {
    DWORD rva;          // address of the 6-byte "call dword ptr [ecx+1B4h]"
    unsigned char reg;  // register pushed just before (push imm8 ; push eax)
    bool levels;        // levels form: push 1 / lea edx,[ebp+x] / push edx between mov ecx and push reg
    const char* what;
};
const ConstSite kConstSites[] = {
    {0x25478, 0x08, false, "c8 saturation / contrast"},
    {0x255BB, 0x19, true, "c25 cLevelsScale (exposure / colour)"},
    {0x255CE, 0x1A, true, "c26 cLevelsBias (lift)"},
    {0x255E1, 0x1B, true, "c27 cLevelsGamma (gamma)"},
    {0x25728, 0x16, false, "c22 cNoiseTerms (noise)"},
};
void* const kConstStub = reinterpret_cast<void*>(&Stub_Const);

struct ListSite {
    DWORD rva;       // address of "E8 <rel32 to +0x2DF62>"
    DWORD strRva;    // RVA of the pass name pushed 11 bytes earlier
    BYTE listOff;    // lea eax,[ebx+listOff]
    const char* name;
    void* stub;
};
const ListSite kListSites[] = {
    {0x2E637, 0x4A0C0, 0x24, "DrawSonarVisible", reinterpret_cast<void*>(&ListStub<kSonarVisible>)},
    {0x2E752, 0x4A0B0, 0x30, "DrawGlowingNpc", reinterpret_cast<void*>(&ListStub<kGlowNpc>)},
    {0x2E788, 0x4A0A0, 0x3C, "DrawGlowingCiv", reinterpret_cast<void*>(&ListStub<kGlowCiv>)},
    {0x2E7BE, 0x4A090, 0x48, "DrawGlowingObj", reinterpret_cast<void*>(&ListStub<kGlowObj>)},
    {0x2E90E, 0x4A078, 0x60, "DrawAlwaysGlowingObj", reinterpret_cast<void*>(&ListStub<kGlowAlways>)},
};

DWORD CallTarget(const BYTE* p) { return reinterpret_cast<DWORD>(p) + 5 + *reinterpret_cast<const int*>(p + 1); }

// Plain:  8B 03 mov eax,[ebx] ; 8B 08 mov ecx,[eax] ; 6A rr push reg ; 50 push eax ; FF 91 B4 01 00 00
// Levels: 8B 03 ; 8B 08 ; 6A 01 ; 8D 55 xx lea edx,[ebp+xx] ; 52 ; 6A rr ; 50 ; FF 91 B4 01 00 00
bool ConstPrefixMatches(const BYTE* base, const ConstSite& s) {
    const BYTE* p = base + s.rva;
    const unsigned char push[] = {0x6A, s.reg, 0x50};
    if (memcmp(p - 3, push, sizeof(push)) != 0) return false;
    const unsigned char load[] = {0x8B, 0x03, 0x8B, 0x08};
    if (!s.levels) return memcmp(p - 7, load, sizeof(load)) == 0;
    return memcmp(p - 13, load, sizeof(load)) == 0 && p[-9] == 0x6A && p[-8] == 0x01 && p[-7] == 0x8D &&
           p[-6] == 0x55 && p[-4] == 0x52;
}
bool ConstMatches(const BYTE* base, const ConstSite& s) {
    const unsigned char call[] = {0xFF, 0x91, 0xB4, 0x01, 0x00, 0x00};
    return ConstPrefixMatches(base, s) && memcmp(base + s.rva, call, sizeof(call)) == 0;
}
bool ConstHooked(const BYTE* base, const ConstSite& s) {
    const BYTE* p = base + s.rva;
    return ConstPrefixMatches(base, s) && p[0] == 0xE8 && p[5] == 0x90 &&
           CallTarget(p) == reinterpret_cast<DWORD>(kConstStub);
}

// 68 <abs32 name> ; 8D 43 xx lea eax,[ebx+xx] ; 50 push eax ; 8B CB mov ecx,ebx ; E8 <rel32>
bool ListPrefixMatches(const BYTE* base, const ListSite& s) {
    const BYTE* p = base + s.rva - 11;
    if (p[0] != 0x68) return false;
    if (*reinterpret_cast<const DWORD*>(p + 1) != reinterpret_cast<DWORD>(base) + s.strRva) return false;
    if (strcmp(reinterpret_cast<const char*>(base + s.strRva), s.name) != 0) return false;
    const unsigned char tail[] = {0x8D, 0x43, s.listOff, 0x50, 0x8B, 0xCB, 0xE8};
    return memcmp(p + 5, tail, sizeof(tail)) == 0;
}
bool ListMatches(const BYTE* base, const ListSite& s) {
    return ListPrefixMatches(base, s) && CallTarget(base + s.rva) == reinterpret_cast<DWORD>(base) + kRvaDrawList;
}
bool ListHooked(const BYTE* base, const ListSite& s) {
    return ListPrefixMatches(base, s) && CallTarget(base + s.rva) == reinterpret_cast<DWORD>(s.stub);
}

// Other mods may patch LeadD3DRender pages at the same instant, and the render thread may already
// run this code: WriteCodeAtomic takes the shared patch lock and swaps the bytes in one locked write.
bool WriteCode(BYTE* p, const BYTE* code, size_t n) {
    return WriteCodeAtomic(reinterpret_cast<DWORD>(p), code, n);
}

bool WriteCall(BYTE* p, void* target, size_t len) {
    BYTE code[6] = {0xE8, 0, 0, 0, 0, 0x90};
    *reinterpret_cast<DWORD*>(code + 1) = reinterpret_cast<DWORD>(target) - (reinterpret_cast<DWORD>(p) + 5);
    return WriteCode(p, code, len);
}

// 68 <abs32 "DrawVisibleTransparent"> ; 6A 01 ; 8D 43 18 lea eax,[ebx+18h] ; 50 ; 8B CB ; E8 <rel32>
constexpr DWORD kRvaTransCall = 0x2E545, kRvaTransFn = 0x2DE4B, kRvaTransStr = 0x4A0E4;

void InstallTransparentHook(BYTE* base) {
    BYTE* p = base + kRvaTransCall;
    const unsigned char tail[] = {0x6A, 0x01, 0x8D, 0x43, 0x18, 0x50, 0x8B, 0xCB, 0xE8};
    bool prefix = p[-13] == 0x68 &&
                  *reinterpret_cast<const DWORD*>(p - 12) == reinterpret_cast<DWORD>(base) + kRvaTransStr &&
                  strcmp(reinterpret_cast<const char*>(base + kRvaTransStr), "DrawVisibleTransparent") == 0 &&
                  memcmp(p - 8, tail, sizeof(tail)) == 0;
    void* stub = reinterpret_cast<void*>(&TransStub);
    if (prefix && CallTarget(p) == reinterpret_cast<DWORD>(stub)) return;
    if (!prefix || CallTarget(p) != reinterpret_cast<DWORD>(base) + kRvaTransFn) {
        Log("Unexpected bytes at LeadD3DRender+0x%lX (DrawVisibleTransparent); HideSonarMaterial not installed",
            kRvaTransCall);
        return;
    }
    g_drawTrans = reinterpret_cast<DrawTransFn>(base + kRvaTransFn);
    if (WriteCall(p, stub, 5)) Log("Hooked LeadD3DRender+0x%lX DrawVisibleTransparent", kRvaTransCall);
    else Log("VirtualProtect failed at LeadD3DRender+0x%lX", kRvaTransCall);
}

// Both pulse calls are "8B CE mov ecx,esi ; (D9 1C 24 fstp [esp]) ; E8 <rel32 to 0x545B40>".
void InstallPulseHook() {
    HMODULE exe = GetModuleHandleA(nullptr);
    if (reinterpret_cast<DWORD>(exe) != 0x400000) {
        Log("Conviction_game.exe not at 0x400000 (%p); DisablePulse not installed", exe);
        return;
    }
    if (!kVaSonarFx) {
        Log("DisablePulse not available on %s", scc::BuildName(scc::GameBuild()));
        return;
    }
    void* stub = reinterpret_cast<void*>(&PulseStub);
    const unsigned char prologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x18, 0x53, 0x8B, 0xD9};
    if (memcmp(reinterpret_cast<const void*>(kVaSonarFx), prologue, sizeof(prologue)) != 0) {
        Log("Unexpected bytes at 0x%lX (sonar FX function); DisablePulse not installed", kVaSonarFx);
        return;
    }
    for (DWORD va : kPulseCalls) {
        const BYTE* p = reinterpret_cast<const BYTE*>(va);
        if (p[0] != 0xE8 || (CallTarget(p) != kVaSonarFx && CallTarget(p) != reinterpret_cast<DWORD>(stub))) {
            Log("Unexpected bytes at 0x%lX (sonar FX call); DisablePulse not installed", va);
            return;
        }
    }
    for (DWORD va : kPulseCalls) {
        BYTE* p = reinterpret_cast<BYTE*>(va);
        if (CallTarget(p) == reinterpret_cast<DWORD>(stub)) continue;
        if (WriteCall(p, stub, 5)) Log("Hooked 0x%lX sonar pulse call", va);
        else Log("VirtualProtect failed at 0x%lX", va);
    }
}

void InstallHooks(HMODULE render) {
    BYTE* base = reinterpret_cast<BYTE*>(render);
    Log("LeadD3DRender.dll at %p (%s)", base, scc::BuildName(scc::RenderBuild(render)));
    g_drawList = reinterpret_cast<DrawListFn>(base + kRvaDrawList);

    // Each feature is checked and installed on its own, so one changed site doesn't block the other.
    bool listsOk = true;
    for (const ListSite& s : kListSites)
        if (!ListHooked(base, s) && !ListMatches(base, s)) {
            Log("Unexpected bytes at LeadD3DRender+0x%lX (%s); [Highlight] not installed", s.rva, s.name);
            listsOk = false;
        }
    if (listsOk)
        for (const ListSite& s : kListSites) {
            if (ListHooked(base, s)) continue;
            if (WriteCall(base + s.rva, s.stub, 5)) Log("Hooked LeadD3DRender+0x%lX %s", s.rva, s.name);
            else Log("VirtualProtect failed at LeadD3DRender+0x%lX", s.rva);
        }

    bool constOk = true;
    for (const ConstSite& s : kConstSites)
        if (!ConstHooked(base, s) && !ConstMatches(base, s)) {
            Log("Unexpected bytes at LeadD3DRender+0x%lX (%s); [NightVision] not installed", s.rva, s.what);
            constOk = false;
        }
    if (constOk)
        for (const ConstSite& s : kConstSites) {
            if (ConstHooked(base, s)) continue;
            if (WriteCall(base + s.rva, kConstStub, 6)) Log("Hooked LeadD3DRender+0x%lX %s", s.rva, s.what);
            else Log("VirtualProtect failed at LeadD3DRender+0x%lX", s.rva);
        }
}

// Bloom weights site: 8B 07 mov eax,[edi] ; 8B 08 mov ecx,[eax] ; 6A 0B push 11 ; 50 push eax ;
// then either the original FF 91 B4 01 00 00 or another mod's E8 <rel32> 90.
constexpr DWORD kRvaBloomWeights = 0x274AF;

void InstallBloomHook(HMODULE render) {
    BYTE* p = reinterpret_cast<BYTE*>(render) + kRvaBloomWeights;
    const unsigned char prefix[] = {0x8B, 0x07, 0x8B, 0x08, 0x6A, 0x0B, 0x50};
    const unsigned char call[] = {0xFF, 0x91, 0xB4, 0x01, 0x00, 0x00};
    if (memcmp(p - 7, prefix, sizeof(prefix)) != 0) {
        Log("Unexpected bytes before LeadD3DRender+0x%lX (c11 bloom weights); NightVision bloom not installed",
            kRvaBloomWeights);
        return;
    }
    int r = scc::ChainCall6(p, call, reinterpret_cast<void*>(&Stub_BloomWeights), reinterpret_cast<void**>(&g_bloomNext));
    if (r == 0)
        Log("Unexpected bytes at LeadD3DRender+0x%lX (c11 bloom weights); NightVision bloom not installed",
            kRvaBloomWeights);
    else if (r < 0)
        Log("VirtualProtect failed at LeadD3DRender+0x%lX", kRvaBloomWeights);
    else if (r == 1)
        Log("Hooked LeadD3DRender+0x%lX c11 cBloomWeights (night-vision bloom)%s", kRvaBloomWeights,
            g_bloomNext ? ", chained to an earlier hook" : "");
}

// ---------------------------------------------------------------------------------------------
// EnhancedVision (render thread)
// ---------------------------------------------------------------------------------------------
using ThisFn = void(__fastcall*)(void* self, void* edx);
using ByteFn = unsigned char(__fastcall*)(void* self, void* edx);
using DrawOpaqueFn = void(__fastcall*)(void* self, void* edx, void* list, int b, const char* name);
ThisFn g_distort = nullptr, g_overlay = nullptr;
ByteFn g_sonarByte = nullptr;
DrawOpaqueFn g_drawOpaque = nullptr;

void __fastcall DistortStub(void* self, void* edx) {
    if (!g_s.enhanced) g_distort(self, edx);
}

unsigned char __fastcall SonarByteStub(void* self, void* edx) {
    return g_s.enhanced ? 0 : g_sonarByte(self, edx);
}

// Both sites pass the same object (renderer+0x6DBC), so the byte read here is the view being drawn.
void __fastcall OverlayStub(void* self, void* edx) {
    if (g_s.enhanced && !g_sonarByte(self, edx)) return;
    g_overlay(self, edx);
}

void __fastcall OpaqueStub(void* self, void* edx, void* list, int b, const char* name) {
    if (!g_s.enhanced) g_drawOpaque(self, edx, list, b, name);
}

struct EvSite {
    DWORD rva;          // the 5-byte call
    DWORD target;       // its original callee
    const char* before; // bytes ending at the call
    void* stub;
    const char* what;
};

// All four or none (the overlay gate stands in for the byte the setup stub hides).
void InstallEnhancedVision(BYTE* base) {
    g_distort = reinterpret_cast<ThisFn>(base + 0x2581C);
    g_sonarByte = reinterpret_cast<ByteFn>(base + 0x2C382);
    g_overlay = reinterpret_cast<ThisFn>(base + 0x2E3E7);
    g_drawOpaque = reinterpret_cast<DrawOpaqueFn>(base + 0x2DD62);
    const EvSite sites[] = {
        {0x2781A, 0x2581C, "83 C4 1C 8B CE", reinterpret_cast<void*>(&DistortStub), "movement distortion"},
        {0x2CB8, 0x2C382, "8D 8E BC 6D 00 00", reinterpret_cast<void*>(&SonarByteStub), "sonar byte (view+0x642C)"},
        {0x3643, 0x2E3E7, "8D 8F BC 6D 00 00", reinterpret_cast<void*>(&OverlayStub), "sonar overlay pass"},
        {0x2E4E1, 0x2DD62, "57 8D 43 0C 50 8B CB", reinterpret_cast<void*>(&OpaqueStub), "DrawVisibleOpaque"},
    };
    // +0x2C382: mov eax,[ecx] ; mov eax,[eax+6198h] ; mov al,[eax+1B4h] ; ret
    bool ok = scc::CheckBytes(reinterpret_cast<DWORD>(base + 0x2C382), "8B 01 8B 80 98 61 00 00 8A 80 B4 01 00 00 C3");
    // DrawVisibleOpaque: push offset "DrawVisibleOpaque" 11 bytes before the call
    const BYTE* q = base + 0x2E4E1 - 12;
    ok = ok && q[0] == 0x68 && *reinterpret_cast<const DWORD*>(q + 1) == reinterpret_cast<DWORD>(base) + 0x4A0FC &&
         strcmp(reinterpret_cast<const char*>(base + 0x4A0FC), "DrawVisibleOpaque") == 0;
    for (const EvSite& s : sites) {
        const BYTE* p = base + s.rva;
        size_t n = strlen(s.before) / 3 + 1;
        DWORD t = p[0] == 0xE8 && scc::CheckBytes(reinterpret_cast<DWORD>(p - n), s.before) ? CallTarget(p) : 0;
        if (t != reinterpret_cast<DWORD>(base) + s.target && t != reinterpret_cast<DWORD>(s.stub)) ok = false;
    }
    if (!ok) {
        Log("Unexpected bytes at the EnhancedVision sites; EnhancedVision not installed");
        return;
    }
    for (const EvSite& s : sites) {
        BYTE* p = base + s.rva;
        if (CallTarget(p) == reinterpret_cast<DWORD>(s.stub)) continue;
        if (WriteCall(p, s.stub, 5)) Log("Hooked LeadD3DRender+0x%lX %s", s.rva, s.what);
        else Log("VirtualProtect failed at LeadD3DRender+0x%lX", s.rva);
    }
}

// ---------------------------------------------------------------------------------------------
// HideLastKnownPosition (exe, game thread)
// ---------------------------------------------------------------------------------------------
const DWORD kVaLkp = scc::VA(0x57102A, 0x571573);
using LkpFn = void(__fastcall*)(void* pawn, void* edx, int visible);
LkpFn g_origLkp = nullptr;

void __fastcall LkpHook(void* pawn, void* edx, int visible) {
    g_origLkp(pawn, edx, g_s.hideLkp && !Networked() ? 0 : visible);  // solo: the events are sim state
}

void InstallLkpHook() {
    if (reinterpret_cast<DWORD>(GetModuleHandleA(nullptr)) != 0x400000) return;
    if (!kVaLkp) {
        Log("HideLastKnownPosition not available on %s", scc::BuildName(scc::GameBuild()));
        return;
    }
    // push ebx ; push esi ; mov esi,ecx ; test byte [esi+0A98h],10h (11 bytes, position independent)
    // | push edi ; je
    if (!scc::CheckBytes(kVaLkp, "53 56 8B F1 F6 86 98 0A 00 00 10 57 74 18")) {
        Log("Unexpected bytes at 0x%lX (last known position); HideLastKnownPosition not installed", kVaLkp);
        return;
    }
    auto t = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) return;
    memcpy(t, reinterpret_cast<void*>(kVaLkp), 11);
    t[11] = 0xE9;
    *reinterpret_cast<DWORD*>(t + 12) = (kVaLkp + 11) - reinterpret_cast<DWORD>(t + 16);
    FlushInstructionCache(GetCurrentProcess(), t, 32);
    g_origLkp = reinterpret_cast<LkpFn>(t);
    BYTE j[5] = {0xE9};
    *reinterpret_cast<DWORD*>(j + 1) = reinterpret_cast<DWORD>(&LkpHook) - (kVaLkp + 5);
    if (WriteCodeAtomic(kVaLkp, j, 5)) Log("Hooked 0x%lX last known position", kVaLkp);
    else Log("VirtualProtect failed at 0x%lX", kVaLkp);
}

DWORD WINAPI Worker(LPVOID) {
    HMODULE render = nullptr;
    for (int i = 0; i < 60000 && !(render = GetModuleHandleA("LeadD3DRender.dll")); ++i) Sleep(5);
    if (!render) {
        Log("LeadD3DRender.dll never loaded");
        return 0;
    }
    WaitModuleReady(render);  // not while the loader is still relocating it
    if (!scc::RenderBuild(render)) {
        Log("LeadD3DRender.dll is an unknown build; renderer hooks not installed");
        return 0;
    }
    InstallHooks(render);
    InstallTransparentHook(reinterpret_cast<BYTE*>(render));
    InstallEnhancedVision(reinterpret_cast<BYTE*>(render));
    InstallBloomHook(render);

    // Live reload without Conviction.Sync: a change applies within a second.
    bool live = ReadBool("MAIN", "LiveReload", true);
    while (live) {
        Sleep(500);
        WatchIni();
    }
    return 0;
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread whenever the INI changes. Returns 1.
// Every hook is installed regardless of the settings and reads g_s each frame / tick, so nothing
// is re-patched here. Reload() records the INI time, so the LiveReload watcher does not reload again.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    Reload(false);
    Log("Settings reloaded (Conviction.Sync): HideSonarMaterial=%d DisablePulse=%d Hide=%d%d%d%d%d NightVision=%d "
        "Exposure=%.3f Gamma=%.3f Bloom=%.3f FadeTime=%.3f",
        g_s.hideSonarMaterial, g_s.disablePulse, g_s.hide[0], g_s.hide[1], g_s.hide[2], g_s.hide[3], g_s.hide[4],
        g_s.nv, g_s.exposure, g_s.gamma, g_s.bloom, g_s.fade);
    Log("  SkipDecals=%d EnhancedVision=%d HideLastKnownPosition=%d", g_s.skipDecals, g_s.enhanced, g_s.hideLkp);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_loadLock);
    QueryPerformanceFrequency(&g_freq);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionSonar.ini", g_dir);
    if (ReadBool("MAIN", "Log", true)) {
        g_log = OpenLog(g_dir, "ConvictionSonar");
    }
    Log("ConvictionSonar loaded (game build: %s)", scc::BuildName(scc::GameBuild()));
    IniTime(&g_iniTime);
    LoadSettings(true);
    InstallPulseHook();  // the exe is already mapped; patch it before the game ticks
    InstallLkpHook();
    if (HANDLE h = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(h);
    return TRUE;
}
