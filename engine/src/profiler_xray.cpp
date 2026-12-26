#include "engine_core.h"
#include "shared_ai.h"
#include "profiler_xray.h"

namespace ra3revo {

int64_t  g_windowStartQpc      = 0;
uint64_t g_windowStartRdtsc    = 0;
uint32_t g_windowStartSimFrame = 0;
static uint32_t g_reportIndex  = 0;

AutoAbvState g_abvState          = ABV_IDLE;
static uint32_t g_abvInitFrame   = 0;
static int64_t  g_abvPhaseStartQpc  = 0;
static uint64_t g_abvPhaseStartTsc  = 0;
static uint32_t g_abvPhaseStartFrm  = 0;
static uint32_t g_abvPhaseRenderCnt = 0;

struct AbvAccum {
    double      wallMs;
    uint64_t    tsc;
    uint32_t    simFrames;
    uint32_t    renderFrames;
    uint32_t    firstFrm;
    uint32_t    lastFrm;
    OptFuncStat opt[OF_COUNT];
    uint64_t    compHits, compBuilds, s0fHits, s0fBuilds, skHits, skBuilds, p69Hits, bg1, bg2, bgMemo, nugPass, nugRaw;
};
static AbvAccum g_abvOffAcc{};
static AbvAccum g_abvOnAcc{};
static double   g_abvSliceFps[5]{};
static double   g_abvSliceSimHz[5]{};
static double   g_abvSliceMsPerTick[5]{};
static uint32_t g_abvSliceFrames[5]{};

static uintptr_t g_stratSubVts[3]{};
static uintptr_t g_strat8C9Vfn2C = 0;

uint32_t __fastcall Hook_CallUpdateModule(void* mod, void*) {
    ++g_updModStep;
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(mod);
    uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt);
    uint64_t c0 = rdtscNow();
    uint32_t sleepFrames = reinterpret_cast<FnUpdateMod>(fn)(mod);
    uint64_t c1 = rdtscNow();
    recordModSample(vt, fn, c1 - c0);
    return sleepFrames;
}

void __fastcall Hook_PlayerUpdate(void* player, void*) {
    int idx = g_curPlayerSlot;
    if (idx < 0 || idx >= 20) idx = 0;
    g_curPlayerSlot = (idx + 1) % 20;

    PlayerStat& ps = g_playerStats[idx];
    if (ps.ptr != reinterpret_cast<uintptr_t>(player)) {
        ps.ptr = reinterpret_cast<uintptr_t>(player);
        safeReadPlayerName(ps.ptr, ps.name);
    }

    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidThiscall>(ra3::FN_Player_Update)(player);
    int64_t dt = qpcNow() - t0;

    ps.ticks += dt;
    if (dt > ps.maxTicks) ps.maxTicks = dt;
    ps.calls++;
}

// Player::update complete breakdown hooks
void __fastcall Hook_AIPlayerUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origAIPlayerUpdate(self);
    recordSample(B_PL_AIPLAYER_UPD, qpcNow() - t0);
}

uint32_t __fastcall Hook_Player_TeamList1(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_TeamList)(self);
    recordSample(B_PL_TEAMLIST1, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_TeamList2(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_TeamList)(self);
    recordSample(B_PL_TEAMLIST2, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_849940(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_849940)(self);
    recordSample(B_PL_849940, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_859690(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_859690)(self);
    recordSample(B_PL_859690, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_ShroudShare(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_ShroudShare)(self);
    recordSample(B_PL_SHROUDSHARE, qpcNow() - t0);
    return r;
}

// SSE2 Fast-Skip for Team::update (0x00842D90)!
// Verified bit-exact: 0x842D90 checks [team+0x18]!=0 then loops 32 bytes [team+0x34..0x53].
// If all 32 bytes are 0, 0x842D90 does nothing and returns immediately!


uint32_t __fastcall Hook_Team_MicroMgr(void* self, void*, uint32_t teamArg) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_Team_MicroMgr)(self, teamArg);
    recordSample(B_TEAM_MICROMGR, qpcNow() - t0);
    return r;
}

// AISkirmishPlayer & AIBuildMgr hooks
void __fastcall Hook_Player_8CC130(void* ai, void*) {
    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidThiscall>(ra3::FN_Player_8CC130)(ai);
    recordSample(B_AI_SKIRMISH_TOTAL, qpcNow() - t0);
}

void __fastcall Hook_AI_TargetMgr_8A2E40(void* targetMgr, void*, void* ai) {
    for (uint32_t i = 0; i < g_prePass.count; ++i) {
        if (g_prePass.aiList[i] == ai && g_prePass.ranTargetMgr[i]) {
            g_prePass.ranTargetMgr[i] = false;
            return;
        }
    }
    reinterpret_cast<FnPtrThiscall>(ra3::FN_AI_TargetMgr_8A2E40)(targetMgr, ai);
}

void __fastcall Hook_AI_EnemyScan_8A9A00(void* ai, void*) {
    for (uint32_t i = 0; i < g_prePass.count; ++i) {
        if (g_prePass.aiList[i] == ai && g_prePass.ranEnemyScan[i]) {
            g_prePass.ranEnemyScan[i] = false;
            return;
        }
    }
    reinterpret_cast<FnVoidThiscall>(ra3::FN_AI_EnemyScan_8A9A00)(ai);
}

void __fastcall Hook_AIBuildMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIBuildMgrUpd(mgr, ai);
    recordSample(B_AI_BUILD_MGR, qpcNow() - t0);
}

uint32_t __fastcall Hook_AIStrat_89D720(void* self, void*);
uint32_t __fastcall Hook_AIStrat_8D0300(void* self, void*, uint32_t a1, uint32_t a2);

void __fastcall Hook_AIStrategyMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    if (g_xrayEnabled) {
        uintptr_t base = reinterpret_cast<uintptr_t>(mgr);
        static const size_t kOffs[3] = {0x20, 0x7C, 0xA4};
        static const BucketId kBkt[3] = {B_STRAT_SUB0, B_STRAT_SUB1, B_STRAT_SUB2};
        for (int k = 0; k < 3; ++k) {
            uintptr_t sub = base + kOffs[k];
            uintptr_t vt = *reinterpret_cast<uintptr_t*>(sub);
            g_stratSubVts[k] = vt;
            if (reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vt + 0x0C))(reinterpret_cast<void*>(sub)) &&
                reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vt + 0x10))(reinterpret_cast<void*>(sub))) {
                int64_t ts = qpcNow();
                reinterpret_cast<FnVoidThiscall>(*reinterpret_cast<uintptr_t*>(vt + 0x08))(reinterpret_cast<void*>(sub));
                reinterpret_cast<FnPtrThiscall>(*reinterpret_cast<uintptr_t*>(vt + 0x18))(reinterpret_cast<void*>(sub), ai);
                recordSample(kBkt[k], qpcNow() - ts);
            }
        }
        uint32_t r89 = Hook_AIStrat_89D720(reinterpret_cast<void*>(base + 0x1C), nullptr);
        if (r89 != 0) {
            uint32_t arg2 = *reinterpret_cast<uint32_t*>(base + 0x08);
            Hook_AIStrat_8D0300(reinterpret_cast<void*>(base + 0x78), nullptr, r89, arg2);
        }
    } else {
        g_origAIStrategyMgrUpd(mgr, ai);
    }
    recordSample(B_AI_STRATEGY_MGR, qpcNow() - t0);
}

void __fastcall Hook_AIEconomyMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIEconomyMgrUpd(mgr, ai);
    recordSample(B_AI_ECONOMY_MGR, qpcNow() - t0);
}

void __fastcall Hook_AIEmergMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIEmergMgrUpd(mgr, ai);
    recordSample(B_BLD_EMERGMGR, qpcNow() - t0);
}
uint32_t __fastcall Hook_AIBaseBuilder_Update(void* mgr, void*, uint32_t ai) {
    int64_t t0 = qpcNow();
    uint32_t r = g_origAIBaseBldrUpd(mgr, ai);
    recordSample(B_BLD_BASEBUILDER, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIUpgSci_Update(void* mgr, void*, uint32_t ai) {
    int64_t t0 = qpcNow();
    uint32_t r = g_origAIUpgSciUpd(mgr, ai);
    recordSample(B_BLD_UPGRADESCI, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuildState_Update(void* mgr, void*, uint32_t ai) {
    int64_t t0 = qpcNow();
    uint32_t r = g_origAIBuildStateUpd(mgr, ai);
    recordSample(B_BLD_BUILDSTATE, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuildStruct5C(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = g_origAIBuildStruct5C(self, a1);
    recordSample(B_BLD_STRUCT_8D7390, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_FireWeap_79F9F0(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(0x0079F9F0u)(self, a1);
    recordSample(B_UPD_FIREWEAP_79F9F0, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_FW_Nuggets_714170(void* self, void*, uint32_t a1, uint32_t a2, uint32_t a3) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_3>(0x00714170u)(self, a1, a2, a3);
    recordSample(B_FW_NUGGETS_714170, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_FW_75A5D0(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(0x0075A5D0u)(self, a1);
    recordSample(B_FW_75A5D0, qpcNow() - t0);
    return r;
}

// Per-window Top-N Heuristic Profiler for AIBuildState::evalScore (0x00889960)
struct HeurStat {
    uintptr_t vt;
    uintptr_t fn;
    uint32_t  calls;
    uint64_t  totalQpc;
    uint64_t  maxQpc;
};
constexpr uint32_t MAX_HEUR_STATS = 64;
HeurStat g_heurStats[MAX_HEUR_STATS]{};
uint32_t g_heurStatCount = 0;

// WeaponSetUpdate (0x006F7B30) X-Ray stats (only active when g_xrayEnabled)
uint64_t  g_wsLoopQpc = 0, g_wsTailQpc = 0;
uint32_t  g_wsLoopCalls = 0, g_wsTailCalls = 0;
uintptr_t g_wsLoopVt = 0, g_wsLoopFn = 0, g_wsTailVt = 0, g_wsTailFn = 0;

uint32_t __fastcall Hook_WeaponSetUpd_XRay(void* self, void*) {
    uintptr_t edi = reinterpret_cast<uintptr_t>(self);
    *reinterpret_cast<uint32_t*>(edi + 0x34) = 0;
    uintptr_t* it  = *reinterpret_cast<uintptr_t**>(edi + 0x14);
    uintptr_t* end = *reinterpret_cast<uintptr_t**>(edi + 0x18);
    while (it != end) {
        uintptr_t elem = *it;
        *reinterpret_cast<uint32_t*>(edi + 0x34) |= *reinterpret_cast<uint32_t*>(elem + 4);
        uintptr_t vt = *reinterpret_cast<uintptr_t*>(elem);
        uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt + 8);
        int64_t t0 = qpcNow();
        reinterpret_cast<FnVoidThiscall>(fn)(reinterpret_cast<void*>(elem));
        g_wsLoopQpc += static_cast<uint64_t>(qpcNow() - t0);
        g_wsLoopCalls++;
        if (!g_wsLoopVt) { g_wsLoopVt = vt; g_wsLoopFn = fn; }
        ++it;
    }
    uintptr_t obj = *reinterpret_cast<uintptr_t*>(edi - 8);
    if (obj) {
        uintptr_t p444 = *reinterpret_cast<uintptr_t*>(obj + 0x444);
        if (p444) {
            uintptr_t p64 = *reinterpret_cast<uintptr_t*>(p444 + 0x64);
            if (p64) {
                uintptr_t vt = *reinterpret_cast<uintptr_t*>(p64);
                uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt + 0x10);
                int64_t t0 = qpcNow();
                reinterpret_cast<FnVoidThiscall>(fn)(reinterpret_cast<void*>(p64));
                g_wsTailQpc += static_cast<uint64_t>(qpcNow() - t0);
                g_wsTailCalls++;
                if (!g_wsTailVt) { g_wsTailVt = vt; g_wsTailFn = fn; }
            }
        }
    }
    return 1u;
}

float __fastcall Hook_AIBuildState_Eval889960(void* statePtr, void*, void* ai, float* outMinInt) {
    uintptr_t listHead = reinterpret_cast<uintptr_t>(statePtr) + 4;
    uintptr_t node = *reinterpret_cast<uintptr_t*>(listHead);
    float score = (node == listHead) ? 0.0f : 1.0f;
    while (node != listHead && score > 0.0f) {
        void* heur = *reinterpret_cast<void**>(node + 8);
        if (heur) {
            uintptr_t vt = *reinterpret_cast<uintptr_t*>(heur);
            uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt + 4);
            int64_t t0 = qpcNow();
            float v = reinterpret_cast<FnHeurEval>(fn)(heur, ai, outMinInt);
            uint64_t dt = static_cast<uint64_t>(qpcNow() - t0);
            HeurStat* hs = nullptr;
            for (uint32_t i = 0; i < g_heurStatCount; ++i) {
                if (g_heurStats[i].vt == vt && g_heurStats[i].fn == fn) { hs = &g_heurStats[i]; break; }
            }
            if (!hs && g_heurStatCount < MAX_HEUR_STATS) {
                hs = &g_heurStats[g_heurStatCount++];
                hs->vt = vt; hs->fn = fn; hs->calls = 0; hs->totalQpc = 0; hs->maxQpc = 0;
            }
            if (hs) {
                hs->calls++;
                hs->totalQpc += dt;
                if (dt > hs->maxQpc) hs->maxQpc = dt;
            }
            if (v < 0.0f) v = 0.0f;
            score *= v;
            if (score == 0.0f) break;
        }
        node = *reinterpret_cast<uintptr_t*>(node);
    }
    return score;
}

uint32_t __fastcall Hook_AIBuild_887F70(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_AIBuild_887F70)(self);
    recordSample(B_BLD_887F70, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_8A3480(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_AIBuild_8A3480)(self, a1);
    recordSample(B_BLD_8A3480, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_894D10(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_AIBuild_894D10)(self, a1);
    recordSample(B_BLD_894D10, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_8C4FB0(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_AIBuild_8C4FB0)(self, a1);
    recordSample(B_BLD_8C4FB0, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_88DFA0(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_AIBuild_88DFA0)(self);
    recordSample(B_BLD_88DFA0, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_8C5490(void* self, void*, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_6>(ra3::FN_AIBuild_8C5490)(self, a1, a2, a3, a4, a5, a6);
    recordSample(B_BLD_8C5490, qpcNow() - t0);
    return r;
}
inline void invalidateBuildGridTickCache();

uint32_t __fastcall Hook_AIBuild_8D5BB0(void* self, void*, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_4>(ra3::FN_AIBuild_8D5BB0)(self, a1, a2, a3, a4);
    invalidateBuildGridTickCache();
    recordSample(B_BLD_PLACESCAN, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_AIStrat_89D720(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_AIStrat_89D720)(self);
    recordSample(B_STRAT_89D720, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_AIStrat_8D0300(void* self, void*, uint32_t a1, uint32_t a2) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_2>(ra3::FN_AIStrat_8D0300)(self, a1, a2);
    recordSample(B_STRAT_8D0300, qpcNow() - t0);
    return r;
}



void __cdecl Hook_Eng_RenderWait() {
    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidCdecl>(ra3::FN_Eng_RenderWait)();
    recordSample(B_ENG_RENDER_WAIT, qpcNow() - t0);
}

void __fastcall Hook_Eng_FXParticles(void* self, void*) {
    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidThiscall>(ra3::FN_Eng_FXParticles)(self);
    recordSample(B_ENG_FX_PARTICLES, qpcNow() - t0);
}



// X-Ray-only per-WeaponEffectNugget vtable RDTSC profiler (exposes what eats 0x0075A5D0!)
constexpr uint32_t MAX_NUGGET_STATS = 64;
struct NuggetVtableStat {
    uintptr_t vtable;
    uintptr_t fn;
    uint32_t  calls;
    uint64_t  cycles;
    uint64_t  maxCycles;
};
NuggetVtableStat g_nuggetStats[MAX_NUGGET_STATS]{};
uint32_t         g_nuggetStatCount = 0;

// X-Ray-only AIState Top-5 profiler (inside 0x007A9870 -> m_stateMachine->update!)
constexpr uint32_t MAX_AISTATE_STATS = 64;
struct AiStateStat {
    uintptr_t vtable;
    uint32_t  stateId;
    uint32_t  calls;
    uint64_t  cycles;
};
AiStateStat g_aiStateStats[MAX_AISTATE_STATS]{};
uint32_t    g_aiStateStatCount = 0;
AiStateStat g_aiSubStateStats[MAX_AISTATE_STATS]{};
uint32_t    g_aiSubStateStatCount = 0;
AiStateStat g_aiL3StateStats[MAX_AISTATE_STATS]{};
uint32_t    g_aiL3StateStatCount = 0;
AiStateStat g_turretStateStats[MAX_AISTATE_STATS]{};
uint32_t    g_turretStateStatCount = 0;

// X-Ray-only TargetHandler::update (0x00837E90) internal sub-call profiler
enum ThSubId { TH_835610 = 0, TH_8266D0, TH_826310, TH_829640, TH_7FE520, TH_8264F0, TH_8378F0, TH_TURRET_837E90,
               TH_836890, TH_836A80_EMPTY, TH_836A80_HIT, TH_831970, TH_835930, TH_COUNT };
static const char* const kThSubNames[TH_COUNT] = {
    "Sync8356", "Get8266", "Val8263", "Best8296", "Can7FE5", "Rdy8264", "Acq8378", "TurTgtH",
    "Acq6890", "FindEmpty", "FindHit", "Par8319", "Alt8359"
};
uint64_t g_thSubCycles[TH_COUNT]{};
uint32_t g_thSubCalls[TH_COUNT]{};

uint8_t __fastcall Hook_TH_835610_XRay(void* s, void*) { uint64_t c0=rdtscNow(); uint8_t r=reinterpret_cast<uint8_t(__thiscall*)(void*)>(0x00835610u)(s); g_thSubCycles[TH_835610]+=rdtscNow()-c0; g_thSubCalls[TH_835610]++; return r; }
void*   __fastcall Hook_TH_8266D0_XRay(void* s, void*, uint32_t a) { uint64_t c0=rdtscNow(); void* r=reinterpret_cast<void*(__thiscall*)(void*,uint32_t)>(0x008266D0u)(s,a); g_thSubCycles[TH_8266D0]+=rdtscNow()-c0; g_thSubCalls[TH_8266D0]++; return r; }
uint8_t __fastcall Hook_TH_826310_XRay(void* s, void*, void* a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) { uint64_t c0=rdtscNow(); uint8_t r=reinterpret_cast<uint8_t(__thiscall*)(void*,void*,uint32_t,uint32_t,uint32_t,uint32_t)>(0x00826310u)(s,a,b,c,d,e); g_thSubCycles[TH_826310]+=rdtscNow()-c0; g_thSubCalls[TH_826310]++; return r; }
void*   __fastcall Hook_TH_829640_XRay(void* s, void*, uint32_t a) { uint64_t c0=rdtscNow(); void* r=reinterpret_cast<void*(__thiscall*)(void*,uint32_t)>(0x00829640u)(s,a); g_thSubCycles[TH_829640]+=rdtscNow()-c0; g_thSubCalls[TH_829640]++; return r; }
uint8_t __fastcall Hook_TH_7FE520_XRay(void* s, void*) { uint64_t c0=rdtscNow(); uint8_t r=reinterpret_cast<uint8_t(__thiscall*)(void*)>(0x007FE520u)(s); g_thSubCycles[TH_7FE520]+=rdtscNow()-c0; g_thSubCalls[TH_7FE520]++; return r; }
uint8_t __fastcall Hook_TH_8264F0_XRay(void* s, void*) { uint64_t c0=rdtscNow(); uint8_t r=reinterpret_cast<uint8_t(__thiscall*)(void*)>(0x008264F0u)(s); g_thSubCycles[TH_8264F0]+=rdtscNow()-c0; g_thSubCalls[TH_8264F0]++; return r; }
void    __fastcall Hook_TH_8378F0_XRay(void* s, void*, uint32_t a) { uint64_t c0=rdtscNow(); reinterpret_cast<void(__thiscall*)(void*,uint32_t)>(0x008378F0u)(s,a); g_thSubCycles[TH_8378F0]+=rdtscNow()-c0; g_thSubCalls[TH_8378F0]++; }
void    __fastcall Hook_TH_Tur837E90_XRay(void* s, void*, uint32_t f) { uint64_t c0=rdtscNow(); reinterpret_cast<void(__thiscall*)(void*,uint32_t)>(0x00837E90u)(s,f); g_thSubCycles[TH_TURRET_837E90]+=rdtscNow()-c0; g_thSubCalls[TH_TURRET_837E90]++; }
void    __fastcall Hook_TH_836890_XRay(void* s, void*) { uint64_t c0=rdtscNow(); reinterpret_cast<void(__thiscall*)(void*)>(0x00836890u)(s); g_thSubCycles[TH_836890]+=rdtscNow()-c0; g_thSubCalls[TH_836890]++; }
uint8_t __fastcall Hook_TH_831970_XRay(void* s, void*, void* outVec) { uint64_t c0=rdtscNow(); uint8_t r=reinterpret_cast<uint8_t(__thiscall*)(void*,void*)>(0x00831970u)(s,outVec); g_thSubCycles[TH_831970]+=rdtscNow()-c0; g_thSubCalls[TH_831970]++; return r; }
uint8_t __fastcall Hook_TH_835930_XRay(void* s, void*, void* outVec) { uint64_t c0=rdtscNow(); uint8_t r=reinterpret_cast<uint8_t(__thiscall*)(void*,void*)>(0x00835930u)(s,outVec); g_thSubCycles[TH_835930]+=rdtscNow()-c0; g_thSubCalls[TH_835930]++; return r; }



enum P1SubId { P1_4E91F0 = 0, P1_4EEC90, P1_4DF4A0, P1_4F23E0, P1_VCE2FD0, P1_VCD8CF4, P1_VCD8D10, P1_VGL194, P1_COUNT };
static const char* const kP1SubNames[P1_COUNT] = { "4E91F0", "4EEC90", "4DF4A0", "Cmd4F23E0", "CE2FD0", "CD8CF4", "CD8D10", "GL+194" };
uint64_t g_p1SubCycles[P1_COUNT]{};
uint32_t g_p1SubCalls[P1_COUNT]{};
uintptr_t g_p1SubFns[4]{};

// X-Ray-only Direction A: PathfindSystem::update internal breakdown (6A8AB0 / Async / Q1 / Q2 / A* Solve / Cleanup)

enum PfSubId { PF_6A8AB0 = 0, PF_ASYNC, PF_Q1, PF_Q2, PF_SOLVE, PF_CLEANUP, PF_COUNT };
static const char* const kPfSubNames[PF_COUNT] = { "Grid6A8AB0", "Async6B4160", "Q1_70D950", "Q2_6B1F50", "AStar69B5E0", "Clean69B6B0" };
uint64_t g_pfSubCycles[PF_COUNT]{};
uint64_t g_pfSubMax[PF_COUNT]{};
uint32_t g_pfSubCalls[PF_COUNT]{};

template<PfSubId Id, uintptr_t FnAddr>
void __fastcall Hook_PfVoid_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(FnAddr)(self);
    uint64_t dt = rdtscNow() - c0;
    g_pfSubCycles[Id] += dt;
    if (dt > g_pfSubMax[Id]) g_pfSubMax[Id] = dt;
    g_pfSubCalls[Id]++;
}

uint8_t __fastcall Hook_PfSolve_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__thiscall*)(void*)>(0x0069B5E0u)(self);
    uint64_t dt = rdtscNow() - c0;
    g_pfSubCycles[PF_SOLVE] += dt;
    if (dt > g_pfSubMax[PF_SOLVE]) g_pfSubMax[PF_SOLVE] = dt;
    g_pfSubCalls[PF_SOLVE]++;
    return r;
}

// X-Ray-only Direction B: Lua 4.0.1 VM / C++ Marshaling (56E7F0) / GC (4093F0) / Bytecode (4077C0) / Top C-Bindings (403C53)
uint64_t g_luaPushObjCycles = 0, g_luaPushObjMax = 0; uint32_t g_luaPushObjCalls = 0;
uint64_t g_luaCall5ACycles  = 0, g_luaCall5AMax  = 0; uint32_t g_luaCall5ACalls  = 0;
uint64_t g_luaGcChkCycles   = 0, g_luaGcRunCycles = 0, g_luaGcRunMax = 0;
uint32_t g_luaGcChkCalls    = 0, g_luaGcRunCalls  = 0;
uint64_t g_luaVmExclCycles  = 0, g_luaVmMax       = 0; uint32_t g_luaVmCalls      = 0;
uint64_t g_luaCExclTotal    = 0; uint32_t g_luaCTotalCalls = 0;

constexpr uint32_t MAX_LUA_C_STATS = 128u;
struct LuaCFnStat {
    uintptr_t fn;
    uint32_t  calls;
    uint64_t  exclCycles;
    uint64_t  maxCycles;
};
LuaCFnStat g_luaCStats[MAX_LUA_C_STATS]{};
uint32_t   g_luaCCount = 0;

constexpr int MAX_LUA_DEPTH = 32;
uint64_t g_luaChildCycles[MAX_LUA_DEPTH]{};
int      g_luaDepth = 0;

void __fastcall Hook_LuaPushObj_XRay(void* self, void*, void* L, void* obj) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*, void*, void*)>(0x0056E7F0u)(self, L, obj);
    uint64_t dt = rdtscNow() - c0;
    g_luaPushObjCycles += dt;
    if (dt > g_luaPushObjMax) g_luaPushObjMax = dt;
    g_luaPushObjCalls++;
}

int __cdecl Hook_LuaCallFrom5A_XRay(void* L, int nargs, int nresults) {
    uint64_t c0 = rdtscNow();
    int r = reinterpret_cast<int(__cdecl*)(void*, int, int)>(0x00403E30u)(L, nargs, nresults);
    uint64_t dt = rdtscNow() - c0;
    g_luaCall5ACycles += dt;
    if (dt > g_luaCall5AMax) g_luaCall5AMax = dt;
    g_luaCall5ACalls++;
    return r;
}

void __cdecl Hook_LuaCheckGC_XRay(void* L) {
    uint32_t nblocks = L ? *reinterpret_cast<const uint32_t*>(reinterpret_cast<uintptr_t>(L) + 0x60) : 0u;
    uint32_t thresh  = L ? *reinterpret_cast<const uint32_t*>(reinterpret_cast<uintptr_t>(L) + 0x5C) : 1u;
    bool willRun = (L != nullptr) && (nblocks >= thresh);
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__cdecl*)(void*)>(0x00409470u)(L);
    uint64_t dt = rdtscNow() - c0;
    g_luaGcChkCycles += dt;
    g_luaGcChkCalls++;
    if (willRun) {
        g_luaGcRunCycles += dt;
        if (dt > g_luaGcRunMax) g_luaGcRunMax = dt;
        g_luaGcRunCalls++;
    }
    if (g_luaDepth > 0 && g_luaDepth <= MAX_LUA_DEPTH) {
        g_luaChildCycles[g_luaDepth - 1] += dt;
    }
}

void* __cdecl Hook_LuaVExecute_XRay(void* L, void* cl, void* base) {
    int d = g_luaDepth++;
    if (d < MAX_LUA_DEPTH) g_luaChildCycles[d] = 0;
    uint64_t c0 = rdtscNow();
    void* ret = reinterpret_cast<void*(__cdecl*)(void*, void*, void*)>(0x004077C0u)(L, cl, base);
    uint64_t dt = rdtscNow() - c0;
    g_luaDepth = d;
    uint64_t child = (d < MAX_LUA_DEPTH) ? g_luaChildCycles[d] : 0;
    uint64_t excl  = (dt > child) ? (dt - child) : 0;
    g_luaVmExclCycles += excl;
    if (excl > g_luaVmMax) g_luaVmMax = excl;
    g_luaVmCalls++;
    if (d > 0 && d <= MAX_LUA_DEPTH) g_luaChildCycles[d - 1] += dt;
    return ret;
}

int __fastcall Hook_LuaCallC_XRay(void* fnPtr, void* L) {
    int d = g_luaDepth++;
    if (d < MAX_LUA_DEPTH) g_luaChildCycles[d] = 0;
    uint64_t c0 = rdtscNow();
    int nres = reinterpret_cast<int(__cdecl*)(void*)>(fnPtr)(L);
    uint64_t dt = rdtscNow() - c0;
    g_luaDepth = d;
    uint64_t child = (d < MAX_LUA_DEPTH) ? g_luaChildCycles[d] : 0;
    uint64_t excl  = (dt > child) ? (dt - child) : 0;
    g_luaCExclTotal += excl;
    g_luaCTotalCalls++;
    uintptr_t fp = reinterpret_cast<uintptr_t>(fnPtr);
    bool found = false;
    for (uint32_t i = 0; i < g_luaCCount; ++i) {
        if (g_luaCStats[i].fn == fp) {
            g_luaCStats[i].calls++;
            g_luaCStats[i].exclCycles += excl;
            if (excl > g_luaCStats[i].maxCycles) g_luaCStats[i].maxCycles = excl;
            found = true;
            break;
        }
    }
    if (!found && g_luaCCount < MAX_LUA_C_STATS) {
        g_luaCStats[g_luaCCount++] = { fp, 1u, excl, excl };
    }
    if (d > 0 && d <= MAX_LUA_DEPTH) g_luaChildCycles[d - 1] += dt;
    return nres << 4;
}

// X-Ray-only State::checkTransitions condition callback profiler (0x00601635, ALL state machines!)
constexpr uint32_t MAX_COND_STATS = 128;
struct StateCondStat {
    uintptr_t fn;
    uint32_t  calls;
    uint32_t  trueCnt;
    uint64_t  cycles;
};
StateCondStat g_stateCondStats[MAX_COND_STATS]{};
uint32_t      g_stateCondCount = 0;

uint8_t __fastcall Hook_StateCond_XRay(void* fn, void*, void* state, void* userData) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__cdecl*)(void*, void*)>(fn)(state, userData);
    uint64_t dt = rdtscNow() - c0;
    uintptr_t f = reinterpret_cast<uintptr_t>(fn);
    for (uint32_t i = 0; i < g_stateCondCount; ++i) {
        if (g_stateCondStats[i].fn == f) {
            g_stateCondStats[i].calls++;
            if (r) g_stateCondStats[i].trueCnt++;
            g_stateCondStats[i].cycles += dt;
            return r;
        }
    }
    if (g_stateCondCount < MAX_COND_STATS) {
        g_stateCondStats[g_stateCondCount++] = StateCondStat{f, 1u, r ? 1u : 0u, dt};
    }
    return r;
}

void __fastcall Hook_P1_4E91F0_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(0x004E91F0u)(self);
    g_p1SubCycles[P1_4E91F0] += rdtscNow() - c0; g_p1SubCalls[P1_4E91F0]++;
}
void __fastcall Hook_P1_4EEC90_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(0x004EEC90u)(self);
    g_p1SubCycles[P1_4EEC90] += rdtscNow() - c0; g_p1SubCalls[P1_4EEC90]++;
}
void __fastcall Hook_P1_4DF4A0_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(0x004DF4A0u)(self);
    g_p1SubCycles[P1_4DF4A0] += rdtscNow() - c0; g_p1SubCalls[P1_4DF4A0]++;
}
void __fastcall Hook_P1_4F23E0_XRay(void* self, void*, void* msg, uint32_t flag) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*, void*, uint32_t)>(0x004F23E0u)(self, msg, flag);
    g_p1SubCycles[P1_4F23E0] += rdtscNow() - c0; g_p1SubCalls[P1_4F23E0]++;
}
template<int SubIdx>
void __fastcall Hook_P1_Vfn14_XRay(void* self, void*) {
    uintptr_t fn = *reinterpret_cast<const uintptr_t*>(*reinterpret_cast<const uintptr_t*>(self) + 0x14);
    g_p1SubFns[SubIdx - P1_VCE2FD0] = fn;
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(fn)(self);
    g_p1SubCycles[SubIdx] += rdtscNow() - c0; g_p1SubCalls[SubIdx]++;
}

inline void recordStateStat(AiStateStat* arr, uint32_t& cnt, uintptr_t vt, uint32_t id, uint64_t dt) {
    for (uint32_t i = 0; i < cnt; ++i) {
        if (arr[i].vtable == vt && arr[i].stateId == id) {
            arr[i].calls++;
            arr[i].cycles += dt;
            return;
        }
    }
    if (cnt < MAX_AISTATE_STATS) {
        arr[cnt++] = AiStateStat{vt, id, 1u, dt};
    }
}

inline void recordNuggetStat(uintptr_t vt, uintptr_t fn, uint64_t dt) {
    for (uint32_t i = 0; i < g_nuggetStatCount; ++i) {
        if (g_nuggetStats[i].vtable == vt && g_nuggetStats[i].fn == fn) {
            g_nuggetStats[i].calls++;
            g_nuggetStats[i].cycles += dt;
            if (dt > g_nuggetStats[i].maxCycles) g_nuggetStats[i].maxCycles = dt;
            return;
        }
    }
    if (g_nuggetStatCount < MAX_NUGGET_STATS) {
        g_nuggetStats[g_nuggetStatCount++] = NuggetVtableStat{vt, fn, 1u, dt, dt};
    }
}

void __fastcall Hook_NuggetPos_XRay(void* nugget, void*, void* info) {
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(nugget);
    uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt + 0x20);
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*, void*)>(fn)(nugget, info);
    recordNuggetStat(vt, fn, rdtscNow() - c0);
}

void __fastcall Hook_NuggetObj_XRay(void* nugget, void*, void* info) {
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(nugget);
    uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt + 0x1C);
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*, void*)>(fn)(nugget, info);
    recordNuggetStat(vt, fn, rdtscNow() - c0);
}

void __fastcall Hook_7A9_6EF5A0_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(0x006EF5A0u)(self);
    g_aiuCycles[AIU_7A9_6EF5A0] += rdtscNow() - c0; g_aiuCalls[AIU_7A9_6EF5A0]++;
}
int __fastcall Hook_7A9_SMUpd_XRay(void* sm, void*) {
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(sm);
    uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt + 0x10);
    uintptr_t curSt = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(sm) + 4);
    uintptr_t stVt  = curSt ? *reinterpret_cast<uintptr_t*>(curSt) : 0;
    uint32_t  stId  = curSt ? *reinterpret_cast<uint32_t*>(curSt + 4) : 0xFFFFFFFFu;
    uintptr_t subVt = 0;
    uint32_t  subId = 0xFFFFFFFFu;
    uintptr_t l3Vt  = 0;
    uint32_t  l3Id  = 0xFFFFFFFFu;
    if (curSt && (stVt == 0x00C54850u || stVt == 0x00C540E8u)) {
        uintptr_t subSM = *reinterpret_cast<uintptr_t*>(curSt + 0x20);
        uintptr_t subSt = subSM ? *reinterpret_cast<uintptr_t*>(subSM + 4) : 0;
        if (subSt) {
            subVt = *reinterpret_cast<uintptr_t*>(subSt);
            subId = *reinterpret_cast<uint32_t*>(subSt + 4);
            if (subVt == 0x00C55598u || subVt == 0x00C541C8u) {
                uintptr_t l3SM = *reinterpret_cast<uintptr_t*>(subSt + 0x20);
                uintptr_t l3St = l3SM ? *reinterpret_cast<uintptr_t*>(l3SM + 4) : 0;
                if (l3St) {
                    l3Vt = *reinterpret_cast<uintptr_t*>(l3St);
                    l3Id = *reinterpret_cast<uint32_t*>(l3St + 4);
                }
            }
        }
    }
    uint64_t c0 = rdtscNow();
    int r = reinterpret_cast<int(__thiscall*)(void*)>(fn)(sm);
    uint64_t dt = rdtscNow() - c0;
    g_aiuCycles[AIU_7A9_SMUPD] += dt; g_aiuCalls[AIU_7A9_SMUPD]++;
    recordStateStat(g_aiStateStats, g_aiStateStatCount, stVt, stId, dt);
    if (subVt) recordStateStat(g_aiSubStateStats, g_aiSubStateStatCount, subVt, subId, dt);
    if (l3Vt)  recordStateStat(g_aiL3StateStats,  g_aiL3StateStatCount,  l3Vt,  l3Id,  dt);
    return r;
}
int __fastcall Hook_7A9_Vfn2A0_XRay(void* ai, void*) {
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(ai);
    uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt + 0x2A0);
    uint64_t c0 = rdtscNow();
    int r = reinterpret_cast<int(__thiscall*)(void*)>(fn)(ai);
    g_aiuCycles[AIU_7A9_VFN2A0] += rdtscNow() - c0; g_aiuCalls[AIU_7A9_VFN2A0]++;
    return r;
}
void __fastcall Hook_WS_838150_XRay(void* self, void*) {
    uintptr_t tSM = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 0x60);
    uintptr_t tSt = tSM ? *reinterpret_cast<uintptr_t*>(tSM + 4) : 0;
    uintptr_t tVt = tSt ? *reinterpret_cast<uintptr_t*>(tSt) : 0;
    uint32_t  tId = tSt ? *reinterpret_cast<uint32_t*>(tSt + 4) : 0xFFFFFFFFu;
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(0x00838150u)(self);
    uint64_t dt = rdtscNow() - c0;
    g_aiuCycles[AIU_WS_838150] += dt; g_aiuCalls[AIU_WS_838150]++;
    recordStateStat(g_turretStateStats, g_turretStateStatCount, tVt, tId, dt);
}
uint8_t __fastcall Hook_WS_7768A0_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__thiscall*)(void*)>(0x007768A0u)(self);
    g_aiuCycles[AIU_WS_7768A0] += rdtscNow() - c0; g_aiuCalls[AIU_WS_7768A0]++;
    return r;
}
uint8_t __fastcall Hook_WS_75A070_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__thiscall*)(void*)>(0x0075A070u)(self);
    g_aiuCycles[AIU_WS_75A070] += rdtscNow() - c0; g_aiuCalls[AIU_WS_75A070]++;
    return r;
}
void __fastcall Hook_WS_79B8D0_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*)>(0x0079B8D0u)(self);
    g_aiuCycles[AIU_WS_79B8D0] += rdtscNow() - c0; g_aiuCalls[AIU_WS_79B8D0]++;
}
void* __fastcall Hook_WS_78B5F0_XRay(void* self, void*) {
    uint64_t c0 = rdtscNow();
    void* r = reinterpret_cast<void*(__thiscall*)(void*)>(0x0078B5F0u)(self);
    g_aiuCycles[AIU_WS_78B5F0] += rdtscNow() - c0; g_aiuCalls[AIU_WS_78B5F0]++;
    return r;
}
uint8_t __fastcall Hook_WS_759DF0_XRay(void* self, void*, void* weap) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x00759DF0u)(self, weap);
    g_aiuCycles[AIU_WS_759DF0] += rdtscNow() - c0; g_aiuCalls[AIU_WS_759DF0]++;
    return r;
}


void __fastcall Hook_AIU_7560C0(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<FnVoidThiscall>(0x007560C0u)(self);
    g_aiuCycles[AIU_7560C0] += rdtscNow() - c0;
    g_aiuCalls[AIU_7560C0]++;
}
void __fastcall Hook_AIU_7558B0(void* self, void*, void* obj) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<FnPtrThiscall>(0x007558B0u)(self, obj);
    g_aiuCycles[AIU_7558B0] += rdtscNow() - c0;
    g_aiuCalls[AIU_7558B0]++;
}
void __fastcall Hook_AIU_837E90(void* self, void*, uint32_t fBits) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<void(__thiscall*)(void*, uint32_t)>(0x00837E90u)(self, fBits);
    g_aiuCycles[AIU_837E90] += rdtscNow() - c0;
    g_aiuCalls[AIU_837E90]++;
}
uint32_t __fastcall Hook_AIU_4E8BF0(void* self, void*, uint32_t id) {
    uint64_t c0 = rdtscNow();
    uint32_t r = reinterpret_cast<FnU32_1>(0x004E8BF0u)(self, id);
    g_aiuCycles[AIU_4E8BF0] += rdtscNow() - c0;
    g_aiuCalls[AIU_4E8BF0]++;
    return r;
}
uint8_t __fastcall Hook_AIU_830320(void* self, void*, void* a1, void* a2) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__thiscall*)(void*, void*, void*)>(0x00830320u)(self, a1, a2);
    g_aiuCycles[AIU_830320] += rdtscNow() - c0;
    g_aiuCalls[AIU_830320]++;
    return r;
}
uint32_t __fastcall Hook_AIU_7A9870(void* self, void*) {
    uint64_t c0 = rdtscNow();
    uint32_t r = reinterpret_cast<FnU32_0>(0x007A9870u)(self);
    g_aiuCycles[AIU_7A9870] += rdtscNow() - c0;
    g_aiuCalls[AIU_7A9870]++;
    return r;
}
void __fastcall Hook_AIU_73AEA0(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<FnVoidThiscall>(0x0073AEA0u)(self);
    g_aiuCycles[AIU_73AEA0] += rdtscNow() - c0;
    g_aiuCalls[AIU_73AEA0]++;
}
uint32_t __fastcall Hook_AIU_7215B0(void* self, void*) {
    uint64_t c0 = rdtscNow();
    uint32_t r = reinterpret_cast<FnU32_0>(0x007215B0u)(self);
    g_aiuCycles[AIU_7215B0] += rdtscNow() - c0;
    g_aiuCalls[AIU_7215B0]++;
    return r;
}
uint8_t __cdecl Hook_AIU_69D240(void* obj, void* gp, uint32_t fl) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__cdecl*)(void*, void*, uint32_t)>(0x0069D240u)(obj, gp, fl);
    g_aiuCycles[AIU_69D240] += rdtscNow() - c0;
    g_aiuCalls[AIU_69D240]++;
    return r;
}
uint8_t __cdecl Hook_XRay_69C160(void* obj, void* ctx) {
    uint64_t c0 = rdtscNow();
    uint8_t r = reinterpret_cast<uint8_t(__cdecl*)(void*, void*)>(0x0069C160u)(obj, ctx);
    g_aiuCycles[AIU_69C160] += rdtscNow() - c0;
    g_aiuCalls[AIU_69C160]++;
    return r;
}
void __fastcall Hook_S1_8A71E0(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<FnVoidThiscall>(0x008A71E0u)(self);
    g_aiuCycles[AIU_S1_8A71E0] += rdtscNow() - c0;
    g_aiuCalls[AIU_S1_8A71E0]++;
}
void __fastcall Hook_S1_8D3D50(void* self, void*) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<FnVoidThiscall>(0x008D3D50u)(self);
    g_aiuCycles[AIU_S1_8D3D50] += rdtscNow() - c0;
    g_aiuCalls[AIU_S1_8D3D50]++;
}
void __fastcall Hook_S1_8C95A0(void* self, void*) {
    uint64_t c0 = rdtscNow();
    uint8_t active14 = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(self) + 0x14);
    uint8_t fl30 = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(self) + 0x30);
    uint8_t fl41 = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(self) + 0x41);
    if (fl30 == 0 && fl41 != 0 && active14 != 0) {
        uintptr_t vt = *reinterpret_cast<uintptr_t*>(self);
        g_strat8C9Vfn2C = *reinterpret_cast<uintptr_t*>(vt + 0x2C);
        uint64_t cv0 = rdtscNow();
        reinterpret_cast<FnVoidThiscall>(g_strat8C9Vfn2C)(self);
        g_aiuCycles[AIU_S1_VFN2C] += rdtscNow() - cv0;
        g_aiuCalls[AIU_S1_VFN2C]++;

        uintptr_t gl = *reinterpret_cast<uintptr_t*>(ra3::PTR_TheGameLogic);
        uint32_t nextF = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(self) + 0x4C);
        uint32_t curF  = *reinterpret_cast<uint32_t*>(gl + 0x50);
        if (nextF <= curF) {
            uint64_t cr0 = rdtscNow();
            reinterpret_cast<FnVoidThiscall>(0x008C9290u)(self);
            g_aiuCycles[AIU_S1_8C9290] += rdtscNow() - cr0;
            g_aiuCalls[AIU_S1_8C9290]++;
        }
    } else {
        reinterpret_cast<FnVoidThiscall>(0x008C95A0u)(self);
    }
    g_aiuCycles[AIU_S1_8C95A0] += rdtscNow() - c0;
    g_aiuCalls[AIU_S1_8C95A0]++;
}
void __fastcall Hook_S1_8D0390(void* self, void*, void* a1) {
    uint64_t c0 = rdtscNow();
    reinterpret_cast<FnPtrThiscall>(0x008D0390u)(self, a1);
    g_aiuCycles[AIU_S1_8D0390] += rdtscNow() - c0;
    g_aiuCalls[AIU_S1_8D0390]++;
}



uint8_t __fastcall Hook_ObjColl_TestNarrow(void* self, void*, void* otherObj, void* pt, void* norm) {
    int64_t t0 = qpcNow();
    uint8_t r = g_origObjCollTest(self, otherObj, pt, norm);
    recordSample(B_COLL_S3_TEST_MT, qpcNow() - t0);
    return r;
}

void __fastcall Hook_ObjColl_OnCollide(void* self, void*, void* otherObj, void* pt, void* norm) {
    int64_t t0 = qpcNow();
    // Exact mirror of 0x006FD190 with per-CollideModule RDTSC profiling!
    auto* base = reinterpret_cast<uintptr_t*>(self);
    uint32_t otherFlags = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(otherObj) + 0x80);
    if (((otherFlags >> 4) & 1u) == 0) {
        uintptr_t begin = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 0x2A0);
        uintptr_t end   = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 0x2A4);
        size_t count = (end > begin) ? ((end - begin) >> 2) : 0;
        for (size_t i = 0; i < count; ++i) {
            uint32_t selfFlags = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(self) + 0x0C);
            if (((selfFlags >> 4) & 1u) != 0) break;
            auto* mods = *reinterpret_cast<void***>(reinterpret_cast<uintptr_t>(self) + 0x2A0);
            void* mod = mods[i];
            uintptr_t vt = *reinterpret_cast<uintptr_t*>(mod);
            uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt);
            uint64_t c0 = rdtscNow();
            reinterpret_cast<FnObjOnCollide>(fn)(mod, otherObj, pt, norm);
            uint64_t c1 = rdtscNow();
            recordCollModSample(vt, fn, c1 - c0);
        }
    }
    (void)base;
    recordSample(B_COLL_S3_ONCOLLIDE, qpcNow() - t0);
}

void __fastcall Hook_DisplayUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origDisplayUpdate(self);
    recordSample(B_DISPLAY, qpcNow() - t0);
}
void __fastcall Hook_GameClientUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origGameClientUpdate(self);
    recordSample(B_GAME_CLIENT, qpcNow() - t0);
}
void __fastcall Hook_AptPlayerUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origAptPlayerUpdate(self);
    recordSample(B_APT_PLAYER, qpcNow() - t0);
}
void __fastcall Hook_AudioUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origAudioUpdate(self);
    recordSample(B_AUDIO, qpcNow() - t0);
}

void tryInstallRuntimeSingletonHooks() {
    if (g_runtimeHooksInstalled) return;
    auto hookObj = [](uintptr_t globalPtrAddr, size_t vtOff, void* hookFn, FnVoidThiscall* outOrig, const char* name) {
        if (*outOrig) return;
        uintptr_t obj = 0, vt = 0;
        if (!safeReadPtr(globalPtrAddr, &obj) || !obj) return;
        if (!safeReadPtr(obj, &vt)) return;
        if (vt < 0x00B00000u || vt > 0x00D00000u) return;
        uintptr_t orig = 0;
        if (patchVtableSlot(vt + vtOff, 0, reinterpret_cast<uintptr_t>(hookFn), &orig)) {
            *outOrig = reinterpret_cast<FnVoidThiscall>(orig);
            if (g_logFile) {
                fprintf(g_logFile, "[HOOK] Runtime vtable %-18s slot=0x%08X orig=0x%08X\n",
                        name, static_cast<unsigned>(vt + vtOff), static_cast<unsigned>(orig));
                fflush(g_logFile);
            }
        }
    };

    hookObj(ra3::PTR_TheDisplay,    ra3::VTOFF_Display_Update,   reinterpret_cast<void*>(&Hook_DisplayUpdate),    &g_origDisplayUpdate,    "Display::update");
    hookObj(ra3::PTR_TheGameClient, ra3::VTOFF_Subsystem_Update, reinterpret_cast<void*>(&Hook_GameClientUpdate), &g_origGameClientUpdate, "GameClient::update");
    hookObj(ra3::PTR_TheAptPlayer,  ra3::VTOFF_Subsystem_Update, reinterpret_cast<void*>(&Hook_AptPlayerUpdate),  &g_origAptPlayerUpdate,  "AptPlayer::update");
    hookObj(ra3::PTR_TheAudio,      ra3::VTOFF_Subsystem_Update, reinterpret_cast<void*>(&Hook_AudioUpdate),      &g_origAudioUpdate,      "Audio::update");

    if (g_origDisplayUpdate && g_origGameClientUpdate && g_origAptPlayerUpdate && g_origAudioUpdate) {
        g_runtimeHooksInstalled = true;
    }
}

void flushProfilerReport(int64_t nowQpc, uint64_t nowRdtsc) {
    double windowMs = (nowQpc - g_windowStartQpc) * g_qpcToMs;
    if (windowMs < 2000.0) return;

    uint64_t dCycles = nowRdtsc - g_windowStartRdtsc;
    if (dCycles > 0) {
        g_rdtscToMs = windowMs / static_cast<double>(dCycles);
        g_cumRdtscCycles += dCycles;
        g_cumWallMs += windowMs;
    }

    uint32_t curSimFrame = readSimFrame();
    uint32_t dSimFrames = (curSimFrame >= g_windowStartSimFrame) ? (curSimFrame - g_windowStartSimFrame) : 0;
    double renderFps = g_stats[B_GAME_ENGINE].calls / (windowMs / 1000.0);
    double simHz     = dSimFrames / (windowMs / 1000.0);
    g_lastRenderFps  = renderFps;
    updateWindowTitleHud();

    uint32_t modCounts[4]{};
    readUpdateModuleCounts(modCounts);
    uint32_t totalMods = modCounts[0] + modCounts[1] + modCounts[2] + modCounts[3];

    int64_t mtWorkTicks = g_mtWorkerTotalTicks.exchange(0, std::memory_order_relaxed);
    uint32_t mtDisp     = g_mtDispatches.exchange(0, std::memory_order_relaxed);
    uint32_t mtItems    = g_mtItemsExecuted.exchange(0, std::memory_order_relaxed);

    g_reportIndex++;

    if (g_logFile) {
        fprintf(g_logFile,
                "\n================ [RA3Revo Phase4 #%u | %.2fs] ================\n"
                "RenderFPS: %5.1f | SimHz: %5.1f (frame=%u, +%u) | UpdMods: %u [%u/%u/%u/%u]\n"
                "Controls: [F7_PathUnlock=%s] [F8_MultiCore(%uW)=%s] [F9_Core0Aff=%s] | TeamSSE2Skip=%u/%u | SquadGrpOpt=%llu/%llu\n"
                "%-30s %7s %8s %8s %7s\n",
                g_reportIndex, windowMs / 1000.0,
                renderFps, simHz, curSimFrame, dSimFrames,
                totalMods, modCounts[0], modCounts[1], modCounts[2], modCounts[3],
                g_pathUnlockEnabled.load() ? "ON" : "OFF",
                g_pool.workerCount(), g_multiCoreEnabled.load() ? "ON" : "OFF",
                g_affinityEnabled.load() ? "ON" : "OFF",
                g_teamFastSkipped, g_teamFastSkipped + g_teamFullRan,
                static_cast<unsigned long long>(g_squad70CAC0FastHits),
                static_cast<unsigned long long>(g_squad70CAC0FastHits + g_squad70CAC0FullRuns),
                "Subsystem", "Calls", "Avg(ms)", "Max(ms)", "%Wall");
        g_squad70CAC0FastHits = 0;
        g_squad70CAC0FullRuns = 0;

        for (int i = 0; i < B_COUNT; ++i) {
            const BucketStats& s = g_stats[i];
            if (s.calls == 0 && i >= B_LOGIC_TOTAL) continue;
            double totalMs = s.ticks * g_qpcToMs;
            double avgMs   = s.calls ? (totalMs / s.calls) : 0.0;
            double maxMs   = s.maxTicks * g_qpcToMs;
            double pctWall = (totalMs / windowMs) * 100.0;
            if (i >= B_PL_AIPLAYER_UPD && pctWall < 0.05 && maxMs < 0.5) continue;
            fprintf(g_logFile, "%-30s %7u %8.3f %8.3f %6.2f%%\n",
                    kBucketNames[i], s.calls, avgMs, maxMs, pctWall);
        }

        if (mtDisp > 0) {
            double mtWallMs = g_stats[B_AI_PREPASS_MT_WALL].ticks * g_qpcToMs;
            double mtCpuMs  = mtWorkTicks * g_qpcToMs;
            double speedup  = (mtWallMs > 0.001) ? (mtCpuMs / mtWallMs) : 1.0;
            fprintf(g_logFile, "MT-Pool: disp=%u items=%u | Wall=%.2fms vs CoreCPU=%.2fms (%.2fx) | FPU=0x%04X MXCSR=0x%04X\n",
                    mtDisp, mtItems, mtWallMs, mtCpuMs, speedup,
                    static_cast<unsigned>(g_pool.mainFpuCw()), static_cast<unsigned>(g_pool.mainMxcsr()));
        }

        if (g_pathQ.samples > 0) {
            fprintf(g_logFile, "PathQ: Q1(avg/max)=%.1f/%u | Q2_Repath(avg/max)=%.1f/%u | Cells/tick=%.1f/%u | Cap=%u | Q2Cap=%u\n",
                    static_cast<double>(g_pathQ.q1Sum) / g_pathQ.samples, g_pathQ.q1Max,
                    static_cast<double>(g_pathQ.q2Sum) / g_pathQ.samples, g_pathQ.q2Max,
                    static_cast<double>(g_pathQ.doneSum) / g_pathQ.samples, g_pathQ.doneMax,
                    g_pathQ.lastCap, g_pathUnlockEnabled.load() ? 32u : 2u);
        }

        if (dSimFrames > 0) {
            std::vector<int> pIdx;
            for (int i = 0; i < 20; ++i) {
                if (g_playerStats[i].ticks > 0) pIdx.push_back(i);
            }
            std::sort(pIdx.begin(), pIdx.end(), [](int a, int b) {
                return g_playerStats[a].ticks > g_playerStats[b].ticks;
            });
            if (!pIdx.empty()) {
                fprintf(g_logFile, "Top Players: ");
                int show = (static_cast<int>(pIdx.size()) < 6) ? static_cast<int>(pIdx.size()) : 6;
                for (int k = 0; k < show; ++k) {
                    int idx = pIdx[k];
                    double ms = g_playerStats[idx].ticks * g_qpcToMs;
                    double mx = g_playerStats[idx].maxTicks * g_qpcToMs;
                    const char* nm = g_playerStats[idx].name[0] ? g_playerStats[idx].name : "?";
                    fprintf(g_logFile, "P%d(%s)=%.2f%%(%.1fms) ", idx, nm, (ms / windowMs) * 100.0, mx);
                }
                fprintf(g_logFile, "\n");
            }

            std::vector<const ModVtableStat*> mods;
            mods.reserve(128);
            uint64_t totalModCycles = 0;
            for (size_t i = 0; i < MOD_HT_SIZE; ++i) {
                if (g_modStats[i].vtable != 0 && g_modStats[i].calls > 0) {
                    mods.push_back(&g_modStats[i]);
                    totalModCycles += g_modStats[i].cycles;
                }
            }
            std::sort(mods.begin(), mods.end(), [](const ModVtableStat* a, const ModVtableStat* b) {
                return a->cycles > b->cycles;
            });
            if (!mods.empty()) {
                double totMs = totalModCycles * g_rdtscToMs;
                fprintf(g_logFile, "Top-5 UpdateMods (total=%.2f%% Wall, %zu classes):\n",
                        (totMs / windowMs) * 100.0, mods.size());
                int show = (static_cast<int>(mods.size()) < 5) ? static_cast<int>(mods.size()) : 5;
                for (int k = 0; k < show; ++k) {
                    const auto* m = mods[k];
                    double mMs = m->cycles * g_rdtscToMs;
                    double avgUs = (mMs * 1000.0) / m->calls;
                    double maxUs = m->maxCycles * g_rdtscToMs * 1000.0;
                    fprintf(g_logFile, "  #%02d vt=0x%08X fn=0x%08X calls=%7u avg=%6.1fus max=%7.1fus %5.2f%%\n",
                            k + 1, static_cast<unsigned>(m->vtable), static_cast<unsigned>(m->fn),
                            m->calls, avgUs, maxUs, (mMs / windowMs) * 100.0);
                }
            }
        }
        if (g_heurStatCount > 0) {
            // Print Top-5 AIBuildState::evalScore heuristics
            HeurStat* sorted[MAX_HEUR_STATS];
            for (uint32_t i = 0; i < g_heurStatCount; ++i) sorted[i] = &g_heurStats[i];
            std::sort(sorted, sorted + g_heurStatCount, [](const HeurStat* a, const HeurStat* b) {
                return a->totalQpc > b->totalQpc;
            });
            fprintf(g_logFile, "BldState-Heur Top-5 (PwrAdvHit=%llu/%llu, HasObjMemo=%llu/%llu, BldGridMemo=%llu/%llu): ",
                    static_cast<unsigned long long>(g_pwrAdvHits),
                    static_cast<unsigned long long>(g_pwrAdvHits + g_pwrAdvMisses),
                    static_cast<unsigned long long>(g_hasObjMemoHits),
                    static_cast<unsigned long long>(g_hasObjCalls),
                    static_cast<unsigned long long>(g_bgMemoHits),
                    static_cast<unsigned long long>(g_bgMemoHits + g_bgMemoMisses));
            uint32_t show = g_heurStatCount < 5u ? g_heurStatCount : 5u;
            for (uint32_t i = 0; i < show; ++i) {
                double totMs = (static_cast<double>(sorted[i]->totalQpc) * 1000.0) / static_cast<double>(g_qpcFreq.QuadPart);
                double maxMs = (static_cast<double>(sorted[i]->maxQpc) * 1000.0) / static_cast<double>(g_qpcFreq.QuadPart);
                fprintf(g_logFile, "[fn=0x%08X n=%u tot=%.2fms max=%.2fms] ",
                        static_cast<unsigned>(sorted[i]->fn), sorted[i]->calls, totMs, maxMs);
            }
            fprintf(g_logFile, "\n");
            g_heurStatCount = 0;
            g_pwrAdvHits = 0;
            g_pwrAdvMisses = 0;
            g_hasObjMemoHits = 0;
            g_hasObjCalls = 0;
            g_bgMemoHits = 0;
            g_bgMemoMisses = 0;
        }
        if (g_xrayEnabled && (g_wsLoopCalls > 0 || g_wsTailCalls > 0)) {
            double lMs = (static_cast<double>(g_wsLoopQpc) * 1000.0) / static_cast<double>(g_qpcFreq.QuadPart);
            double tMs = (static_cast<double>(g_wsTailQpc) * 1000.0) / static_cast<double>(g_qpcFreq.QuadPart);
            fprintf(g_logFile, "WeapSet-XRay: Loop(vt=0x%08X fn=0x%08X n=%u tot=%.2fms %.2f%%) | Tail(vt=0x%08X fn=0x%08X n=%u tot=%.2fms %.2f%%)\n",
                    static_cast<unsigned>(g_wsLoopVt), static_cast<unsigned>(g_wsLoopFn), g_wsLoopCalls, lMs, (lMs / windowMs) * 100.0,
                    static_cast<unsigned>(g_wsTailVt), static_cast<unsigned>(g_wsTailFn), g_wsTailCalls, tMs, (tMs / windowMs) * 100.0);
            g_wsLoopQpc = 0; g_wsTailQpc = 0; g_wsLoopCalls = 0; g_wsTailCalls = 0;
        }
        if (g_xrayEnabled && g_nuggetStatCount > 0 && g_rdtscToMs > 0.0) {
            NuggetVtableStat* sorted[MAX_NUGGET_STATS];
            uint64_t totCyc = 0;
            for (uint32_t i = 0; i < g_nuggetStatCount; ++i) {
                sorted[i] = &g_nuggetStats[i];
                totCyc += g_nuggetStats[i].cycles;
            }
            std::sort(sorted, sorted + g_nuggetStatCount, [](const NuggetVtableStat* a, const NuggetVtableStat* b) {
                return a->cycles > b->cycles;
            });
            double totMs = totCyc * g_rdtscToMs;
            fprintf(g_logFile, "Nugget-XRay Top-5 (total=%.2f%% Wall, %u classes):\n",
                    (totMs / windowMs) * 100.0, g_nuggetStatCount);
            uint32_t show = g_nuggetStatCount < 5u ? g_nuggetStatCount : 5u;
            for (uint32_t k = 0; k < show; ++k) {
                const NuggetVtableStat* ns = sorted[k];
                double ms = ns->cycles * g_rdtscToMs;
                double avgUs = ns->calls ? ((ms * 1000.0) / ns->calls) : 0.0;
                double maxMs = ns->maxCycles * g_rdtscToMs;
                fprintf(g_logFile, "  N#%02u vt=0x%08X fn=0x%08X calls=%7u avg=%6.1fus max=%6.2fms %5.2f%%\n",
                        k + 1, static_cast<unsigned>(ns->vtable), static_cast<unsigned>(ns->fn),
                        ns->calls, avgUs, maxMs, (ms / windowMs) * 100.0);
            }
            g_nuggetStatCount = 0;
        }
        if (g_xrayEnabled && g_rdtscToMs > 0.0) {
            auto printStateTop = [&](const char* label, AiStateStat* arr, uint32_t& cnt) {
                if (cnt == 0) return;
                AiStateStat* sorted[MAX_AISTATE_STATS];
                for (uint32_t i = 0; i < cnt; ++i) sorted[i] = &arr[i];
                std::sort(sorted, sorted + cnt, [](const AiStateStat* a, const AiStateStat* b) {
                    return a->cycles > b->cycles;
                });
                fprintf(g_logFile, "%s (%u states): ", label, cnt);
                uint32_t show = cnt < 5u ? cnt : 5u;
                for (uint32_t k = 0; k < show; ++k) {
                    double ms = sorted[k]->cycles * g_rdtscToMs;
                    fprintf(g_logFile, "[id=%u vt=0x%08X n=%u %.2f%%(%.1fus)] ",
                            sorted[k]->stateId, static_cast<unsigned>(sorted[k]->vtable),
                            sorted[k]->calls, (ms / windowMs) * 100.0,
                            sorted[k]->calls ? (ms * 1000.0 / sorted[k]->calls) : 0.0);
                }
                fprintf(g_logFile, "\n");
                cnt = 0;
            };
            printStateTop("AIState-XRay Top-5", g_aiStateStats, g_aiStateStatCount);
            printStateTop("AIState33-Sub Top-5", g_aiSubStateStats, g_aiSubStateStatCount);
            printStateTop("AIState33-L3 Top-5", g_aiL3StateStats, g_aiL3StateStatCount);
            printStateTop("TurretState Top-5", g_turretStateStats, g_turretStateStatCount);
            if (g_thSubCalls[TH_835610] > 0 || g_thSubCalls[TH_TURRET_837E90] > 0) {
                fprintf(g_logFile, "TgtH-XRay: ");
                for (int k = 0; k < TH_COUNT; ++k) {
                    if (g_thSubCalls[k] == 0) continue;
                    double ms = g_thSubCycles[k] * g_rdtscToMs;
                    fprintf(g_logFile, "%s=%.2f%%(%.1fus/%u) ", kThSubNames[k], (ms / windowMs) * 100.0,
                            (ms * 1000.0) / g_thSubCalls[k], g_thSubCalls[k]);
                    g_thSubCycles[k] = 0; g_thSubCalls[k] = 0;
                }
                fprintf(g_logFile, "\n");
            }
            if (g_stateCondCount > 0) {
                StateCondStat* sorted[MAX_COND_STATS];
                uint64_t totCyc = 0;
                for (uint32_t i = 0; i < g_stateCondCount; ++i) {
                    sorted[i] = &g_stateCondStats[i];
                    totCyc += g_stateCondStats[i].cycles;
                }
                std::sort(sorted, sorted + g_stateCondCount, [](const StateCondStat* a, const StateCondStat* b) {
                    return a->cycles > b->cycles;
                });
                fprintf(g_logFile, "StateCond Top-8 (tot=%.2f%% Wall, %u fns):\n", (totCyc * g_rdtscToMs / windowMs) * 100.0, g_stateCondCount);
                uint32_t show = g_stateCondCount < 8u ? g_stateCondCount : 8u;
                for (uint32_t k = 0; k < show; ++k) {
                    double ms = sorted[k]->cycles * g_rdtscToMs;
                    fprintf(g_logFile, "  C#%02u fn=0x%08X calls=%7u true=%6u avg=%5.2fus %5.2f%%\n",
                            k + 1, static_cast<unsigned>(sorted[k]->fn), sorted[k]->calls, sorted[k]->trueCnt,
                            sorted[k]->calls ? (ms * 1000.0 / sorted[k]->calls) : 0.0, (ms / windowMs) * 100.0);
                }
                g_stateCondCount = 0;
            }
            bool anyP1 = false;
            for (int k = 0; k < P1_COUNT; ++k) if (g_p1SubCalls[k] > 0) anyP1 = true;
            if (anyP1) {
                fprintf(g_logFile, "LogicP1-XRay: ");
                for (int k = 0; k < P1_COUNT; ++k) {
                    double ms = g_p1SubCycles[k] * g_rdtscToMs;
                    if (k >= P1_VCE2FD0) {
                        fprintf(g_logFile, "%s(0x%08X)=%.2f%%(%.2fms/%u) ", kP1SubNames[k],
                                static_cast<unsigned>(g_p1SubFns[k - P1_VCE2FD0]), (ms / windowMs) * 100.0, ms, g_p1SubCalls[k]);
                    } else {
                        fprintf(g_logFile, "%s=%.2f%%(%.2fms/%u) ", kP1SubNames[k], (ms / windowMs) * 100.0, ms, g_p1SubCalls[k]);
                    }
                    g_p1SubCycles[k] = 0; g_p1SubCalls[k] = 0;
                }
                fprintf(g_logFile, "\n");
            }
            bool anyPf = false;
            for (int k = 0; k < PF_COUNT; ++k) if (g_pfSubCalls[k] > 0) anyPf = true;
            if (anyPf) {
                fprintf(g_logFile, "Pathfind-XRay: ");
                for (int k = 0; k < PF_COUNT; ++k) {
                    double ms = g_pfSubCycles[k] * g_rdtscToMs;
                    double mx = g_pfSubMax[k] * g_rdtscToMs;
                    fprintf(g_logFile, "%s=%.2f%%(%.2fms/%u,max=%.2f) ", kPfSubNames[k],
                            (ms / windowMs) * 100.0, ms, g_pfSubCalls[k], mx);
                    g_pfSubCycles[k] = 0; g_pfSubMax[k] = 0; g_pfSubCalls[k] = 0;
                }
                fprintf(g_logFile, "\n");
            }
            if (g_luaVmCalls > 0 || g_luaCall5ACalls > 0 || g_luaCTotalCalls > 0) {
                double pushMs = g_luaPushObjCycles * g_rdtscToMs;
                double c5aMs  = g_luaCall5ACycles  * g_rdtscToMs;
                double gcMs   = g_luaGcRunCycles   * g_rdtscToMs;
                double gcMx   = g_luaGcRunMax      * g_rdtscToMs;
                double vmMs   = g_luaVmExclCycles  * g_rdtscToMs;
                double cExMs  = g_luaCExclTotal    * g_rdtscToMs;
                fprintf(g_logFile, "LuaVM-XRay: PushObj56E7F0=%.2f%%(%.2fms/%u) Call5A=%.2f%%(%.2fms/%u,max=%.2f) GC=%.2f%%(%.2fms/%u/%u,max=%.2f) BytecodeExcl=%.2f%%(%.2fms/%u) CBindExcl=%.2f%%(%.2fms/%u)\n",
                        (pushMs / windowMs) * 100.0, pushMs, g_luaPushObjCalls,
                        (c5aMs  / windowMs) * 100.0, c5aMs,  g_luaCall5ACalls, g_luaCall5AMax * g_rdtscToMs,
                        (gcMs   / windowMs) * 100.0, gcMs,   g_luaGcRunCalls,  g_luaGcChkCalls, gcMx,
                        (vmMs   / windowMs) * 100.0, vmMs,   g_luaVmCalls,
                        (cExMs  / windowMs) * 100.0, cExMs,  g_luaCTotalCalls);
                if (g_luaCCount > 0) {
                    LuaCFnStat* sorted[MAX_LUA_C_STATS];
                    for (uint32_t i = 0; i < g_luaCCount; ++i) sorted[i] = &g_luaCStats[i];
                    std::sort(sorted, sorted + g_luaCCount, [](const LuaCFnStat* a, const LuaCFnStat* b) {
                        return a->exclCycles > b->exclCycles;
                    });
                    uint32_t show = g_luaCCount < 10u ? g_luaCCount : 10u;
                    fprintf(g_logFile, "LuaCBind Top-%u (%u fns):\n", show, g_luaCCount);
                    for (uint32_t k = 0; k < show; ++k) {
                        double ms = sorted[k]->exclCycles * g_rdtscToMs;
                        double mx = sorted[k]->maxCycles  * g_rdtscToMs;
                        char modName[64] = "unknown";
                        uintptr_t rva = sorted[k]->fn;
                        HMODULE hm = nullptr;
                        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<LPCSTR>(sorted[k]->fn), &hm) && hm) {
                            char pathBuf[MAX_PATH]{};
                            if (GetModuleFileNameA(hm, pathBuf, MAX_PATH) > 0) {
                                const char* slash = std::strrchr(pathBuf, '\\');
                                strncpy_s(modName, sizeof(modName), slash ? (slash + 1) : pathBuf, _TRUNCATE);
                            }
                            rva = sorted[k]->fn - reinterpret_cast<uintptr_t>(hm);
                        }
                        fprintf(g_logFile, "  L#%02u %-18s+0x%06X (0x%08X) calls=%6u avg=%6.2fus max=%5.2fms %5.2f%%\n",
                                k + 1, modName, static_cast<unsigned>(rva), static_cast<unsigned>(sorted[k]->fn),
                                sorted[k]->calls, sorted[k]->calls ? (ms * 1000.0 / sorted[k]->calls) : 0.0,
                                mx, (ms / windowMs) * 100.0);
                    }
                }
                g_luaPushObjCycles = 0; g_luaPushObjMax = 0; g_luaPushObjCalls = 0;
                g_luaCall5ACycles  = 0; g_luaCall5AMax  = 0; g_luaCall5ACalls  = 0;
                g_luaGcChkCycles   = 0; g_luaGcRunCycles = 0; g_luaGcRunMax = 0;
                g_luaGcChkCalls    = 0; g_luaGcRunCalls  = 0;
                g_luaVmExclCycles  = 0; g_luaVmMax       = 0; g_luaVmCalls      = 0;
                g_luaCExclTotal    = 0; g_luaCTotalCalls = 0; g_luaCCount = 0;
            }
        }
        if (g_verifyEnabled) {
            fprintf(g_logFile, "[VERIFY] TotalChecks=%llu | Mismatches=%llu | Benign470=%llu | (AiSkip=%llu, Dir786=%llu, Crush=%llu, Squad=%llu, Team=%llu, Stage1=%llu, P690680=%llu, P69C160=%llu, StratTgt=%llu, BldScore=%llu, PwrAdv=%llu, HasObj=%llu, BldGrid=%llu, FlagDiff=%llu, Locom=%llu, NugEvt=%llu, TgtFind=%llu, TgtSupp=%llu, MicroSens=%llu, StratCent=%llu)\n",
                    static_cast<unsigned long long>(g_verifyChecks),
                    static_cast<unsigned long long>(g_verifyMismatches),
                    static_cast<unsigned long long>(g_verifyBenign470),
                    static_cast<unsigned long long>(g_verifyAiSkipChk),
                    static_cast<unsigned long long>(g_verifyDir786Chk),
                    static_cast<unsigned long long>(g_verifyCrushChk),
                    static_cast<unsigned long long>(g_verifySquadChk),
                    static_cast<unsigned long long>(g_verifyTeamChk),
                    static_cast<unsigned long long>(g_verifyS1Chk),
                    static_cast<unsigned long long>(g_verify690680Chk),
                    static_cast<unsigned long long>(g_verify69C160Chk),
                    static_cast<unsigned long long>(g_verifyStratTgtChk),
                    static_cast<unsigned long long>(g_verifyBldScoreChk),
                    static_cast<unsigned long long>(g_verifyPwrAdvChk),
                    static_cast<unsigned long long>(g_verifyHasObjChk),
                    static_cast<unsigned long long>(g_verifyBldGridChk),
                    static_cast<unsigned long long>(g_verifyFlagDiffChk),
                    static_cast<unsigned long long>(g_verifyLocomChk),
                    static_cast<unsigned long long>(g_verifyNugEvtChk),
                    static_cast<unsigned long long>(g_verifyTgtFindChk),
                    static_cast<unsigned long long>(g_verifyTgtSuppChk),
                    static_cast<unsigned long long>(g_verifyMicroSensChk),
                    static_cast<unsigned long long>(g_verifyStratCentChk));
        }

        if (g_cumRdtscCycles > 0 && g_cumWallMs > 0.0) {
            double cumMsPerCyc = g_cumWallMs / static_cast<double>(g_cumRdtscCycles);
            fprintf(g_logFile, "[OPT-REUSE] CompSnap=%llu/%llu Snap0F=%llu/%llu SkirmComp=%llu/%llu P69CHandoff=%llu BldGridCallers=(8848B2:%llu,8C2FF8:%llu,memo:%llu) NugEvtFilter=(%llu/%llu)\n",
                    static_cast<unsigned long long>(g_reuseCompSnapHits),
                    static_cast<unsigned long long>(g_reuseCompSnapBuilds),
                    static_cast<unsigned long long>(g_reuse0FSnapHits),
                    static_cast<unsigned long long>(g_reuse0FSnapBuilds),
                    static_cast<unsigned long long>(g_reuseSkirmCompHits),
                    static_cast<unsigned long long>(g_reuseSkirmCompBuilds),
                    static_cast<unsigned long long>(g_reuse69CHandoffHits),
                    static_cast<unsigned long long>(g_reuseBgCaller8848B2),
                    static_cast<unsigned long long>(g_reuseBgCaller8C2FF8),
                    static_cast<unsigned long long>(g_reuseBgMemoHitsCum),
                    static_cast<unsigned long long>(g_nugEvtPassed),
                    static_cast<unsigned long long>(g_nugEvtRawTested));
            for (int k = 0; k < OF_COUNT; ++k) {
                const OptFuncStat& c = g_optFuncCum[k];
                double totMs = c.cycles * cumMsPerCyc;
                double avgUs = c.calls ? ((totMs * 1000.0) / static_cast<double>(c.calls)) : 0.0;
                double maxMs = c.maxCycles * cumMsPerCyc;
                fprintf(g_logFile, "[OPT-CUM] %-22s calls=%-8llu fast=%-8llu total_ms=%8.3f avg_us=%8.2f max_ms=%7.3f\n",
                        kOptFuncNames[k],
                        static_cast<unsigned long long>(c.calls),
                        static_cast<unsigned long long>(c.fastHits),
                        totMs, avgUs, maxMs);
            }
            std::memset(g_optFuncWin, 0, sizeof(g_optFuncWin));
        }

        if (g_xrayEnabled && g_rdtscToMs > 0.0) {
            fprintf(g_logFile, "AIUpd-XRay: ");
            for (int k = 0; k < AIU_COUNT; ++k) {
                if (g_aiuCalls[k] == 0) continue;
                double ms = g_aiuCycles[k] * g_rdtscToMs;
                double pct = (ms / windowMs) * 100.0;
                if (pct >= 0.10 || g_aiuCalls[k] > 500) {
                    fprintf(g_logFile, "%s=%.2f%%(%.1fus/%u) ", kAiuNames[k], pct, (ms * 1000.0) / g_aiuCalls[k], g_aiuCalls[k]);
                }
            }
            fprintf(g_logFile, "\nAIStratSubVts: +20=0x%08X +7C=0x%08X +A4=0x%08X Vfn2C=0x%08X | Dir786B=[1:%llu 2:%llu 3:%llu 4:%llu 5:%llu 6:%llu] B4Inl=%llu | 69CShort=%llu | OthBreak(Crush=%llu NonCrush=%llu HotFn=0x%08X)\n",
                    static_cast<unsigned>(g_stratSubVts[0]),
                    static_cast<unsigned>(g_stratSubVts[1]),
                    static_cast<unsigned>(g_stratSubVts[2]),
                    static_cast<unsigned>(g_strat8C9Vfn2C),
                    static_cast<unsigned long long>(g_dir786BlockCnt[1]),
                    static_cast<unsigned long long>(g_dir786BlockCnt[2]),
                    static_cast<unsigned long long>(g_dir786BlockCnt[3]),
                    static_cast<unsigned long long>(g_dir786BlockCnt[4]),
                    static_cast<unsigned long long>(g_dir786BlockCnt[5]),
                    static_cast<unsigned long long>(g_dir786BlockCnt[6]),
                    static_cast<unsigned long long>(g_s3B4InlineRan),
                    static_cast<unsigned long long>(g_p69C160ShortCut),
                    static_cast<unsigned long long>(g_s3CrushRan),
                    static_cast<unsigned long long>(g_s3NonCrushRan),
                    static_cast<unsigned>(g_s3HotOtherFn));
            std::memset(g_aiuCycles, 0, sizeof(g_aiuCycles));
            std::memset(g_aiuCalls, 0, sizeof(g_aiuCalls));
            g_s3CrushRan = 0;
            g_s3NonCrushRan = 0;
            g_s3B4InlineRan = 0;
            g_p69C160ShortCut = 0;
        }
        fflush(g_logFile);
    }

    if (g_collTel.samples > 0 && g_logFile) {
        uint64_t fOut = g_aiCollFilteredOut.exchange(0, std::memory_order_relaxed);
        uint64_t sSkp = g_aiCollSpecSkipped.exchange(0, std::memory_order_relaxed);
        uint64_t f1A9 = g_aiCollFlag1A9Skip.exchange(0, std::memory_order_relaxed);
        uint64_t dRan = g_aiCollDirectRan.exchange(0, std::memory_order_relaxed);
        uint64_t dFbk = g_aiCollDirtyFallback.exchange(0, std::memory_order_relaxed);
        uint64_t disp = g_aiCollDispatched.exchange(0, std::memory_order_relaxed);
        uint64_t cOut = g_crushFilteredOut.exchange(0, std::memory_order_relaxed);
        uint64_t r0 = g_aiMode1Reasons[0].exchange(0, std::memory_order_relaxed);
        uint64_t r1 = g_aiMode1Reasons[1].exchange(0, std::memory_order_relaxed);
        uint64_t r2 = g_aiMode1Reasons[2].exchange(0, std::memory_order_relaxed);
        uint64_t r3 = g_aiMode1Reasons[3].exchange(0, std::memory_order_relaxed);
        fprintf(g_logFile, "CollPairs: total=%.1f/%u | needNarrow=%.1f/%u | activeHit=%.1f/%u | AI_OnColl(MTskip=%llu, Spec=%llu, 1A9Skip=%llu, Dir786=%llu, DirtyRe=%llu, Full7B7=%llu) | CrushSkip=%llu | OthRan=%llu | GoalHit=%llu\n",
                static_cast<double>(g_collTel.totalPairsSum) / g_collTel.samples, g_collTel.totalPairsMax,
                static_cast<double>(g_collTel.needNarrowSum) / g_collTel.samples, g_collTel.needNarrowMax,
                static_cast<double>(g_collTel.state1Sum) / g_collTel.samples, g_collTel.state1Max,
                static_cast<unsigned long long>(fOut), static_cast<unsigned long long>(sSkp),
                static_cast<unsigned long long>(f1A9), static_cast<unsigned long long>(dRan),
                static_cast<unsigned long long>(dFbk), static_cast<unsigned long long>(disp),
                static_cast<unsigned long long>(cOut),
                static_cast<unsigned long long>(g_s3OtherModCalls),
                static_cast<unsigned long long>(g_b56PassCacheHit));
        std::memset(g_dirtySrc, 0, sizeof(g_dirtySrc));
        std::memset(g_dir786BlockCnt, 0, sizeof(g_dir786BlockCnt));
        g_s3OtherModCalls = 0;
        g_s3HotOtherFn = 0;
        g_b56PassCacheHit = 0;
        (void)r0; (void)r1; (void)r2; (void)r3;
    }

    if (g_logFile && g_rdtscToMs > 0.0) {
        std::vector<const ModVtableStat*> cmods;
        uint64_t totalCCycles = 0;
        for (size_t i = 0; i < MOD_HT_SIZE; ++i) {
            if (g_collModStats[i].vtable != 0 && g_collModStats[i].calls > 0) {
                cmods.push_back(&g_collModStats[i]);
                totalCCycles += g_collModStats[i].cycles;
            }
        }
        if (!cmods.empty()) {
            std::sort(cmods.begin(), cmods.end(), [](const ModVtableStat* a, const ModVtableStat* b) {
                return a->cycles > b->cycles;
            });
            double totalCMs = totalCCycles * g_rdtscToMs;
            fprintf(g_logFile, "Top-5 CollideMods (total=%.2f%% Wall, %zu classes):\n",
                    (totalCMs / windowMs) * 100.0, cmods.size());
            size_t topN = std::min<size_t>(5, cmods.size());
            for (size_t k = 0; k < topN; ++k) {
                const ModVtableStat* m = cmods[k];
                double mMs = m->cycles * g_rdtscToMs;
                double avgUs = (mMs * 1000.0) / m->calls;
                double maxUs = m->maxCycles * g_rdtscToMs * 1000.0;
                fprintf(g_logFile, "  C#%02d vt=0x%08X fn=0x%08X calls=%7u avg=%6.1fus max=%7.1fus %5.2f%%\n",
                        k + 1, static_cast<unsigned>(m->vtable), static_cast<unsigned>(m->fn),
                        m->calls, avgUs, maxUs, (mMs / windowMs) * 100.0);
            }
        }
        fflush(g_logFile);
    }

    if (g_csvFile) {
        fprintf(g_csvFile, "%u,%u,%.2f,%.2f,%u,%d,%d,%d,%u,%u,%u",
                g_reportIndex, curSimFrame, renderFps, simHz, totalMods,
                g_affinityEnabled.load() ? 1 : 0,
                g_pathUnlockEnabled.load() ? 1 : 0,
                g_multiCoreEnabled.load() ? 1 : 0,
                g_pathQ.q1Max, g_pathQ.q2Max, g_pathQ.doneMax);
        for (int i = 0; i < B_COUNT; ++i) {
            double pct = (g_stats[i].ticks * g_qpcToMs / windowMs) * 100.0;
            fprintf(g_csvFile, ",%.3f", pct);
        }
        fprintf(g_csvFile, "\n");
        fflush(g_csvFile);
    }

    std::memset(g_stats, 0, sizeof(g_stats));
    std::memset(g_modStats, 0, sizeof(g_modStats));
    std::memset(g_collModStats, 0, sizeof(g_collModStats));
    for (int i = 0; i < 20; ++i) {
        g_playerStats[i].ticks = 0;
        g_playerStats[i].maxTicks = 0;
        g_playerStats[i].calls = 0;
    }
    std::memset(&g_pathQ, 0, sizeof(g_pathQ));
    std::memset(&g_collTel, 0, sizeof(g_collTel));
    g_teamFastSkipped = 0;
    g_teamFullRan = 0;
    g_windowStartQpc = nowQpc;
    g_windowStartRdtsc = nowRdtsc;
    g_windowStartSimFrame = curSimFrame;
}

inline void updateWindowTitleHud() {
    HWND hwnd = getGameMainHwnd();
    if (!hwnd) return;
    char buf[160]{};
    const char* f7 = g_pathUnlockEnabled.load(std::memory_order_relaxed) ? "ON" : "OFF";
    const char* f8 = g_multiCoreEnabled.load(std::memory_order_relaxed) ? "ON" : "OFF";
    const char* f9 = g_affinityEnabled.load(std::memory_order_relaxed) ? "ON" : "OFF";
    if (g_autoAbvEnabled && g_abvState != ABV_IDLE) {
        const char* st = "WAIT";
        uint32_t curTarget = g_autoAbvSec;
        if (g_abvState == ABV_WARMUP) { st = "WARMUP"; curTarget = 4; }
        else if (g_abvState == ABV_OFF_1) st = "1/6 OFF#1";
        else if (g_abvState == ABV_ON_1)  st = "2/6 ON#1";
        else if (g_abvState == ABV_OFF_2) st = "3/6 OFF#2";
        else if (g_abvState == ABV_ON_2)  st = "4/6 ON#2";
        else if (g_abvState == ABV_OFF_3) st = "5/6 OFF#3";
        else if (g_abvState == ABV_VERIFY) st = "6/6 VERIFY";
        else if (g_abvState == ABV_DONE)  st = "DONE!";
        bool inTimed = (g_abvState >= ABV_OFF_1 && g_abvState <= ABV_VERIFY);
        double el = (g_abvPhaseStartQpc > 0 && inTimed)
            ? ((qpcNow() - g_abvPhaseStartQpc) * g_qpcToMs / 1000.0) : 0.0;
        if (inTimed) {
            std::snprintf(buf, sizeof(buf), "RA3Revo [AUTO %s %.0f/%us] | F7:%s F8:%s | %.1f FPS",
                          st, el, curTarget, f7, f8, g_lastRenderFps);
        } else {
            std::snprintf(buf, sizeof(buf), "RA3Revo [AUTO %s] | F7:%s F8:%s | %.1f FPS",
                          st, f7, f8, g_lastRenderFps);
        }
    } else {
        std::snprintf(buf, sizeof(buf), "Red Alert 3 | RA3Revo [F7:%s F8:%s F9:%s%s] | %.1f FPS",
                      f7, f8, f9, g_verifyEnabled ? " VERIFY" : "", g_lastRenderFps);
    }
    SetWindowTextA(hwnd, buf);
}

static void dumpAutoAbvPhase(const char* phaseName, int64_t nowQpc, uint64_t nowTsc, uint32_t curSimFrame) {
    if (!g_logFile) return;
    double wallMs = (nowQpc - g_abvPhaseStartQpc) * g_qpcToMs;
    uint64_t dTsc = (nowTsc > g_abvPhaseStartTsc) ? (nowTsc - g_abvPhaseStartTsc) : 1u;
    double msPerCyc = wallMs / static_cast<double>(dTsc);
    uint32_t dSim = (curSimFrame >= g_abvPhaseStartFrm) ? (curSimFrame - g_abvPhaseStartFrm) : 0u;
    double avgFps = (wallMs > 1.0) ? (g_abvPhaseRenderCnt / (wallMs / 1000.0)) : 0.0;
    double avgSim = (wallMs > 1.0) ? (dSim / (wallMs / 1000.0)) : 0.0;

    fprintf(g_logFile, "\n[AUTO-ABV-BEGIN] PHASE=%s\n", phaseName);
    fprintf(g_logFile, "[AUTO-ABV-SUMMARY] PHASE=%s SimFrames=%u AvgFPS=%.2f AvgSimHz=%.2f WallMs=%.1f FrameRange=%u..%u\n",
            phaseName, dSim, avgFps, avgSim, wallMs, g_abvPhaseStartFrm, curSimFrame);
    fprintf(g_logFile, "[OPT-REUSE] CompSnap=%llu/%llu Snap0F=%llu/%llu SkirmComp=%llu/%llu P69CHandoff=%llu BldGridCallers=(8848B2:%llu,8C2FF8:%llu,memo:%llu) NugEvtFilter=(%llu/%llu)\n",
            static_cast<unsigned long long>(g_reuseCompSnapHits),
            static_cast<unsigned long long>(g_reuseCompSnapBuilds),
            static_cast<unsigned long long>(g_reuse0FSnapHits),
            static_cast<unsigned long long>(g_reuse0FSnapBuilds),
            static_cast<unsigned long long>(g_reuseSkirmCompHits),
            static_cast<unsigned long long>(g_reuseSkirmCompBuilds),
            static_cast<unsigned long long>(g_reuse69CHandoffHits),
            static_cast<unsigned long long>(g_reuseBgCaller8848B2),
            static_cast<unsigned long long>(g_reuseBgCaller8C2FF8),
            static_cast<unsigned long long>(g_reuseBgMemoHitsCum),
            static_cast<unsigned long long>(g_nugEvtPassed),
            static_cast<unsigned long long>(g_nugEvtRawTested));
    for (int k = 0; k < OF_COUNT; ++k) {
        const OptFuncStat& c = g_optFuncCum[k];
        double totMs = c.cycles * msPerCyc;
        double avgUs = c.calls ? ((totMs * 1000.0) / static_cast<double>(c.calls)) : 0.0;
        double maxMs = c.maxCycles * msPerCyc;
        fprintf(g_logFile, "[OPT-CUM] %-22s calls=%-8llu fast=%-8llu total_ms=%8.3f avg_us=%8.2f max_ms=%7.3f\n",
                kOptFuncNames[k],
                static_cast<unsigned long long>(c.calls),
                static_cast<unsigned long long>(c.fastHits),
                totMs, avgUs, maxMs);
    }
    if (g_verifyEnabled) {
        fprintf(g_logFile, "[VERIFY] TotalChecks=%llu | Mismatches=%llu | Benign470=%llu | (AiSkip=%llu, Dir786=%llu, Crush=%llu, Squad=%llu, Team=%llu, Stage1=%llu, P690680=%llu, P69C160=%llu, StratTgt=%llu, BldScore=%llu, PwrAdv=%llu, HasObj=%llu, BldGrid=%llu, FlagDiff=%llu, Locom=%llu, NugEvt=%llu, TgtFind=%llu, TgtSupp=%llu, MicroSens=%llu, StratCent=%llu)\n",
                static_cast<unsigned long long>(g_verifyChecks),
                static_cast<unsigned long long>(g_verifyMismatches),
                static_cast<unsigned long long>(g_verifyBenign470),
                static_cast<unsigned long long>(g_verifyAiSkipChk),
                static_cast<unsigned long long>(g_verifyDir786Chk),
                static_cast<unsigned long long>(g_verifyCrushChk),
                static_cast<unsigned long long>(g_verifySquadChk),
                static_cast<unsigned long long>(g_verifyTeamChk),
                static_cast<unsigned long long>(g_verifyS1Chk),
                static_cast<unsigned long long>(g_verify690680Chk),
                static_cast<unsigned long long>(g_verify69C160Chk),
                static_cast<unsigned long long>(g_verifyStratTgtChk),
                static_cast<unsigned long long>(g_verifyBldScoreChk),
                static_cast<unsigned long long>(g_verifyPwrAdvChk),
                static_cast<unsigned long long>(g_verifyHasObjChk),
                static_cast<unsigned long long>(g_verifyBldGridChk),
                static_cast<unsigned long long>(g_verifyFlagDiffChk),
                static_cast<unsigned long long>(g_verifyLocomChk),
                static_cast<unsigned long long>(g_verifyNugEvtChk),
                static_cast<unsigned long long>(g_verifyTgtFindChk),
                static_cast<unsigned long long>(g_verifyTgtSuppChk),
                static_cast<unsigned long long>(g_verifyMicroSensChk),
                static_cast<unsigned long long>(g_verifyStratCentChk));
    }
    fprintf(g_logFile, "[AUTO-ABV-END] PHASE=%s\n\n", phaseName);
    fflush(g_logFile);
}



static void accumAbvSlice(AbvAccum& dst, int sliceIdx, const char* sliceName, int64_t nowQpc, uint64_t nowTsc, uint32_t curSimFrame) {
    double wallMs = (nowQpc - g_abvPhaseStartQpc) * g_qpcToMs;
    uint64_t dTsc = (nowTsc > g_abvPhaseStartTsc) ? (nowTsc - g_abvPhaseStartTsc) : 1u;
    uint32_t dSim = (curSimFrame >= g_abvPhaseStartFrm) ? (curSimFrame - g_abvPhaseStartFrm) : 0u;
    double avgFps = (wallMs > 1.0) ? (g_abvPhaseRenderCnt / (wallMs / 1000.0)) : 0.0;
    double avgSim = (wallMs > 1.0) ? (dSim / (wallMs / 1000.0)) : 0.0;
    double msTick = (dSim > 0) ? (wallMs / static_cast<double>(dSim)) : 0.0;

    if (dst.simFrames == 0 && dst.wallMs == 0.0) dst.firstFrm = g_abvPhaseStartFrm;
    dst.lastFrm       = curSimFrame;
    dst.wallMs       += wallMs;
    dst.tsc          += dTsc;
    dst.simFrames    += dSim;
    dst.renderFrames += g_abvPhaseRenderCnt;
    for (int k = 0; k < OF_COUNT; ++k) {
        dst.opt[k].calls    += g_optFuncCum[k].calls;
        dst.opt[k].fastHits += g_optFuncCum[k].fastHits;
        dst.opt[k].cycles   += g_optFuncCum[k].cycles;
        if (g_optFuncCum[k].maxCycles > dst.opt[k].maxCycles) dst.opt[k].maxCycles = g_optFuncCum[k].maxCycles;
    }
    dst.compHits   += g_reuseCompSnapHits;   dst.compBuilds += g_reuseCompSnapBuilds;
    dst.s0fHits    += g_reuse0FSnapHits;     dst.s0fBuilds  += g_reuse0FSnapBuilds;
    dst.skHits     += g_reuseSkirmCompHits;  dst.skBuilds   += g_reuseSkirmCompBuilds;
    dst.p69Hits    += g_reuse69CHandoffHits;
    dst.bg1        += g_reuseBgCaller8848B2; dst.bg2        += g_reuseBgCaller8C2FF8;
    dst.bgMemo     += g_reuseBgMemoHitsCum;
    dst.nugPass    += g_nugEvtPassed;        dst.nugRaw     += g_nugEvtRawTested;

    if (sliceIdx >= 0 && sliceIdx < 5) {
        g_abvSliceFps[sliceIdx]       = avgFps;
        g_abvSliceSimHz[sliceIdx]     = avgSim;
        g_abvSliceMsPerTick[sliceIdx] = msTick;
        g_abvSliceFrames[sliceIdx]    = dSim;
    }
    if (g_logFile) {
        fprintf(g_logFile, "[ABV-SLICE] SLICE=%-6s SimFrames=%3u AvgFPS=%6.2f AvgSimHz=%6.2f MsPerTick=%6.2f WallMs=%.1f FrameRange=%u..%u\n",
                sliceName, dSim, avgFps, avgSim, msTick, wallMs, g_abvPhaseStartFrm, curSimFrame);
        fflush(g_logFile);
    }
}

static void dumpAbvAccumPhase(const char* phaseName, const AbvAccum& acc) {
    if (!g_logFile) return;
    double msPerCyc = (acc.tsc > 0) ? (acc.wallMs / static_cast<double>(acc.tsc)) : 0.0;
    double avgFps   = (acc.wallMs > 1.0) ? (acc.renderFrames / (acc.wallMs / 1000.0)) : 0.0;
    double avgSim   = (acc.wallMs > 1.0) ? (acc.simFrames / (acc.wallMs / 1000.0)) : 0.0;

    fprintf(g_logFile, "\n[AUTO-ABV-BEGIN] PHASE=%s\n", phaseName);
    fprintf(g_logFile, "[AUTO-ABV-SUMMARY] PHASE=%s SimFrames=%u AvgFPS=%.2f AvgSimHz=%.2f WallMs=%.1f FrameRange=%u..%u\n",
            phaseName, acc.simFrames, avgFps, avgSim, acc.wallMs, acc.firstFrm, acc.lastFrm);
    fprintf(g_logFile, "[OPT-REUSE] CompSnap=%llu/%llu Snap0F=%llu/%llu SkirmComp=%llu/%llu P69CHandoff=%llu BldGridCallers=(8848B2:%llu,8C2FF8:%llu,memo:%llu) NugEvtFilter=(%llu/%llu)\n",
            static_cast<unsigned long long>(acc.compHits),
            static_cast<unsigned long long>(acc.compBuilds),
            static_cast<unsigned long long>(acc.s0fHits),
            static_cast<unsigned long long>(acc.s0fBuilds),
            static_cast<unsigned long long>(acc.skHits),
            static_cast<unsigned long long>(acc.skBuilds),
            static_cast<unsigned long long>(acc.p69Hits),
            static_cast<unsigned long long>(acc.bg1),
            static_cast<unsigned long long>(acc.bg2),
            static_cast<unsigned long long>(acc.bgMemo),
            static_cast<unsigned long long>(acc.nugPass),
            static_cast<unsigned long long>(acc.nugRaw));
    for (int k = 0; k < OF_COUNT; ++k) {
        const OptFuncStat& c = acc.opt[k];
        double totMs = c.cycles * msPerCyc;
        double avgUs = c.calls ? ((totMs * 1000.0) / static_cast<double>(c.calls)) : 0.0;
        double maxMs = c.maxCycles * msPerCyc;
        fprintf(g_logFile, "[OPT-CUM] %-22s calls=%-8llu fast=%-8llu total_ms=%8.3f avg_us=%8.2f max_ms=%7.3f\n",
                kOptFuncNames[k],
                static_cast<unsigned long long>(c.calls),
                static_cast<unsigned long long>(c.fastHits),
                totMs, avgUs, maxMs);
    }
    fprintf(g_logFile, "[AUTO-ABV-END] PHASE=%s\n\n", phaseName);
    fflush(g_logFile);
}

void stepAutoAbvStateMachine(int64_t nowQpc, uint64_t nowTsc) {
    if (!g_autoAbvEnabled || g_abvState == ABV_IDLE || g_abvState == ABV_DONE) return;
    uint32_t sf = readSimFrame();

    if (g_abvState == ABV_WAIT_SIM) {
        if (sf > 0) {
            if (g_abvInitFrame == 0) g_abvInitFrame = sf;
            else if (sf >= g_abvInitFrame + 3u) {
                g_abvState = ABV_WARMUP;
                g_abvPhaseStartQpc = nowQpc;
                g_abvPhaseStartTsc = nowTsc;
                g_abvPhaseStartFrm = sf;
                g_abvPhaseRenderCnt = 0;
                std::memset(&g_abvOffAcc, 0, sizeof(g_abvOffAcc));
                std::memset(&g_abvOnAcc,  0, sizeof(g_abvOnAcc));
                if (g_logFile) {
                    fprintf(g_logFile, "[AUTO-ABV] Simulation live (frame=%u). Warming up 4s before symmetric OFF1->ON1->OFF2->ON2->OFF3->VERIFY (%us each)...\n", sf, g_autoAbvSec);
                    fflush(g_logFile);
                }
                updateWindowTitleHud();
            }
        }
        return;
    }

    g_abvPhaseRenderCnt++;
    double elapsedSec = (nowQpc - g_abvPhaseStartQpc) * g_qpcToMs / 1000.0;
    double targetSec = (g_abvState == ABV_WARMUP) ? 4.0 : static_cast<double>(g_autoAbvSec);
    if (elapsedSec < targetSec) return;

    auto startNextSlice = [&](AutoAbvState nextState, bool f8On, bool verOn, uint32_t toneHz, const char* label) {
        g_multiCoreEnabled.store(f8On);
        g_verifyEnabled = verOn;
        if (verOn) resetVerifyCounters();
        clearAllRuntimeCaches();
        g_abvState = nextState;
        g_abvPhaseStartQpc = nowQpc;
        g_abvPhaseStartTsc = nowTsc;
        g_abvPhaseStartFrm = sf;
        g_abvPhaseRenderCnt = 0;
        if (toneHz) playToneAsync(toneHz, 65);
        if (g_logFile) {
            fprintf(g_logFile, "[AUTO-ABV] Starting %s (%us, frame=%u)\n", label, g_autoAbvSec, sf);
            fflush(g_logFile);
        }
        updateWindowTitleHud();
    };

    if (g_abvState == ABV_WARMUP) {
        startNextSlice(ABV_OFF_1, false, false, 660, "1/6 OFF#1 (F8=OFF)");
    } else if (g_abvState == ABV_OFF_1) {
        accumAbvSlice(g_abvOffAcc, 0, "OFF_1", nowQpc, nowTsc, sf);
        startNextSlice(ABV_ON_1, true, false, 1046, "2/6 ON#1  (F8=ON)");
    } else if (g_abvState == ABV_ON_1) {
        accumAbvSlice(g_abvOnAcc, 1, "ON_1", nowQpc, nowTsc, sf);
        startNextSlice(ABV_OFF_2, false, false, 660, "3/6 OFF#2 (F8=OFF)");
    } else if (g_abvState == ABV_OFF_2) {
        accumAbvSlice(g_abvOffAcc, 2, "OFF_2", nowQpc, nowTsc, sf);
        startNextSlice(ABV_ON_2, true, false, 1046, "4/6 ON#2  (F8=ON)");
    } else if (g_abvState == ABV_ON_2) {
        accumAbvSlice(g_abvOnAcc, 3, "ON_2", nowQpc, nowTsc, sf);
        startNextSlice(ABV_OFF_3, false, false, 660, "5/6 OFF#3 (F8=OFF)");
    } else if (g_abvState == ABV_OFF_3) {
        accumAbvSlice(g_abvOffAcc, 4, "OFF_3", nowQpc, nowTsc, sf);
        // Trapezoidal time-centroid-matched comparison (centroid = slice #2 for BOTH OFF and ON!)
        double offMsMatched  = 0.25 * (g_abvSliceMsPerTick[0] + 2.0 * g_abvSliceMsPerTick[2] + g_abvSliceMsPerTick[4]);
        double onMsMatched   = 0.50 * (g_abvSliceMsPerTick[1] + g_abvSliceMsPerTick[3]);
        double offFpsMatched = 0.25 * (g_abvSliceFps[0]       + 2.0 * g_abvSliceFps[2]       + g_abvSliceFps[4]);
        double onFpsMatched  = 0.50 * (g_abvSliceFps[1]       + g_abvSliceFps[3]);
        double tickSpeedup   = (onMsMatched > 0.01)  ? (offMsMatched / onMsMatched) : 1.0;
        double fpsSpeedup    = (offFpsMatched > 0.01) ? (onFpsMatched / offFpsMatched) : 1.0;
        if (g_logFile) {
            fprintf(g_logFile,
                    "\n[ABV-SANDWICH] CentroidMatched: OFF_FPS=%.2f -> ON_FPS=%.2f (%.3fx, %+.2f%%) | OFF_MsTick=%.2fms -> ON_MsTick=%.2fms (%.3fx, %+.2f%%)\n",
                    offFpsMatched, onFpsMatched, fpsSpeedup, (fpsSpeedup - 1.0) * 100.0,
                    offMsMatched, onMsMatched, tickSpeedup, (tickSpeedup - 1.0) * 100.0);
        }
        dumpAbvAccumPhase("OFF", g_abvOffAcc);
        dumpAbvAccumPhase("ON",  g_abvOnAcc);
        startNextSlice(ABV_VERIFY, true, true, 1318, "6/6 VERIFY (F8=ON + VERIFY=1)");
    } else if (g_abvState == ABV_VERIFY) {
        dumpAutoAbvPhase("VERIFY", nowQpc, nowTsc, sf);
        g_verifyEnabled = false;
        g_multiCoreEnabled.store(true);
        clearAllRuntimeCaches();
        g_abvState = ABV_DONE;
        playToneAsync(880, 80, 1175, 80, 1568, 160);
        if (g_logFile) {
            fprintf(g_logFile, "[AUTO-ABV] ALL 6 SLICES COMPLETE! Restored F8=ON (VERIFY=OFF).\n");
            fflush(g_logFile);
        }
        updateWindowTitleHud();
    }
}



void installProfilerHooks(PatchContext& ctx) {
    // AI / Player / Build sub-manager vtables (profiler timing)
    ctx.installVtable("AIPlayer::update",      ra3::VTSLOT_AIPlayer_Update,      ra3::FN_AIPlayer_Update,      reinterpret_cast<void*>(&Hook_AIPlayerUpdate),      &g_origAIPlayerUpdate);
    ctx.installVtable("AIBuildMgr::update",    ra3::VTSLOT_AIBuildMgr_Update,    ra3::FN_AIBuildMgr_Update,    reinterpret_cast<void*>(&Hook_AIBuildMgr_Update),    &g_origAIBuildMgrUpd);
    ctx.installVtable("AIStrategyMgr::update", ra3::VTSLOT_AIStrategyMgr_Update, ra3::FN_AIStrategyMgr_Update, reinterpret_cast<void*>(&Hook_AIStrategyMgr_Update), &g_origAIStrategyMgrUpd);
    ctx.installVtable("AIEconomyMgr::update",  ra3::VTSLOT_AIEconomyMgr_Update,  ra3::FN_AIEconomyMgr_Update,  reinterpret_cast<void*>(&Hook_AIEconomyMgr_Update),  &g_origAIEconomyMgrUpd);
    ctx.installVtable("AIEmergMgr::update",    ra3::VTSLOT_AIEmergMgr_Update,    ra3::FN_AIEmergMgr_Update,    reinterpret_cast<void*>(&Hook_AIEmergMgr_Update),    &g_origAIEmergMgrUpd);
    ctx.installVtable("AIBaseBuilder::update", 0x00C5F910u,                      0x008CCDC0u,                  reinterpret_cast<void*>(&Hook_AIBaseBuilder_Update), &g_origAIBaseBldrUpd);
    ctx.installVtable("AIUpgSci::update",      0x00C5F390u,                      0x008D8A10u,                  reinterpret_cast<void*>(&Hook_AIUpgSci_Update),      &g_origAIUpgSciUpd);
    ctx.installVtable("AIBuildState::update",  0x00C60324u,                      0x008899F0u,                  reinterpret_cast<void*>(&Hook_AIBuildState_Update),  &g_origAIBuildStateUpd);
    ctx.installVtable("AIBuildStruct::vfn5C",  0x00C60294u,                      0x008D7390u,                  reinterpret_cast<void*>(&Hook_AIBuildStruct5C),      &g_origAIBuildStruct5C);

    // UpdateModule RDTSC X-Ray & g_updModStep increment
    {
        const uint8_t exp[8] = {0x8B, 0x16, 0x8B, 0x02, 0x8B, 0xCE, 0xFF, 0xD0};
        uint8_t rep[8] = {0x8B, 0xCE, 0xE8, 0, 0, 0, 0, 0x90};
        int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_CallUpdateModule) - (ra3::SITE_UpdateModule_Call + 2 + 5));
        std::memcpy(rep + 3, &rel, 4);
        ctx.installBytes("UpdateModule::update", ra3::SITE_UpdateModule_Call, exp, rep, 8);
    }

    // Player / Team / Build / Strategy / Engine timing wrappers
    ctx.installCall("PlayerList->Player::upd", ra3::SITE_PlayerList_PlayerUpd, ra3::FN_Player_Update,      reinterpret_cast<void*>(&Hook_PlayerUpdate));
    ctx.installCall("Player->TeamList1",       ra3::SITE_Player_TeamList1,     ra3::FN_Player_TeamList,    reinterpret_cast<void*>(&Hook_Player_TeamList1));
    ctx.installCall("Player->SkirmishAI::upd", ra3::SITE_Player_8CC130,        ra3::FN_Player_8CC130,      reinterpret_cast<void*>(&Hook_Player_8CC130));
    ctx.installCall("Player->sub_849940",      ra3::SITE_Player_849940,        ra3::FN_Player_849940,      reinterpret_cast<void*>(&Hook_Player_849940));
    ctx.installCall("Player->TeamList2",       ra3::SITE_Player_TeamList2,     ra3::FN_Player_TeamList,    reinterpret_cast<void*>(&Hook_Player_TeamList2));
    ctx.installCall("Player->sub_859690",      ra3::SITE_Player_859690,        ra3::FN_Player_859690,      reinterpret_cast<void*>(&Hook_Player_859690));
    ctx.installCall("TeamList->MicroMgr",      ra3::SITE_TeamList_MicroMgr,    ra3::FN_Team_MicroMgr,      reinterpret_cast<void*>(&Hook_Team_MicroMgr));
    ctx.installCall("AI::TargetMgr(MT-skip)",  ra3::SITE_AI_TargetMgr_8A2E40,  ra3::FN_AI_TargetMgr_8A2E40,reinterpret_cast<void*>(&Hook_AI_TargetMgr_8A2E40));
    ctx.installCall("AI::EnemyScan(MT-skip)",  ra3::SITE_AI_EnemyScan_8A9A00,  ra3::FN_AI_EnemyScan_8A9A00,reinterpret_cast<void*>(&Hook_AI_EnemyScan_8A9A00));
    ctx.installCall("AIBuild->sub_887F70",     ra3::SITE_AIBuild_887F70,       ra3::FN_AIBuild_887F70,     reinterpret_cast<void*>(&Hook_AIBuild_887F70));
    ctx.installCall("AIBuild->sub_8A3480",     ra3::SITE_AIBuild_8A3480,       ra3::FN_AIBuild_8A3480,     reinterpret_cast<void*>(&Hook_AIBuild_8A3480));
    ctx.installCall("AIBuild->sub_894D10",     ra3::SITE_AIBuild_894D10,       ra3::FN_AIBuild_894D10,     reinterpret_cast<void*>(&Hook_AIBuild_894D10));
    ctx.installCall("AIBuild->sub_8C4FB0",     ra3::SITE_AIBuild_8C4FB0,       ra3::FN_AIBuild_8C4FB0,     reinterpret_cast<void*>(&Hook_AIBuild_8C4FB0));
    ctx.installCall("AIBuild->sub_88DFA0",     ra3::SITE_AIBuild_88DFA0,       ra3::FN_AIBuild_88DFA0,     reinterpret_cast<void*>(&Hook_AIBuild_88DFA0));
    ctx.installCall("AIBuild->sub_8C5490",     ra3::SITE_AIBuild_8C5490,       ra3::FN_AIBuild_8C5490,     reinterpret_cast<void*>(&Hook_AIBuild_8C5490));
    ctx.installCall("AIBuild->PlaceScan1",     ra3::SITE_AIBuild_8D5BB0,       ra3::FN_AIBuild_8D5BB0,     reinterpret_cast<void*>(&Hook_AIBuild_8D5BB0));
    ctx.installCall("AIBuild->PlaceScan2",     ra3::SITE_AIBuild_8D5BB0_2,     ra3::FN_AIBuild_8D5BB0,     reinterpret_cast<void*>(&Hook_AIBuild_8D5BB0));
    ctx.installCall("AIBuildState->Eval",      0x00889A3Cu,                    0x00889960u,                reinterpret_cast<void*>(&Hook_AIBuildState_Eval889960));
    ctx.installCall("FireWeap->79F9F0_1",      0x007AA832u,                    0x0079F9F0u,                reinterpret_cast<void*>(&Hook_FireWeap_79F9F0));
    ctx.installCall("FireWeap->79F9F0_2",      0x007AA84Fu,                    0x0079F9F0u,                reinterpret_cast<void*>(&Hook_FireWeap_79F9F0));
    ctx.installCall("FW->Nuggets(714170)",     0x00790EA8u,                    0x00714170u,                reinterpret_cast<void*>(&Hook_FW_Nuggets_714170));
    ctx.installCall("FW->sub_75A5D0",          0x00790ECCu,                    0x0075A5D0u,                reinterpret_cast<void*>(&Hook_FW_75A5D0));
    ctx.installCall("AIStrat->sub_89D720",     ra3::SITE_AIStrat_89D720,       ra3::FN_AIStrat_89D720,     reinterpret_cast<void*>(&Hook_AIStrat_89D720));
    ctx.installCall("AIStrat->sub_8D0300",     ra3::SITE_AIStrat_8D0300,       ra3::FN_AIStrat_8D0300,     reinterpret_cast<void*>(&Hook_AIStrat_8D0300));
    ctx.installCall("Eng->RenderWait(99F970)", ra3::SITE_Eng_RenderWait,       ra3::FN_Eng_RenderWait,     reinterpret_cast<void*>(&Hook_Eng_RenderWait));
    ctx.installCall("Eng->FXParticles(6D1B)",  ra3::SITE_Eng_FXParticles,      ra3::FN_Eng_FXParticles,    reinterpret_cast<void*>(&Hook_Eng_FXParticles));
}

void installXRayHooks(PatchContext& ctx) {
    ctx.installVtable("WeaponSetUpd(XRay)", 0x00C458D4u, 0x006F7B30u, reinterpret_cast<void*>(&Hook_WeaponSetUpd_XRay), &g_origWeaponSetUpd);
    auto installCall = [&](const char* name, uintptr_t site, uintptr_t expTgt, void* fn) {
        ctx.installCall(name, site, expTgt, fn);
    };
    // Optional deep X-Ray hooks inside AIUpdateInterface::update & Strat.Sub1 (ZERO overhead unless RA3REVO_XRAY=1)
    if (g_xrayEnabled) {
        installCall("AIUpd->7560C0",    0x007D9FA0u, 0x007560C0u, reinterpret_cast<void*>(&Hook_AIU_7560C0));
        installCall("AIUpd->7558B0",    0x007D9FA8u, 0x007558B0u, reinterpret_cast<void*>(&Hook_AIU_7558B0));
        installCall("AIUpd->837E90",    0x007DA011u, 0x00837E90u, reinterpret_cast<void*>(&Hook_AIU_837E90));
        installCall("AIUpd->830320",    0x007DA0AEu, 0x00830320u, reinterpret_cast<void*>(&Hook_AIU_830320));
        installCall("AIUpd->7A9870",    0x007DA106u, 0x007A9870u, reinterpret_cast<void*>(&Hook_AIU_7A9870));
        installCall("AIUpd->73AEA0",    0x007DA138u, 0x0073AEA0u, reinterpret_cast<void*>(&Hook_AIU_73AEA0));
        installCall("AIUpd->7215B0",    0x007DA13Fu, 0x007215B0u, reinterpret_cast<void*>(&Hook_AIU_7215B0));
        installCall("AIUpd->69D240_1",  0x007DA1B8u, 0x0069D240u, reinterpret_cast<void*>(&Hook_AIU_69D240));
        installCall("AIUpd->69D240_2",  0x007DA21Du, 0x0069D240u, reinterpret_cast<void*>(&Hook_AIU_69D240));
        installCall("Strat1->8A71E0",   0x008D6DDAu, 0x008A71E0u, reinterpret_cast<void*>(&Hook_S1_8A71E0));
        installCall("Strat1->8D3D50",   0x008D6DF4u, 0x008D3D50u, reinterpret_cast<void*>(&Hook_S1_8D3D50));
        installCall("Strat1->8C95A0",   0x008D6DFBu, 0x008C95A0u, reinterpret_cast<void*>(&Hook_S1_8C95A0));
        installCall("Strat1->8D0390",   0x008D6E18u, 0x008D0390u, reinterpret_cast<void*>(&Hook_S1_8D0390));

        // 0x0075A5D0 WeaponEffectNugget vtable X-Ray (3 exact 10-byte dispatch sites)
        auto patchNuggetSite = [](const char* name, uintptr_t site, const uint8_t exp[10], void* hookFn) {
            uint8_t rep[10] = {0x56, 0x8B, 0xCF, 0xE8, 0, 0, 0, 0, 0x90, 0x90};
            int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(hookFn) - (site + 3 + 5));
            std::memcpy(rep + 4, &rel, 4);
            bool ok = applyBytesPatch(site, exp, rep, 10);
            if (g_logFile) {
                fprintf(g_logFile, "[HOOK] XRaySite %-23s site=0x%08X -> %s\n",
                        name, static_cast<unsigned>(site), ok ? "OK" : "SKIPPED");
                fflush(g_logFile);
            }
        };
        const uint8_t expPos[10] = {0x8B, 0x17, 0x8B, 0x42, 0x20, 0x56, 0x8B, 0xCF, 0xFF, 0xD0};
        const uint8_t expObj[10] = {0x8B, 0x07, 0x8B, 0x50, 0x1C, 0x56, 0x8B, 0xCF, 0xFF, 0xD2};
        patchNuggetSite("NuggetPos1(75AAE1)", 0x0075AAE1u, expPos, reinterpret_cast<void*>(&Hook_NuggetPos_XRay));
        patchNuggetSite("NuggetObj (75AB58)", 0x0075AB58u, expObj, reinterpret_cast<void*>(&Hook_NuggetObj_XRay));
        patchNuggetSite("NuggetPos2(75ABB4)", 0x0075ABB4u, expPos, reinterpret_cast<void*>(&Hook_NuggetPos_XRay));

        // 0x007A9870 (10% Wall) & 0x007AD3C0/7AD200 (7.7% Wall) deep X-Ray
        // (7A9->6EF5A0 is now always hooked by production Hook_FlagDiff_6EF5A0 which also feeds AIU_7A9_6EF5A0!)
        installCall("WS->Turret",     0x007AD3CDu, 0x00838150u, reinterpret_cast<void*>(&Hook_WS_838150_XRay));
        installCall("WS->7768A0",     0x007AD227u, 0x007768A0u, reinterpret_cast<void*>(&Hook_WS_7768A0_XRay));
        installCall("WS->75A070",     0x007AD240u, 0x0075A070u, reinterpret_cast<void*>(&Hook_WS_75A070_XRay));
        installCall("WS->79B8D0",     0x007AD25Cu, 0x0079B8D0u, reinterpret_cast<void*>(&Hook_WS_79B8D0_XRay));
        installCall("WS->78B5F0",     0x007AD2DAu, 0x0078B5F0u, reinterpret_cast<void*>(&Hook_WS_78B5F0_XRay));
        installCall("WS->759DF0",     0x007AD2F6u, 0x00759DF0u, reinterpret_cast<void*>(&Hook_WS_759DF0_XRay));
        {
            const uint8_t expSM[12] = {0x8B, 0x11, 0x8B, 0x42, 0x10, 0xBF, 0xFF, 0xFF, 0xFF, 0x3F, 0xFF, 0xD0};
            uint8_t repSM[12] = {0xBF, 0xFF, 0xFF, 0xFF, 0x3F, 0xE8, 0, 0, 0, 0, 0x90, 0x90};
            int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_7A9_SMUpd_XRay) - (0x007A99AEu + 5 + 5));
            std::memcpy(repSM + 6, &rel, 4);
            applyBytesPatch(0x007A99AEu, expSM, repSM, 12);
        }
        {
            const uint8_t expV2[12] = {0x8B, 0x16, 0x8B, 0x82, 0xA0, 0x02, 0x00, 0x00, 0x8B, 0xCE, 0xFF, 0xD0};
            uint8_t repV2[12] = {0x8B, 0xCE, 0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
            int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_7A9_Vfn2A0_XRay) - (0x007A9A58u + 2 + 5));
            std::memcpy(repV2 + 3, &rel, 4);
            applyBytesPatch(0x007A9A58u, expV2, repV2, 12);
        }
        // Logic.P1 sub-call X-Ray (exposes Corona's 7.95% Logic.P1!)
        installCall("P1->4E91F0",     0x004F85C3u, 0x004E91F0u, reinterpret_cast<void*>(&Hook_P1_4E91F0_XRay));
        installCall("P1->4EEC90",     0x004F85CEu, 0x004EEC90u, reinterpret_cast<void*>(&Hook_P1_4EEC90_XRay));
        installCall("P1->4DF4A0",     0x004F85D9u, 0x004DF4A0u, reinterpret_cast<void*>(&Hook_P1_4DF4A0_XRay));
        // NOTE: Do NOT hook 0x004F85FD or 0x004F8627 (P1->Cmd4F23E0_1/2)!
        // RA3BattleNet NativeDll.dll patches 0x004F85FD..0x004F8602 and 0x004F8627..0x004F862C
        // and FailFast-aborts (0xc0000409) if overwritten. Cmd4F23E0 time is inferred as Logic.P1 minus the rest.
        {
            const uint8_t exp7[7] = {0x8B, 0x11, 0x8B, 0x42, 0x14, 0xFF, 0xD0};
            auto patchV14 = [&](uintptr_t site, void* fn) {
                uint8_t rep7[7] = {0xE8, 0, 0, 0, 0, 0x90, 0x90};
                int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(fn) - (site + 5));
                std::memcpy(rep7 + 1, &rel, 4);
                applyBytesPatch(site, exp7, rep7, 7);
            };
            patchV14(0x004F8598u, reinterpret_cast<void*>(&Hook_P1_Vfn14_XRay<P1_VCE2FD0>));
            patchV14(0x004F85A5u, reinterpret_cast<void*>(&Hook_P1_Vfn14_XRay<P1_VCD8CF4>));
            patchV14(0x004F85E4u, reinterpret_cast<void*>(&Hook_P1_Vfn14_XRay<P1_VGL194>));
            const uint8_t exp11[11] = {0x8B, 0x51, 0x04, 0x8B, 0x42, 0x14, 0x83, 0xC1, 0x04, 0xFF, 0xD0};
            uint8_t rep11[11] = {0x83, 0xC1, 0x04, 0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90};
            int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_P1_Vfn14_XRay<P1_VCD8D10>) - (0x004F85B2u + 3 + 5));
            std::memcpy(rep11 + 4, &rel, 4);
            applyBytesPatch(0x004F85B2u, exp11, rep11, 11);
        }

        // TargetHandler::update (0x00837E90) internal breakdown
        installCall("TH->835610",     0x00837EFBu, 0x00835610u, reinterpret_cast<void*>(&Hook_TH_835610_XRay));
        installCall("TH->8266D0",     0x00837F0Eu, 0x008266D0u, reinterpret_cast<void*>(&Hook_TH_8266D0_XRay));
        installCall("TH->826310",     0x00838031u, 0x00826310u, reinterpret_cast<void*>(&Hook_TH_826310_XRay));
        installCall("TH->829640",     0x00838050u, 0x00829640u, reinterpret_cast<void*>(&Hook_TH_829640_XRay));
        installCall("TH->7FE520",     0x008380EBu, 0x007FE520u, reinterpret_cast<void*>(&Hook_TH_7FE520_XRay));
        installCall("TH->8264F0",     0x008380F9u, 0x008264F0u, reinterpret_cast<void*>(&Hook_TH_8264F0_XRay));
        installCall("TH->8378F0",     0x00838106u, 0x008378F0u, reinterpret_cast<void*>(&Hook_TH_8378F0_XRay));
        installCall("Tur->837E90",    0x008381C6u, 0x00837E90u, reinterpret_cast<void*>(&Hook_TH_Tur837E90_XRay));
        installCall("Acq->836890",    0x0083791Au, 0x00836890u, reinterpret_cast<void*>(&Hook_TH_836890_XRay));
        installCall("Acq->831970_1",  0x00837984u, 0x00831970u, reinterpret_cast<void*>(&Hook_TH_831970_XRay));
        installCall("Acq->831970_2",  0x008379A2u, 0x00831970u, reinterpret_cast<void*>(&Hook_TH_831970_XRay));
        installCall("Acq->835930",    0x00837B8Bu, 0x00835930u, reinterpret_cast<void*>(&Hook_TH_835930_XRay));

        // State::checkTransitions (0x00601635) condition callback X-Ray (ALL AI / Turret / Weapon state machines!)
        {
            const uint8_t expC[7] = {0x50, 0x53, 0xFF, 0xD1, 0x83, 0xC4, 0x08};
            uint8_t repC[7] = {0x50, 0x53, 0xE8, 0, 0, 0, 0};
            int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_StateCond_XRay) - (0x00601635u + 2 + 5));
            std::memcpy(repC + 3, &rel, 4);
            bool ok = applyBytesPatch(0x00601635u, expC, repC, 7);
            if (g_logFile) {
                fprintf(g_logFile, "[HOOK] XRaySite StateCond(601635)       -> %s\n", ok ? "OK" : "SKIPPED");
                fflush(g_logFile);
            }
        }

        // Direction A X-Ray: PathfindSystem::update breakdown (ZERO collision with BattleNet/Corona)
        installCall("PF->Grid(6A8AB0)",     0x006B4F9Cu, 0x006A8AB0u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_6A8AB0, 0x006A8AB0u>));
        installCall("PF->Async(6B4160)",    0x006B460Au, 0x006B4160u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_ASYNC,  0x006B4160u>));
        installCall("PF->Q1(70D950)",       0x006B46ECu, 0x0070D950u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_Q1,     0x0070D950u>));
        installCall("PF->Q2(6B1F50)",       0x006B4806u, 0x006B1F50u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_Q2,     0x006B1F50u>));
        installCall("PF->Solve(69B5E0)_1",  0x006B40F2u, 0x0069B5E0u, reinterpret_cast<void*>(&Hook_PfSolve_XRay));
        installCall("PF->Solve(69B5E0)_2",  0x006B3D99u, 0x0069B5E0u, reinterpret_cast<void*>(&Hook_PfSolve_XRay));
        installCall("PF->Solve(69B5E0)_3",  0x006A23A5u, 0x0069B5E0u, reinterpret_cast<void*>(&Hook_PfSolve_XRay));
        installCall("PF->Solve(69B5E0)_4",  0x006A269Du, 0x0069B5E0u, reinterpret_cast<void*>(&Hook_PfSolve_XRay));
        installCall("PF->Clean(69B6B0)_1",  0x006B40FBu, 0x0069B6B0u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_CLEANUP, 0x0069B6B0u>));
        installCall("PF->Clean(69B6B0)_2",  0x006B3DA0u, 0x0069B6B0u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_CLEANUP, 0x0069B6B0u>));
        installCall("PF->Clean(69B6B0)_3",  0x006A23ACu, 0x0069B6B0u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_CLEANUP, 0x0069B6B0u>));
        installCall("PF->Clean(69B6B0)_4",  0x006A26A4u, 0x0069B6B0u, reinterpret_cast<void*>(&Hook_PfVoid_XRay<PF_CLEANUP, 0x0069B6B0u>));

        // Direction B X-Ray: Lua 4.0.1 C++ Marshaling (56E7F0) / GC (409470) / Bytecode (4077C0) / C-Bindings (403C53)
        installCall("Lua->PushObj_1",       0x005A017Cu, 0x0056E7F0u, reinterpret_cast<void*>(&Hook_LuaPushObj_XRay));
        installCall("Lua->PushObj_2",       0x005A0212u, 0x0056E7F0u, reinterpret_cast<void*>(&Hook_LuaPushObj_XRay));
        installCall("Lua->PushObj_3",       0x005A0444u, 0x0056E7F0u, reinterpret_cast<void*>(&Hook_LuaPushObj_XRay));
        installCall("Lua->PushObj_4",       0x005A0454u, 0x0056E7F0u, reinterpret_cast<void*>(&Hook_LuaPushObj_XRay));
        installCall("Lua->PushObj_5",       0x005A04E6u, 0x0056E7F0u, reinterpret_cast<void*>(&Hook_LuaPushObj_XRay));
        installCall("Lua->Call5A_1",        0x005A02ACu, 0x00403E30u, reinterpret_cast<void*>(&Hook_LuaCallFrom5A_XRay));
        installCall("Lua->Call5A_2",        0x005A0548u, 0x00403E30u, reinterpret_cast<void*>(&Hook_LuaCallFrom5A_XRay));
        installCall("Lua->CheckGC_1",       0x00403D47u, 0x00409470u, reinterpret_cast<void*>(&Hook_LuaCheckGC_XRay));
        installCall("Lua->CheckGC_2",       0x00403DF5u, 0x00409470u, reinterpret_cast<void*>(&Hook_LuaCheckGC_XRay));
        installCall("Lua->Bytecode",        0x00403CF9u, 0x004077C0u, reinterpret_cast<void*>(&Hook_LuaVExecute_XRay));
        {
            // 0x00403C53 (11 bytes): 8B 03 56 FF D0 C1 E0 04 83 C4 04 -> mov ecx,[ebx]; mov edx,esi; call Hook_LuaCallC_XRay; nop; nop
            const uint8_t expLC[11] = {0x8B, 0x03, 0x56, 0xFF, 0xD0, 0xC1, 0xE0, 0x04, 0x83, 0xC4, 0x04};
            uint8_t repLC[11] = {0x8B, 0x0B, 0x8B, 0xD6, 0xE8, 0, 0, 0, 0, 0x90, 0x90};
            int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_LuaCallC_XRay) - (0x00403C53u + 4 + 5));
            std::memcpy(repLC + 5, &rel, 4);
            bool ok = applyBytesPatch(0x00403C53u, expLC, repLC, 11);
            if (g_logFile) {
                fprintf(g_logFile, "[HOOK] XRaySite LuaCallC(403C53)        -> %s\n", ok ? "OK" : "SKIPPED");
                fflush(g_logFile);
            }
        }
    }


}


} // namespace ra3revo
