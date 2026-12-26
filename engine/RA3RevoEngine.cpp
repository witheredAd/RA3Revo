#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <intrin.h>
#include <emmintrin.h>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <share.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "ra3_offsets.h"
#include "thread_pool.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "synchronization.lib")

namespace {

// ---------------------------------------------------------------------------
// High-resolution QPC + calibrated RDTSC timers
// ---------------------------------------------------------------------------
LARGE_INTEGER g_qpcFreq{};
double g_qpcToMs = 0.0;
double g_rdtscToMs = 0.0;

inline int64_t qpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline uint64_t rdtscNow() {
    return __rdtsc();
}

enum BucketId {
    B_GAME_ENGINE = 0,
    B_DISPLAY,
    B_GAME_CLIENT,
    B_APT_PLAYER,
    B_AUDIO,
    B_LOGIC_TOTAL,
    B_LOGIC_P1,
    B_LOGIC_P2,
    B_LOGIC_P3,
    B_LOGIC_P4,
    B_LOGIC_P5,
    B_SCRIPT_ENG,
    B_PARTITION,
    B_COLLISION,
    B_THE_AI,
    B_PATHFIND,
    B_SHROUD,
    // Full Player::update breakdown
    B_PL_AIPLAYER_UPD,     // 0x82FAF0 (AIPlayer::update)
    B_PL_TEAMLIST1,        // 0x852FD0 (#1 on AIPlayer+0xC)
    B_PL_TEAMLIST2,        // 0x852FD0 (#2 on Player+0xA8)
    B_TEAM_UPDATE,         // 0x842D90 (inside TeamList)
    B_TEAM_MICROMGR,       // 0x8D98D0 (inside TeamList)
    B_PL_849940,           // 0x849940
    B_PL_859690,           // 0x859690
    B_PL_SHROUDSHARE,      // 0x83BEE0
    // Full AISkirmishPlayer & AIBuildMgr breakdown
    B_AI_SKIRMISH_TOTAL,   // 0x8CC130
    B_AI_PREPASS_MT_WALL,  // Parallel worker wall time
    B_AI_BUILD_MGR,        // 0x8D7920
    B_AI_STRATEGY_MGR,     // 0x8D1020
    B_AI_ECONOMY_MGR,      // 0x8823C0
    B_BLD_EMERGMGR,        // 0x8D17F0
    B_BLD_887F70,          // 0x887F70
    B_BLD_8A3480,          // 0x8A3480
    B_BLD_894D10,          // 0x894D10
    B_BLD_8C4FB0,          // 0x8C4FB0
    B_BLD_88DFA0,          // 0x88DFA0
    B_BLD_8C5490,          // 0x8C5490
    B_BLD_PLACESCAN,       // 0x8D5BB0 (both 8D7DA2 & 8D7DC4)
    B_BLD_BASEBUILDER,     // 0x8CCDC0 (AIBaseBuilder::update, slot 0x00C5F910)
    B_BLD_UPGRADESCI,      // 0x8D8A10 (AIUpgradeSciBuilder::update, slot 0x00C5F390)
    B_BLD_BUILDSTATE,      // 0x8899F0 (AIBuildStateMgr::update, slot 0x00C60324)
    B_BLD_STRUCT_8D7390,   // 0x8D7390 (AIBuildableStructure::vfn+5C, slot 0x00C60294)
    B_UPD_FIREWEAP_79F9F0, // 0x79F9F0 (FireWeaponUpdate -> fireTempWeapon, 7AA832 & 7AA84F)
    B_FW_NUGGETS_714170,   // 0x714170 (Weapon::fireWeapon -> fireNuggets, 790EA8)
    B_FW_75A5D0,           // 0x75A5D0 (Weapon::fireWeapon -> 75A5D0, 790ECC)
    // Phase 2 v3 / Phase 3 deep X-Ray: RenderWait, FXParticles, Collision 3-Stage, AIStrat
    B_ENG_RENDER_WAIT,     // 0x99F970 WaitForRenderThread(-1)
    B_ENG_FX_PARTICLES,    // 0x6D1B70 TheFXParticleMgr::update
    B_COLL_STAGE1_RESET,   // 0x998010
    B_COLL_STAGE2_SAP,     // 0x998880
    B_COLL_STAGE3_NARROW,  // 0x9980E0
    B_COLL_MT_NARROW_WALL, // 6-core deterministic narrow-phase wall time
    B_COLL_S3_TEST_MT,     // Remaining main-thread 0x6FD170
    B_COLL_S3_ONCOLLIDE,   // 0x6FD190 CollideModule dispatch
    B_STRAT_89D720,        // 0x89D720
    B_STRAT_8D0300,        // 0x8D0300
    B_STRAT_SUB0,          // AIStrategyMgr +0x20 vfn+0x18
    B_STRAT_SUB1,          // AIStrategyMgr +0x7C vfn+0x18
    B_STRAT_SUB2,          // AIStrategyMgr +0xA4 vfn+0x18
    B_COUNT
};

static const char* const kBucketNames[B_COUNT] = {
    "GameEngine::update (Frame)",
    "  Display::update (Render)",
    "  GameClient::update",
    "  AptPlayer::update (UI)",
    "  Audio::update",
    "GameLogic::update (All P1-6)",
    "  Logic.P1 (Scripts/Cmds)",
    "  Logic.P2 (Part+Coll)",
    "  Logic.P3 (UpdMod B0 80%)",
    "  Logic.P4 (UpdMod B0 20%)",
    "  Logic.P5 (B2+AI+Path+Shr)",
    "    ScriptEngine::update",
    "    PartitionManager::update",
    "    CollisionManager::update",
    "    TheAI::update (PlayerList)",
    "    PathfindSystem::update",
    "    ShroudManager::update",
    "      Pl.AIPlayer (82FAF0)",
    "      Pl.TeamList1 (AI+C)",
    "      Pl.TeamList2 (Pl+A8)",
    "        Team::upd (842D90)",
    "        Team::Micro (8D98D0)",
    "      Pl.sub_849940",
    "      Pl.sub_859690",
    "      Pl.ShroudShare (83BEE0)",
    "      AI.Skirmish (8CC130)",
    "      MT.Parallel (Wall)",
    "      AI.BuildMgr (8D7920)",
    "      AI.StrategyMgr (8D1020)",
    "      AI.EconomyMgr (8823C0)",
    "        Bld.EmergMgr (8D17F0)",
    "        Bld.sub_887F70",
    "        Bld.sub_8A3480",
    "        Bld.sub_894D10",
    "        Bld.sub_8C4FB0",
    "        Bld.sub_88DFA0",
    "        Bld.sub_8C5490",
    "        Bld.PlaceScan(8D5BB0)",
    "        Bld.BaseBldr(8CCDC0)",
    "        Bld.UpgSci  (8D8A10)",
    "        Bld.StateMgr(8899F0)",
    "        Bld.Struct5C(8D7390)",
    "    Upd.FireWeap(79F9F0)",
    "      FW.Nuggets(714170)",
    "      FW.sub_75A5D0",
    "  Eng.RenderWait (99F970)",
    "  Eng.FXParticles (6D1B70)",
    "      Coll.S1_Reset (998010)",
    "      Coll.S2_SAP   (998880)",
    "      Coll.S3_Narrow(9980E0)",
    "      Coll.MT_Narrow(6Core)",
    "        Coll.TestNarrow(Main)",
    "        Coll.OnCollide(6FD190)",
    "        Strat.sub_89D720",
    "        Strat.sub_8D0300",
    "        Strat.Sub0(+0x20)",
    "        Strat.Sub1(+0x7C)",
    "        Strat.Sub2(+0xA4)",
};

struct BucketStats {
    int64_t ticks = 0;
    int64_t maxTicks = 0;
    uint32_t calls = 0;
};

BucketStats g_stats[B_COUNT]{};

// SSE2 Team::update fast-skip counters
uint32_t g_teamFastSkipped = 0;
uint32_t g_teamFullRan = 0;

// Per-UpdateModule-vtable RDTSC profiler
struct ModVtableStat {
    uintptr_t vtable = 0;
    uintptr_t fn = 0;
    uint64_t cycles = 0;
    uint64_t maxCycles = 0;
    uint32_t calls = 0;
};
constexpr size_t MOD_HT_SIZE = 512;
ModVtableStat g_modStats[MOD_HT_SIZE]{};

inline void recordModSample(uintptr_t vt, uintptr_t fn, uint64_t dtCycles) {
    uint32_t h = static_cast<uint32_t>((vt >> 2) * 2654435761u) & (MOD_HT_SIZE - 1);
    for (size_t probe = 0; probe < MOD_HT_SIZE; ++probe) {
        ModVtableStat& slot = g_modStats[(h + probe) & (MOD_HT_SIZE - 1)];
        if (slot.vtable == vt) {
            slot.cycles += dtCycles;
            if (dtCycles > slot.maxCycles) slot.maxCycles = dtCycles;
            slot.calls++;
            return;
        }
        if (slot.vtable == 0) {
            slot.vtable = vt;
            slot.fn = fn;
            slot.cycles = dtCycles;
            slot.maxCycles = dtCycles;
            slot.calls = 1;
            return;
        }
    }
}

// Per-player timing (with actual internal Player name!)
struct PlayerStat {
    uintptr_t ptr = 0;
    char name[32]{};
    int64_t ticks = 0;
    int64_t maxTicks = 0;
    uint32_t calls = 0;
};
PlayerStat g_playerStats[20]{};
int g_curPlayerSlot = 0;

// Pathfind queue telemetry
struct PathQueueTelemetry {
    uint64_t q1Sum = 0;
    uint32_t q1Max = 0;
    uint64_t q2Sum = 0;
    uint32_t q2Max = 0;
    uint64_t doneSum = 0;
    uint32_t doneMax = 0;
    uint32_t samples = 0;
    uint32_t lastCap = 0;
};
PathQueueTelemetry g_pathQ{};

// Multi-core worker pool & parallel telemetry
ra3::WorkerPool g_pool;
std::atomic<int64_t> g_mtWorkerTotalTicks{0};
std::atomic<uint32_t> g_mtDispatches{0};
std::atomic<uint32_t> g_mtItemsExecuted{0};

struct PrePassState {
    void* aiList[20]{};
    uint32_t count = 0;
    bool ranTargetMgr[20]{};
    bool ranEnemyScan[20]{};
};
PrePassState g_prePass{};

int64_t g_windowStartQpc = 0;
uint64_t g_windowStartRdtsc = 0;
uint32_t g_windowStartSimFrame = 0;
uint32_t g_reportIndex = 0;

// Collision pair & CollideModule telemetry
struct CollTelemetry {
    uint64_t totalPairsSum = 0;
    uint32_t totalPairsMax = 0;
    uint64_t needNarrowSum = 0;
    uint32_t needNarrowMax = 0;
    uint64_t state1Sum = 0;
    uint32_t state1Max = 0;
    uint32_t maxChainLen = 0;
    uint32_t samples = 0;
};
CollTelemetry g_collTel{};

// Per-CollideModule vtable RDTSC profiler (exposes what eats Coll.OnCollide!)
ModVtableStat g_collModStats[MOD_HT_SIZE]{};

inline void recordCollModSample(uintptr_t vt, uintptr_t fn, uint64_t dtCycles) {
    uint32_t h = static_cast<uint32_t>((vt >> 2) * 2654435761u) & (MOD_HT_SIZE - 1);
    for (size_t probe = 0; probe < MOD_HT_SIZE; ++probe) {
        ModVtableStat& slot = g_collModStats[(h + probe) & (MOD_HT_SIZE - 1)];
        if (slot.vtable == vt) {
            slot.cycles += dtCycles;
            if (dtCycles > slot.maxCycles) slot.maxCycles = dtCycles;
            slot.calls++;
            return;
        }
        if (slot.vtable == 0) {
            slot.vtable = vt;
            slot.fn = fn;
            slot.cycles = dtCycles;
            slot.maxCycles = dtCycles;
            slot.calls = 1;
            return;
        }
    }
}

// Flat POD job buffer for deterministic 5-core Collision Stage 3 (Narrow-Phase + Per-Object Pre-Pass + Full OnCollide Pre-Eval)
struct ObjCollMeta {
    uintptr_t coll;
    uintptr_t obj;
    uintptr_t tmpl;
    uintptr_t ai;
    uintptr_t aiMod;
    uintptr_t crushMod;
    void*     goalObj;
    uint32_t  objId;
    uint32_t  tmplC0;
    uint32_t  tmplCC;
    uint32_t  tmplD4;
    uint32_t  selfPrio;
    uint32_t  waitLim;
    int8_t    crusherLv;
    int8_t    crushableLv;
    uint8_t   f1; // bit0=canAirHover, bit1=aiPermEarly, bit2=aiPermPostSt5, bit3=aiSpecSkipSelf,
                  // bit4=otherAiReject, bit5=isMoving, bit6=onCooldown, bit7=waitOk
    uint8_t   f2; // bit0=hasContain, bit1=hasTransport3EC, bit2=statusBit5, bit3=flag8CBit6,
                  // bit4=selfFlagsSkip, bit5=crushOtherSkip, bit6=crushSelfSkip, bit7=hasOtherNonCrushMod
};
constexpr uint32_t MAX_OBJ_META = 8192;
constexpr uint32_t OBJ_META_HT_SIZE = 16384;
constexpr uint32_t OBJ_META_HT_MASK = OBJ_META_HT_SIZE - 1;
ObjCollMeta g_objMeta[MAX_OBJ_META];
uint32_t    g_objMetaCount = 0;

struct ObjMetaHtSlot {
    uintptr_t coll;
    uint32_t  gen;
    uint16_t  idx;
    uint16_t  pad;
};
ObjMetaHtSlot g_objMetaHt[OBJ_META_HT_SIZE]{};
uint32_t      g_objMetaGen = 1;

inline uint16_t internObjMeta(uintptr_t coll) {
    uint32_t h = static_cast<uint32_t>((coll >> 4) * 2654435761u) & OBJ_META_HT_MASK;
    for (uint32_t p = 0; p < 64; ++p) {
        ObjMetaHtSlot& s = g_objMetaHt[(h + p) & OBJ_META_HT_MASK];
        if (s.gen != g_objMetaGen) {
            if (g_objMetaCount >= MAX_OBJ_META) return 0xFFFFu;
            uint16_t idx = static_cast<uint16_t>(g_objMetaCount++);
            g_objMeta[idx].coll = coll;
            s.coll = coll;
            s.gen  = g_objMetaGen;
            s.idx  = idx;
            return idx;
        }
        if (s.coll == coll) return s.idx;
    }
    return 0xFFFFu;
}

struct CollDirRes {
    uint8_t  aiMode;    // 0=SkipPerm, 1=RunFull7B78D0, 2=RunDirect786210, 3=SkipSpec
    uint8_t  blockType; // 1..10 from 0x76CEB0 (when aiMode==2)
    uint8_t  dirFlags;  // bit0=otherMov, bit1=relIsAlly(rel==2), bit2=onCooldown, bit3=vehVsInf, bit4=b4FastCapValid
    uint8_t  otherMods; // bit0=runCrushCollide, bit1=runOtherNonCrush
    uint32_t selfPrio;  // arg5 to 0x786210
    uint32_t otherPrio; // arg6 to 0x786210
};

struct CollJob {
    uintptr_t  pairNode;
    uintptr_t  nodeA;
    uintptr_t  nodeB;
    uintptr_t  collA;
    uintptr_t  collB;
    uint32_t   initState;
    uint16_t   metaA;
    uint16_t   metaB;
    uint8_t    flags; // bit0=activeHit, bit7=exoticFallback
    uint8_t    pad[3];
    CollDirRes dirA;
    CollDirRes dirB;
};
constexpr uint32_t MAX_COLL_JOBS = 131072;
CollJob g_collJobs[MAX_COLL_JOBS];
uint32_t g_collJobCount = 0;

struct CollBatchCtx {
    CollJob*     jobs;
    ObjCollMeta* metas;
    uint32_t     count;
    uint32_t     metaCount;
    uint32_t     numChunks;
    uint32_t     curFrame;
    uint32_t     repathWaitFrames;
    bool         filterOnCollide;
};

// Parallel Stage 1 Reset (0x00998010) context
struct Stage1ResetCtx {
    uintptr_t inner;
    uint32_t  numChunks;
    uintptr_t deadPairs[ra3::WorkerPool::MAX_WORKERS + 1][1024];
    uint32_t  deadCount[ra3::WorkerPool::MAX_WORKERS + 1];
    std::atomic<bool> overflow{false};
};
Stage1ResetCtx g_stage1Ctx{};

// Live Shadow Determinism Verifier (enabled via RA3REVO_VERIFY=1, zero overhead when off!)
bool g_verifyEnabled  = false;
bool g_xrayEnabled    = false;
bool g_stressToggle   = false;
bool g_autoAbvEnabled = false;
uint32_t g_autoAbvSec = 20;
HWND g_gameHwnd       = nullptr;
double g_lastRenderFps = 0.0;
PVOID g_vehHandle     = nullptr;
uint64_t g_verifyChecks      = 0;
uint64_t g_verifyMismatches  = 0;
uint64_t g_verifyBenign470   = 0;
uint64_t g_verifyAiSkipChk   = 0;
uint64_t g_verifyDir786Chk   = 0;
uint64_t g_verifyCrushChk    = 0;
uint64_t g_verifySquadChk    = 0;
uint64_t g_verifyTeamChk     = 0;
uint64_t g_verifyS1Chk       = 0;
uint64_t g_verify690680Chk   = 0;
uint64_t g_verify69C160Chk   = 0;
uint64_t g_verifyB4FastChk   = 0;
uint64_t g_verifyStratTgtChk = 0;
uint64_t g_verifyBldScoreChk = 0;
uint64_t g_verifyPwrAdvChk   = 0;
uint64_t g_verifyHasObjChk   = 0;
uint64_t g_verifyBldGridChk  = 0;
uint64_t g_verifyFlagDiffChk = 0;
uint64_t g_verifyLocomChk    = 0;
uint64_t g_verifyNugEvtChk   = 0;
uint64_t g_verifyTgtFindChk  = 0;
uint64_t g_verifyTgtSuppChk  = 0;
uint64_t g_verifyMicroSensChk= 0;
uint64_t g_verifyStratCentChk= 0;
uint32_t g_verifyMismatchLogs = 0;

// Unified Per-Function OFF/ON Telemetry + Cross-Function Reuse Counters
enum OptFuncId {
    OF_COLL_STAGE1 = 0,
    OF_COLL_STAGE3,
    OF_TEAM_UPD,
    OF_SQUAD_OPT,
    OF_PATH_69C160,
    OF_PATH_690680,
    OF_STRAT_TGT,
    OF_BLD_SCORE,
    OF_PWR_ADV,
    OF_HAS_OBJ,
    OF_BLD_GRID,
    OF_FLAG_DIFF,
    OF_LOCOM_PICK,
    OF_NUGGET_EVT,
    OF_TGT_FIND,
    OF_TGT_SUPP,
    OF_MICRO_SENS,
    OF_STRAT_CENT,
    OF_COUNT
};
static const char* const kOptFuncNames[OF_COUNT] = {
    "Coll_Stage1_998010",
    "Coll_Stage3_NarrowMT",
    "Team_Update_842D90",
    "Squad_70CAC0",
    "Path_69C160",
    "Path_690680",
    "AIStrat_Target_8C8E60",
    "AIBld_Score_8939C0",
    "AIPwrAdv_89AE70",
    "AIHasObj_89B9F0",
    "BuildGrid_4E7950",
    "FlagDiff_6EF5A0",
    "LocomPick_73ABC0",
    "NuggetEvt_726740",
    "TgtFind_836A80",
    "TgtSupp_835770",
    "AIMicro_Sensor_8C6780",
    "AIStrat_Cent_89D590"
};
struct OptFuncStat {
    uint64_t calls;
    uint64_t fastHits;
    uint64_t cycles;
    uint64_t maxCycles;
};
OptFuncStat g_optFuncWin[OF_COUNT]{};
OptFuncStat g_optFuncCum[OF_COUNT]{};
uint64_t g_cumRdtscCycles = 0;
double   g_cumWallMs      = 0.0;

uint64_t g_reuseCompSnapHits    = 0;
uint64_t g_reuseCompSnapBuilds  = 0;
uint64_t g_reuse0FSnapHits      = 0;
uint64_t g_reuse0FSnapBuilds    = 0;
uint64_t g_reuseSkirmCompHits   = 0;
uint64_t g_reuseSkirmCompBuilds = 0;
uint64_t g_reuse69CHandoffHits  = 0;
uint64_t g_reuseBgCaller8848B2  = 0;
uint64_t g_reuseBgCaller8C2FF8  = 0;
uint64_t g_reuseBgMemoHitsCum   = 0;

inline void recordOptFunc(OptFuncId id, uint64_t dtCycles) {
    OptFuncStat& w = g_optFuncWin[id];
    w.calls++;
    w.cycles += dtCycles;
    if (dtCycles > w.maxCycles) w.maxCycles = dtCycles;
    OptFuncStat& c = g_optFuncCum[id];
    c.calls++;
    c.cycles += dtCycles;
    if (dtCycles > c.maxCycles) c.maxCycles = dtCycles;
}

inline void addOptFuncFastHit(OptFuncId id, uint64_t n = 1) {
    g_optFuncWin[id].fastHits += n;
    g_optFuncCum[id].fastHits += n;
}

inline void recordOptFuncSampled(OptFuncId id, uint64_t dtCycles, uint64_t stride, uint64_t fastInc) {
    OptFuncStat& w = g_optFuncWin[id];
    w.calls += stride;
    w.fastHits += fastInc;
    w.cycles += dtCycles * stride;
    if (dtCycles > w.maxCycles) w.maxCycles = dtCycles;
    OptFuncStat& c = g_optFuncCum[id];
    c.calls += stride;
    c.fastHits += fastInc;
    c.cycles += dtCycles * stride;
    if (dtCycles > c.maxCycles) c.maxCycles = dtCycles;
}

inline void resetVerifyCounters() {
    g_verifyChecks      = 0;
    g_verifyMismatches  = 0;
    g_verifyBenign470   = 0;
    g_verifyAiSkipChk   = 0;
    g_verifyDir786Chk   = 0;
    g_verifyCrushChk    = 0;
    g_verifySquadChk    = 0;
    g_verifyTeamChk     = 0;
    g_verifyS1Chk       = 0;
    g_verify690680Chk   = 0;
    g_verify69C160Chk   = 0;
    g_verifyB4FastChk   = 0;
    g_verifyStratTgtChk = 0;
    g_verifyBldScoreChk = 0;
    g_verifyPwrAdvChk   = 0;
    g_verifyHasObjChk   = 0;
    g_verifyBldGridChk  = 0;
    g_verifyFlagDiffChk = 0;
    g_verifyLocomChk    = 0;
    g_verifyNugEvtChk   = 0;
    g_verifyTgtFindChk  = 0;
    g_verifyTgtSuppChk  = 0;
    g_verifyMicroSensChk= 0;
    g_verifyStratCentChk= 0;
    g_verifyMismatchLogs = 0;
}

struct ToneArgs {
    uint32_t f1, d1, f2, d2, f3, d3;
};

DWORD WINAPI ToneThreadProc(LPVOID param) {
    auto* a = reinterpret_cast<ToneArgs*>(param);
    if (a) {
        if (a->f1 && a->d1) Beep(a->f1, a->d1);
        if (a->f2 && a->d2) Beep(a->f2, a->d2);
        if (a->f3 && a->d3) Beep(a->f3, a->d3);
        delete a;
    }
    return 0;
}

inline void playToneAsync(uint32_t f1, uint32_t d1, uint32_t f2 = 0, uint32_t d2 = 0, uint32_t f3 = 0, uint32_t d3 = 0) {
    if (g_stressToggle) return;
    auto* a = new ToneArgs{f1, d1, f2, d2, f3, d3};
    HANDLE h = CreateThread(nullptr, 0, &ToneThreadProc, a, 0, nullptr);
    if (h) CloseHandle(h);
    else delete a;
}

BOOL CALLBACK EnumGameHwndProc(HWND hwnd, LPARAM lParam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
        *reinterpret_cast<HWND*>(lParam) = hwnd;
        return FALSE;
    }
    return TRUE;
}

inline HWND getGameMainHwnd() {
    if (g_gameHwnd && IsWindow(g_gameHwnd)) return g_gameHwnd;
    g_gameHwnd = nullptr;
    EnumWindows(&EnumGameHwndProc, reinterpret_cast<LPARAM>(&g_gameHwnd));
    return g_gameHwnd;
}

enum AutoAbvState {
    ABV_IDLE = 0,
    ABV_WAIT_SIM,
    ABV_WARMUP,
    ABV_OFF_1,
    ABV_ON_1,
    ABV_OFF_2,
    ABV_ON_2,
    ABV_OFF_3,
    ABV_VERIFY,
    ABV_DONE
};
AutoAbvState g_abvState          = ABV_IDLE;
uint32_t     g_abvInitFrame      = 0;
int64_t      g_abvPhaseStartQpc  = 0;
uint64_t     g_abvPhaseStartTsc  = 0;
uint32_t     g_abvPhaseStartFrm  = 0;
uint32_t     g_abvPhaseRenderCnt = 0;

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
AbvAccum g_abvOffAcc{};
AbvAccum g_abvOnAcc{};
double   g_abvSliceFps[5]{};
double   g_abvSliceSimHz[5]{};
double   g_abvSliceMsPerTick[5]{};
uint32_t g_abvSliceFrames[5]{};

inline void updateWindowTitleHud();

inline void resetOptFuncCum() {
    std::memset(g_optFuncWin, 0, sizeof(g_optFuncWin));
    std::memset(g_optFuncCum, 0, sizeof(g_optFuncCum));
    g_cumRdtscCycles       = 0;
    g_cumWallMs            = 0.0;
    g_reuseCompSnapHits    = 0;
    g_reuseCompSnapBuilds  = 0;
    g_reuse0FSnapHits      = 0;
    g_reuse0FSnapBuilds    = 0;
    g_reuseSkirmCompHits   = 0;
    g_reuseSkirmCompBuilds = 0;
    g_reuse69CHandoffHits  = 0;
    g_reuseBgCaller8848B2  = 0;
    g_reuseBgCaller8C2FF8  = 0;
    g_reuseBgMemoHitsCum   = 0;
}

struct OptFuncScope {
    OptFuncId id;
    uint64_t  c0;
    explicit OptFuncScope(OptFuncId i) : id(i), c0(rdtscNow()) {}
    ~OptFuncScope() { recordOptFunc(id, rdtscNow() - c0); }
};

// 1-slot handoff from Hook_69C160_ShortCircuit -> Hook_690680_BoolOnly (avoids duplicate scan!)
void*    g_pass690680Ctx      = nullptr;
void*    g_pass690680Obj      = nullptr;
uint32_t g_pass690680IgnoreId = 0;

// AIUpdateInterface::update (0x007D9F10) & Path/Strat inner X-Ray (enabled via RA3REVO_XRAY=1)
enum AiuProbeId {
    AIU_7560C0 = 0,
    AIU_7558B0,
    AIU_837E90,
    AIU_4E8BF0,
    AIU_830320,
    AIU_7A9870,
    AIU_73AEA0,
    AIU_7215B0,
    AIU_70CAC0,
    AIU_69D240,
    AIU_69C160,
    AIU_690680,
    AIU_S1_8A71E0,
    AIU_S1_8D3D50,
    AIU_S1_8C95A0,
    AIU_S1_8D0390,
    AIU_S1_8C9290,
    AIU_S1_8BE330,
    AIU_S1_VFN2C,
    AIU_7A9_6EF5A0,
    AIU_7A9_SMUPD,
    AIU_7A9_VFN2A0,
    AIU_WS_838150,
    AIU_WS_7768A0,
    AIU_WS_75A070,
    AIU_WS_79B8D0,
    AIU_WS_78B5F0,
    AIU_WS_759DF0,
    AIU_COUNT
};
static const char* const kAiuNames[AIU_COUNT] = {
    "7560C0", "7558B0", "837E90(TgtH)", "4E8BF0", "830320",
    "7A9870(Loc)", "73AEA0", "7215B0", "70CAC0(Grp)", "69D240(Pass)",
    "69C160", "690680", "S1:8A71E0", "S1:8D3D50", "S1:8C95A0", "S1:8D0390",
    "S1:8C9290", "S1:8BE330", "S1:Vfn2C",
    "7A9:FlagDiff", "7A9:SMUpd", "7A9:Vfn2A0",
    "WS:Turret", "WS:7768A0", "WS:TgtChk", "WS:BestWeap", "WS:78B5F0", "WS:CanFire"
};
uint64_t g_aiuCycles[AIU_COUNT]{};
uint32_t g_aiuCalls[AIU_COUNT]{};
uintptr_t g_stratSubVts[3]{};
uintptr_t g_strat8C9Vfn2C = 0;
uint64_t g_s3CrushRan = 0;
uint64_t g_s3NonCrushRan = 0;
uint64_t g_s3B4InlineRan = 0;
uint64_t g_p69C160ShortCut = 0;

// Open-addressing dirty-object set for speculative parallel validation (16384 slots = zero overflow!)
constexpr uint32_t MUTATED_SET_SIZE = 16384;
constexpr uint32_t MUTATED_SET_MASK = MUTATED_SET_SIZE - 1;
uintptr_t g_mutatedObjs[MUTATED_SET_SIZE]{};
bool g_mutatedOverflow = false;

inline void resetMutatedSet() {
    std::memset(g_mutatedObjs, 0, sizeof(g_mutatedObjs));
    g_mutatedOverflow = false;
}

inline void markObjMutated(uintptr_t obj) {
    if (!obj || g_mutatedOverflow) return;
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & MUTATED_SET_MASK;
    for (uint32_t probe = 0; probe < 64; ++probe) {
        uintptr_t& slot = g_mutatedObjs[(h + probe) & MUTATED_SET_MASK];
        if (slot == obj) return;
        if (slot == 0) { slot = obj; return; }
    }
    g_mutatedOverflow = true;
}

inline bool isObjMutated(uintptr_t obj) {
    if (g_mutatedOverflow) return true;
    if (!obj) return false;
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & MUTATED_SET_MASK;
    for (uint32_t probe = 0; probe < 64; ++probe) {
        uintptr_t slot = g_mutatedObjs[(h + probe) & MUTATED_SET_MASK];
        if (slot == obj) return true;
        if (slot == 0) return false;
    }
    return true;
}

// Telemetry counters for Phase 3 pre-filter effectiveness
std::atomic<uint64_t> g_aiCollFilteredOut{0};
std::atomic<uint64_t> g_aiCollSpecSkipped{0};
std::atomic<uint64_t> g_aiCollFlag1A9Skip{0};
std::atomic<uint64_t> g_aiCollDirectRan{0};
std::atomic<uint64_t> g_aiCollDispatched{0};
std::atomic<uint64_t> g_aiCollDirtyFallback{0};
std::atomic<uint64_t> g_crushFilteredOut{0};
std::atomic<uint64_t> g_aiMode1Reasons[5]{}; // 0=air, 1=st5, 2=trans3EC, 3=terr, 4=c1match
uint64_t g_dirtySrc[4]{}; // 0=dir786_self, 1=vehInf_other, 2=mode1, 3=otherMods
uint64_t g_dir786BlockCnt[7]{}; // histogram of blockType 1..6 hitting Dir786
uint64_t g_s3OtherModCalls = 0;
uintptr_t g_s3HotOtherFn = 0;
uint64_t g_b56PassCacheHit = 0;

// Per-tick open-addressed cache for Monotonicity Theorem on sub_69D240(selfObj, goalPos, 0):
// If sub_69D240(selfObj, gp, 0) with [ai+0x180]==0 returns TRUE, then ignoring ANY otherId MUST also return TRUE!
struct GoalPassCacheSlot {
    uintptr_t obj;
    uint32_t  frame;
    uint8_t   passable0; // 1 = passable even with ignoreId=0 -> guaranteed no-op for ALL b5/b6->case5 this tick!
};
constexpr uint32_t GOAL_PASS_CAP = 4096;
constexpr uint32_t GOAL_PASS_MASK = GOAL_PASS_CAP - 1;
GoalPassCacheSlot g_goalPassCache[GOAL_PASS_CAP]{};
uint32_t          g_goalPassGen = 1;

inline void bumpGoalPassGen() {
    g_goalPassGen++;
    if (g_goalPassGen == 0) {
        std::memset(g_goalPassCache, 0, sizeof(g_goalPassCache));
        g_goalPassGen = 1;
    }
}

inline int lookupGoalPass0(uintptr_t obj, uint32_t curGen) {
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & GOAL_PASS_MASK;
    for (uint32_t p = 0; p < 16; ++p) {
        const GoalPassCacheSlot& s = g_goalPassCache[(h + p) & GOAL_PASS_MASK];
        if (s.frame != curGen) return -1;
        if (s.obj == obj) return s.passable0 ? 1 : 0;
    }
    return -1;
}

inline void storeGoalPass0(uintptr_t obj, uint32_t curGen, bool pass0) {
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & GOAL_PASS_MASK;
    for (uint32_t p = 0; p < 16; ++p) {
        GoalPassCacheSlot& s = g_goalPassCache[(h + p) & GOAL_PASS_MASK];
        if (s.frame != curGen || s.obj == obj) {
            s.obj = obj;
            s.frame = curGen;
            s.passable0 = pass0 ? 1 : 0;
            return;
        }
    }
}

// Deterministic checkpoint logging (verify bit-exact PosHash across F8=OFF vs F8=ON!)
uint32_t g_lastDetCheckFrame = 0;

std::atomic<bool> g_unloading{false};
std::atomic<bool> g_affinityEnabled{false};    // F9 default OFF (avoid single-core thermal throttling on laptops)
std::atomic<bool> g_affinityApplied{false};
std::atomic<bool> g_multiCoreEnabled{true};    // F8 default ON: 100% DETERMINISTIC 6-Core Collision Engine!
std::atomic<bool> g_pathUnlockEnabled{true};   // F7 (full 16000 cells + Q2Cap 32, NO throttling!)
bool g_pathUnlockApplied = false;
uint32_t g_origMaxCellsPerFrame = 0;
bool g_savedOrigMaxCells = false;

DWORD g_mainThreadId = 0;
HMODULE g_selfModule = nullptr;
FILE* g_logFile = nullptr;
FILE* g_csvFile = nullptr;
std::wstring g_dllDir;

inline void recordSample(BucketId id, int64_t dt) {
    BucketStats& s = g_stats[id];
    s.ticks += dt;
    if (dt > s.maxTicks) s.maxTicks = dt;
    s.calls++;
}

std::atomic<bool> g_crashLogged{false};
thread_local int  g_inSafeProbe = 0;

static LONG CALLBACK CrashVehHandler(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (g_inSafeProbe > 0) return EXCEPTION_CONTINUE_SEARCH;

    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_PRIV_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW &&
        code != 0xC0000409u /* STATUS_STACK_BUFFER_OVERRUN */) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (g_crashLogged.exchange(true)) return EXCEPTION_CONTINUE_SEARCH;

    if (g_logFile) {
        CONTEXT* c = ep->ContextRecord;
        uintptr_t eip = static_cast<uintptr_t>(c->Eip);
        char modPath[MAX_PATH] = "<unknown>";
        uintptr_t modOff = eip;
        HMODULE hMod = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(eip), &hMod) && hMod) {
            GetModuleFileNameA(hMod, modPath, MAX_PATH);
            modOff = eip - reinterpret_cast<uintptr_t>(hMod);
        }
        const char* baseName = modPath;
        for (const char* p = modPath; *p; ++p) {
            if (*p == '\\' || *p == '/') baseName = p + 1;
        }

        uintptr_t faultAddr = (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
            ? static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]) : 0;
        uintptr_t rwOp = (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 1)
            ? static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[0]) : 0;

        fprintf(g_logFile,
                "\n!!!!!!!!!!!!!!!!!!!! [RA3REVO CRASH CAUGHT] !!!!!!!!!!!!!!!!!!!!\n"
                "Exception=0x%08lX (%s addr=0x%08X) | EIP=0x%08X (%s+0x%X)\n"
                "TID=%lu (MainTID=%lu) | F7=%s F8=%s F9=%s | CollJobs=%u ObjMeta=%u\n"
                "EAX=0x%08lX EBX=0x%08lX ECX=0x%08lX EDX=0x%08lX\n"
                "ESI=0x%08lX EDI=0x%08lX EBP=0x%08lX ESP=0x%08lX\n"
                "Stack[0..15]:",
                code, (rwOp == 1 ? "WRITE" : (rwOp == 8 ? "EXEC" : "READ")),
                static_cast<unsigned>(faultAddr),
                static_cast<unsigned>(eip), baseName, static_cast<unsigned>(modOff),
                GetCurrentThreadId(), g_mainThreadId,
                g_pathUnlockEnabled.load() ? "ON" : "OFF",
                g_multiCoreEnabled.load() ? "ON" : "OFF",
                g_affinityEnabled.load() ? "ON" : "OFF",
                g_collJobCount, g_objMetaCount,
                c->Eax, c->Ebx, c->Ecx, c->Edx,
                c->Esi, c->Edi, c->Ebp, c->Esp);
        g_inSafeProbe++;
        __try {
            const uint32_t* sp = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(c->Esp));
            for (int i = 0; i < 16; ++i) {
                fprintf(g_logFile, " %08X", sp[i]);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            fprintf(g_logFile, " <unreadable>");
        }
        g_inSafeProbe--;
        fprintf(g_logFile, "\n!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!\n");
        fflush(g_logFile);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---------------------------------------------------------------------------
// Safe memory helpers & reversible patching
// ---------------------------------------------------------------------------
static bool safeReadPtr(uintptr_t addr, uintptr_t* out) {
    bool ok = false;
    g_inSafeProbe++;
    __try {
        *out = *reinterpret_cast<uintptr_t*>(addr);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    g_inSafeProbe--;
    return ok;
}

static bool safeReadU32(uintptr_t addr, uint32_t* out) {
    bool ok = false;
    g_inSafeProbe++;
    __try {
        *out = *reinterpret_cast<uint32_t*>(addr);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    g_inSafeProbe--;
    return ok;
}

static bool safeWriteU32(uintptr_t addr, uint32_t val) {
    bool ok = false;
    g_inSafeProbe++;
    __try {
        *reinterpret_cast<uint32_t*>(addr) = val;
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    g_inSafeProbe--;
    return ok;
}

static void safeReadPlayerName(uintptr_t player, char outBuf[32]) {
    outBuf[0] = '\0';
    g_inSafeProbe++;
    __try {
        const char* p = *reinterpret_cast<const char**>(player + ra3::OFF_Player_NameAsciiPtr);
        if (p) {
            for (int i = 0; i < 31; ++i) {
                char c = p[i];
                if (c == '\0') { outBuf[i] = '\0'; break; }
                outBuf[i] = (c >= 32 && c < 127) ? c : '?';
            }
            outBuf[31] = '\0';
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
    }
    g_inSafeProbe--;
}

struct BytePatch {
    uintptr_t addr = 0;
    uint8_t orig[16]{};
    size_t len = 0;
    bool active = false;
};

std::vector<BytePatch> g_bytePatches;
std::mutex g_patchMutex;

bool applyBytesPatch(uintptr_t addr, const uint8_t* expectedOrig, const uint8_t* newBytes, size_t len) {
    if (!addr || len == 0 || len > 16) return false;
    std::lock_guard<std::mutex> lock(g_patchMutex);

    uint8_t cur[16]{};
    std::memcpy(cur, reinterpret_cast<const void*>(addr), len);
    if (expectedOrig && std::memcmp(cur, expectedOrig, len) != 0) {
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(addr), len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), newBytes, len);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(addr), len);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<void*>(addr), len, oldProt, &dummy);

    BytePatch bp{};
    bp.addr = addr;
    bp.len = len;
    bp.active = true;
    std::memcpy(bp.orig, cur, len);
    g_bytePatches.push_back(bp);
    return true;
}

bool patchVtableSlot(uintptr_t slotAddr, uintptr_t expectedOrig, uintptr_t hookFn, uintptr_t* outOrig) {
    if (!slotAddr) return false;
    uintptr_t cur = 0;
    if (!safeReadPtr(slotAddr, &cur)) return false;
    if (expectedOrig != 0 && cur != expectedOrig) return false;
    if (cur == hookFn) return true;

    if (outOrig) *outOrig = cur;
    uint8_t expBytes[4], newBytes[4];
    std::memcpy(expBytes, &cur, 4);
    std::memcpy(newBytes, &hookFn, 4);
    return applyBytesPatch(slotAddr, expBytes, newBytes, 4);
}

bool patchRel32Opcode(uintptr_t siteAddr, uint8_t opcode, uintptr_t expectedTarget, void* hookFn) {
    int32_t expRel = static_cast<int32_t>(expectedTarget - (siteAddr + 5));
    uint8_t expBytes[5];
    expBytes[0] = opcode;
    std::memcpy(expBytes + 1, &expRel, 4);

    int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(hookFn) - (siteAddr + 5));
    uint8_t newBytes[5];
    newBytes[0] = opcode;
    std::memcpy(newBytes + 1, &newRel, 4);
    return applyBytesPatch(siteAddr, expBytes, newBytes, 5);
}

bool patchCallSiteE8(uintptr_t callAddr, uintptr_t expectedTarget, void* hookFn) {
    return patchRel32Opcode(callAddr, 0xE8, expectedTarget, hookFn);
}

bool patchJmpSiteE9(uintptr_t jmpAddr, uintptr_t expectedTarget, void* hookFn) {
    return patchRel32Opcode(jmpAddr, 0xE9, expectedTarget, hookFn);
}

void restoreAllPatches() {
    std::lock_guard<std::mutex> lock(g_patchMutex);
    for (auto it = g_bytePatches.rbegin(); it != g_bytePatches.rend(); ++it) {
        if (!it->active) continue;
        DWORD oldProt = 0;
        if (VirtualProtect(reinterpret_cast<void*>(it->addr), it->len, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(reinterpret_cast<void*>(it->addr), it->orig, it->len);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(it->addr), it->len);
            DWORD dummy = 0;
            VirtualProtect(reinterpret_cast<void*>(it->addr), it->len, oldProt, &dummy);
        }
        it->active = false;
    }
    if (g_savedOrigMaxCells) {
        uintptr_t ps = 0;
        if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps) {
            safeWriteU32(ps + ra3::OFF_PathSettings_MaxCells, g_origMaxCellsPerFrame);
        }
    }
    DWORD oldProt = 0;
    if (VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, PAGE_EXECUTE_READWRITE, &oldProt)) {
        *reinterpret_cast<uint8_t*>(ra3::ADDR_Pathfind_Q2Cap_Imm8) = 0x02;
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1);
        DWORD dummy = 0;
        VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, oldProt, &dummy);
    }
}

// ---------------------------------------------------------------------------
// F7 Pathfinding Throttle Unlock (full 16000 cells + Q2Cap 32 — zero AI stuck!)
// ---------------------------------------------------------------------------
void applyPathfindUnlock(bool enable, bool logChange = true) {
    uintptr_t ps = 0;
    uint32_t curCap = 0;
    bool updatedCap = false;
    if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps) {
        if (safeReadU32(ps + ra3::OFF_PathSettings_MaxCells, &curCap) && curCap > 0 && curCap < 200000) {
            if (!g_savedOrigMaxCells) {
                g_origMaxCellsPerFrame = curCap;
                g_savedOrigMaxCells = true;
            }
            uint32_t target = enable ? std::clamp(g_origMaxCellsPerFrame * 8u, 8000u, 65536u) : g_origMaxCellsPerFrame;
            if (curCap != target) {
                safeWriteU32(ps + ra3::OFF_PathSettings_MaxCells, target);
                curCap = target;
                updatedCap = true;
            }
            g_pathUnlockApplied = true;
        }
    }

    uint8_t newImm = enable ? 0x20 : 0x02;
    DWORD oldProt = 0;
    if (VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, PAGE_EXECUTE_READWRITE, &oldProt)) {
        *reinterpret_cast<uint8_t*>(ra3::ADDR_Pathfind_Q2Cap_Imm8) = newImm;
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1);
        DWORD dummy = 0;
        VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, oldProt, &dummy);
    }

    if (g_logFile && (logChange || updatedCap)) {
        fprintf(g_logFile, "[F7 PATHFIND-UNLOCK] %s: maxCellsPerFrame=%u (orig=%u), Q2_RepathCap=%u (orig=2)\n",
                enable ? "ENABLED" : "DISABLED", curCap, g_origMaxCellsPerFrame, static_cast<unsigned>(newImm));
        fflush(g_logFile);
    }
}

// ---------------------------------------------------------------------------
// F9 Thread Affinity
// ---------------------------------------------------------------------------
void applyThreadAffinity(bool enable) {
    DWORD_PTR procMask = 0, sysMask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) || procMask == 0) return;

    int cpuCount = 0;
    for (int i = 0; i < 32; ++i) {
        if (procMask & (static_cast<DWORD_PTR>(1) << i)) cpuCount++;
    }

    DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    int movedOthers = 0;

    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (g_pool.isWorkerThreadId(te.th32ThreadID)) continue;
            HANDLE hThread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!hThread) continue;
            if (enable && cpuCount >= 4 && g_mainThreadId != 0) {
                if (te.th32ThreadID == g_mainThreadId) {
                    SetThreadAffinityMask(hThread, static_cast<DWORD_PTR>(1));
                    SetThreadPriority(hThread, THREAD_PRIORITY_ABOVE_NORMAL);
                } else {
                    DWORD_PTR otherMask = procMask & ~static_cast<DWORD_PTR>(0x3);
                    if (otherMask) {
                        SetThreadAffinityMask(hThread, otherMask);
                        movedOthers++;
                    }
                }
            } else {
                SetThreadAffinityMask(hThread, procMask);
                if (te.th32ThreadID == g_mainThreadId) {
                    SetThreadPriority(hThread, THREAD_PRIORITY_NORMAL);
                }
            }
            CloseHandle(hThread);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);

    if (g_logFile) {
        fprintf(g_logFile, "[F9 AFFINITY] %s: MainThread(tid=%lu)->Core0, %u Workers->Cores 1..%u, %d other threads->mask 0x%llX\n",
                enable ? "ENABLED" : "DISABLED", g_mainThreadId, g_pool.workerCount(), g_pool.workerCount(),
                movedOthers, static_cast<unsigned long long>(enable ? (procMask & ~static_cast<DWORD_PTR>(0x3)) : procMask));
        fflush(g_logFile);
    }
}

// ---------------------------------------------------------------------------
// Telemetry helpers
// ---------------------------------------------------------------------------
uint32_t readSimFrame() {
    uintptr_t gl = 0;
    uint32_t f = 0;
    if (safeReadPtr(ra3::PTR_TheGameLogic, &gl) && gl) {
        safeReadU32(gl + ra3::OFF_GameLogic_Frame, &f);
    }
    return f;
}

void readUpdateModuleCounts(uint32_t counts[4]) {
    counts[0] = counts[1] = counts[2] = counts[3] = 0;
    uintptr_t gl = 0;
    if (!safeReadPtr(ra3::PTR_TheGameLogic, &gl) || !gl) return;
    for (int i = 0; i < 4; ++i) {
        uintptr_t base = gl + ra3::OFF_GameLogic_UpdateLists + i * 16;
        uintptr_t beg = 0, end = 0;
        if (safeReadPtr(base, &beg) && safeReadPtr(base + 4, &end) && end >= beg && (end - beg) < (1u << 24)) {
            counts[i] = static_cast<uint32_t>((end - beg) / 4);
        }
    }
}

// ---------------------------------------------------------------------------
// Typedefs & originals
// ---------------------------------------------------------------------------
using FnVoidThiscall  = void(__thiscall*)(void*);
using FnU32_0         = uint32_t(__thiscall*)(void*);
using FnU32_1         = uint32_t(__thiscall*)(void*, uint32_t);
using FnVoidCdecl     = void(__cdecl*)();
using FnU32_2         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t);
using FnU32_3         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t);
using FnU32_4         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnU32_6         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
using FnIntThiscall   = void(__thiscall*)(void*, int);
using FnPtrThiscall   = void(__thiscall*)(void*, void*);
using FnBoolThiscall  = uint8_t(__thiscall*)(void*);
using FnBoolU8        = uint8_t(__thiscall*)(void*, uint8_t);
using FnI8Thiscall    = int8_t(__thiscall*)(void*);
using FnU32Ptr        = uint32_t(__thiscall*)(void*, void*);
using FnPtrThiscall0  = void*(__thiscall*)(void*);
using FnFindContain   = void*(__thiscall*)(void*, void*, uint32_t);
using FnSub75CE20          = uint8_t(__thiscall*)(void*, void*, uint32_t);
using FnU32Ptr1            = uint32_t(__thiscall*)(void*, void*);
using FnFloatPtr1          = float(__thiscall*)(void*, void*);
using FnHandleCollWithUnit = uint8_t(__thiscall*)(void*, void*, void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnCanContain    = uint8_t(__thiscall*)(void*, void*, uint32_t, uint32_t);
using FnIsOverlapping = uint8_t(__thiscall*)(void*, void*, int);
using FnObjCollTest   = uint8_t(__thiscall*)(void*, void*, void*, void*);
using FnObjOnCollide  = void(__thiscall*)(void*, void*, void*, void*);
using FnUpdateMod     = uint32_t(__thiscall*)(void*);

FnVoidThiscall g_origGameEngineUpdate  = nullptr;
FnIntThiscall  g_origGameLogicUpdate   = nullptr;
FnVoidThiscall g_origPartitionUpdate   = nullptr;
FnVoidThiscall g_origCollisionUpdate   = nullptr;
FnVoidThiscall g_origShroudUpdate      = nullptr;
FnVoidThiscall g_origTheAIUpdate       = nullptr;
FnVoidThiscall g_origPathfindUpdate    = nullptr;
FnVoidThiscall g_origScriptEngUpdate   = nullptr;
FnVoidThiscall g_origGameClientUpdate  = nullptr;
FnVoidThiscall g_origDisplayUpdate     = nullptr;
FnVoidThiscall g_origAptPlayerUpdate   = nullptr;
FnVoidThiscall g_origAudioUpdate       = nullptr;

FnVoidThiscall g_origAIPlayerUpdate    = nullptr;
FnPtrThiscall  g_origAIBuildMgrUpd     = nullptr;
FnPtrThiscall  g_origAIStrategyMgrUpd  = nullptr;
FnPtrThiscall  g_origAIEconomyMgrUpd   = nullptr;
FnPtrThiscall  g_origAIEmergMgrUpd     = nullptr;
FnU32_1        g_origAIBaseBldrUpd     = nullptr;
FnU32_1        g_origAIUpgSciUpd       = nullptr;
FnU32_1        g_origAIBuildStateUpd   = nullptr;
FnU32_1        g_origAIBuildStruct5C   = nullptr;
using FnHeurEval = float(__thiscall*)(void*, void*, float*);
FnHeurEval     g_origPwrAdv89AE70      = nullptr;
FnHeurEval     g_origHasObj89B9F0      = nullptr;
FnU32_0        g_origWeaponSetUpd      = nullptr;
FnVoidThiscall g_origStrat8C8E60       = nullptr;
FnObjCollTest  g_origObjCollTest       = nullptr;
FnObjOnCollide g_origObjOnCollide      = nullptr;

bool g_runtimeHooksInstalled = false;

// ---------------------------------------------------------------------------
// Phase 3: 100% DETERMINISTIC 6-Core Parallel Collision Engine
//   1. Narrow-Phase (0x006FBE70): proven pure leaf geometry -> disjoint pair->state write.
//   2. AIUpdateInterface::onCollide (0x007B78D0) & CrushCollide (0x007A34E0) Pre-Filter:
//      100% monotonic read-only checks + SSE2 m_collidedIDs scan on 6 Zen4 cores.
//      Writes ONLY a per-job bitmask; Main Thread dispatches surviving calls in
//      100% BIT-FOR-BIT IDENTICAL hash-bucket & module order!
// ---------------------------------------------------------------------------
inline bool sse2ContainsU32(const uint32_t* begin, const uint32_t* end, uint32_t target) {
    size_t n = static_cast<size_t>(end - begin);
    size_t i = 0;
    if (n >= 4) {
        __m128i vt = _mm_set1_epi32(static_cast<int>(target));
        for (; i + 4 <= n; i += 4) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(begin + i));
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(v, vt)) != 0) return true;
        }
    }
    for (; i < n; ++i) {
        if (begin[i] == target) return true;
    }
    return false;
}

inline bool canObjAirHover(uintptr_t obj) {
    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
    if ((*reinterpret_cast<uint32_t*>(tmpl + 0xC0) >> 14) & 1u) return true;
    uintptr_t ai = *reinterpret_cast<uintptr_t*>(obj + 0x374);
    if (!ai) return false;
    uintptr_t loco = *reinterpret_cast<uintptr_t*>(ai + 0x21C);
    if (!loco) return false;
    uintptr_t locoTmpl = *reinterpret_cast<uintptr_t*>(loco + 0x04);
    return (*reinterpret_cast<uint8_t*>(locoTmpl + 0x08) & 8u) != 0;
}

// Complete 100% pure read-only parallel Stage 1 Reset (0x00998010) across 5 cores!
// Disjoint bucket ranges -> disjoint writes to pair->state (+0x10 = 0).
// Rare dead pairs (nodeA->coll==0 || nodeB->coll==0) are recorded in per-chunk lists
// and unlinked sequentially on the Main Thread in exact bucket order into [inner+0xC05C]!
void parallelStage1ResetChunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<Stage1ResetCtx*>(ctxPtr);
    uint32_t bStart = (chunkIdx * static_cast<uint32_t>(ra3::NUM_CollInner_Buckets)) / ctx->numChunks;
    uint32_t bEnd   = ((chunkIdx + 1) * static_cast<uint32_t>(ra3::NUM_CollInner_Buckets)) / ctx->numChunks;
    auto* buckets = reinterpret_cast<uintptr_t*>(ctx->inner + ra3::OFF_CollInner_Buckets);
    uint32_t dCnt = 0;

    for (uint32_t b = bStart; b < bEnd; ++b) {
        uintptr_t pair = buckets[b];
        while (pair) {
            uintptr_t next = *reinterpret_cast<uintptr_t*>(pair + 0x30);
            uintptr_t nA   = *reinterpret_cast<uintptr_t*>(pair + 0x00);
            uintptr_t nB   = *reinterpret_cast<uintptr_t*>(pair + 0x04);
            if (!nA || !nB) { pair = next; continue; }
            if (*reinterpret_cast<uint32_t*>(nA + 0x14) != 0 || *reinterpret_cast<uint32_t*>(nB + 0x14) != 0) {
                if (*reinterpret_cast<uintptr_t*>(nA + 0x04) != 0 && *reinterpret_cast<uintptr_t*>(nB + 0x04) != 0) {
                    *reinterpret_cast<uint32_t*>(pair + 0x10) = 0;
                } else {
                    if (dCnt < 1024) {
                        ctx->deadPairs[chunkIdx][dCnt++] = pair;
                    } else {
                        ctx->overflow.store(true, std::memory_order_relaxed);
                    }
                }
            }
            pair = next;
        }
    }
    ctx->deadCount[chunkIdx] = dCnt;
}

void runParallelStage1Reset(uintptr_t inner) {
    uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, ra3::WorkerPool::MAX_WORKERS + 1u);
    if (nChunks < 2) {
        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage1_Reset)(reinterpret_cast<void*>(inner));
        return;
    }
    g_stage1Ctx.inner = inner;
    g_stage1Ctx.numChunks = nChunks;
    g_stage1Ctx.overflow.store(false, std::memory_order_relaxed);
    for (uint32_t c = 0; c < nChunks; ++c) g_stage1Ctx.deadCount[c] = 0;

    g_pool.parallelFor(nChunks, &parallelStage1ResetChunk, &g_stage1Ctx);

    if (g_stage1Ctx.overflow.load(std::memory_order_relaxed)) {
        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage1_Reset)(reinterpret_cast<void*>(inner));
        return;
    }

    // Sequential unlink in EXACT bucket order -> bit-exact freelist [inner+0xC05C]!
    for (uint32_t c = 0; c < nChunks; ++c) {
        uint32_t n = g_stage1Ctx.deadCount[c];
        for (uint32_t i = 0; i < n; ++i) {
            uintptr_t pair = g_stage1Ctx.deadPairs[c][i];
            uintptr_t next = *reinterpret_cast<uintptr_t*>(pair + 0x30);
            uintptr_t prevPtr = *reinterpret_cast<uintptr_t*>(pair + 0x2C);
            if (next) {
                *reinterpret_cast<uintptr_t*>(next + 0x2C) = prevPtr;
            }
            *reinterpret_cast<uintptr_t*>(prevPtr) = next;
            *reinterpret_cast<uintptr_t*>(pair + 0x2C) = 0;
            uintptr_t flHead = *reinterpret_cast<uintptr_t*>(inner + 0xC05C);
            *reinterpret_cast<uintptr_t*>(pair + 0x30) = flHead;
            *reinterpret_cast<uintptr_t*>(inner + 0xC05C) = pair;
        }
    }
    *reinterpret_cast<uint32_t*>(inner + 0xC060) = static_cast<uint32_t>(ra3::NUM_CollInner_Buckets - 1);
    *reinterpret_cast<uintptr_t*>(inner + 0xC064) = 0;

    if (g_verifyEnabled) {
        g_verifyChecks++;
        g_verifyS1Chk++;
        auto* buckets = reinterpret_cast<uintptr_t*>(inner + ra3::OFF_CollInner_Buckets);
        for (size_t b = 0; b < ra3::NUM_CollInner_Buckets; ++b) {
            uintptr_t pair = buckets[b];
            while (pair) {
                uintptr_t nA = *reinterpret_cast<uintptr_t*>(pair + 0x00);
                uintptr_t nB = *reinterpret_cast<uintptr_t*>(pair + 0x04);
                if (*reinterpret_cast<uint32_t*>(nA + 0x14) != 0 || *reinterpret_cast<uint32_t*>(nB + 0x14) != 0) {
                    if (*reinterpret_cast<uintptr_t*>(nA + 0x04) == 0 || *reinterpret_cast<uintptr_t*>(nB + 0x04) == 0 ||
                        *reinterpret_cast<uint32_t*>(pair + 0x10) != 0) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] Stage1Reset bucket=%zu pair=0x%08X state=%u\n",
                                    b, static_cast<unsigned>(pair), *reinterpret_cast<uint32_t*>(pair + 0x10));
                            fflush(g_logFile);
                        }
                        break;
                    }
                }
                pair = *reinterpret_cast<uintptr_t*>(pair + 0x30);
            }
        }
    }
}

// Phase 4B: 5-Core Per-Object Pre-Pass — computes all per-unit invariants ONCE per ~1,800 unique colliders
// instead of redundantly 80,000+ times per tick!
void parallelObjMetaChunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<CollBatchCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx->metaCount) / ctx->numChunks;
    uint32_t end   = ((chunkIdx + 1) * ctx->metaCount) / ctx->numChunks;
    if (start >= end) return;

    int64_t t0 = qpcNow();
    for (uint32_t i = start; i < end; ++i) {
        ObjCollMeta& m = ctx->metas[i];
        uintptr_t coll = m.coll;
        uintptr_t obj  = coll - 0x74;
        uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
        uintptr_t ai   = *reinterpret_cast<uintptr_t*>(obj + 0x374);

        m.obj    = obj;
        m.tmpl   = tmpl;
        m.ai     = ai;
        m.aiMod  = 0;
        m.crushMod = 0;
        m.goalObj  = nullptr;
        m.objId    = *reinterpret_cast<uint32_t*>(obj + 0xDC);
        m.waitLim  = 0;
        if (!tmpl) {
            m.tmplC0 = m.tmplCC = m.tmplD4 = 0;
            m.selfPrio = 0;
            m.crusherLv = 0;
            m.crushableLv = 0;
            m.f1 = 0;
            m.f2 = 0x80u;
            continue;
        }
        m.tmplC0   = *reinterpret_cast<uint32_t*>(tmpl + 0xC0);
        m.tmplCC   = *reinterpret_cast<uint32_t*>(tmpl + 0xCC);
        m.tmplD4   = *reinterpret_cast<uint32_t*>(tmpl + 0xD4);

        uintptr_t tmpl14 = *reinterpret_cast<uintptr_t*>(tmpl + 0x14);
        uint32_t prio = tmpl14 ? *reinterpret_cast<uint32_t*>(tmpl14 + 0x12C) : 0u;
        if (((*reinterpret_cast<uint32_t*>(obj + 0x90)) >> 21) & 1u) prio += 100u;
        m.selfPrio = prio;

        uint8_t f1 = 0;
        uint8_t f2 = 0;

        // Scan collide module vector ONCE per object!
        uintptr_t beg = *reinterpret_cast<uintptr_t*>(coll + 0x2A0);
        uintptr_t endM = *reinterpret_cast<uintptr_t*>(coll + 0x2A4);
        if (endM > beg) {
            auto** mods = reinterpret_cast<uintptr_t**>(beg);
            size_t cnt = (endM - beg) >> 2;
            for (size_t k = 0; k < cnt; ++k) {
                uintptr_t mod = reinterpret_cast<uintptr_t>(mods[k]);
                if (!mod) continue;
                uintptr_t vtMod = *reinterpret_cast<uintptr_t*>(mod);
                if (!vtMod) { f2 |= 0x80u; continue; }
                uintptr_t fn  = *reinterpret_cast<uintptr_t*>(vtMod);
                if (fn == ra3::FN_AIUpdate_OnCollide) {
                    if (!m.aiMod) m.aiMod = mod;
                    else f2 |= 0x80u;
                } else if (fn == ra3::FN_CrushCollide_OnCollide) {
                    if (!m.crushMod) m.crushMod = mod;
                    else f2 |= 0x80u;
                } else if (fn == 0x007C8940u) {
                    if (*reinterpret_cast<uint8_t*>(mod + 0x1Cu) != 0) f2 |= 0x80u;
                } else if (fn == 0x006D40E0u) {
                    // Audited CollideMod_6D40E0: calls [mod-4]->vfn+0x10(otherObj) first!
                    //   0x007A8B80 always returns false (100% no-op!)
                    //   0x00791FD0 returns false when [base+0x24]==[base+0x28] || [base+0x20]==0!
                    uintptr_t base4 = mod - 4;
                    uintptr_t vt4 = *reinterpret_cast<uintptr_t*>(base4);
                    uintptr_t fn10 = vt4 ? *reinterpret_cast<uintptr_t*>(vt4 + 0x10) : 0;
                    if (fn10 == 0x007A8B80u) {
                        // always no-op!
                    } else if (fn10 == 0x00791FD0u) {
                        if (*reinterpret_cast<uintptr_t*>(base4 + 0x24) != *reinterpret_cast<uintptr_t*>(base4 + 0x28) &&
                            *reinterpret_cast<uintptr_t*>(base4 + 0x20) != 0) {
                            f2 |= 0x80u;
                        }
                    } else {
                        f2 |= 0x80u;
                    }
                } else if (fn == 0x007CD250u) {
                    // Audited CollideMod_7CD250: returns immediately with ZERO writes when dword[mod+0x14] == 0!
                    if (*reinterpret_cast<uint32_t*>(mod + 0x14u) != 0) f2 |= 0x80u;
                } else {
                    f2 |= 0x80u;
                }
            }
        }

        // Common object flags
        if ((*reinterpret_cast<uintptr_t*>(obj + 0x328) != 0) ||
            (*reinterpret_cast<uintptr_t*>(obj + 0x32C) != *reinterpret_cast<uintptr_t*>(obj + 0x330))) {
            f2 |= 0x01u; // hasContain
        }
        if (*reinterpret_cast<uint32_t*>(obj + 0x3EC) != 0) f2 |= 0x02u; // hasTransport3EC
        if ((*reinterpret_cast<uint32_t*>(obj + 0x26C) & 0x20u) != 0) f2 |= 0x04u; // statusBit5
        if (((*reinterpret_cast<uint32_t*>(obj + 0x8C)) >> 6) & 1u) f2 |= 0x08u; // flag8CBit6
        if (((*reinterpret_cast<uint32_t*>(obj + 0x80)) >> 4) & 1u) f2 |= 0x10u; // selfFlagsSkip (== coll+0x0C)

        // Air/hover flag
        uintptr_t loco = ai ? *reinterpret_cast<uintptr_t*>(ai + 0x21C) : 0;
        bool airHover = ((m.tmplC0 >> 14) & 1u) != 0;
        if (!airHover && loco) {
            uintptr_t locoTmpl = *reinterpret_cast<uintptr_t*>(loco + 0x04);
            if (locoTmpl) airHover = ((*reinterpret_cast<uint8_t*>(locoTmpl + 0x08) & 8u) != 0);
        }
        if (airHover) f1 |= 0x01u;

        // AI invariants
        if (ai) {
            uintptr_t vtAI = *reinterpret_cast<uintptr_t*>(ai);
            uint8_t mov = reinterpret_cast<FnBoolU8>(ra3::FN_AI_IsMoving)(reinterpret_cast<void*>(ai), 0);
            if (mov) f1 |= 0x20u;
            uint8_t v274 = reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtAI + 0x274))(reinterpret_cast<void*>(ai));
            uint8_t s6EF = reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai));
            if (!v274 || s6EF) f1 |= 0x10u; // otherAiReject

            bool specSelf = (!mov || !v274 || s6EF);
            if (!specSelf && loco && (((*reinterpret_cast<uint32_t*>(loco + 0x40)) >> 7) & 1u)) specSelf = true;
            if (!specSelf && ((m.tmplC0 >> 10) & 1u)) {
                uintptr_t sm = *reinterpret_cast<uintptr_t*>(ai + 0x3C);
                uintptr_t st = sm ? *reinterpret_cast<uintptr_t*>(sm + 4) : 0;
                uint32_t stId = st ? *reinterpret_cast<uint32_t*>(st + 4) : 0xF423Fu;
                if (stId == 0x12u) specSelf = true;
            }
            if (specSelf) f1 |= 0x08u;

            if (m.aiMod) {
                if (*reinterpret_cast<uint8_t*>(m.aiMod + 0x414) != 0 ||
                    *reinterpret_cast<uint8_t*>(m.aiMod + 0x415) != 0 ||
                    *reinterpret_cast<uint32_t*>(m.aiMod + 0x174) > ctx->curFrame) {
                    f1 |= 0x02u; // aiPermEarly
                }
                if (((m.tmplD4 >> 12) & 1u) != 0 || *reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0) {
                    f1 |= 0x04u; // aiPermPostSt5
                }
                uint32_t elapsed = ctx->curFrame - *reinterpret_cast<uint32_t*>(ai + 0x1A0);
                if (elapsed < ctx->repathWaitFrames) f1 |= 0x40u; // onCooldown
                uint32_t wl = reinterpret_cast<FnU32_0>(0x006D8E40u)(reinterpret_cast<void*>(obj)) * 2u + 1u;
                m.waitLim = wl;
                if (*reinterpret_cast<uint32_t*>(ai + 0x190) <= wl) f1 |= 0x80u; // waitOk
            }

            m.goalObj = reinterpret_cast<FnPtrThiscall0>(*reinterpret_cast<uintptr_t*>(vtAI + 0x24C))(reinterpret_cast<void*>(ai));
        }

        // CrushCollide invariants (precomputed ONCE per object!)
        m.crusherLv   = reinterpret_cast<FnI8Thiscall>(ra3::FN_Obj_GetCrusherLevel)(reinterpret_cast<void*>(obj));
        m.crushableLv = reinterpret_cast<FnI8Thiscall>(ra3::FN_Obj_GetCrushableLevel)(reinterpret_cast<void*>(obj));

        bool crushOtherSkip = ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) != 0) || (((m.tmplCC >> 10) & 1u) != 0);
        if (!crushOtherSkip) {
            if (!reinterpret_cast<FnPtrThiscall0>(0x006DD170u)(reinterpret_cast<void*>(obj))) {
                crushOtherSkip = true;
            } else if (*reinterpret_cast<uint8_t*>(tmpl + 0x311) == 0 &&
                       (((*reinterpret_cast<uint32_t*>(obj + 0x98)) >> 27) & 1u) == 0) {
                if ((((*reinterpret_cast<uint32_t*>(obj + 0x84)) >> 19) & 1u) != 0 || !loco) {
                    crushOtherSkip = true;
                } else {
                    float spd = *reinterpret_cast<const float*>(loco + 0x38);
                    if (spd <= *reinterpret_cast<const float*>(0x00BE8B30u) ||
                        spd <= *reinterpret_cast<const float*>(0x00BE6670u)) {
                        crushOtherSkip = true;
                    }
                }
            }
        }
        if (crushOtherSkip) f2 |= 0x20u;

        bool crushSelfSkip = ((*reinterpret_cast<uint8_t*>(obj + 0x9A) & 1u) != 0) ||
                             ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) != 0) ||
                             ((f2 & 0x08u) != 0);
        if (!crushSelfSkip) {
            uintptr_t body = *reinterpret_cast<uintptr_t*>(obj + 0x378);
            if (body && *reinterpret_cast<uint8_t*>(body + 0xE0) != 0) crushSelfSkip = true;
        }
        if (crushSelfSkip) f2 |= 0x40u;

        m.f1 = f1;
        m.f2 = f2;
    }
    int64_t dt = qpcNow() - t0;
    g_mtWorkerTotalTicks.fetch_add(dt, std::memory_order_relaxed);
}

// Complete 100% pure read-only parallel evaluator for AIUpdateInterface::onCollide (0x007B78D0 + 0x00796AA0 + 0x0076CEB0)
// using precomputed ObjCollMeta (ZERO redundant virtual/function calls across 83k+ pair directions!).
inline void evalAIOnCollideMeta(const ObjCollMeta& ms, const ObjCollMeta& mo, CollDirRes& out) {
    if (ms.f1 & 0x02u) { out.aiMode = 0; return; } // aiPermEarly (414/415/174>frame)

    uintptr_t mod = ms.aiMod;
    uint32_t otherId = mo.objId;
    if (otherId == *reinterpret_cast<uint32_t*>(mod + 0x158)) { out.aiMode = 0; return; }

    uintptr_t ai = ms.ai;
    if (!ai) { out.aiMode = 1; return; }
    uintptr_t ignBeg = *reinterpret_cast<uintptr_t*>(ai + 0x474);
    uintptr_t ignEnd = *reinterpret_cast<uintptr_t*>(ai + 0x478);
    for (uintptr_t p = ignBeg; p < ignEnd; p += 0x14) {
        if (*reinterpret_cast<uint32_t*>(p + 8) == otherId) { out.aiMode = 0; return; }
    }

    // If both are air/hover, 0x76CCC0 can adjust speed -> must run original 0x007B78D0 on Main Thread!
    if ((ms.f1 & 0x01u) && (mo.f1 & 0x01u)) {
        g_aiMode1Reasons[0].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    if (otherId == *reinterpret_cast<uint32_t*>(mod + 0x4E8)) { out.aiMode = 0; return; }

    // SSE2-accelerated 0x6F0500: m_collidedIDs ([ai+0x514..0x518])
    auto* colBeg = *reinterpret_cast<const uint32_t**>(ai + 0x514);
    auto* colEnd = *reinterpret_cast<const uint32_t**>(ai + 0x518);
    if (colBeg < colEnd && sse2ContainsU32(colBeg, colEnd, otherId)) { out.aiMode = 0; return; }

    uintptr_t otherAI = mo.ai;
    if (!otherAI) { out.aiMode = 0; return; }

    uintptr_t selfObj  = ms.obj;
    uintptr_t otherObj = mo.obj;

    // Template checks (0x7B7951..0x7B79A1)
    uint32_t rel = 0xFFFFFFFFu;
    if (((ms.tmplCC >> 10) & 1u) && ((mo.tmplCC >> 10) & 1u)) {
        rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj));
        if (rel != 0) { out.aiMode = 0; return; }
    }
    if (((ms.tmplCC >> 27) & 1u) && ((mo.tmplC0 >> 10) & 1u)) {
        out.aiMode = 0; return;
    }

    // Status bit 5 (garrison/capture) -> must run full 0x007B78D0 on Main Thread
    if (ms.f2 & 0x04u) {
        g_aiMode1Reasons[1].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // Monotonic early exits directly from handleCollisionWithUnit (0x00786232 & 0x00786243)!
    if (ms.f1 & 0x04u) { out.aiMode = 0; return; }

    // Fast guard for transports (+0x3EC != 0) -> Main Thread
    if ((ms.f2 & 0x02u) || (mo.f2 & 0x02u)) {
        g_aiMode1Reasons[2].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // Ultra-fast 1-instruction precomputed reject: replaces loco+0x40, IsMoving, 2x v274, stId==0x12, 2x 6EF8A0!
    if ((ms.f1 & 0x08u) || (mo.f1 & 0x10u)) { out.aiMode = 3; return; }

    if (rel == 0xFFFFFFFFu) {
        rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj));
    }
    if (rel == 0 && reinterpret_cast<FnSub75CE20>(ra3::FN_Obj_Sub75CE20)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj), 2u)) {
        out.aiMode = 3; return;
    }

    if (((ms.tmplCC >> 10) & 1u) && rel == 2u) {
        if (*reinterpret_cast<uint32_t*>(selfObj + 0x454) != 1u) { out.aiMode = 3; return; }
        g_aiMode1Reasons[3].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // 0x7B7B32..0x7B7B9E: obj+0x8C bit 6 ignore-list check
    if (ms.f2 & 0x08u) {
        auto* b = *reinterpret_cast<const uint32_t**>(otherObj + 0x4B8);
        auto* e = *reinterpret_cast<const uint32_t**>(otherObj + 0x4BC);
        if (b < e && sse2ContainsU32(b, e, ms.objId)) { out.aiMode = 3; return; }
    } else if (mo.f2 & 0x08u) {
        auto* b = *reinterpret_cast<const uint32_t**>(selfObj + 0x4B8);
        auto* e = *reinterpret_cast<const uint32_t**>(selfObj + 0x4BC);
        if (b < e && sse2ContainsU32(b, e, otherId)) { out.aiMode = 3; return; }
    }

    // 0x796B8E..0x796BCC: goal-object match check using precomputed goalObj (ZERO virtual calls!)
    if (mo.goalObj == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
    if (mo.goalObj != nullptr && mo.goalObj == ms.goalObj) {
        float d2 = reinterpret_cast<FnFloatPtr1>(0x0068A450u)(reinterpret_cast<void*>(selfObj), mo.goalObj);
        float thresh = *reinterpret_cast<const float*>(0x00BE6708u);
        if (thresh > d2) { out.aiMode = 3; return; }
    }

    // 0x796D15: findBlockingAhead(ai, otherObj) — pure read-only, ZERO locks!
    uint32_t blockType = reinterpret_cast<FnU32Ptr1>(ra3::FN_AI_FindBlockingAhead)(
        reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj));
    if (blockType == 0) { out.aiMode = 3; return; }

    // 0x7B79F0..0x7B7A63: contain-module checks
    if (mo.f2 & 0x01u) {
        void* cm1 = reinterpret_cast<FnFindContain>(ra3::FN_Obj_FindContain)(
            reinterpret_cast<void*>(otherObj), reinterpret_cast<void*>(selfObj), 1u);
        if (cm1) {
            uintptr_t vtCM = *reinterpret_cast<uintptr_t*>(cm1);
            if (reinterpret_cast<FnCanContain>(*reinterpret_cast<uintptr_t*>(vtCM + 0x94))(
                    cm1, reinterpret_cast<void*>(selfObj), 1u, 0u)) {
                if (ms.goalObj == reinterpret_cast<void*>(otherObj)) { out.aiMode = 3; return; }
            }
        }
    }
    if (ms.f2 & 0x01u) {
        void* cm2 = reinterpret_cast<FnFindContain>(ra3::FN_Obj_FindContain)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj), 1u);
        if (cm2) {
            uintptr_t vtCM = *reinterpret_cast<uintptr_t*>(cm2);
            if (reinterpret_cast<FnCanContain>(*reinterpret_cast<uintptr_t*>(vtCM + 0x94))(
                    cm2, reinterpret_cast<void*>(otherObj), 1u, 0u)) {
                if (mo.goalObj == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
            }
        }
    }

    // 0x7B79A8..0x7B79EA: lock-free pre-check for 0x716660(selfObj)==otherObj & 0x716660(otherObj)==selfObj
    auto mightTargetMatch = [](uintptr_t obj, uintptr_t aiPtr, uint32_t targetId) -> bool {
        if ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) != 0) return false;
        uintptr_t h1 = *reinterpret_cast<uintptr_t*>(aiPtr + 0x484);
        if (h1) {
            if (*reinterpret_cast<uint32_t*>(h1 + 0x2C) == targetId ||
                *reinterpret_cast<uint32_t*>(h1 + 0x24) == targetId ||
                *reinterpret_cast<uint8_t*>(h1 + 0xA0) != 0) return true;
        }
        uintptr_t ws = *reinterpret_cast<uintptr_t*>(obj + 0x37C);
        if (ws) {
            auto* b = *reinterpret_cast<uintptr_t**>(ws + 0x24);
            auto* e = *reinterpret_cast<uintptr_t**>(ws + 0x28);
            for (auto* p = b; p < e; ++p) {
                uintptr_t w = *p;
                if (!w) continue;
                uintptr_t vtW = *reinterpret_cast<uintptr_t*>(w);
                if (!vtW) continue;
                uintptr_t sl = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtW + 0x10))(reinterpret_cast<void*>(w));
                if (sl) {
                    uintptr_t h2 = *reinterpret_cast<uintptr_t*>(sl + 0x90);
                    if (h2 && (*reinterpret_cast<uint32_t*>(h2 + 0x2C) == targetId ||
                               *reinterpret_cast<uint32_t*>(h2 + 0x24) == targetId ||
                               *reinterpret_cast<uint8_t*>(h2 + 0xA0) != 0)) return true;
                }
            }
        }
        return false;
    };
    if (mightTargetMatch(selfObj, ai, otherId)) {
        void* c1 = reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetContainerA)(reinterpret_cast<void*>(selfObj));
        if (c1 == reinterpret_cast<void*>(otherObj)) { out.aiMode = 3; return; }
    }
    if (mightTargetMatch(otherObj, otherAI, ms.objId)) {
        void* c2 = reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetContainerA)(reinterpret_cast<void*>(otherObj));
        if (c2 == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
    }

    uint8_t otherMov = (mo.f1 & 0x20u) ? 1u : 0u;
    uint32_t selfPrio  = ms.selfPrio;
    uint32_t otherPrio = mo.selfPrio;

    bool vehVsInf = (blockType != 1u) && (((mo.tmplC0 >> 10) & 1u) != 0) && (((ms.tmplC0 >> 10) & 1u) == 0);
    bool onCooldown = (ms.f1 & 0x40u) != 0;

    if ((ms.f1 & 0x80u) && !vehVsInf) {
        if (blockType > 6u) {
            out.aiMode = 3; return;
        }
        if (onCooldown && rel == 2u) {
            if (blockType == 1u || blockType == 2u || blockType == 5u) {
                out.aiMode = 3; return;
            }
        }
        if (blockType == 1u) {
            if (reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF8F0u)(
                    reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj))) {
                out.aiMode = 3; return;
            }
        } else if (blockType == 3u) {
            if (reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006F04D0u)(
                    reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj))) {
                out.aiMode = 3; return;
            }
        } else if (blockType == 6u) {
            if (reinterpret_cast<uint8_t(__thiscall*)(void*, uint32_t)>(0x006EF960u)(
                    reinterpret_cast<void*>(ai), otherId)) {
                out.aiMode = 3; return;
            }
            if (onCooldown && rel == 2u) {
                bool goesToCase5 = (selfPrio > otherPrio) ||
                    (selfPrio == otherPrio &&
                     !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                         reinterpret_cast<void*>(otherAI), reinterpret_cast<void*>(selfObj)));
                if (goesToCase5) {
                    out.aiMode = 3; return;
                }
            }
        }
    }

    out.aiMode    = 2;
    out.blockType = static_cast<uint8_t>(blockType);
    out.dirFlags  = (otherMov ? 1u : 0u) | ((rel == 2u) ? 2u : 0u) | (onCooldown ? 4u : 0u) | (vehVsInf ? 8u : 0u);
    out.selfPrio  = selfPrio;
    out.otherPrio = otherPrio;
}

// Phase 4A + 4B: Meta-accelerated CrushCollide pre-filter (fixes FrontCrushOnly=1 friendly leak -> kills 367k OthRan!)
inline bool prefilterCrushCollideMeta(const ObjCollMeta& ms, const ObjCollMeta& mo) {
    if ((mo.f2 & 0x20u) || (ms.f2 & 0x40u)) return false; // 1-cycle skip for 95% of pairs!
    if (mo.crusherLv < ms.crushableLv) return false;

    uintptr_t mod = ms.crushMod;
    auto* beg = *reinterpret_cast<const uint32_t**>(mod + 0x24);
    auto* end = *reinterpret_cast<const uint32_t**>(mod + 0x28);
    if (beg < end && sse2ContainsU32(beg, end, mo.objId)) return false;

    if (mo.crusherLv == ms.crushableLv &&
        !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006FB430u)(
            reinterpret_cast<void*>(mo.obj), reinterpret_cast<void*>(ms.obj))) {
        return false;
    }

    // 0x7A3720..0x7A37B4: Friendly-unit no-crush filter — reached for BOTH FrontCrushOnly==0 AND FrontCrushOnly==1!
    // (0x7A3657..0x7A371A is pure read-only dot-product math that either early-returns or falls through to 0x7A3720!)
    uintptr_t modData = *reinterpret_cast<uintptr_t*>(mod - 0x0C);
    if (modData &&
        (ms.tmplC0 & 1u) == 0 &&
        (*reinterpret_cast<uint32_t*>(mo.obj + 0x84) & ((1u << 28) | (1u << 22))) == 0 &&
        (((*reinterpret_cast<uint32_t*>(mo.obj + 0xB0)) >> 21) & 1u) == 0 &&
        (((*reinterpret_cast<uint32_t*>(ms.tmpl + 0xDC)) >> 7) & 1u) == 0 &&
        *reinterpret_cast<uint8_t*>(mo.tmpl + 0x310) == 0 &&
        *reinterpret_cast<uint8_t*>(modData + 0x12) == 0) {
        uint32_t rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(mo.obj), reinterpret_cast<void*>(ms.obj));
        if (rel != 0 &&
            (((*reinterpret_cast<uint32_t*>(ms.tmpl + 0xE0)) >> 15) & 1u) == 0 &&
            (((ms.f2 & 0x04u) == 0) || (((*reinterpret_cast<uint32_t*>(ms.tmpl + 0xD8)) >> 12) & 1u) == 0)) {
            return false;
        }
    }
    return true;
}

inline void evalDirMeta(const ObjCollMeta& ms, const ObjCollMeta& mo,
                        CollDirRes& out, uint32_t& outAiSkip, uint32_t& outCrushSkip) {
    out.aiMode = 0;
    out.otherMods = 0;
    if ((mo.f2 & 0x10u) || (ms.f2 & 0x10u)) return;

    if (ms.aiMod) {
        evalAIOnCollideMeta(ms, mo, out);
        if (out.aiMode == 0) outAiSkip++;
    }
    if (ms.crushMod) {
        if (prefilterCrushCollideMeta(ms, mo)) {
            out.otherMods |= 0x01u;
        } else {
            outCrushSkip++;
        }
    }
    if (ms.f2 & 0x80u) {
        out.otherMods |= 0x02u;
    }
}

void parallelCollStage3Chunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<CollBatchCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx->count) / ctx->numChunks;
    uint32_t end = ((chunkIdx + 1) * ctx->count) / ctx->numChunks;
    if (start >= end) return;

    int64_t t0 = qpcNow();
    auto fnIsOverlap = reinterpret_cast<FnIsOverlapping>(ra3::FN_Object_IsOverlapping);
    uint32_t localAiSkip = 0;
    uint32_t localCrushSkip = 0;

    for (uint32_t i = start; i < end; ++i) {
        CollJob& j = ctx->jobs[i];
        if (j.metaA == 0xFFFFu || j.metaB == 0xFFFFu) {
            j.flags = 0x80u;
            continue;
        }

        const ObjCollMeta& mA = ctx->metas[j.metaA];
        const ObjCollMeta& mB = ctx->metas[j.metaB];
        uint32_t st = j.initState;
        if (st == 0) {
            uint8_t hit = fnIsOverlap(reinterpret_cast<void*>(mA.obj), reinterpret_cast<void*>(mB.obj), 2);
            st = hit ? 1u : 2u;
            *reinterpret_cast<uint32_t*>(j.pairNode + 0x10) = st;
        }
        if (st != 1u) {
            j.flags = 0;
            continue;
        }

        j.flags = 0x01u;
        evalDirMeta(mA, mB, j.dirA, localAiSkip, localCrushSkip);
        evalDirMeta(mB, mA, j.dirB, localAiSkip, localCrushSkip);
    }

    if (localAiSkip) g_aiCollFilteredOut.fetch_add(localAiSkip, std::memory_order_relaxed);
    if (localCrushSkip) g_crushFilteredOut.fetch_add(localCrushSkip, std::memory_order_relaxed);
    int64_t dt = qpcNow() - t0;
    g_mtWorkerTotalTicks.fetch_add(dt, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(end - start, std::memory_order_relaxed);
}

void runParallelAIPrePassImpl();
void refreshSpatialRelCache();

void runParallelAIPrePass() {
    g_prePass.count = 0;
    runParallelAIPrePassImpl();
}

// Fast zero-SEH simulation frame reader & per-UpdateModule step counter (valid inside live sim hooks)
static uint32_t g_updModStep = 1u;
static uint32_t g_lastTheAiSnapObjs = 0u;

static inline uint32_t readSimFrameFast() {
    uintptr_t gl = *reinterpret_cast<const uintptr_t*>(ra3::PTR_TheGameLogic);
    return gl ? *reinterpret_cast<const uint32_t*>(gl + ra3::OFF_GameLogic_Frame) : 0u;
}

// ---------------------------------------------------------------------------
// Hook Wrappers
// ---------------------------------------------------------------------------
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
uint32_t __fastcall Hook_Team_Update(void* team, void*) {
    OptFuncScope _of(OF_TEAM_UPD);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        g_teamFullRan++;
        int64_t t0 = qpcNow();
        uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Team_Update)(team);
        recordSample(B_TEAM_UPDATE, qpcNow() - t0);
        return r;
    }
    auto* base = reinterpret_cast<const uint8_t*>(team);
    bool fastSkip = (base[ra3::OFF_Team_HasScriptConds] == 0);
    if (!fastSkip) {
        __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags));
        __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags + 16));
        __m128i any = _mm_or_si128(v0, v1);
        __m128i z = _mm_setzero_si128();
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(any, z)) == 0xFFFF) {
            fastSkip = true;
        }
    }
    if (fastSkip) {
        g_teamFastSkipped++;
        addOptFuncFastHit(OF_TEAM_UPD);
        if (g_verifyEnabled) {
            uint8_t snap[0x60];
            std::memcpy(snap, team, sizeof(snap));
            uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Team_Update)(team);
            g_verifyChecks++;
            g_verifyTeamChk++;
            if (std::memcmp(snap, team, sizeof(snap)) != 0) {
                g_verifyMismatches++;
                if (g_logFile && g_verifyMismatchLogs < 32) {
                    g_verifyMismatchLogs++;
                    fprintf(g_logFile, "[VERIFY-MISMATCH] Team::update fastSkip modified team=0x%08X (ret=%u)\n",
                            static_cast<unsigned>(reinterpret_cast<uintptr_t>(team)), r);
                    fflush(g_logFile);
                }
            }
        }
        return 0;
    }
    g_teamFullRan++;
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Team_Update)(team);
    recordSample(B_TEAM_UPDATE, qpcNow() - t0);
    return r;
}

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

// ---------------------------------------------------------------------------
// Phase 5A: 100% Deterministic 5-Core AI Tactical Target Acquisition (0x008C8E60 / 0x0089BF30)
//   1. Per-tick flat ZoneCandCache built ONCE per (SimFrame, zoneId) across ALL AI players:
//      Eliminates 99% of RB-tree walks (0xB74A10), global mutex locks (0xCD8D80), and DIV hash lookups!
//   2. Distance-first pruning BEFORE pure read-only AITargetHandler::canTarget (0x007FE650):
//      Skips 90%+ of 0x7FE650 calls while preserving exact IEEE-754 ((dz*dz)+(dy*dy))+(dx*dx) tie order!
//   3. 5-Core parallel evaluation across idle squad members + exact-order Main Thread commit (0x571F60 + 0x8B39F0)!
// ---------------------------------------------------------------------------
struct ZoneCand {
    uintptr_t obj;
    float     x;
    float     y;
    float     z;
};

struct ZoneCandSlice {
    int32_t  zoneId;
    uint32_t offset;
    uint32_t count;
    uint32_t gen;
};

constexpr uint32_t MAX_ZONE_CANDS   = 65536;
constexpr uint32_t ZONE_CACHE_HT_SZ = 1024;
constexpr uint32_t ZONE_CACHE_MASK  = ZONE_CACHE_HT_SZ - 1;

ZoneCand      g_zoneCands[MAX_ZONE_CANDS];
uint32_t      g_zoneCandCount = 0;
ZoneCandSlice g_zoneCacheHt[ZONE_CACHE_HT_SZ]{};
uint32_t      g_zoneCacheGen  = 1;
bool          g_zoneCandOverflow = false;
uint64_t      g_stratTgtSearches = 0;
uint64_t      g_stratTgtMtDisps  = 0;

inline void resetZoneCandCache() {
    g_zoneCandCount = 0;
    g_zoneCandOverflow = false;
    g_zoneCacheGen++;
    if (g_zoneCacheGen == 0) {
        std::memset(g_zoneCacheHt, 0, sizeof(g_zoneCacheHt));
        g_zoneCacheGen = 1;
    }
}

inline uintptr_t lookupGameLogicObjectMT(uintptr_t gameLogic, uint32_t objId) {
    if (!gameLogic || !objId) return 0;
    uint32_t bucketCount = *reinterpret_cast<uint32_t*>(gameLogic + 0xC4);
    if (!bucketCount) return 0;
    auto* buckets = *reinterpret_cast<uintptr_t**>(gameLogic + 0xC0);
    if (!buckets) return 0;
    uintptr_t node = buckets[objId % bucketCount];
    while (node) {
        if (*reinterpret_cast<uint32_t*>(node) == objId) {
            return *reinterpret_cast<uintptr_t*>(node + 4);
        }
        node = *reinterpret_cast<uintptr_t*>(node + 8);
    }
    return 0;
}

// Pre-warms RA3 Object's 3 lazy-cached fields ([obj+0x48] bits 0/1/2) on Main Thread BEFORE
// waking worker threads. Eliminates ALL 3 cross-machine P2P Lockstep desync vectors:
//   - Bit 0 (0x007E2920 getUnitDirectionVector2D): concurrent non-atomic `or [obj+0x48], 1` + fsincos
//   - Bit 1 (0x007DF6D0 getHeightAboveTerrain): skips recompute when GetCurrentThreadId() != [0x00D075AC]
//   - Bit 2 (0x007E2A90 getHeightAboveTerrainOrWater): sets bit 2 BEFORE storing [obj+0x5C]
static inline void prewarmObjectCachesMT(uintptr_t obj) {
    if (!obj) return;
    uint8_t fl = *reinterpret_cast<const uint8_t*>(obj + 0x48u);
    if ((fl & 7u) == 7u) return;
    if ((fl & 1u) == 0u) {
        reinterpret_cast<void*(__thiscall*)(void*)>(0x007E2920u)(reinterpret_cast<void*>(obj));
    }
    if ((fl & 2u) == 0u) {
        (void)reinterpret_cast<float(__thiscall*)(void*)>(0x007DF6D0u)(reinterpret_cast<void*>(obj));
    }
    if ((fl & 4u) == 0u) {
        (void)reinterpret_cast<float(__thiscall*)(void*)>(0x007E2A90u)(reinterpret_cast<void*>(obj));
    }
}

static const ZoneCandSlice* getOrBuildZoneCandSlice(int32_t zoneId) {
    uint32_t h = static_cast<uint32_t>(static_cast<uint32_t>(zoneId) * 2654435761u) & ZONE_CACHE_MASK;
    for (uint32_t p = 0; p < 64; ++p) {
        ZoneCandSlice& s = g_zoneCacheHt[(h + p) & ZONE_CACHE_MASK];
        if (s.gen != g_zoneCacheGen) {
            uint32_t startOff = g_zoneCandCount;
            uintptr_t partMgr   = *reinterpret_cast<uintptr_t*>(0x00CD8D08u);
            uintptr_t gameLogic = *reinterpret_cast<uintptr_t*>(ra3::PTR_TheGameLogic);
            if (partMgr && gameLogic) {
                auto fnGetSet = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
                auto fnNextNd = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);
                static const uint32_t kKinds[2] = {0x0Du, 0x0Au};
                for (int ki = 0; ki < 2; ++ki) {
                    uintptr_t setHdr = fnGetSet(reinterpret_cast<void*>(partMgr), zoneId, kKinds[ki]);
                    if (!setHdr) continue;
                    uintptr_t sentinel = setHdr + 4;
                    uintptr_t node = *reinterpret_cast<uintptr_t*>(setHdr + 8);
                    while (node && node != sentinel) {
                        uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
                        if (objId) {
                            uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                            if (obj) {
                                uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                                if (tmpl &&
                                    (((*reinterpret_cast<uint32_t*>(tmpl + 0xD4)) >> 2) & 1u) == 0 &&
                                    (((*reinterpret_cast<uint32_t*>(obj + 0x84)) >> 31) & 1u) == 0 &&
                                    (*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) == 0 &&
                                    (*reinterpret_cast<uint8_t*>(obj + 0x80) & 1u) == 0) {
                                    if (g_zoneCandCount < MAX_ZONE_CANDS) {
                                        prewarmObjectCachesMT(obj);
                                        ZoneCand& c = g_zoneCands[g_zoneCandCount++];
                                        c.obj = obj;
                                        c.x   = *reinterpret_cast<const float*>(obj + 0x38);
                                        c.y   = *reinterpret_cast<const float*>(obj + 0x3C);
                                        c.z   = *reinterpret_cast<const float*>(obj + 0x40);
                                    } else {
                                        g_zoneCandOverflow = true;
                                    }
                                }
                            }
                        }
                        node = fnNextNd(node);
                    }
                }
            }
            s.zoneId = zoneId;
            s.offset = startOff;
            s.count  = g_zoneCandCount - startOff;
            s.gen    = g_zoneCacheGen;
            return &s;
        }
        if (s.zoneId == zoneId) return &s;
    }
    g_zoneCandOverflow = true;
    return nullptr;
}

struct StratTargetJob {
    uintptr_t unit;
    uintptr_t ai;
    uintptr_t targetHandler;
    uintptr_t bestObj;
    float     ux, uy, uz;
    bool      needsSearch;
};

struct StratZoneRef {
    uint32_t             prioBits;
    int32_t              zoneId;
    const ZoneCandSlice* slice;
};

constexpr uint32_t MAX_STRAT_JOBS  = 1024;
constexpr uint32_t MAX_STRAT_ZONES = 256;
StratTargetJob g_stratJobs[MAX_STRAT_JOBS];
StratZoneRef   g_stratZones[MAX_STRAT_ZONES];

struct StratTargetBatchCtx {
    StratTargetJob*     jobs;
    const uint32_t*     searchIndices;
    uint32_t            searchCount;
    const StratZoneRef* zones;
    uint32_t            zoneCount;
    uint32_t            numChunks;
};
uint32_t g_stratSearchIdx[MAX_STRAT_JOBS];

static uintptr_t findBestTargetFast(const StratTargetJob& j, const StratZoneRef* zones, uint32_t zoneCount) {
    auto fnCanTarget = reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x007FE650u);
    void* th = reinterpret_cast<void*>(j.targetHandler);
    float ux = j.ux, uy = j.uy, uz = j.uz;

    uint32_t zi = 0;
    while (zi < zoneCount) {
        uint32_t tierPrio = zones[zi].prioBits;
        uintptr_t bestObj = 0;
        float bestDistSq = 0.0f;

        bool hitNegOne = false;
        while (zi < zoneCount && zones[zi].prioBits == tierPrio) {
            int32_t zid = zones[zi].zoneId;
            const ZoneCandSlice* sl = zones[zi].slice;
            zi++;
            if (zid == -1) {
                hitNegOne = true;
                break;
            }
            if (!sl || sl->count == 0) continue;
            const ZoneCand* cands = &g_zoneCands[sl->offset];
            uint32_t n = sl->count;
            for (uint32_t c = 0; c < n; ++c) {
                float dx = ux - cands[c].x;
                float dy = uy - cands[c].y;
                float dz = uz - cands[c].z;
                // Exact IEEE-754 instruction order matching 0x0089C0E8..0x0089C0FE: ((dz*dz)+(dy*dy))+(dx*dx)
                float distSq = ((dz * dz) + (dy * dy)) + (dx * dx);
                if (bestObj && !(bestDistSq > distSq)) continue;
                if (fnCanTarget(th, reinterpret_cast<void*>(cands[c].obj))) {
                    bestObj = cands[c].obj;
                    bestDistSq = distSq;
                }
            }
        }
        if (hitNegOne) {
            while (zi < zoneCount && zones[zi].prioBits == tierPrio) zi++;
        }
        if (bestObj) return bestObj;
    }
    return 0;
}

static void parallelStratTargetChunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<StratTargetBatchCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx->searchCount) / ctx->numChunks;
    uint32_t end   = ((chunkIdx + 1) * ctx->searchCount) / ctx->numChunks;
    for (uint32_t i = start; i < end; ++i) {
        StratTargetJob& j = ctx->jobs[ctx->searchIndices[i]];
        j.bestObj = findBestTargetFast(j, ctx->zones, ctx->zoneCount);
    }
}

void __fastcall Hook_Strat_8C8E60(void* self, void*) {
    OptFuncScope _of(OF_STRAT_TGT);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        g_origStrat8C8E60(self);
        return;
    }

    uintptr_t team = reinterpret_cast<uintptr_t(__thiscall*)(void*, uint32_t)>(0x00884CB0u)(self, 0u);
    if (!team) {
        g_origStrat8C8E60(self);
        return;
    }

    auto* vec = reinterpret_cast<uintptr_t**>(
        reinterpret_cast<void*(__thiscall*)(void*)>(0x00839E80u)(reinterpret_cast<void*>(team)));
    if (!vec || vec[0] >= vec[1]) return;

    size_t memCount = static_cast<size_t>(vec[1] - vec[0]);
    if (memCount > MAX_STRAT_JOBS) {
        g_origStrat8C8E60(self);
        return;
    }

    auto fnCurTarget = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(0x006FC780u);
    uint32_t jobCount = 0;
    uint32_t searchCount = 0;

    for (size_t i = 0; i < memCount; ++i) {
        uintptr_t unit = vec[0][i];
        if (!unit) continue;
        uintptr_t ai = *reinterpret_cast<uintptr_t*>(unit + 0x374);
        if (!ai) continue;
        uintptr_t vtAI = *reinterpret_cast<uintptr_t*>(ai);
        if (!reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtAI + 0x208))(reinterpret_cast<void*>(ai))) {
            continue;
        }
        uintptr_t curTgt = fnCurTarget(reinterpret_cast<void*>(unit));
        StratTargetJob& j = g_stratJobs[jobCount];
        j.unit = unit;
        j.ai   = ai;
        j.bestObj = curTgt;
        if (!curTgt) {
            uintptr_t th = *reinterpret_cast<uintptr_t*>(ai + 0x484);
            if (!th) continue;
            prewarmObjectCachesMT(unit);
            j.targetHandler = th;
            j.ux = *reinterpret_cast<const float*>(unit + 0x38);
            j.uy = *reinterpret_cast<const float*>(unit + 0x3C);
            j.uz = *reinterpret_cast<const float*>(unit + 0x40);
            j.needsSearch = true;
            g_stratSearchIdx[searchCount++] = jobCount;
        } else {
            j.targetHandler = 0;
            j.needsSearch = false;
        }
        jobCount++;
    }

    if (jobCount == 0) return;

    if (searchCount > 0) {
        uintptr_t base = reinterpret_cast<uintptr_t>(self);
        uintptr_t pl = *reinterpret_cast<uintptr_t*>(base + 0x2C);
        uintptr_t sk = pl ? *reinterpret_cast<uintptr_t*>(pl + 0x90) : 0;
        uintptr_t tm = sk ? *reinterpret_cast<uintptr_t*>(sk + 0x6F8) : 0;
        uintptr_t zl = tm ? *reinterpret_cast<uintptr_t*>(tm + 0x34) : 0;

        uint32_t zoneCount = 0;
        uint32_t totalCands = 0;
        if (zl) {
            uintptr_t zBeg = *reinterpret_cast<uintptr_t*>(zl + 0x08);
            uintptr_t zEnd = *reinterpret_cast<uintptr_t*>(zl + 0x0C);
            if (zEnd > zBeg) {
                size_t nRaw = (zEnd - zBeg) >> 3;
                if (nRaw > MAX_STRAT_ZONES) {
                    g_origStrat8C8E60(self);
                    return;
                }
                struct RawZoneEntry { uint32_t prioBits; int32_t zoneId; };
                const auto* raw = reinterpret_cast<const RawZoneEntry*>(zBeg);
                // Walk backwards from end-1 down to 0 (exact priority-descending order of 0x88A790!)
                for (size_t k = nRaw; k > 0; --k) {
                    const RawZoneEntry& re = raw[k - 1];
                    const ZoneCandSlice* sl = (re.zoneId != -1) ? getOrBuildZoneCandSlice(re.zoneId) : nullptr;
                    if (g_zoneCandOverflow) {
                        g_origStrat8C8E60(self);
                        return;
                    }
                    g_stratZones[zoneCount++] = StratZoneRef{re.prioBits, re.zoneId, sl};
                    if (sl) totalCands += sl->count;
                }
            }
        }

        if (zoneCount > 0) {
            g_stratTgtSearches += searchCount;
            addOptFuncFastHit(OF_STRAT_TGT, 1);
            uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, searchCount);
            if (nChunks >= 2 && (searchCount >= 4 || (searchCount >= 2 && totalCands >= 64))) {
                StratTargetBatchCtx bctx{g_stratJobs, g_stratSearchIdx, searchCount, g_stratZones, zoneCount, nChunks};
                g_stratTgtMtDisps++;
                g_pool.parallelFor(nChunks, &parallelStratTargetChunk, &bctx);
            } else {
                for (uint32_t i = 0; i < searchCount; ++i) {
                    StratTargetJob& j = g_stratJobs[g_stratSearchIdx[i]];
                    j.bestObj = findBestTargetFast(j, g_stratZones, zoneCount);
                }
            }

            if (g_verifyEnabled) {
                auto fnVan89BF30 = reinterpret_cast<uintptr_t(__thiscall*)(void*, void*)>(0x0089BF30u);
                for (uint32_t i = 0; i < searchCount; ++i) {
                    const StratTargetJob& j = g_stratJobs[g_stratSearchIdx[i]];
                    uintptr_t van = fnVan89BF30(self, reinterpret_cast<void*>(j.unit));
                    g_verifyChecks++;
                    g_verifyStratTgtChk++;
                    if (van != j.bestObj) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] Strat8C8E60 opt=0x%08X van=0x%08X unit=0x%08X\n",
                                    static_cast<unsigned>(j.bestObj), static_cast<unsigned>(van),
                                    static_cast<unsigned>(j.unit));
                            fflush(g_logFile);
                        }
                    }
                }
            }
        }
    }

    // Exact-order Main Thread commit matching 0x008C8EEC..0x008C8F21
    auto fnIssueAtk = reinterpret_cast<void(__thiscall*)(void*, void*, uint32_t)>(0x00571F60u);
    auto fnMapSlot  = reinterpret_cast<uint32_t*(__thiscall*)(void*, uint32_t*)>(0x008B39F0u);
    void* tgtMap = reinterpret_cast<void*>(team + 0x29C);
    for (uint32_t i = 0; i < jobCount; ++i) {
        const StratTargetJob& j = g_stratJobs[i];
        if (!j.bestObj) continue;
        fnIssueAtk(reinterpret_cast<void*>(j.ai + 0x24), reinterpret_cast<void*>(j.bestObj), 0u);
        uint32_t unitId = *reinterpret_cast<uint32_t*>(j.unit + 0xDC);
        uint32_t tgtId  = *reinterpret_cast<uint32_t*>(j.bestObj + 0xDC);
        uint32_t* slot = fnMapSlot(tgtMap, &unitId);
        slot[0] = tgtId;
        slot[1] = 0;
    }
}

// ---------------------------------------------------------------------------
// Phase 5B: 100% Bit-Exact Per-Tick Enemy Composition Cache for AIBuildMgr (0x008939C0)
//   Vanilla 0x008C4FB0 calls 0x008939C0 once per buildable template in queue; EVERY call
//   re-walks every enemy player's 0x0D & 0x2E RB-trees and locks global 0xCD8D80 thousands of times,
//   even though myArmyComp, enemyUnitsComp, and enemyStructsComp are 100% template-independent!
//   Here:
//     1. Lock-free Per-Tick PlayerUnitCache (0x0D units + pre-aggregated 0x2E struct histograms)
//        shared across ALL 5-7 AI players (ZERO 0xCD8D80 mutex locks!).
//     2. Per-Tick SkirmishCompCache builds myArmyComp + enemyUnitsComp + enemyStructsComp ONCE per
//        AI player, reused across all templates scored this tick, and destroyed at end of TheAI::update!
// ---------------------------------------------------------------------------
struct Ra3UnitComp {
    uint32_t  pad0;
    uintptr_t left;
    uintptr_t right;
    uintptr_t root;
    uint32_t  color;
    uint32_t  size;

    void init() {
        pad0 = 0;
        uintptr_t sent = reinterpret_cast<uintptr_t>(&left);
        left = sent;
        right = sent;
        root = 0;
        color = 0;
        size = 0;
    }
    void destroy() {
        if (root) {
            reinterpret_cast<void(__thiscall*)(void*, uintptr_t)>(0x005C7050u)(this, root);
        }
        init();
    }
    void addId(uint32_t tid, uint32_t count) {
        auto fnOpIdx = reinterpret_cast<uint32_t*(__thiscall*)(void*, const uint32_t*)>(0x0053CB30u);
        uint32_t* slot = fnOpIdx(this, &tid);
        *slot += count;
    }
};

struct CachedPlayerUnit {
    uintptr_t obj;
    uint32_t  tmplId;
    float     x;
    float     y;
    float     z;
};
struct CachedPlayerStructHist {
    uint32_t tmplId;
    uint32_t count;
    uint32_t countAlive;
};
struct PlayerCompSnap {
    int32_t  playerId;
    uint32_t unitOff;
    uint32_t unitCnt;
    uint32_t structOff;
    uint32_t structCnt;
    uint32_t gen;
};

constexpr uint32_t MAX_PL_UNIT_CACHE   = 32768;
constexpr uint32_t MAX_PL_STRUCT_HIST  = 4096;
constexpr uint32_t MAX_PL_CACHE_SLOTS  = 32;

CachedPlayerUnit       g_plUnits[MAX_PL_UNIT_CACHE];
uint32_t               g_plUnitCnt = 0;
CachedPlayerStructHist g_plStructs[MAX_PL_STRUCT_HIST];
uint32_t               g_plStructCnt = 0;
PlayerCompSnap         g_plSnaps[MAX_PL_CACHE_SLOTS]{};
uint32_t               g_plSnapCount = 0;
uint32_t               g_plSnapGen   = 1;
bool                   g_plSnapOverflow = false;

struct SkirmishCompEntry {
    uintptr_t   skirmishAI;
    bool        valid;
    Ra3UnitComp myArmy;
    Ra3UnitComp enemyUnits;
    Ra3UnitComp enemyStructs;
};
constexpr uint32_t MAX_SKIRMISH_COMPS = 16;
SkirmishCompEntry g_skirmishComps[MAX_SKIRMISH_COMPS]{};
uint32_t          g_skirmishCompCount = 0;

struct PwrAdvCacheEntry {
    int32_t   myPlayerId;
    int32_t   enemyPlayerId;
    uintptr_t paramsPtr;
    float     scoreA;
    float     scoreB;
};
constexpr uint32_t MAX_PWRADV_CACHE = 256;
PwrAdvCacheEntry g_pwrAdvCache[MAX_PWRADV_CACHE]{};
uint32_t         g_pwrAdvCacheCount = 0;
uint64_t         g_pwrAdvHits = 0;
uint64_t         g_pwrAdvMisses = 0;

// ---------------------------------------------------------------------------
// Phase 6A-2: 100% Bit-Exact Per-Tick Player 0x0F Template-Bucketed Cache
//             for AIHasObjectHeuristic (0x0089B9F0, slot 0x00C5E8E8)
// ---------------------------------------------------------------------------
struct Cached0FObj {
    uintptr_t obj;
    uint8_t   layerBit; // 1 = underwater, 2 = above water
    uint8_t   pad[3];
};
struct Cached0FBucket {
    uintptr_t ctrlPlayer;
    uintptr_t tmplPtr;
    uint32_t  objOff;
    uint32_t  objCnt;
    uint8_t   layerMaskUnion;
    uint8_t   pad[3];
};
struct Player0FSnap {
    int32_t  playerId;
    uint32_t bktOff;
    uint32_t bktCnt;
    uint32_t gen;
};
struct HasObjMemoEntry {
    uintptr_t paramsPtr;
    uintptr_t myPlayer;
    uint32_t  wantLayerMask;
    uint8_t   invert;
    uint8_t   matched;
    uint8_t   pad[2];
    uint8_t   filterBytes[0x70];
};

constexpr uint32_t MAX_0F_OBJS     = 32768;
constexpr uint32_t MAX_0F_BUCKETS  = 4096;
constexpr uint32_t MAX_0F_MEMO     = 512;

Cached0FObj     g_0fObjs[MAX_0F_OBJS];
uint32_t        g_0fObjCnt = 0;
Cached0FBucket  g_0fBkts[MAX_0F_BUCKETS];
uint32_t        g_0fBktCnt = 0;
Player0FSnap    g_0fSnaps[MAX_PL_CACHE_SLOTS]{};
uint32_t        g_0fSnapCnt = 0;
bool            g_0fOverflow = false;
HasObjMemoEntry g_hasObjMemo[MAX_0F_MEMO]{};
uint32_t        g_hasObjMemoCnt = 0;
uint64_t        g_hasObjMemoHits = 0;
uint64_t        g_hasObjCalls = 0;

struct Temp0FItem {
    uintptr_t obj;
    uintptr_t ctrlPlayer;
    uintptr_t tmplPtr;
    uint8_t   layerBit;
    uint8_t   pad[3];
};
Temp0FItem g_tmp0F[MAX_0F_OBJS];

inline void clearBldScoreCaches() {
    for (uint32_t i = 0; i < g_skirmishCompCount; ++i) {
        if (g_skirmishComps[i].valid) {
            g_skirmishComps[i].myArmy.destroy();
            g_skirmishComps[i].enemyUnits.destroy();
            g_skirmishComps[i].enemyStructs.destroy();
            g_skirmishComps[i].valid = false;
        }
    }
    g_skirmishCompCount = 0;
    g_pwrAdvCacheCount = 0;
    g_0fObjCnt = 0;
    g_0fBktCnt = 0;
    g_0fSnapCnt = 0;
    g_0fOverflow = false;
    g_hasObjMemoCnt = 0;
    g_plUnitCnt = 0;
    g_plStructCnt = 0;
    g_plSnapCount = 0;
    g_plSnapOverflow = false;
    g_plSnapGen++;
    if (g_plSnapGen == 0) g_plSnapGen = 1;
    invalidateBuildGridTickCache();
}

inline uint32_t readTmplId(uintptr_t tmpl) {
    uintptr_t p14 = *reinterpret_cast<uintptr_t*>(tmpl + 0x14);
    uintptr_t p0  = *reinterpret_cast<uintptr_t*>(p14);
    return *reinterpret_cast<uint32_t*>(p0 + 4);
}

static const PlayerCompSnap* getOrBuildPlayerCompSnap(int32_t playerId) {
    for (uint32_t i = 0; i < g_plSnapCount; ++i) {
        if (g_plSnaps[i].playerId == playerId && g_plSnaps[i].gen == g_plSnapGen) {
            g_reuseCompSnapHits++;
            return &g_plSnaps[i];
        }
    }
    if (g_plSnapCount >= MAX_PL_CACHE_SLOTS) {
        g_plSnapOverflow = true;
        return nullptr;
    }
    g_reuseCompSnapBuilds++;

    uintptr_t partMgr   = *reinterpret_cast<uintptr_t*>(0x00CD8D08u);
    uintptr_t gameLogic = *reinterpret_cast<uintptr_t*>(ra3::PTR_TheGameLogic);
    if (!partMgr || !gameLogic) return nullptr;

    auto fnGetSet = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
    auto fnNextNd = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);

    uint32_t uStart = g_plUnitCnt;
    uintptr_t uSet = fnGetSet(reinterpret_cast<void*>(partMgr), playerId, 0x0Du);
    if (uSet) {
        uintptr_t sent = uSet + 4;
        uintptr_t node = *reinterpret_cast<uintptr_t*>(uSet + 8);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj && (*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) == 0) {
                    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                    if (tmpl) {
                        if (g_plUnitCnt < MAX_PL_UNIT_CACHE) {
                            CachedPlayerUnit& cu = g_plUnits[g_plUnitCnt++];
                            cu.obj    = obj;
                            cu.tmplId = readTmplId(tmpl);
                            cu.x = *reinterpret_cast<const float*>(obj + 0x38);
                            cu.y = *reinterpret_cast<const float*>(obj + 0x3C);
                            cu.z = *reinterpret_cast<const float*>(obj + 0x40);
                        } else {
                            g_plSnapOverflow = true;
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    uint32_t sStart = g_plStructCnt;
    uintptr_t sSet = fnGetSet(reinterpret_cast<void*>(partMgr), playerId, 0x2Eu);
    if (sSet) {
        uintptr_t sent = sSet + 4;
        uintptr_t node = *reinterpret_cast<uintptr_t*>(sSet + 8);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj) {
                    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                    if (tmpl) {
                        uint32_t tid = readTmplId(tmpl);
                        uint32_t aliveInc = ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) == 0) ? 1u : 0u;
                        bool found = false;
                        for (uint32_t k = sStart; k < g_plStructCnt; ++k) {
                            if (g_plStructs[k].tmplId == tid) {
                                g_plStructs[k].count++;
                                g_plStructs[k].countAlive += aliveInc;
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            if (g_plStructCnt < MAX_PL_STRUCT_HIST) {
                                g_plStructs[g_plStructCnt++] = CachedPlayerStructHist{tid, 1u, aliveInc};
                            } else {
                                g_plSnapOverflow = true;
                            }
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    PlayerCompSnap& snap = g_plSnaps[g_plSnapCount++];
    snap.playerId  = playerId;
    snap.unitOff   = uStart;
    snap.unitCnt   = g_plUnitCnt - uStart;
    snap.structOff = sStart;
    snap.structCnt = g_plStructCnt - sStart;
    snap.gen       = g_plSnapGen;
    return &snap;
}

static SkirmishCompEntry* getOrBuildSkirmishComp(uintptr_t skirmishAI) {
    for (uint32_t i = 0; i < g_skirmishCompCount; ++i) {
        if (g_skirmishComps[i].skirmishAI == skirmishAI && g_skirmishComps[i].valid) {
            g_reuseSkirmCompHits++;
            addOptFuncFastHit(OF_BLD_SCORE);
            return &g_skirmishComps[i];
        }
    }
    if (g_skirmishCompCount >= MAX_SKIRMISH_COMPS) return nullptr;
    g_reuseSkirmCompBuilds++;

    uintptr_t ownerPl = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8A8);
    if (!ownerPl) return nullptr;
    uintptr_t armyInfo = *reinterpret_cast<uintptr_t*>(ownerPl + 0x38);
    if (!armyInfo) return nullptr;
    uintptr_t tgtMgr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x6F8);
    if (!tgtMgr) return nullptr;
    uintptr_t zoneData = *reinterpret_cast<uintptr_t*>(tgtMgr + 0x34);
    if (!zoneData) return nullptr;

    SkirmishCompEntry& e = g_skirmishComps[g_skirmishCompCount];
    e.skirmishAI = skirmishAI;
    e.myArmy.init();
    e.enemyUnits.init();
    e.enemyStructs.init();
    e.valid = true;
    g_skirmishCompCount++;

    // 1. Copy own army composition once (matches 0x893A30)
    reinterpret_cast<void(__cdecl*)(void*, const void*)>(0x0086D610u)(
        &e.myArmy, reinterpret_cast<const void*>(armyInfo + 8));

    // 2. Build enemyUnits + enemyStructs once across all enemy players (lock-free!)
    uint32_t enemyMask = *reinterpret_cast<uint32_t*>(zoneData + 0x2C);
    uintptr_t playerList = *reinterpret_cast<uintptr_t*>(ra3::PTR_ThePlayerList);
    if (enemyMask && playerList) {
        auto fnNextPl   = reinterpret_cast<uintptr_t(__thiscall*)(void*, uint32_t*)>(0x00839120u);
        auto fnFindBase = reinterpret_cast<void*(__thiscall*)(void*, void*, const float*)>(0x00893320u);
        auto fnBasePos  = reinterpret_cast<const float*(__thiscall*)(void*)>(0x00892E50u);

        uintptr_t aiDataPtr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8B0);
        uintptr_t aiData    = aiDataPtr ? *reinterpret_cast<uintptr_t*>(aiDataPtr) : 0;
        void* baseFilter    = aiData ? *reinterpret_cast<void**>(aiData + 0x17C) : nullptr;
        float threatRad     = aiData ? *reinterpret_cast<const float*>(aiData + 0x38) : 0.0f;
        float threatRadSq   = threatRad * threatRad;
        uint32_t threatWt   = aiData ? *reinterpret_cast<uint32_t*>(aiData + 0x3C) : 1u;

        while (enemyMask != 0) {
            uintptr_t ep = fnNextPl(reinterpret_cast<void*>(playerList), &enemyMask);
            if (!ep) break;
            int32_t epId = *reinterpret_cast<int32_t*>(ep + 0x20);
            const PlayerCompSnap* snap = getOrBuildPlayerCompSnap(epId);
            if (!snap || g_plSnapOverflow) {
                e.myArmy.destroy();
                e.enemyUnits.destroy();
                e.enemyStructs.destroy();
                e.valid = false;
                g_skirmishCompCount--;
                return nullptr;
            }
            for (uint32_t u = 0; u < snap->unitCnt; ++u) {
                const CachedPlayerUnit& cu = g_plUnits[snap->unitOff + u];
                uint32_t wt = 1u;
                float pos[3] = {cu.x, cu.y, 0.0f};
                void* nearBase = fnFindBase(reinterpret_cast<void*>(skirmishAI + 0x458), baseFilter, pos);
                if (nearBase) {
                    const float* bp = fnBasePos(nearBase);
                    float dy = cu.y - bp[1];
                    float dx = cu.x - bp[0];
                    float d2 = (dy * dy) + (dx * dx);
                    if (threatRadSq > d2) wt = threatWt;
                }
                e.enemyUnits.addId(cu.tmplId, wt);
            }
            for (uint32_t s = 0; s < snap->structCnt; ++s) {
                const CachedPlayerStructHist& sh = g_plStructs[snap->structOff + s];
                e.enemyStructs.addId(sh.tmplId, sh.count);
            }
        }
    }
    return &e;
}

using FnBldScore8939C0 = float(__thiscall*)(void*, void*, void*, float*);
using Fn86EEF0 = float(__cdecl*)(const void*, const void*, float, const void*, const void*, float);

float __fastcall Hook_BldScore_8939C0(void* self, void*, void* tmplPtr, void* skirmishAIPtr, float* outBaseRatio) {
    OptFuncScope _of(OF_BLD_SCORE);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !tmplPtr || !skirmishAIPtr || !outBaseRatio) {
        return reinterpret_cast<FnBldScore8939C0>(0x008939C0u)(self, tmplPtr, skirmishAIPtr, outBaseRatio);
    }

    uintptr_t skirmishAI = reinterpret_cast<uintptr_t>(skirmishAIPtr);
    uintptr_t ownerPl = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8A8);
    if (!ownerPl || !*reinterpret_cast<uintptr_t*>(ownerPl + 0x38)) return 0.0f;
    uintptr_t tgtMgr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x6F8);
    if (!tgtMgr || !*reinterpret_cast<uintptr_t*>(tgtMgr + 0x34)) return 0.0f;

    float savedBaseIn = *outBaseRatio;
    SkirmishCompEntry* comp = getOrBuildSkirmishComp(skirmishAI);
    if (!comp) {
        return reinterpret_cast<FnBldScore8939C0>(0x008939C0u)(self, tmplPtr, skirmishAIPtr, outBaseRatio);
    }

    uintptr_t aiDataPtr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8B0);
    uintptr_t aiData    = *reinterpret_cast<uintptr_t*>(aiDataPtr);
    float wCost       = *reinterpret_cast<const float*>(aiData + 0x24);
    float wTime       = *reinterpret_cast<const float*>(aiData + 0x28);
    float wDef        = *reinterpret_cast<const float*>(aiData + 0x2C);
    float wOff        = *reinterpret_cast<const float*>(aiData + 0x30);
    float structScale = *reinterpret_cast<const float*>(aiData + 0x34);

    float defScale = reinterpret_cast<float(__thiscall*)(void*, void*)>(0x008865B0u)(skirmishAIPtr, tmplPtr);
    float offScale = reinterpret_cast<float(__thiscall*)(void*, void*)>(0x00886640u)(skirmishAIPtr, tmplPtr);
    int32_t iCost  = reinterpret_cast<int32_t(__thiscall*)(void*, void*, uint32_t, int32_t)>(0x007DF7E0u)(
        tmplPtr, reinterpret_cast<void*>(ownerPl), 0u, -1);
    int32_t iTime  = reinterpret_cast<int32_t(__thiscall*)(void*, void*, uint32_t, int32_t, uint32_t)>(0x007E2E90u)(
        tmplPtr, reinterpret_cast<void*>(ownerPl), 0u, -1, 1u);

    float costTimeFactor = *reinterpret_cast<const float*>(0x00BE6200u); // 1.0f
    float fCost = static_cast<float>(iCost);
    float fTime = static_cast<float>(iTime);
    if (wCost > 0.0f && fCost > 0.0f && fTime > 0.0f) {
        float cTerm = (*reinterpret_cast<const float*>(0x00C5DD38u) / fCost) * (costTimeFactor - wTime);
        float tTerm = (*reinterpret_cast<const float*>(0x00C5DD3Cu) / fTime) * wTime;
        costTimeFactor = (cTerm + tTerm) * wCost + (costTimeFactor - wCost);
    }

    float offWeight = (costTimeFactor * offScale) * wOff;
    float defWeight = (costTimeFactor * defScale) * wDef;

    auto fn86EEF0 = reinterpret_cast<Fn86EEF0>(0x0086EEF0u);
    const void* emptyComp = reinterpret_cast<const void*>(0x00CB1E68u);
    float maxCap = *reinterpret_cast<const float*>(0x00C5DD48u);
    float eps    = *reinterpret_cast<const float*>(0x00BE8B30u);

    if (*outBaseRatio <= 0.0f) {
        float bDef = fn86EEF0(&comp->myArmy, emptyComp, defWeight, &comp->enemyUnits, &comp->enemyStructs, structScale);
        float bOff = fn86EEF0(&comp->enemyUnits, &comp->enemyStructs, structScale, &comp->myArmy, emptyComp, offWeight);
        float bRat = maxCap;
        if (bDef > 0.0f) {
            float q = bOff / bDef;
            bRat = (maxCap > q) ? q : maxCap;
        }
        *outBaseRatio = bRat;
    }

    Ra3UnitComp candComp;
    candComp.init();
    candComp.addId(readTmplId(reinterpret_cast<uintptr_t>(tmplPtr)), 1u);

    float cDef = fn86EEF0(&comp->myArmy, &candComp, defWeight, &comp->enemyUnits, &comp->enemyStructs, structScale);
    float cOff = fn86EEF0(&comp->enemyUnits, &comp->enemyStructs, structScale, &comp->myArmy, &candComp, offWeight);
    candComp.destroy();

    float res = maxCap;
    if (cDef > 0.0f) {
        float q = cOff / cDef;
        res = (maxCap > q) ? q : maxCap;
    }
    if (*outBaseRatio > eps) {
        res = res / *outBaseRatio;
    }

    if (g_verifyEnabled) {
        float vanBase = savedBaseIn;
        float vanRes  = reinterpret_cast<FnBldScore8939C0>(0x008939C0u)(self, tmplPtr, skirmishAIPtr, &vanBase);
        uint32_t optBits = 0, vanBits = 0, optBaseBits = 0, vanBaseBits = 0;
        std::memcpy(&optBits, &res, 4);
        std::memcpy(&vanBits, &vanRes, 4);
        std::memcpy(&optBaseBits, outBaseRatio, 4);
        std::memcpy(&vanBaseBits, &vanBase, 4);
        g_verifyChecks++;
        g_verifyBldScoreChk++;
        if (optBits != vanBits || optBaseBits != vanBaseBits) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] BldScore8939C0 res=%.6f/%.6f (0x%08X/0x%08X) base=%.6f/%.6f\n",
                        res, vanRes, optBits, vanBits, *outBaseRatio, vanBase);
                fflush(g_logFile);
            }
        }
    }
    return res;
}

// ---------------------------------------------------------------------------
// Phase 6A: 100% Bit-Exact Per-Tick Cache + Lock-Free PlayerCompSnap for
//           AIPowerAdvantageHeuristic::evaluate (0x0089AE70, slot 0x00C5E8C0)
// ---------------------------------------------------------------------------
float __fastcall Hook_PwrAdv_89AE70(void* self, void*, void* aiPtr, float* outMinInt) {
    OptFuncScope _of(OF_PWR_ADV);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !self || !aiPtr || !outMinInt) {
        return g_origPwrAdv89AE70(self, aiPtr, outMinInt);
    }

    float savedMinInt = *outMinInt;
    float oneF = *reinterpret_cast<const float*>(0x00BE6200u); // 1.0f
    if (*outMinInt > oneF) *outMinInt = oneF;

    uintptr_t ai = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t myPlayer = *reinterpret_cast<uintptr_t*>(ai + 0x8A8);
    if (!myPlayer) return 0.0f;
    uintptr_t tgtMgr = *reinterpret_cast<uintptr_t*>(ai + 0x6F8);
    if (!tgtMgr) return 0.0f;
    uintptr_t curTgt = *reinterpret_cast<uintptr_t*>(tgtMgr + 0x34);
    if (!curTgt) return 0.0f;

    struct { uintptr_t p0; uint32_t p1; uint32_t p2; uint8_t f; uint8_t pad[3]; } itObj;
    itObj.p0 = curTgt;
    itObj.p1 = *reinterpret_cast<uint32_t*>(curTgt + 0x0C);
    itObj.p2 = *reinterpret_cast<uint32_t*>(curTgt + 0x08);
    itObj.f  = 0;
    *reinterpret_cast<uint16_t*>(curTgt + 0x30) += 1u;
    int32_t enemyId = reinterpret_cast<int32_t(__thiscall*)(void*)>(0x0088A790u)(&itObj);
    if (itObj.p0) *reinterpret_cast<uint16_t*>(itObj.p0 + 0x30) -= 1u;

    int32_t myId = *reinterpret_cast<int32_t*>(myPlayer + 0x20);
    uintptr_t paramsPtr = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 4);
    if (!paramsPtr) {
        *outMinInt = savedMinInt;
        return g_origPwrAdv89AE70(self, aiPtr, outMinInt);
    }

    float scoreA = 0.0f, scoreB = 0.0f;
    bool hit = false;
    for (uint32_t i = 0; i < g_pwrAdvCacheCount; ++i) {
        const PwrAdvCacheEntry& ce = g_pwrAdvCache[i];
        if (ce.myPlayerId == myId && ce.enemyPlayerId == enemyId && ce.paramsPtr == paramsPtr) {
            scoreA = ce.scoreA;
            scoreB = ce.scoreB;
            hit = true;
            g_pwrAdvHits++;
            addOptFuncFastHit(OF_PWR_ADV);
            break;
        }
    }

    if (!hit) {
        const PlayerCompSnap* mySnap = getOrBuildPlayerCompSnap(myId);
        const PlayerCompSnap* enSnap = getOrBuildPlayerCompSnap(enemyId);
        if (!mySnap || !enSnap || g_plSnapOverflow) {
            *outMinInt = savedMinInt;
            return g_origPwrAdv89AE70(self, aiPtr, outMinInt);
        }

        Ra3UnitComp myMap, enMap;
        myMap.init();
        enMap.init();

        void* objFilter = reinterpret_cast<void*>(paramsPtr + 8);
        auto fnMatch = reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x007DF6C0u);
        for (uint32_t i = 0; i < mySnap->unitCnt; ++i) {
            const CachedPlayerUnit& cu = g_plUnits[mySnap->unitOff + i];
            if (fnMatch(reinterpret_cast<void*>(cu.obj), objFilter)) {
                myMap.addId(cu.tmplId, 1u);
            }
        }
        for (uint32_t i = 0; i < enSnap->unitCnt; ++i) {
            const CachedPlayerUnit& cu = g_plUnits[enSnap->unitOff + i];
            if (fnMatch(reinterpret_cast<void*>(cu.obj), objFilter)) {
                enMap.addId(cu.tmplId, 1u);
            }
        }
        if (*reinterpret_cast<const uint8_t*>(paramsPtr + 0x51) != 0) {
            for (uint32_t s = 0; s < mySnap->structCnt; ++s) {
                const CachedPlayerStructHist& sh = g_plStructs[mySnap->structOff + s];
                if (sh.countAlive > 0) myMap.addId(sh.tmplId, sh.countAlive);
            }
        }
        if (*reinterpret_cast<const uint8_t*>(paramsPtr + 0x52) != 0) {
            for (uint32_t s = 0; s < enSnap->structCnt; ++s) {
                const CachedPlayerStructHist& sh = g_plStructs[enSnap->structOff + s];
                if (sh.countAlive > 0) enMap.addId(sh.tmplId, sh.countAlive);
            }
        }

        auto fn86F330 = reinterpret_cast<float(__cdecl*)(const void*, const void*)>(0x0086F330u);
        scoreA = fn86F330(&myMap, &enMap);
        scoreB = fn86F330(&enMap, &myMap);
        myMap.destroy();
        enMap.destroy();

        g_pwrAdvMisses++;
        if (g_pwrAdvCacheCount < MAX_PWRADV_CACHE) {
            g_pwrAdvCache[g_pwrAdvCacheCount++] = PwrAdvCacheEntry{myId, enemyId, paramsPtr, scoreA, scoreB};
        }
    }

    float cap9999 = *reinterpret_cast<const float*>(0x00C20C78u);
    uint8_t invert = *reinterpret_cast<const uint8_t*>(paramsPtr + 0x50);
    float thresh   = *reinterpret_cast<const float*>(paramsPtr + 0x04);
    float res = 0.0f;
    if (scoreB > cap9999) {
        res = invert ? 1.0f : 0.0f;
    } else if (scoreA > cap9999) {
        res = invert ? 0.0f : 1.0f;
    } else if ((scoreB / scoreA) > thresh) {
        res = invert ? 1.0f : 0.0f;
    } else {
        res = invert ? 0.0f : 1.0f;
    }

    if (g_verifyEnabled) {
        float vanMinInt = savedMinInt;
        float vanRes = g_origPwrAdv89AE70(self, aiPtr, &vanMinInt);
        uint32_t ob = 0, vb = 0, om = 0, vm = 0;
        std::memcpy(&ob, &res, 4); std::memcpy(&vb, &vanRes, 4);
        std::memcpy(&om, outMinInt, 4); std::memcpy(&vm, &vanMinInt, 4);
        g_verifyChecks++;
        g_verifyPwrAdvChk++;
        if (ob != vb || om != vm) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] PwrAdv89AE70 res=%.6f/%.6f min=%.6f/%.6f sA=%.4f sB=%.4f\n",
                        res, vanRes, *outMinInt, vanMinInt, scoreA, scoreB);
                fflush(g_logFile);
            }
        }
    }
    return res;
}

static const Player0FSnap* getOrBuildPlayer0FSnap(int32_t playerId) {
    for (uint32_t i = 0; i < g_0fSnapCnt; ++i) {
        if (g_0fSnaps[i].playerId == playerId && g_0fSnaps[i].gen == g_plSnapGen) {
            g_reuse0FSnapHits++;
            return &g_0fSnaps[i];
        }
    }
    if (g_0fSnapCnt >= MAX_PL_CACHE_SLOTS) {
        g_0fOverflow = true;
        return nullptr;
    }
    g_reuse0FSnapBuilds++;

    uintptr_t partMgr     = *reinterpret_cast<uintptr_t*>(0x00CD8D08u);
    uintptr_t gameLogic   = *reinterpret_cast<uintptr_t*>(ra3::PTR_TheGameLogic);
    uintptr_t terrainLog  = *reinterpret_cast<uintptr_t*>(0x00CE8F68u);
    if (!partMgr || !gameLogic || !terrainLog) return nullptr;

    auto fnGetSet    = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
    auto fnNextNd    = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);
    auto fnIsUndWtr  = reinterpret_cast<uint8_t(__thiscall*)(void*, float, float, uint32_t, uint32_t)>(0x0085A780u);
    auto fnGetCtrlPl = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(0x006DD460u);

    uint32_t tmpCnt = 0;
    uintptr_t oSet = fnGetSet(reinterpret_cast<void*>(partMgr), playerId, 0x0Fu);
    if (oSet) {
        uintptr_t sent = oSet + 4;
        uintptr_t node = *reinterpret_cast<uintptr_t*>(oSet + 8);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj) {
                    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                    if (tmpl) {
                        if (tmpCnt < MAX_0F_OBJS) {
                            float ox = *reinterpret_cast<const float*>(obj + 0x38);
                            float oy = *reinterpret_cast<const float*>(obj + 0x3C);
                            uint8_t uw = fnIsUndWtr(reinterpret_cast<void*>(terrainLog), ox, oy, 0u, 0u);
                            Temp0FItem& it = g_tmp0F[tmpCnt++];
                            it.obj        = obj;
                            it.ctrlPlayer = fnGetCtrlPl(reinterpret_cast<void*>(obj));
                            it.tmplPtr    = tmpl;
                            it.layerBit   = uw ? 1u : 2u;
                        } else {
                            g_0fOverflow = true;
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    uint32_t bktStart = g_0fBktCnt;
    if (tmpCnt > 0 && !g_0fOverflow) {
        if (g_0fObjCnt + tmpCnt > MAX_0F_OBJS) {
            g_0fOverflow = true;
            return nullptr;
        }
        std::sort(g_tmp0F, g_tmp0F + tmpCnt, [](const Temp0FItem& a, const Temp0FItem& b) {
            if (a.ctrlPlayer != b.ctrlPlayer) return a.ctrlPlayer < b.ctrlPlayer;
            return a.tmplPtr < b.tmplPtr;
        });

        uint32_t i = 0;
        while (i < tmpCnt) {
            if (g_0fBktCnt >= MAX_0F_BUCKETS) {
                g_0fOverflow = true;
                return nullptr;
            }
            uintptr_t cp = g_tmp0F[i].ctrlPlayer;
            uintptr_t tp = g_tmp0F[i].tmplPtr;
            uint32_t oStart = g_0fObjCnt;
            uint8_t lMask = 0;
            while (i < tmpCnt && g_tmp0F[i].ctrlPlayer == cp && g_tmp0F[i].tmplPtr == tp) {
                g_0fObjs[g_0fObjCnt++] = Cached0FObj{g_tmp0F[i].obj, g_tmp0F[i].layerBit, {0, 0, 0}};
                lMask |= g_tmp0F[i].layerBit;
                ++i;
            }
            g_0fBkts[g_0fBktCnt++] = Cached0FBucket{cp, tp, oStart, g_0fObjCnt - oStart, lMask, {0, 0, 0}};
        }
    }
    if (g_0fOverflow) return nullptr;

    Player0FSnap& snap = g_0fSnaps[g_0fSnapCnt++];
    snap.playerId = playerId;
    snap.bktOff   = bktStart;
    snap.bktCnt   = g_0fBktCnt - bktStart;
    snap.gen      = g_plSnapGen;
    return &snap;
}

float __fastcall Hook_HasObj_89B9F0(void* self, void*, void* aiPtr, float* outMinInt) {
    OptFuncScope _of(OF_HAS_OBJ);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !self || !aiPtr) {
        return g_origHasObj89B9F0(self, aiPtr, outMinInt);
    }

    uintptr_t ai       = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t myPlayer = *reinterpret_cast<uintptr_t*>(ai + 0x8A8);
    uintptr_t params   = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 4);
    if (!params) {
        return g_origHasObj89B9F0(self, aiPtr, outMinInt);
    }

    g_hasObjCalls++;
    uint8_t invert = *reinterpret_cast<const uint8_t*>(params + 0x78);
    uint32_t wantLayerMask = *reinterpret_cast<const uint32_t*>(params + 4);
    const void* filterBytesPtr = reinterpret_cast<const void*>(params + 8);

    int matched = -1;
    for (uint32_t i = 0; i < g_hasObjMemoCnt; ++i) {
        const HasObjMemoEntry& me = g_hasObjMemo[i];
        if (me.myPlayer == myPlayer &&
            (me.paramsPtr == params ||
             (me.wantLayerMask == wantLayerMask && me.invert == invert &&
              std::memcmp(me.filterBytes, filterBytesPtr, 0x70) == 0))) {
            matched = me.matched;
            g_hasObjMemoHits++;
            addOptFuncFastHit(OF_HAS_OBJ);
            break;
        }
    }

    if (matched < 0) {
        void* filter = reinterpret_cast<void*>(params + 8);
        uint32_t playerMask = reinterpret_cast<uint32_t(__thiscall*)(void*, void*)>(0x004D93C0u)(
            filter, reinterpret_cast<void*>(myPlayer));

        auto fnRelCheck  = reinterpret_cast<uint8_t(__cdecl*)(void*, uintptr_t, uintptr_t, uint32_t)>(0x004D9310u);
        auto fnTmplCheck = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t, uintptr_t, uintptr_t, uint32_t)>(0x004DFF50u);
        auto fnStatCheck = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t)>(0x004D9280u);
        auto fnFullMatch = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t, uintptr_t)>(0x004E39C0u);
        bool hasShroudRule = (*reinterpret_cast<const uint32_t*>(params + 0x10) != 0);

        matched = 0;
        int32_t pid = 0;
        uint32_t pm = playerMask;
        while (pm != 0 && !matched) {
            if (pm & 1u) {
                const Player0FSnap* snap = getOrBuildPlayer0FSnap(pid);
                if (!snap) {
                    return g_origHasObj89B9F0(self, aiPtr, outMinInt);
                }
                for (uint32_t b = 0; b < snap->bktCnt; ++b) {
                    const Cached0FBucket& bkt = g_0fBkts[snap->bktOff + b];
                    if ((bkt.layerMaskUnion & wantLayerMask) == 0) continue;
                    if (!fnTmplCheck(filter, bkt.tmplPtr, bkt.ctrlPlayer, myPlayer, 1u)) continue;
                    if (!hasShroudRule) {
                        if (!fnRelCheck(reinterpret_cast<void*>(params + 0x10), bkt.ctrlPlayer, myPlayer, 1u)) continue;
                    }
                    for (uint32_t o = 0; o < bkt.objCnt; ++o) {
                        const Cached0FObj& co = g_0fObjs[bkt.objOff + o];
                        if ((co.layerBit & wantLayerMask) == 0) continue;
                        uint8_t ok = hasShroudRule
                            ? fnFullMatch(filter, co.obj, myPlayer)
                            : fnStatCheck(filter, co.obj);
                        if (ok) {
                            matched = 1;
                            break;
                        }
                    }
                    if (matched) break;
                }
            }
            pm >>= 1;
            pid++;
        }

        if (g_hasObjMemoCnt < MAX_0F_MEMO) {
            HasObjMemoEntry& ne = g_hasObjMemo[g_hasObjMemoCnt++];
            ne.paramsPtr     = params;
            ne.myPlayer      = myPlayer;
            ne.wantLayerMask = wantLayerMask;
            ne.invert        = invert;
            ne.matched       = static_cast<uint8_t>(matched);
            ne.pad[0] = ne.pad[1] = 0;
            std::memcpy(ne.filterBytes, filterBytesPtr, 0x70);
        }
    }

    float oneF = *reinterpret_cast<const float*>(0x00BE6200u);
    float res = matched ? (invert ? oneF : 0.0f) : (invert ? 0.0f : oneF);

    if (g_verifyEnabled) {
        float vanMin = outMinInt ? *outMinInt : 0.0f;
        float vanRes = g_origHasObj89B9F0(self, aiPtr, outMinInt ? &vanMin : nullptr);
        uint32_t ob = 0, vb = 0;
        std::memcpy(&ob, &res, 4); std::memcpy(&vb, &vanRes, 4);
        g_verifyChecks++;
        g_verifyHasObjChk++;
        if (ob != vb) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] HasObj89B9F0 res=%.4f/%.4f matched=%d inv=%u\n",
                        res, vanRes, matched, static_cast<unsigned>(invert));
                fflush(g_logFile);
            }
        }
    }
    return res;
}

// ---------------------------------------------------------------------------
// Phase 6B: 100% Bit-Exact 4-Layer 5-Core Turbo for BuildGrid::forEachBuildableCell (0x004E7950)
//   Both call sites in RA3:
//     - 0x008848B2 (AIHasBuildableSpaceHeuristic 0x00884820 -> 101ms/2s, 33ms/call, 69ms freeze!)
//     - 0x008C2FF8 (AIBuildableStructure::vfn5C 0x008D7390 -> 41.6ms single-tick freeze!)
//   4-Layer Bit-Exact Acceleration:
//     1. Instant 1-cycle empty-cell skip when !(flags & 0x10800) && cell->zoneHead == cell
//     2. Map-static border + 9-neighbor terrain slope bitmap (eliminates 360,000 getGroundHeight calls!)
//     3. 5-core parallel disjoint X-column stripe scan (each (x,y) writes only its own cell[+0x0C])
//     4. Per-tick exact memoization on (grid, playerId, filterOpts[0..9]), invalidated on 0x8D5BB0 & tick end
// ---------------------------------------------------------------------------
constexpr uint32_t MAX_BG_STATIC_CELLS = 262144; // up to 512x512 build grid
uint8_t   g_bgStaticCache[MAX_BG_STATIC_CELLS]{}; // 0=unknown, 1=fail(border/slope), 2=pass
uintptr_t g_bgStaticGrid = 0;
uint32_t  g_bgStaticW = 0;
uint32_t  g_bgStaticH = 0;
uint32_t  g_bgStaticLastFrame = 0;

struct BgCellXY {
    uint16_t x;
    uint16_t y;
};
struct BgTickEntry {
    uintptr_t grid;
    int32_t   playerId;
    uint8_t   opts[10];
    uint16_t  pad;
    uint32_t  cellOff;
    uint32_t  cellCnt;
};
constexpr uint32_t MAX_BG_TICK_ENTRIES = 64;
constexpr uint32_t MAX_BG_TICK_CELLS   = 262144;
BgTickEntry g_bgTickEntries[MAX_BG_TICK_ENTRIES]{};
uint32_t    g_bgTickEntryCnt = 0;
BgCellXY    g_bgTickCells[MAX_BG_TICK_CELLS];
uint32_t    g_bgTickCellCnt = 0;
uint64_t    g_bgMemoHits = 0;
uint64_t    g_bgMemoMisses = 0;

// Per-worker stripe buffers for 5-core parallel scan (up to 8 stripes, max 65536 cells each)
constexpr uint32_t BG_MAX_STRIPES = 8;
constexpr uint32_t BG_STRIPE_CAP  = 65536;
BgCellXY g_bgStripeOut[BG_MAX_STRIPES][BG_STRIPE_CAP];
uint32_t g_bgStripeCnt[BG_MAX_STRIPES]{};
bool     g_bgStripeOverflow[BG_MAX_STRIPES]{};

inline void invalidateBuildGridTickCache() {
    g_bgTickEntryCnt = 0;
    g_bgTickCellCnt  = 0;
}

inline uint8_t evalBuildCellStatic(uintptr_t grid, int32_t x, int32_t y) {
    auto fnGridToWorld = reinterpret_cast<void*(__thiscall*)(void*, float*, int32_t, int32_t, int32_t)>(0x004DC8B0u);
    uintptr_t terrain = *reinterpret_cast<uintptr_t*>(0x00CE8F60u);
    if (!terrain) return 1u;
    uintptr_t tVt = *reinterpret_cast<uintptr_t*>(terrain);

    float c0[3], c1[3], c2[3], c3[3];
    fnGridToWorld(reinterpret_cast<void*>(grid), c0, x,     y,     0);
    fnGridToWorld(reinterpret_cast<void*>(grid), c1, x + 1, y,     0);
    fnGridToWorld(reinterpret_cast<void*>(grid), c2, x,     y + 1, 0);
    fnGridToWorld(reinterpret_cast<void*>(grid), c3, x + 1, y + 1, 0);

    float bounds[6]{};
    reinterpret_cast<void(__thiscall*)(void*, float*)>(*reinterpret_cast<uintptr_t*>(tVt + 0x38))(
        reinterpret_cast<void*>(terrain), bounds);
    float minX = bounds[0], minY = bounds[1], maxX = bounds[3], maxY = bounds[4];

    if (!(c0[0] > minX && maxX > c0[0] && c0[1] > minY && maxY > c0[1])) return 1u;
    if (!(c1[0] > minX && maxX > c1[0] && c1[1] > minY && maxY > c1[1])) return 1u;
    if (!(c2[0] > minX && maxX > c2[0] && c2[1] > minY && maxY > c2[1])) return 1u;
    if (!(c3[0] > minX && maxX > c3[0] && c3[1] > minY && maxY > c3[1])) return 1u;

    auto fnGetH = reinterpret_cast<float(__thiscall*)(void*, const float*, uint32_t)>(*reinterpret_cast<uintptr_t*>(tVt + 0x20));
    float center[3];
    fnGridToWorld(reinterpret_cast<void*>(grid), center, x, y, 1);
    float h0 = fnGetH(reinterpret_cast<void*>(terrain), center, 0u);
    uintptr_t cfgPtr = *reinterpret_cast<uintptr_t*>(0x00CE97FCu);
    float maxDiff = cfgPtr ? *reinterpret_cast<const float*>(cfgPtr + 4) : 0.0f;

    for (int32_t dx = -1; dx <= 1; ++dx) {
        for (int32_t dy = -1; dy <= 1; ++dy) {
            if (dx == 0 && dy == 0) continue;
            float nb[3];
            fnGridToWorld(reinterpret_cast<void*>(grid), nb, x + dx, y + dy, 1);
            float hN = fnGetH(reinterpret_cast<void*>(terrain), nb, 0u);
            float diff = h0 - hN;
            if (diff < 0.0f) diff = -diff;
            if (diff > maxDiff) return 1u;
        }
    }
    return 2u;
}

struct BuildGridParallelCtx {
    uintptr_t   grid;
    uintptr_t   colBegin;
    uint32_t    width;
    uint32_t    height;
    int32_t     playerId;
    const void* filterOpts;
    uint32_t    flags;
    bool        fastEmptySkip;
    bool        useStaticCache;
    uint32_t    numStripes;
};

static void parallelBuildGridStripe(uint32_t stripeIdx, void* userCtx) {
    const BuildGridParallelCtx& ctx = *reinterpret_cast<const BuildGridParallelCtx*>(userCtx);
    uint32_t xStart = (ctx.width * stripeIdx) / ctx.numStripes;
    uint32_t xEnd   = (ctx.width * (stripeIdx + 1u)) / ctx.numStripes;

    auto fn4E7480 = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, uint32_t, uint32_t, uint32_t)>(0x004E7480u);
    auto fn4E08F0 = reinterpret_cast<void(__thiscall*)(void*, int32_t, int32_t, const void*, int32_t)>(0x004E08F0u);

    uint32_t outCnt = 0;
    bool overflow = false;
    BgCellXY* outBuf = g_bgStripeOut[stripeIdx];

    for (uint32_t x = xStart; x < xEnd; ++x) {
        uintptr_t colPtr  = ctx.colBegin + x * 16u;
        uintptr_t cellBeg = *reinterpret_cast<uintptr_t*>(colPtr);
        uintptr_t cellEnd = *reinterpret_cast<uintptr_t*>(colPtr + 4);
        if (cellBeg == cellEnd) continue;
        uint32_t colH = static_cast<uint32_t>((cellEnd - cellBeg) / 28u);
        uint32_t baseIdx = x * ctx.height;

        for (uint32_t y = 0; y < colH; ++y) {
            uintptr_t cell = cellBeg + y * 28u;
            // Layer 1: 1-cycle empty-cell reject when !(flags & 0x10800) && cell->zones is empty
            if (ctx.fastEmptySkip && *reinterpret_cast<uintptr_t*>(cell) == cell) {
                continue;
            }
            if (fn4E7480(reinterpret_cast<void*>(cell), ctx.playerId, 0u, 3u, ctx.flags) != 0) {
                continue;
            }
            // Layer 2: Map-static border + 9-neighbor terrain slope check
            uint8_t st = 0;
            if (ctx.useStaticCache && y < ctx.height) {
                st = g_bgStaticCache[baseIdx + y];
                if (st == 0) {
                    st = evalBuildCellStatic(ctx.grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
                    g_bgStaticCache[baseIdx + y] = st;
                }
            } else {
                st = evalBuildCellStatic(ctx.grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
            }
            if (st == 1u) {
                *reinterpret_cast<uint32_t*>(cell + 0x0C) = 1u;
                continue;
            }
            *reinterpret_cast<uint32_t*>(cell + 0x0C) = 0u;
            fn4E08F0(reinterpret_cast<void*>(ctx.grid), static_cast<int32_t>(x), static_cast<int32_t>(y), ctx.filterOpts, ctx.playerId);
            if (*reinterpret_cast<uint32_t*>(cell + 0x0C) == 0u) {
                if (outCnt < BG_STRIPE_CAP) {
                    outBuf[outCnt++] = BgCellXY{static_cast<uint16_t>(x), static_cast<uint16_t>(y)};
                } else {
                    overflow = true;
                }
            }
        }
    }
    g_bgStripeCnt[stripeIdx] = outCnt;
    g_bgStripeOverflow[stripeIdx] = overflow;
}

// Recording callback used ONLY under RA3REVO_VERIFY=1 to shadow-compare vanilla 0x004E7950
struct BgVerifyRecCb {
    void*    vtable;
    uint32_t count;
    uint32_t hash;
    uint32_t stopAt;
};
static uint32_t __fastcall BgVerifyRec_OnCell(void* self, void*, int32_t x, int32_t y) {
    BgVerifyRecCb* cb = reinterpret_cast<BgVerifyRecCb*>(self);
    cb->count++;
    cb->hash = (cb->hash * 16777619u) ^ (static_cast<uint32_t>(x) * 65537u + static_cast<uint32_t>(y));
    return (cb->stopAt != 0 && cb->count >= cb->stopAt) ? 1u : 0u;
}
static void* g_bgVerifyRecVt[1] = { reinterpret_cast<void*>(&BgVerifyRec_OnCell) };

void __fastcall Hook_BuildGrid_4E7950(void* gridPtr, void*, int32_t playerId, const void* filterOpts, void* callback) {
    OptFuncScope _of(OF_BLD_GRID);
    uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (retAddr == 0x008848B7u) g_reuseBgCaller8848B2++;
    else if (retAddr == 0x008C2FFDu) g_reuseBgCaller8C2FF8++;
    auto fnOrig = reinterpret_cast<void(__thiscall*)(void*, int32_t, const void*, void*)>(0x004E7950u);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !gridPtr || !filterOpts || !callback) {
        fnOrig(gridPtr, playerId, filterOpts, callback);
        return;
    }

    uintptr_t grid     = reinterpret_cast<uintptr_t>(gridPtr);
    uintptr_t colBegin = *reinterpret_cast<uintptr_t*>(grid + 0x24);
    uintptr_t colEnd   = *reinterpret_cast<uintptr_t*>(grid + 0x28);
    if (colBegin >= colEnd) return;
    uint32_t width = static_cast<uint32_t>((colEnd - colBegin) / 16u);
    uintptr_t firstBeg = *reinterpret_cast<uintptr_t*>(colBegin);
    uintptr_t firstEnd = *reinterpret_cast<uintptr_t*>(colBegin + 4);
    uint32_t height = (firstEnd > firstBeg) ? static_cast<uint32_t>((firstEnd - firstBeg) / 28u) : 0u;
    if (width == 0 || height == 0) {
        fnOrig(gridPtr, playerId, filterOpts, callback);
        return;
    }

    // Reset map-static border/slope cache on map change or load-game
    uint32_t curFrame = readSimFrame();
    bool useStatic = (width * height <= MAX_BG_STATIC_CELLS);
    if (useStatic && (grid != g_bgStaticGrid || width != g_bgStaticW || height != g_bgStaticH || curFrame < g_bgStaticLastFrame)) {
        std::memset(g_bgStaticCache, 0, width * height);
        g_bgStaticGrid = grid;
        g_bgStaticW    = width;
        g_bgStaticH    = height;
    }
    g_bgStaticLastFrame = curFrame;

    auto fnCbOnCell = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, int32_t)>(
        *reinterpret_cast<uintptr_t*>(*reinterpret_cast<uintptr_t*>(callback)));

    // Layer 4: Per-tick exact memoization check on (grid, playerId, filterOpts[0..9])
    uint8_t keyOpts[10];
    std::memcpy(keyOpts, filterOpts, 10);
    int hitIdx = -1;
    for (uint32_t i = 0; i < g_bgTickEntryCnt; ++i) {
        const BgTickEntry& e = g_bgTickEntries[i];
        if (e.grid == grid && e.playerId == playerId && std::memcmp(e.opts, keyOpts, 10) == 0) {
            hitIdx = static_cast<int>(i);
            break;
        }
    }

    uint32_t cellOff = 0, cellCnt = 0;
    if (hitIdx >= 0) {
        g_bgMemoHits++;
        g_reuseBgMemoHitsCum++;
        addOptFuncFastHit(OF_BLD_GRID);
        cellOff = g_bgTickEntries[hitIdx].cellOff;
        cellCnt = g_bgTickEntries[hitIdx].cellCnt;
    } else {
        // Fast Early-Stop Path for Cb_C5F100 (AIHasBuildableSpaceHeuristic 0x00884820):
        // Cb_C5F100 increments [cb+4] and stops as soon as [cb+4] > [cb+8] (stopAt).
        // When needToStop <= 64, scanning sequentially with Layer-1 empty-cell skip + Layer-2 static slope cache
        // finds stopAt+1 cells in ~25us instead of scanning all 65,536 cells across 5 cores (4.2ms -> 0.03ms)!
        uintptr_t cbVt = *reinterpret_cast<uintptr_t*>(callback);
        if (cbVt == 0x00C5F100u) {
            uint32_t curCnt = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(callback) + 4);
            uint32_t stopAt = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(callback) + 8);
            uint32_t needToStop = (stopAt >= curCnt) ? (stopAt - curCnt + 1u) : 1u;
            if (needToStop <= 64u) {
                uint32_t flags = *reinterpret_cast<const uint32_t*>(filterOpts);
                bool fastEmptySkip = ((flags & 0x10800u) == 0u);
                auto fn4E7480 = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, uint32_t, uint32_t, uint32_t)>(0x004E7480u);
                auto fn4E08F0 = reinterpret_cast<void(__thiscall*)(void*, int32_t, int32_t, const void*, int32_t)>(0x004E08F0u);

                BgCellXY earlyCells[64];
                uint32_t earlyCnt = 0;
                bool hitLimit = false;
                for (uint32_t x = 0; x < width && !hitLimit; ++x) {
                    uintptr_t colPtr  = colBegin + x * 16u;
                    uintptr_t cellBeg = *reinterpret_cast<uintptr_t*>(colPtr);
                    uintptr_t cellEnd = *reinterpret_cast<uintptr_t*>(colPtr + 4);
                    if (cellBeg == cellEnd) continue;
                    uint32_t colH = static_cast<uint32_t>((cellEnd - cellBeg) / 28u);
                    uint32_t baseIdx = x * height;
                    for (uint32_t y = 0; y < colH; ++y) {
                        uintptr_t cell = cellBeg + y * 28u;
                        if (fastEmptySkip && *reinterpret_cast<uintptr_t*>(cell) == cell) continue;
                        if (fn4E7480(reinterpret_cast<void*>(cell), playerId, 0u, 3u, flags) != 0) continue;
                        uint8_t st = 0;
                        if (useStatic && y < height) {
                            st = g_bgStaticCache[baseIdx + y];
                            if (st == 0) {
                                st = evalBuildCellStatic(grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
                                g_bgStaticCache[baseIdx + y] = st;
                            }
                        } else {
                            st = evalBuildCellStatic(grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
                        }
                        if (st == 1u) {
                            *reinterpret_cast<uint32_t*>(cell + 0x0C) = 1u;
                            continue;
                        }
                        *reinterpret_cast<uint32_t*>(cell + 0x0C) = 0u;
                        fn4E08F0(reinterpret_cast<void*>(grid), static_cast<int32_t>(x), static_cast<int32_t>(y), filterOpts, playerId);
                        if (*reinterpret_cast<uint32_t*>(cell + 0x0C) == 0u) {
                            earlyCells[earlyCnt++] = BgCellXY{static_cast<uint16_t>(x), static_cast<uint16_t>(y)};
                            if (earlyCnt >= needToStop) {
                                hitLimit = true;
                                break;
                            }
                        }
                    }
                }

                // If we exhausted the entire map without hitting needToStop, memoize the complete cell list!
                if (!hitLimit && g_bgTickEntryCnt < MAX_BG_TICK_ENTRIES && g_bgTickCellCnt + earlyCnt <= MAX_BG_TICK_CELLS) {
                    uint32_t cOff = g_bgTickCellCnt;
                    if (earlyCnt > 0) {
                        std::memcpy(&g_bgTickCells[g_bgTickCellCnt], earlyCells, earlyCnt * sizeof(BgCellXY));
                        g_bgTickCellCnt += earlyCnt;
                    }
                    BgTickEntry& ne = g_bgTickEntries[g_bgTickEntryCnt++];
                    ne.grid     = grid;
                    ne.playerId = playerId;
                    std::memcpy(ne.opts, keyOpts, 10);
                    ne.cellOff  = cOff;
                    ne.cellCnt  = earlyCnt;
                }

                addOptFuncFastHit(OF_BLD_GRID);
                uint32_t optDelivered = 0;
                uint32_t optHash = 2166136261u;
                bool stoppedEarly = false;
                for (uint32_t i = 0; i < earlyCnt; ++i) {
                    const BgCellXY& c = earlyCells[i];
                    optDelivered++;
                    optHash = (optHash * 16777619u) ^ (static_cast<uint32_t>(c.x) * 65537u + static_cast<uint32_t>(c.y));
                    if (fnCbOnCell(callback, c.x, c.y) == 1u) {
                        stoppedEarly = true;
                        break;
                    }
                }
                if (g_verifyEnabled) {
                    BgVerifyRecCb vanCb{ g_bgVerifyRecVt, 0u, 2166136261u, stoppedEarly ? optDelivered : 0u };
                    fnOrig(gridPtr, playerId, filterOpts, &vanCb);
                    g_verifyChecks++;
                    g_verifyBldGridChk++;
                    if (vanCb.count != optDelivered || vanCb.hash != optHash) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] BuildGrid4E7950(Early) pid=%d cnt=%u/%u hash=0x%08X/0x%08X\n",
                                    playerId, optDelivered, vanCb.count, optHash, vanCb.hash);
                            fflush(g_logFile);
                        }
                    }
                }
                return;
            }
        }

        g_bgMemoMisses++;
        uint32_t flags = *reinterpret_cast<const uint32_t*>(filterOpts);
        BuildGridParallelCtx ctx{};
        ctx.grid           = grid;
        ctx.colBegin       = colBegin;
        ctx.width          = width;
        ctx.height         = height;
        ctx.playerId       = playerId;
        ctx.filterOpts     = filterOpts;
        ctx.flags          = flags;
        ctx.fastEmptySkip  = ((flags & 0x10800u) == 0u);
        ctx.useStaticCache = useStatic;
        uint32_t nStripes  = g_pool.workerCount() + 1u;
        if (nStripes > BG_MAX_STRIPES) nStripes = BG_MAX_STRIPES;
        if (width < nStripes * 4u) nStripes = 1u;
        ctx.numStripes = nStripes;

        if (nStripes >= 2u) {
            g_pool.parallelFor(nStripes, &parallelBuildGridStripe, &ctx);
        } else {
            parallelBuildGridStripe(0, &ctx);
        }

        uint32_t total = 0;
        bool anyOvf = false;
        for (uint32_t s = 0; s < nStripes; ++s) {
            total += g_bgStripeCnt[s];
            if (g_bgStripeOverflow[s]) anyOvf = true;
        }
        if (anyOvf) {
            fnOrig(gridPtr, playerId, filterOpts, callback);
            return;
        }

        if (g_bgTickEntryCnt < MAX_BG_TICK_ENTRIES && g_bgTickCellCnt + total <= MAX_BG_TICK_CELLS) {
            cellOff = g_bgTickCellCnt;
            for (uint32_t s = 0; s < nStripes; ++s) {
                uint32_t sc = g_bgStripeCnt[s];
                if (sc > 0) {
                    std::memcpy(&g_bgTickCells[g_bgTickCellCnt], g_bgStripeOut[s], sc * sizeof(BgCellXY));
                    g_bgTickCellCnt += sc;
                }
            }
            cellCnt = total;
            BgTickEntry& ne = g_bgTickEntries[g_bgTickEntryCnt++];
            ne.grid     = grid;
            ne.playerId = playerId;
            std::memcpy(ne.opts, keyOpts, 10);
            ne.cellOff  = cellOff;
            ne.cellCnt  = cellCnt;
        } else {
            // Replay directly from stripes without caching
            for (uint32_t s = 0; s < nStripes; ++s) {
                for (uint32_t j = 0; j < g_bgStripeCnt[s]; ++j) {
                    if (fnCbOnCell(callback, g_bgStripeOut[s][j].x, g_bgStripeOut[s][j].y) == 1u) return;
                }
            }
            return;
        }
    }

    // Replay exact ordered (x, y) list to caller's callback
    uint32_t optDelivered = 0;
    uint32_t optHash = 2166136261u;
    bool stoppedEarly = false;
    for (uint32_t i = 0; i < cellCnt; ++i) {
        const BgCellXY& c = g_bgTickCells[cellOff + i];
        optDelivered++;
        optHash = (optHash * 16777619u) ^ (static_cast<uint32_t>(c.x) * 65537u + static_cast<uint32_t>(c.y));
        if (fnCbOnCell(callback, c.x, c.y) == 1u) {
            stoppedEarly = true;
            break;
        }
    }

    if (g_verifyEnabled) {
        BgVerifyRecCb vanCb{ g_bgVerifyRecVt, 0u, 2166136261u, stoppedEarly ? optDelivered : 0u };
        fnOrig(gridPtr, playerId, filterOpts, &vanCb);
        g_verifyChecks++;
        g_verifyBldGridChk++;
        if (vanCb.count != optDelivered || vanCb.hash != optHash) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] BuildGrid4E7950 pid=%d cnt=%u/%u hash=0x%08X/0x%08X\n",
                        playerId, optDelivered, vanCb.count, optHash, vanCb.hash);
                fflush(g_logFile);
            }
        }
    }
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
// Per-tick cache eliminating the catastrophic O(N^2) AIGroup destroy/rebuild thrash in 0x0070CAC0!
// Vanilla 0x0070CAC0 destroys & rebuilds a 150-unit AIGroup for EVERY SINGLE UNIT in the same Team on the same tick!
// Here: unit #1 of a Team runs original 0x0070CAC0 (building the exact fresh AIGroup); units #2..#N reuse that
// already-built AIGroup with an O(1) early-exit scan + bit-exact TheAI->m_nextGroupID ([0xCE8908]+0x38) parity!
struct TeamGroupCacheEntry {
    uintptr_t team;
    uintptr_t group;
    uintptr_t vecBytes;
};
constexpr uint32_t TEAM_GRP_CACHE_CAP = 64;
uint32_t g_teamGrpCacheFrame = 0xFFFFFFFFu;
uint32_t g_teamGrpCacheCount = 0;
TeamGroupCacheEntry g_teamGrpCache[TEAM_GRP_CACHE_CAP]{};
uint64_t g_squad70CAC0FastHits = 0;
uint64_t g_squad70CAC0FullRuns = 0;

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

// Phase 7A: High-Impact Corona & Vanilla Deterministic Engine Optimizations
//   1. FlagDiff_6EF5A0   (0x006EF5A0 + 0x005A2750/0x005A2850): SSE2 88B flag compare + per-template Lua flag-event filter
//   2. LocomPick_73ABC0  (0x0073ABC0 inside 0x007DCFD0): Exact single-locomotor no-op short-circuit
//   3. NuggetEvt_726740  (0x00726740 + 0x005A0060): Inline Lua-listener PartitionFilter before vector/quicksort/Lua dispatch

struct QtIterVec {
    uintptr_t begin;     // +0x00 (array of {Object*, float distSq}, 8 bytes each)
    uintptr_t end;       // +0x04
    uintptr_t cap;       // +0x08
    uint32_t  pad0C;     // +0x0C
    uintptr_t cur;       // +0x10
    uint32_t  refCount;  // +0x14
};

// Shared L1 direct-mapped cache: (LuaEventList*, eventHash) -> hasNonEmptyHandler (immutable per ObjectTemplate!)
constexpr uint32_t LUA_EV_CACHE_SIZE = 4096u;
constexpr uint32_t LUA_EV_CACHE_MASK = LUA_EV_CACHE_SIZE - 1u;
struct LuaEvCacheEntry {
    uintptr_t evList;
    uint32_t  evHash;
    uint8_t   valid;
    uint8_t   hasHandler;
    uint16_t  pad;
};
static LuaEvCacheEntry g_luaEvCache[LUA_EV_CACHE_SIZE]{};

static inline uintptr_t getObjLuaEventList(uintptr_t obj) {
    uintptr_t scriptMod = *reinterpret_cast<const uintptr_t*>(obj + 0x370);
    if (!scriptMod) return 0u;
    uintptr_t vt = *reinterpret_cast<const uintptr_t*>(scriptMod);
    if (!vt) return 0u;
    using FnGetEvList = uintptr_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetEvList>(*reinterpret_cast<const uintptr_t*>(vt + 0x04))(reinterpret_cast<void*>(scriptMod));
}

static inline bool luaEventListHasHandler(uintptr_t evList, uint32_t evHash) {
    if (!evList) return false;
    uintptr_t beg = *reinterpret_cast<const uintptr_t*>(evList + 0x08);
    uintptr_t end = *reinterpret_cast<const uintptr_t*>(evList + 0x0C);
    if (beg == end) return false;

    uint32_t slot = ((static_cast<uint32_t>(evList) >> 3) ^ (evHash * 2654435761u)) & LUA_EV_CACHE_MASK;
    LuaEvCacheEntry& ce = g_luaEvCache[slot];
    if (ce.valid && ce.evList == evList && ce.evHash == evHash) {
        return ce.hasHandler != 0u;
    }

    // Cold miss (once per (ObjectTemplate, eventHash)): call vanilla 0x0059FF80 so sorting & lookup are 100% identical!
    uint8_t outFlag = 0;
    using FnLookup = uintptr_t(__thiscall*)(void*, uint32_t, uint8_t*);
    uintptr_t strSlot = reinterpret_cast<FnLookup>(0x0059FF80u)(reinterpret_cast<void*>(evList), evHash, &outFlag);
    bool has = false;
    if (strSlot) {
        const char* strData = *reinterpret_cast<const char* const*>(strSlot);
        if (strData && *reinterpret_cast<const uint16_t*>(strData - 4) != 0u) {
            has = true;
        }
    }
    ce.evList     = evList;
    ce.evHash     = evHash;
    ce.hasHandler = has ? 1u : 0u;
    ce.valid      = 1u;
    return has;
}

// Per-LuaEventList pre-indexed cache of matching ModelCondition (0x150..0x154) & ObjectStatus (0x160..0x164) global events
constexpr uint32_t LUA_FLAG_CACHE_SIZE = 256u;
constexpr uint32_t LUA_FLAG_CACHE_MASK = LUA_FLAG_CACHE_SIZE - 1u;
constexpr uint32_t LUA_FLAG_MAX_MATCH  = 16u;
struct LuaFlagFilterEntry {
    uintptr_t evList;
    uintptr_t mcBeg;
    uintptr_t mcEnd;
    uintptr_t osBeg;
    uintptr_t osEnd;
    uint8_t   valid;
    uint8_t   mcOverflow;
    uint8_t   osOverflow;
    uint8_t   mcCount;
    uint8_t   osCount;
    uintptr_t mcPtrs[LUA_FLAG_MAX_MATCH];
    uintptr_t osPtrs[LUA_FLAG_MAX_MATCH];
};
static LuaFlagFilterEntry g_luaFlagCache[LUA_FLAG_CACHE_SIZE]{};

static inline const LuaFlagFilterEntry& getLuaFlagFilter(uintptr_t evList, uintptr_t luaEng) {
    uintptr_t mcBeg = *reinterpret_cast<const uintptr_t*>(luaEng + 0x150);
    uintptr_t mcEnd = *reinterpret_cast<const uintptr_t*>(luaEng + 0x154);
    uintptr_t osBeg = *reinterpret_cast<const uintptr_t*>(luaEng + 0x160);
    uintptr_t osEnd = *reinterpret_cast<const uintptr_t*>(luaEng + 0x164);

    uint32_t slot = ((static_cast<uint32_t>(evList) >> 3) * 2654435761u) & LUA_FLAG_CACHE_MASK;
    LuaFlagFilterEntry& fe = g_luaFlagCache[slot];
    if (fe.valid && fe.evList == evList && fe.mcBeg == mcBeg && fe.mcEnd == mcEnd && fe.osBeg == osBeg && fe.osEnd == osEnd) {
        return fe;
    }

    fe.evList     = evList;
    fe.mcBeg      = mcBeg;
    fe.mcEnd      = mcEnd;
    fe.osBeg      = osBeg;
    fe.osEnd      = osEnd;
    fe.mcOverflow = 0u;
    fe.osOverflow = 0u;
    fe.mcCount    = 0u;
    fe.osCount    = 0u;

    for (uintptr_t p = mcBeg; p < mcEnd; p += 0x80u) {
        uint32_t h = *reinterpret_cast<const uint32_t*>(p);
        if (luaEventListHasHandler(evList, h)) {
            if (fe.mcCount < LUA_FLAG_MAX_MATCH) fe.mcPtrs[fe.mcCount++] = p;
            else { fe.mcOverflow = 1u; break; }
        }
    }
    for (uintptr_t p = osBeg; p < osEnd; p += 0x40u) {
        uint32_t h = *reinterpret_cast<const uint32_t*>(p);
        if (luaEventListHasHandler(evList, h)) {
            if (fe.osCount < LUA_FLAG_MAX_MATCH) fe.osPtrs[fe.osCount++] = p;
            else { fe.osOverflow = 1u; break; }
        }
    }
    fe.valid = 1u;
    return fe;
}

static uint32_t g_curNugget726740EvHash = 0u;
static uint64_t g_nugEvtRawTested = 0;
static uint64_t g_nugEvtPassed    = 0;

static inline void clearPhase7ACaches() {
    std::memset(g_luaEvCache, 0, sizeof(g_luaEvCache));
    std::memset(g_luaFlagCache, 0, sizeof(g_luaFlagCache));
    g_nugEvtRawTested = 0;
    g_nugEvtPassed    = 0;
}

// 1. FlagDiff_6EF5A0 (0x006EF5A0): SSE2 88B direct compare + per-template Lua flag-event skip!
void __fastcall Hook_FlagDiff_6EF5A0(void* aiPtr, void*) {
    OptFuncScope _of(OF_FLAG_DIFF);
    uint64_t t0 = g_xrayEnabled ? __rdtsc() : 0;
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x006EF5A0u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !aiPtr) {
        fnOrig(aiPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    uintptr_t gl = *reinterpret_cast<const uintptr_t*>(0x00CD8CE4u);
    if (!gl || *reinterpret_cast<const uint32_t*>(gl + 0x50) < 2u) {
        fnOrig(aiPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    uintptr_t ai  = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t obj = *reinterpret_cast<const uintptr_t*>(ai + 0x08);
    const uint32_t* curMC = reinterpret_cast<const uint32_t*>(obj + 0xA0);
    uint32_t*       oldMC = reinterpret_cast<uint32_t*>(ai + 0x2B8);
    const uint32_t* curOS = reinterpret_cast<const uint32_t*>(obj + 0x80);
    uint32_t*       oldOS = reinterpret_cast<uint32_t*>(ai + 0x2F4);

    // SSE2 60-byte ModelCondition compare (48B SIMD + 12B scalar)
    __m128i m0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curMC + 0)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldMC + 0)));
    __m128i m1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curMC + 4)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldMC + 4)));
    __m128i m2 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curMC + 8)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldMC + 8)));
    __m128i mOr = _mm_or_si128(_mm_or_si128(m0, m1), m2);
    uint32_t mcDiff = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(mOr, _mm_setzero_si128())) ^ 0xFFFF)
                    | (curMC[12] ^ oldMC[12]) | (curMC[13] ^ oldMC[13]) | (curMC[14] ^ oldMC[14]);

    // SSE2 28-byte ObjectStatus compare (16B SIMD + 12B scalar)
    __m128i s0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curOS + 0)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldOS + 0)));
    uint32_t osDiff = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(s0, _mm_setzero_si128())) ^ 0xFFFF)
                    | (curOS[4] ^ oldOS[4]) | (curOS[5] ^ oldOS[5]) | (curOS[6] ^ oldOS[6]);

    if ((mcDiff | osDiff) == 0u) {
        addOptFuncFastHit(OF_FLAG_DIFF);
        if (g_verifyEnabled) {
            g_verifyChecks++;
            g_verifyFlagDiffChk++;
            if (std::memcmp(curMC, oldMC, 60) != 0 || std::memcmp(curOS, oldOS, 28) != 0) {
                g_verifyMismatches++;
            }
        }
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    uintptr_t luaEng = *reinterpret_cast<const uintptr_t*>(0x00CDD17Cu);
    if (!luaEng || *reinterpret_cast<const uint32_t*>(0x00CDD180u) != 0u) {
        fnOrig(aiPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    // Snapshot new flags BEFORE any Lua callback could mutate obj flags (exact same as vanilla 0x006EF5E5..0x006EF5FA)
    uint32_t newMC[15];
    uint32_t newOS[7];
    if (mcDiff) std::memcpy(newMC, curMC, 60);
    if (osDiff) std::memcpy(newOS, curOS, 28);

    uintptr_t evList = getObjLuaEventList(obj);
    bool emptyEvList = (!evList || *reinterpret_cast<const uintptr_t*>(evList + 0x08) == *reinterpret_cast<const uintptr_t*>(evList + 0x0C));

    bool anyFastSkip = false;
    if (mcDiff) {
        bool needVanillaMC = false;
        if (!emptyEvList) {
            const LuaFlagFilterEntry& fe = getLuaFlagFilter(evList, luaEng);
            if (fe.mcOverflow) {
                needVanillaMC = true;
            } else if (fe.mcCount > 0u) {
                using FnMatchMC = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchMC = reinterpret_cast<FnMatchMC>(0x0056E2B0u);
                for (uint8_t i = 0; i < fe.mcCount; ++i) {
                    void* ev = reinterpret_cast<void*>(fe.mcPtrs[i]);
                    if (fnMatchMC(ev, newMC) && !fnMatchMC(ev, oldMC)) {
                        needVanillaMC = true;
                        break;
                    }
                }
            }
        }
        if (needVanillaMC) {
            using FnFireMC = void(__thiscall*)(void*, const void*, const void*, void*);
            reinterpret_cast<FnFireMC>(0x005A2750u)(reinterpret_cast<void*>(luaEng), newMC, oldMC, reinterpret_cast<void*>(obj));
        } else {
            anyFastSkip = true;
            if (g_verifyEnabled) {
                g_verifyChecks++;
                g_verifyFlagDiffChk++;
                // Verify NO global MC event had both a transition AND a handler on this object
                using FnMatchMC = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchMC = reinterpret_cast<FnMatchMC>(0x0056E2B0u);
                uintptr_t b = *reinterpret_cast<const uintptr_t*>(luaEng + 0x150);
                uintptr_t e = *reinterpret_cast<const uintptr_t*>(luaEng + 0x154);
                for (uintptr_t p = b; p < e; p += 0x80u) {
                    if (fnMatchMC(reinterpret_cast<void*>(p), newMC) && !fnMatchMC(reinterpret_cast<void*>(p), oldMC)) {
                        if (!emptyEvList && luaEventListHasHandler(evList, *reinterpret_cast<const uint32_t*>(p))) {
                            g_verifyMismatches++;
                            break;
                        }
                    }
                }
            }
        }
        std::memcpy(oldMC, newMC, 60);
    }

    if (osDiff) {
        bool needVanillaOS = false;
        if (!emptyEvList) {
            const LuaFlagFilterEntry& fe = getLuaFlagFilter(evList, luaEng);
            if (fe.osOverflow) {
                needVanillaOS = true;
            } else if (fe.osCount > 0u) {
                using FnMatchOS = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchOS = reinterpret_cast<FnMatchOS>(0x0056E310u);
                for (uint8_t i = 0; i < fe.osCount; ++i) {
                    void* ev = reinterpret_cast<void*>(fe.osPtrs[i]);
                    if (fnMatchOS(ev, newOS) && !fnMatchOS(ev, oldOS)) {
                        needVanillaOS = true;
                        break;
                    }
                }
            }
        }
        if (needVanillaOS) {
            using FnFireOS = void(__thiscall*)(void*, const void*, const void*, void*);
            reinterpret_cast<FnFireOS>(0x005A2850u)(reinterpret_cast<void*>(luaEng), newOS, oldOS, reinterpret_cast<void*>(obj));
        } else {
            anyFastSkip = true;
            if (g_verifyEnabled) {
                g_verifyChecks++;
                g_verifyFlagDiffChk++;
                using FnMatchOS = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchOS = reinterpret_cast<FnMatchOS>(0x0056E310u);
                uintptr_t b = *reinterpret_cast<const uintptr_t*>(luaEng + 0x160);
                uintptr_t e = *reinterpret_cast<const uintptr_t*>(luaEng + 0x164);
                for (uintptr_t p = b; p < e; p += 0x40u) {
                    if (fnMatchOS(reinterpret_cast<void*>(p), newOS) && !fnMatchOS(reinterpret_cast<void*>(p), oldOS)) {
                        if (!emptyEvList && luaEventListHasHandler(evList, *reinterpret_cast<const uint32_t*>(p))) {
                            g_verifyMismatches++;
                            break;
                        }
                    }
                }
            }
        }
        std::memcpy(oldOS, newOS, 28);
    }

    if (anyFastSkip) {
        addOptFuncFastHit(OF_FLAG_DIFF);
    }
    if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
}

// 2. LocomPick_73ABC0 (0x0073ABC0 inside 0x007DCFD0): Exact single-locomotor no-op short-circuit!
// Proven from 0x0073ABD7..0x0073AC17 + 0x0070CEB0 + 0x006EF43D: when curLoco != NULL and locomotor list
// has 0 entries or 1 entry == curLoco, 0x0073ABC0 is 100% side-effect-free and skips pathfind grid lookup!
void __fastcall Hook_LocomPick_73ABC0(void* aiPtr, void*) {
    OptFuncScope _of(OF_LOCOM_PICK);
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x0073ABC0u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !aiPtr) {
        fnOrig(aiPtr);
        return;
    }

    uintptr_t ai      = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t curLoco = *reinterpret_cast<const uintptr_t*>(ai + 0x21C);
    if (curLoco) {
        uintptr_t beg = *reinterpret_cast<const uintptr_t*>(ai + 0x200);
        uintptr_t end = *reinterpret_cast<const uintptr_t*>(ai + 0x204);
        if (end == beg || (end - beg == 4u && *reinterpret_cast<const uintptr_t*>(beg) == curLoco)) {
            addOptFuncFastHit(OF_LOCOM_PICK);
            if (g_verifyEnabled) {
                g_verifyChecks++;
                g_verifyLocomChk++;
                fnOrig(aiPtr);
                if (*reinterpret_cast<const uintptr_t*>(ai + 0x21C) != curLoco) {
                    g_verifyMismatches++;
                    if (g_verifyMismatchLogs < 20 && g_logFile) {
                        g_verifyMismatchLogs++;
                        fprintf(g_logFile, "[VERIFY-MISMATCH] LocomPick_73ABC0 cur=0x%08X after=0x%08X\n",
                                static_cast<unsigned>(curLoco),
                                static_cast<unsigned>(*reinterpret_cast<const uintptr_t*>(ai + 0x21C)));
                        fflush(g_logFile);
                    }
                }
            }
            return;
        }
    }
    fnOrig(aiPtr);
}

// 3. NuggetEvt_726740 (0x00726740):
// Chains a 2-ns inline PartitionFilter onto PartitionManager::iterateObjectsInRange (0x007267E4)
// so dead objects and objects whose ObjectTemplate does NOT listen to eventHash are rejected
// INSIDE QuadTree traversal — eliminating heap vector growth, distance quicksort (sortMode=1), and 0x005A0060 misses!

struct LuaListenerFilter {
    virtual void* dtor(uint32_t) { return this; }
    virtual bool apply(void* objPtr) {
        g_nugEvtRawTested++;
        if (!objPtr) return false;
        uintptr_t obj = reinterpret_cast<uintptr_t>(objPtr);
        if (*reinterpret_cast<const uint8_t*>(obj + 0x471) & 1u) return false; // dead (0x0072684A skips dead!)
        uintptr_t evList = getObjLuaEventList(obj);
        if (luaEventListHasHandler(evList, eventHash)) {
            g_nugEvtPassed++;
            return true;
        }
        if (clearCdd180OnReject) {
            *reinterpret_cast<uint32_t*>(0x00CDD180u) = 0u;
        }
        return false;
    }
    virtual uint32_t getPlayerMask() { return 0xFFFFFFFFu; }
    virtual bool wantSlot21() { return false; }

    void*    next;                // +0x04 (matches PartitionFilter::m_next!)
    uint32_t eventHash;           // +0x08
    bool     clearCdd180OnReject; // +0x0C
};
static_assert(offsetof(LuaListenerFilter, next) == 4, "LuaListenerFilter::next must be at +0x04");

void* __fastcall Hook_Nugget726740_FindTpl(void* storePtr, void*, uint32_t nameHash) {
    using FnOrig = void*(__thiscall*)(void*, uint32_t);
    void* tpl = reinterpret_cast<FnOrig>(0x0056E900u)(storePtr, nameHash);
    g_curNugget726740EvHash = tpl ? *reinterpret_cast<const uint32_t*>(tpl) : 0u;
    return tpl;
}

void* __fastcall Hook_Nugget726740_Query(
    void* pmPtr, void*,
    void* outIter, const float* pos, float radius,
    uint32_t distMode, void* filters, uint32_t sortMode)
{
    OptFuncScope _of(OF_NUGGET_EVT);
    using FnOrig = void*(__thiscall*)(void*, void*, const float*, float, uint32_t, void*, uint32_t);
    auto fnOrig = reinterpret_cast<FnOrig>(0x009977E0u);

    uint32_t evHash = g_curNugget726740EvHash;
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !pmPtr || !outIter || !filters || evHash == 0u) {
        return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
    }

    uintptr_t luaEng = *reinterpret_cast<const uintptr_t*>(0x00CDD17Cu);
    if (!luaEng || *reinterpret_cast<const uintptr_t*>(luaEng + 0x24) == 0u ||
        *reinterpret_cast<const int32_t*>(luaEng + 0x170) > 10) {
        return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
    }

    LuaListenerFilter lf{};
    lf.eventHash = evHash;
    bool cddZero = (*reinterpret_cast<const uint32_t*>(0x00CDD180u) == 0u);
    uint64_t testedBefore = g_nugEvtRawTested;
    uint64_t passedBefore = g_nugEvtPassed;

    void* ret = nullptr;
    if (cddZero) {
        // Put LuaListenerFilter FIRST: rejects trees/props/non-listeners in 2 insns BEFORE PartitionFilterRelationship!
        lf.next = filters;
        lf.clearCdd180OnReject = false;
        ret = fnOrig(pmPtr, outIter, pos, radius, distMode, &lf, sortMode);
    } else {
        // Rare nested Lua yield case: put LuaListenerFilter AFTER filters so 0x00CDD180 is cleared iff pfr passed!
        uintptr_t tail = reinterpret_cast<uintptr_t>(filters);
        while (*reinterpret_cast<const uintptr_t*>(tail + 0x04) != 0u) {
            tail = *reinterpret_cast<const uintptr_t*>(tail + 0x04);
        }
        lf.next = nullptr;
        lf.clearCdd180OnReject = true;
        *reinterpret_cast<uintptr_t*>(tail + 0x04) = reinterpret_cast<uintptr_t>(&lf);
        ret = fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        *reinterpret_cast<uintptr_t*>(tail + 0x04) = 0u;
    }

    uint64_t nTested = g_nugEvtRawTested - testedBefore;
    uint64_t nPassed = g_nugEvtPassed - passedBefore;
    if (nTested > nPassed) {
        addOptFuncFastHit(OF_NUGGET_EVT);
    }

    if (g_verifyEnabled) {
        QtIterVec* vanIv = nullptr;
        fnOrig(pmPtr, &vanIv, pos, radius, distMode, filters, sortMode);
        g_verifyChecks++;
        g_verifyNugEvtChk++;
        QtIterVec* optIv = *reinterpret_cast<QtIterVec**>(outIter);
        size_t optCnt = (optIv && optIv->end >= optIv->begin) ? ((optIv->end - optIv->begin) >> 3) : 0u;
        size_t vanPassCnt = 0u;
        bool diff = false;
        if (vanIv && vanIv->end > vanIv->begin) {
            const uintptr_t* vp = reinterpret_cast<const uintptr_t*>(vanIv->begin);
            size_t vn = (vanIv->end - vanIv->begin) >> 3;
            const uintptr_t* op = optIv ? reinterpret_cast<const uintptr_t*>(optIv->begin) : nullptr;
            for (size_t i = 0; i < vn; ++i) {
                uintptr_t obj = vp[i * 2];
                if (!obj || (*reinterpret_cast<const uint8_t*>(obj + 0x471) & 1u)) continue;
                uintptr_t evList = getObjLuaEventList(obj);
                if (!evList) continue;
                uint8_t fl = 0;
                uintptr_t ss = reinterpret_cast<uintptr_t(__thiscall*)(void*, uint32_t, uint8_t*)>(0x0059FF80u)(
                    reinterpret_cast<void*>(evList), evHash, &fl);
                const char* sd = ss ? *reinterpret_cast<const char* const*>(ss) : nullptr;
                if (!sd || *reinterpret_cast<const uint16_t*>(sd - 4) == 0u) continue;
                if (vanPassCnt >= optCnt || !op || op[vanPassCnt * 2] != obj) {
                    diff = true;
                }
                vanPassCnt++;
            }
        }
        if (vanPassCnt != optCnt) diff = true;
        if (diff) {
            g_verifyMismatches++;
            if (g_verifyMismatchLogs < 20 && g_logFile) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] NuggetEvt_726740 evHash=0x%08X optCnt=%u vanPass=%u\n",
                        evHash, static_cast<unsigned>(optCnt), static_cast<unsigned>(vanPassCnt));
                fflush(g_logFile);
            }
        }
        if (vanIv) {
            auto fnFree = reinterpret_cast<void(__cdecl*)(void*)>(0x00416830u);
            if (vanIv->begin) fnFree(reinterpret_cast<void*>(vanIv->begin));
            fnFree(vanIv);
        }
    }

    return ret;
}

// ---------------------------------------------------------------------------
// Phase 8A (Direction 4): Zero-Alloc Implicit Per-Player QuadTree Broadphase & Target Wakeup
//   Reads SAGE's live 21+1 ref-counted implicit QuadTrees ([pm + 0x18 + slot*16] & [pm + 0x168])
//   directly with 0.000 ms maintenance overhead and zero heap allocations:
//     1. TgtFind_836A80 (0x00837968, 0x008379B1, 0x008379D3):
//        Replaces 22 function calls/query in 0x007FE750 + 11 stack filters + malloc(0x18)/free()
//        + redundant slot-0 neutral-prop tree walk with a ~25 ns enemy-QuadTree presence check!
//     2. TgtSupp_835770 (0x008368C8 -> 0x00835770 HealFind + 0x00837A81/0x00837B8B -> 0x00835930 AltFind):
//        Inline healthRatio < 1.0f injured check inside QuadTree broadphase skips 100% of full-HP
//        friendly bases without malloc/free or 0x007AE610 relationship evaluations!
// ---------------------------------------------------------------------------
struct QtImplicitNode {
    uint32_t  childObjCount; // +0x00: exact object count in 4 descendant subtrees (0 -> leaf / empty subtree!)
    uintptr_t head;          // +0x04: PartitionNode* linked list at this cell (next at +0x14, part at +0x04)
};

struct SpatialRelCache {
    uint32_t  frame;
    bool      valid;
    uint32_t  activeCnt;
    uintptr_t plPtrs[20];
    uintptr_t activePtrs[20];
    uint32_t  activeBits[20];
    uint32_t  rel3[20]; // allies | neutral (mode 3)
    uint32_t  rel4[20]; // enemies (mode 4)
    uint32_t  rel7[20]; // all (mode 7)
    uint32_t  disgStep;
    uint32_t  allDisgMask;
};
static SpatialRelCache g_spRelCache{};

struct EmptyTgtDisk {
    uint32_t  step;
    uint32_t  mask;
    uintptr_t selfObj;
    float     x;
    float     y;
    float     r;
};
static EmptyTgtDisk g_emptyTgtDisk{};

void refreshSpatialRelCache() {
    uintptr_t plList = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePlayerList);
    if (!plList) {
        g_spRelCache.valid = false;
        return;
    }
    uint32_t curF = readSimFrameFast();
    auto fnGetNth = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t)>(0x00838F60u);
    auto fnGetRel = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, uint32_t)>(0x00839170u);

    uint32_t actCnt = 0u;
    for (int32_t i = 0; i < 20; ++i) {
        uintptr_t p = fnGetNth(reinterpret_cast<void*>(plList), i);
        g_spRelCache.plPtrs[i] = p;
        if (p) {
            int32_t pid = *reinterpret_cast<const int32_t*>(p + 0x20);
            if (pid >= 0 && pid < 20) {
                g_spRelCache.rel3[pid] = fnGetRel(reinterpret_cast<void*>(plList), pid, 3u);
                g_spRelCache.rel4[pid] = fnGetRel(reinterpret_cast<void*>(plList), pid, 4u);
                g_spRelCache.rel7[pid] = fnGetRel(reinterpret_cast<void*>(plList), pid, 7u);
                g_spRelCache.activePtrs[actCnt] = p;
                g_spRelCache.activeBits[actCnt] = (1u << static_cast<uint32_t>(pid));
                ++actCnt;
            }
        }
    }
    g_spRelCache.activeCnt   = actCnt;
    g_spRelCache.disgStep    = 0u;
    g_spRelCache.allDisgMask = 0u;
    g_spRelCache.frame       = curF;
    g_spRelCache.valid       = true;
}

static inline void ensureSpatialRelCache() {
    uint32_t curF = readSimFrameFast();
    if (!g_spRelCache.valid || g_spRelCache.frame != curF) {
        refreshSpatialRelCache();
    }
}

static inline uint32_t getDisguisedPlayerMaskFast() {
    if (g_spRelCache.disgStep != g_updModStep) {
        uint32_t dm = 0u;
        uint32_t n = g_spRelCache.activeCnt;
        for (uint32_t i = 0u; i < n; ++i) {
            uintptr_t p = g_spRelCache.activePtrs[i];
            if (*reinterpret_cast<const int32_t*>(p + 0x125Cu) > 0) {
                dm |= g_spRelCache.activeBits[i];
            }
        }
        g_spRelCache.allDisgMask = dm;
        g_spRelCache.disgStep    = g_updModStep;
    }
    return g_spRelCache.allDisgMask;
}

// Bit-exact O(1) replacement for AITargetHandler::getTargetPlayerMask (0x007FE750)
static inline uint32_t computeTargetPlayerMaskFast(uintptr_t ownerObj) {
    uintptr_t ownerPl = *reinterpret_cast<const uintptr_t*>(ownerObj + 0x418u); // exact 0x006DD460
    if (!ownerPl) return 0u;
    int32_t myPid = *reinterpret_cast<const int32_t*>(ownerPl + 0x20u);
    if (myPid < 0 || myPid >= 20) return 0xFFFFFFFFu;

    ensureSpatialRelCache();
    if (!g_spRelCache.valid) return 0xFFFFFFFFu;

    uint32_t cc = *reinterpret_cast<const uint32_t*>(ownerObj + 0xCCu);
    if ((cc >> 10) & 1u) {
        return g_spRelCache.rel7[myPid];
    }

    uint32_t r3 = g_spRelCache.rel3[myPid];
    uint32_t disgMask = (r3 != 0u) ? (r3 & getDisguisedPlayerMaskFast()) : 0u;
    return g_spRelCache.rel4[myPid] | disgMask;
}

using FnQtDistLeaf = float(__cdecl*)(const float*, void*, float);

enum QtBroadphaseMode : uint32_t {
    QTBM_COMBAT_FIND = 0, // BEF5E0: requires ctrlPlayer != NULL && ((playerMask >> pid) & 1)
    QTBM_HEAL_INJURED,    // BEF5F0 + C1CC64: requires injured (healthRatio < 1.0f), skips unowned teamless props
    QTBM_ALT_ALLY,        // BEF5F0: skips unowned teamless props
    QTBM_MICRO_ENEMY      // BEC210 + C1CBCC: alive & (ctrlPlayer != NULL || team != NULL)
};

static bool qtTreeHasCandidateRec(
    const QtImplicitNode* node, uint32_t childStride,
    int32_t minGX, int32_t minGY, int32_t maxGX, int32_t maxGY,
    int32_t nodeX, int32_t nodeY, int32_t nodeSize,
    const float* pos, float radius, float radiusSq, FnQtDistLeaf fnDist,
    uintptr_t selfObj, uint32_t allowedPlayerMask, QtBroadphaseMode bmode)
{
    for (;;) {
        for (uintptr_t pn = node->head; pn != 0u; pn = *reinterpret_cast<const uintptr_t*>(pn + 0x14u)) {
            uintptr_t part = *reinterpret_cast<const uintptr_t*>(pn + 0x04u);
            if (!part) continue;

            // Distance check FIRST on hot PartitionData (matches 0x00996B23, avoids 99% of cold Object* cache misses!)
            float d = fnDist(pos, reinterpret_cast<void*>(part), radius);
            if (d > radiusSq) continue;

            uintptr_t partVt = *reinterpret_cast<const uintptr_t*>(part);
            auto fnGetObj = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<const uintptr_t*>(partVt + 0x08u));
            uintptr_t cand = fnGetObj(reinterpret_cast<void*>(part));
            if (!cand || cand == selfObj) continue;
            if (*reinterpret_cast<const uint8_t*>(cand + 0x471u) & 1u) continue; // dead

            if (bmode == QTBM_COMBAT_FIND) {
                // Exact BEF5E0 (0x006DE920) check: cand->m_controllingPlayer must be non-null & in allowedPlayerMask!
                uintptr_t ctrlPl = *reinterpret_cast<const uintptr_t*>(cand + 0x418u);
                if (!ctrlPl) continue;
                uint32_t pid = *reinterpret_cast<const uint32_t*>(ctrlPl + 0x20u);
                if (pid >= 32u || ((allowedPlayerMask >> pid) & 1u) == 0u) continue;
                if (*reinterpret_cast<const uint8_t*>(cand + 0x80u) & 1u) continue; // 0x7AC7B6
            } else {
                // Exact BEF5F0 (0x006DE990) / C1CBCC (0x006DE610): unowned teamless props are always NEUTRAL (1) -> rejected!
                uintptr_t ctrlPl = *reinterpret_cast<const uintptr_t*>(cand + 0x418u);
                uintptr_t team   = *reinterpret_cast<const uintptr_t*>(cand + 0x414u);
                if (!ctrlPl && !team) continue;
                if (bmode == QTBM_HEAL_INJURED) {
                    uintptr_t body = *reinterpret_cast<const uintptr_t*>(cand + 0x33Cu);
                    if (!body) continue;
                    uintptr_t bVt = *reinterpret_cast<const uintptr_t*>(body);
                    float hpRatio = reinterpret_cast<float(__thiscall*)(void*)>(
                        *reinterpret_cast<const uintptr_t*>(bVt + 0x40u))(reinterpret_cast<void*>(body));
                    float oneF = *reinterpret_cast<const float*>(0x00BE6200u);
                    if (!(oneF > hpRatio)) continue;
                }
            }
            return true;
        }

        if (node->childObjCount == 0u || nodeSize <= 1) {
            return false;
        }

        int32_t half = nodeSize >> 1;
        int32_t midX = nodeX + half;
        int32_t midY = nodeY + half;
        const QtImplicitNode* childBase = node + 1; // +8 bytes
        uint32_t nextStride = childStride >> 2;

        bool doY0 = (minGY < midY);
        bool doY1 = (maxGY >= midY);
        bool doX0 = (minGX < midX);
        bool doX1 = (maxGX >= midX);

        if (doY0) {
            if (doX0) {
                if (!doX1 && !doY1) {
                    node = childBase;
                    childStride = nextStride;
                    nodeSize = half;
                    continue;
                }
                if (qtTreeHasCandidateRec(childBase, nextStride, minGX, minGY, maxGX, maxGY,
                                          nodeX, nodeY, half, pos, radius, radiusSq, fnDist,
                                          selfObj, allowedPlayerMask, bmode)) return true;
            }
            if (doX1) {
                const QtImplicitNode* c1 = childBase + childStride;
                if (!doY1) {
                    node = c1;
                    childStride = nextStride;
                    nodeX = midX;
                    nodeSize = half;
                    continue;
                }
                if (qtTreeHasCandidateRec(c1, nextStride, minGX, minGY, maxGX, maxGY,
                                          midX, nodeY, half, pos, radius, radiusSq, fnDist,
                                          selfObj, allowedPlayerMask, bmode)) return true;
            }
        }
        if (doY1) {
            if (doX0) {
                const QtImplicitNode* c2 = childBase + (childStride << 1);
                if (!doX1) {
                    node = c2;
                    childStride = nextStride;
                    nodeY = midY;
                    nodeSize = half;
                    continue;
                }
                if (qtTreeHasCandidateRec(c2, nextStride, minGX, minGY, maxGX, maxGY,
                                          nodeX, midY, half, pos, radius, radiusSq, fnDist,
                                          selfObj, allowedPlayerMask, bmode)) return true;
            }
            if (doX1) {
                node = childBase + childStride * 3u;
                childStride = nextStride;
                nodeX = midX;
                nodeY = midY;
                nodeSize = half;
                continue;
            }
        }
        return false;
    }
}

static bool qtHasAnyCandidate(
    const float* pos, float radius, uint32_t distMode,
    uint32_t allowedPlayerMask, uintptr_t selfObj, QtBroadphaseMode bmode)
{
    if (bmode == QTBM_COMBAT_FIND && allowedPlayerMask == 0u) return false;
    if (!(radius >= 0.0f) || distMode > 3u) return true; // conservative fallback for negative/NaN
    uintptr_t outerPm = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePartitionManager);
    if (!outerPm) return true;
    uintptr_t pm = *reinterpret_cast<const uintptr_t*>(outerPm + 0x28u);
    if (!pm) return true;

    int32_t gridDim = *reinterpret_cast<const int32_t*>(pm + 0x180u);
    if (gridDim <= 0) return true;

    float fDim      = static_cast<float>(static_cast<uint32_t>(gridDim));
    float invScale  = *reinterpret_cast<const float*>(pm + 0x17Cu);
    float worldMinX = *reinterpret_cast<const float*>(pm + 0x00u);
    float worldMinY = *reinterpret_cast<const float*>(pm + 0x04u);

    int32_t minGX = static_cast<int32_t>(((pos[0] - radius) - worldMinX) * invScale * fDim);
    int32_t maxGX = static_cast<int32_t>(((pos[0] + radius) - worldMinX) * invScale * fDim);
    int32_t minGY = static_cast<int32_t>(((pos[1] - radius) - worldMinY) * invScale * fDim);
    int32_t maxGY = static_cast<int32_t>(((pos[1] + radius) - worldMinY) * invScale * fDim);
    if (minGX < 0) minGX = 0; else if (minGX >= gridDim) minGX = gridDim - 1;
    if (maxGX < 0) maxGX = 0; else if (maxGX >= gridDim) maxGX = gridDim - 1;
    if (minGY < 0) minGY = 0; else if (minGY >= gridDim) minGY = gridDim - 1;
    if (maxGY < 0) maxGY = 0; else if (maxGY >= gridDim) maxGY = gridDim - 1;

    float radiusSq = radius * radius;
    FnQtDistLeaf fnDist = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + distMode * 4u);
    if (!fnDist) return true;

    auto checkTreeAt = [&](uintptr_t tree) -> bool {
        uintptr_t beg = *reinterpret_cast<const uintptr_t*>(tree + 0x00u);
        uintptr_t end = *reinterpret_cast<const uintptr_t*>(tree + 0x04u);
        if (!beg || beg >= end) return false;
        const auto* root = reinterpret_cast<const QtImplicitNode*>(beg);
        if (root->childObjCount == 0u && root->head == 0u) return false;
        uint32_t stride = static_cast<uint32_t>((end - beg) >> 3) >> 2;
        return qtTreeHasCandidateRec(root, stride, minGX, minGY, maxGX, maxGY,
                                     0, 0, gridDim, pos, radius, radiusSq, fnDist,
                                     selfObj, allowedPlayerMask, bmode);
    };

    // 1. Check active player trees (slots 1..20) FIRST via BSF bit-scan so hits early-exit in ~0.08us!
    unsigned long slotIdx = 0;
    uint32_t playerSlots = (allowedPlayerMask & 0xFFFFFu) << 1;
    while (_BitScanForward(&slotIdx, playerSlots)) {
        playerSlots &= (playerSlots - 1u);
        if (checkTreeAt(pm + 0x18u + static_cast<uint32_t>(slotIdx) * 16u)) {
            return true;
        }
    }

    // 2. Check Slot 0 (unowned/neutral tree [pm + 0x18]) LAST!
    // Note: Slot 21 ([pm + 0x168]) is NEVER visited because all 14 PartitionFilters in
    // 0x836A80 / 0x835770 / 0x835930 / 0x8C6780 have vfn0C (wantSlot21) == 0x0076C230 (return false)!
    if (checkTreeAt(pm + 0x18u)) return true;
    return false;
}

struct Ra3RawPtrVec {
    uintptr_t begin;
    uintptr_t end;
    uintptr_t cap;
};

static inline void freeRa3RawPtrVec(Ra3RawPtrVec& v) {
    if (v.begin) {
        reinterpret_cast<void(__cdecl*)(void*)>(0x00416830u)(reinterpret_cast<void*>(v.begin));
        v.begin = v.end = v.cap = 0u;
    }
}

uint8_t __fastcall Hook_TgtFind_836A80(void* thPtr, void*, uint32_t mode, void* outVec, void* weapPtr) {
    OptFuncScope _of(OF_TGT_FIND);
    using FnOrig = uint8_t(__thiscall*)(void*, uint32_t, void*, void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x00836A80u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !thPtr || !outVec) {
        return fnOrig(thPtr, mode, outVec, weapPtr);
    }

    uintptr_t th = reinterpret_cast<uintptr_t>(thPtr);
    uintptr_t ownerObj = *reinterpret_cast<const uintptr_t*>(th + 0x80);
    if (!ownerObj) {
        return fnOrig(thPtr, mode, outVec, weapPtr);
    }
    if (mode > 2u || (mode == 0u && !weapPtr)) {
        return 0u;
    }

    float pos[3]{};
    float scanRadius = 0.0f;
    if (mode == 0u) {
        uintptr_t w = reinterpret_cast<uintptr_t>(weapPtr);
        scanRadius = reinterpret_cast<float(__thiscall*)(void*)>(0x0099ACE0u)(reinterpret_cast<void*>(w + 0x10));
        reinterpret_cast<void(__thiscall*)(void*, float*)>(0x0085AAA0u)(weapPtr, pos);
    } else {
        float vis = reinterpret_cast<float(__thiscall*)(void*)>(0x006FCA80u)(reinterpret_cast<void*>(ownerObj));
        float mult = *reinterpret_cast<const float*>(th + 0x20);
        scanRadius = vis * mult;
        const float* p = reinterpret_cast<const float*(__thiscall*)(void*)>(0x007FE810u)(thPtr);
        if (!p) return fnOrig(thPtr, mode, outVec, weapPtr);
        pos[0] = p[0]; pos[1] = p[1]; pos[2] = p[2];
    }

    uint32_t playerMask = computeTargetPlayerMaskFast(ownerObj);
    bool provenEmpty = (playerMask == 0u);

    // Intra-UpdateModule frozen-world Triangle-Inequality empty-disk reuse:
    // Eliminates redundant mode=0 weaponRange QuadTree walk 6 insns after mode=2 visionRange returned empty!
    if (!provenEmpty &&
        g_emptyTgtDisk.step == g_updModStep &&
        g_emptyTgtDisk.mask == playerMask &&
        g_emptyTgtDisk.selfObj == ownerObj &&
        scanRadius >= 0.0f) {
        float marginR = g_emptyTgtDisk.r - scanRadius - 0.05f;
        if (marginR >= 0.0f) {
            float dx = pos[0] - g_emptyTgtDisk.x;
            float dy = pos[1] - g_emptyTgtDisk.y;
            if ((dx * dx + dy * dy) <= (marginR * marginR)) {
                provenEmpty = true;
            }
        }
    }

    if (!provenEmpty && !qtHasAnyCandidate(pos, scanRadius, 1u, playerMask, ownerObj, QTBM_COMBAT_FIND)) {
        provenEmpty = true;
        if (g_emptyTgtDisk.step != g_updModStep ||
            g_emptyTgtDisk.selfObj != ownerObj ||
            g_emptyTgtDisk.mask != playerMask ||
            scanRadius > g_emptyTgtDisk.r) {
            g_emptyTgtDisk.step    = g_updModStep;
            g_emptyTgtDisk.mask    = playerMask;
            g_emptyTgtDisk.selfObj = ownerObj;
            g_emptyTgtDisk.x       = pos[0];
            g_emptyTgtDisk.y       = pos[1];
            g_emptyTgtDisk.r       = scanRadius;
        }
    }

    if (provenEmpty) {
        addOptFuncFastHit(OF_TGT_FIND);
        if (g_verifyEnabled) {
            Ra3RawPtrVec verVec{0u, 0u, 0u};
            uint8_t vanRet = fnOrig(thPtr, mode, &verVec, weapPtr);
            g_verifyChecks++;
            g_verifyTgtFindChk++;
            if (vanRet != 0u || verVec.end != verVec.begin) {
                g_verifyMismatches++;
                if (g_logFile && g_verifyMismatchLogs < 32) {
                    g_verifyMismatchLogs++;
                    fprintf(g_logFile, "[VERIFY-MISMATCH] TgtFind_836A80 mode=%u mask=0x%X rad=%.2f vanRet=%u cnt=%u\n",
                            mode, playerMask, scanRadius, static_cast<unsigned>(vanRet),
                            static_cast<unsigned>((verVec.end - verVec.begin) >> 2));
                    fflush(g_logFile);
                }
            }
            freeRa3RawPtrVec(verVec);
        }
        return 0u;
    }

    g_emptyTgtDisk.step = 0u;
    return fnOrig(thPtr, mode, outVec, weapPtr);
}

uint8_t __fastcall Hook_TgtSupp_835770(void* thPtr, void*, void* outVec) {
    OptFuncScope _of(OF_TGT_SUPP);
    using FnOrig = uint8_t(__thiscall*)(void*, void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x00835770u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !thPtr || !outVec) {
        return fnOrig(thPtr, outVec);
    }

    uintptr_t th = reinterpret_cast<uintptr_t>(thPtr);
    uintptr_t ownerObj = *reinterpret_cast<const uintptr_t*>(th + 0x80u);
    if (!ownerObj) return 0u;

    uintptr_t ownerPl = *reinterpret_cast<const uintptr_t*>(ownerObj + 0x418u);
    if (ownerPl) {
        int32_t myPid = *reinterpret_cast<const int32_t*>(ownerPl + 0x20u);
        if (myPid >= 0 && myPid < 20) {
            ensureSpatialRelCache();
            if (g_spRelCache.valid) {
                float vis = reinterpret_cast<float(__thiscall*)(void*)>(0x006FCA80u)(reinterpret_cast<void*>(ownerObj));
                const float* pos = reinterpret_cast<const float*>(ownerObj + 0x38u);
                uint32_t allyMask = g_spRelCache.rel3[myPid];
                if (!qtHasAnyCandidate(pos, vis, 2u, allyMask, ownerObj, QTBM_HEAL_INJURED)) {
                    addOptFuncFastHit(OF_TGT_SUPP);
                    if (g_verifyEnabled) {
                        Ra3RawPtrVec verVec{0u, 0u, 0u};
                        uint8_t vanRet = fnOrig(thPtr, &verVec);
                        g_verifyChecks++;
                        g_verifyTgtSuppChk++;
                        if (vanRet != 0u || verVec.end != verVec.begin) {
                            g_verifyMismatches++;
                            if (g_logFile && g_verifyMismatchLogs < 32) {
                                g_verifyMismatchLogs++;
                                fprintf(g_logFile, "[VERIFY-MISMATCH] TgtSupp_835770 pid=%d rad=%.2f vanRet=%u cnt=%u\n",
                                        myPid, vis, static_cast<unsigned>(vanRet),
                                        static_cast<unsigned>((verVec.end - verVec.begin) >> 2));
                                fflush(g_logFile);
                            }
                        }
                        freeRa3RawPtrVec(verVec);
                    }
                    return 0u;
                }
            }
        }
    }
    return fnOrig(thPtr, outVec);
}

uint8_t __fastcall Hook_TgtAlt_835930(void* thPtr, void*, void* outVec) {
    OptFuncScope _of(OF_TGT_SUPP);
    if (!thPtr) return 0u;
    uintptr_t th = reinterpret_cast<uintptr_t>(thPtr);
    uintptr_t thData = *reinterpret_cast<const uintptr_t*>(th + 0x14u);
    if (!thData || !(*reinterpret_cast<const float*>(thData + 0x0Cu) > 0.0f)) {
        return 0u; // exact 0x00835939..0x00835948 3-insn early return for non-alt-target units!
    }

    using FnOrig = uint8_t(__thiscall*)(void*, void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x00835930u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !outVec) {
        return fnOrig(thPtr, outVec);
    }

    float radius = *reinterpret_cast<const float*>(thData + 0x0Cu);

    uintptr_t ownerObj = *reinterpret_cast<const uintptr_t*>(th + 0x80u);
    if (!ownerObj) return 0u;

    // Exact 0x00835954..0x0083596B early-exit check BEFORE touching PartitionManager (skips 99.9% of units in 15ns!)
    void* altMod = reinterpret_cast<void*(__thiscall*)(void*)>(0x006DE200u)(reinterpret_cast<void*>(ownerObj));
    if (!altMod || reinterpret_cast<int32_t(__thiscall*)(void*)>(0x00A81360u)(altMod) != 1) {
        addOptFuncFastHit(OF_TGT_SUPP);
        if (g_verifyEnabled) {
            Ra3RawPtrVec verVec{0u, 0u, 0u};
            uint8_t vanRet = fnOrig(thPtr, &verVec);
            g_verifyChecks++;
            g_verifyTgtSuppChk++;
            if (vanRet != 0u || verVec.end != verVec.begin) {
                g_verifyMismatches++;
            }
            freeRa3RawPtrVec(verVec);
        }
        return 0u;
    }

    uintptr_t ownerPl = *reinterpret_cast<const uintptr_t*>(ownerObj + 0x418u);
    if (ownerPl) {
        int32_t myPid = *reinterpret_cast<const int32_t*>(ownerPl + 0x20u);
        if (myPid >= 0 && myPid < 20) {
            ensureSpatialRelCache();
            if (g_spRelCache.valid) {
                const float* pos = reinterpret_cast<const float*>(ownerObj + 0x38u);
                uint32_t allyMask = g_spRelCache.rel3[myPid];
                if (!qtHasAnyCandidate(pos, radius, 0u, allyMask, ownerObj, QTBM_ALT_ALLY)) {
                    addOptFuncFastHit(OF_TGT_SUPP);
                    if (g_verifyEnabled) {
                        Ra3RawPtrVec verVec{0u, 0u, 0u};
                        uint8_t vanRet = fnOrig(thPtr, &verVec);
                        g_verifyChecks++;
                        g_verifyTgtSuppChk++;
                        if (vanRet != 0u || verVec.end != verVec.begin) {
                            g_verifyMismatches++;
                            if (g_logFile && g_verifyMismatchLogs < 32) {
                                g_verifyMismatchLogs++;
                                fprintf(g_logFile, "[VERIFY-MISMATCH] TgtAlt_835930 pid=%d rad=%.2f vanRet=%u\n",
                                        myPid, radius, static_cast<unsigned>(vanRet));
                                fflush(g_logFile);
                            }
                        }
                        freeRa3RawPtrVec(verVec);
                    }
                    return 0u;
                }
            }
        }
    }
    return fnOrig(thPtr, outVec);
}

// ---------------------------------------------------------------------------
// Phase 8B (Direction 3): 5-Core TheAI::update Read-Only Parallel Pre-Evaluation
//   1. 5-Core runParallelAIPrePassImpl():
//      Pre-builds ALL active players' PlayerCompSnap (0x0D units + 0x2E struct histograms)
//      and Player0FSnap (0x0F underwater-classified template buckets) in parallel across
//      5 CPU cores into disjoint per-player slots before Player 0..19 updates on Main Thread!
//   2. 5-Core AIMicro_Sensor_8C6780 (0x008CDBA8 + 0x008C6AF5):
//      Pre-gathers squad members' enemy-only QuadTree spatial candidates in parallel across
//      5 CPU cores in exact 0x00996AD0 depth-first order, then serves 0x008C6AF5 via a
//      ref-counted static QtIterVec with ZERO malloc/free and ZERO Main-Thread QuadTree walks!
//   3. Lock-Free AIStrat_Cent_89D590 (0x008C9F90):
//      Computes Strat.Sub0 army centroid directly from 5-core PlayerCompSnap using exact
//      SSE2 addss + x87 fdivrp/fmul parity (ZERO 0x00CD8D80 mutex locks, ZERO hash lookups!).
// ---------------------------------------------------------------------------
constexpr uint32_t PAR_PL_MAX_UNITS   = 2048u;
constexpr uint32_t PAR_PL_MAX_STRUCTS = 256u;
constexpr uint32_t PAR_PL_MAX_0F_OBJS = 2048u;
constexpr uint32_t PAR_PL_MAX_0F_BKTS = 256u;

struct ParPlayerSlot {
    int32_t                playerId;
    uint32_t               unitCnt;
    uint32_t               structCnt;
    uint32_t               obj0FCnt;
    uint32_t               bkt0FCnt;
    bool                   compOk;
    bool                   s0fOk;
    CachedPlayerUnit       units[PAR_PL_MAX_UNITS];
    CachedPlayerStructHist structs[PAR_PL_MAX_STRUCTS];
    Temp0FItem             tmp0F[PAR_PL_MAX_0F_OBJS];
    Cached0FObj            objs0F[PAR_PL_MAX_0F_OBJS];
    Cached0FBucket         bkts0F[PAR_PL_MAX_0F_BKTS];
};
static ParPlayerSlot g_parPlSlots[20];

struct ParAIPrePassCtx {
    uintptr_t partMgr;
    uintptr_t gameLogic;
    uintptr_t terrainLog;
    int32_t   pids[20];
    uint32_t  count;
    uint32_t  numChunks;
};

static void buildParPlayerSlot(ParPlayerSlot& dst, int32_t pid, uintptr_t partMgr, uintptr_t gameLogic, uintptr_t terrainLog) {
    dst.playerId  = pid;
    dst.unitCnt   = 0u;
    dst.structCnt = 0u;
    dst.obj0FCnt  = 0u;
    dst.bkt0FCnt  = 0u;
    dst.compOk    = true;
    dst.s0fOk     = (terrainLog != 0u);

    auto fnGetSet    = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
    auto fnNextNd    = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);
    auto fnIsUndWtr  = reinterpret_cast<uint8_t(__thiscall*)(void*, float, float, uint32_t, uint32_t)>(0x0085A780u);
    auto fnGetCtrlPl = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(0x006DD460u);

    // 1. 0x0D Units (with exact x, y, z in RB-tree order)
    uintptr_t uSet = fnGetSet(reinterpret_cast<void*>(partMgr), pid, 0x0Du);
    if (uSet) {
        uintptr_t sent = uSet + 4u;
        uintptr_t node = *reinterpret_cast<const uintptr_t*>(uSet + 8u);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<const uint32_t*>(node + 0x10u);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj && (*reinterpret_cast<const uint8_t*>(obj + 0x471u) & 1u) == 0u) {
                    uintptr_t tmpl = *reinterpret_cast<const uintptr_t*>(obj + 0x04u);
                    if (tmpl) {
                        if (dst.unitCnt < PAR_PL_MAX_UNITS) {
                            CachedPlayerUnit& cu = dst.units[dst.unitCnt++];
                            cu.obj    = obj;
                            cu.tmplId = readTmplId(tmpl);
                            cu.x      = *reinterpret_cast<const float*>(obj + 0x38u);
                            cu.y      = *reinterpret_cast<const float*>(obj + 0x3Cu);
                            cu.z      = *reinterpret_cast<const float*>(obj + 0x40u);
                        } else {
                            dst.compOk = false;
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    // 2. 0x2E Structures histogram
    uintptr_t sSet = fnGetSet(reinterpret_cast<void*>(partMgr), pid, 0x2Eu);
    if (sSet && dst.compOk) {
        uintptr_t sent = sSet + 4u;
        uintptr_t node = *reinterpret_cast<const uintptr_t*>(sSet + 8u);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<const uint32_t*>(node + 0x10u);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj) {
                    uintptr_t tmpl = *reinterpret_cast<const uintptr_t*>(obj + 0x04u);
                    if (tmpl) {
                        uint32_t tid = readTmplId(tmpl);
                        uint32_t aliveInc = ((*reinterpret_cast<const uint8_t*>(obj + 0x471u) & 1u) == 0u) ? 1u : 0u;
                        bool found = false;
                        for (uint32_t k = 0; k < dst.structCnt; ++k) {
                            if (dst.structs[k].tmplId == tid) {
                                dst.structs[k].count++;
                                dst.structs[k].countAlive += aliveInc;
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            if (dst.structCnt < PAR_PL_MAX_STRUCTS) {
                                dst.structs[dst.structCnt++] = CachedPlayerStructHist{tid, 1u, aliveInc};
                            } else {
                                dst.compOk = false;
                            }
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    // 3. 0x0F Template-bucketed objects + underwater terrain classification
    if (dst.s0fOk) {
        uint32_t tmpCnt = 0u;
        uintptr_t oSet = fnGetSet(reinterpret_cast<void*>(partMgr), pid, 0x0Fu);
        if (oSet) {
            uintptr_t sent = oSet + 4u;
            uintptr_t node = *reinterpret_cast<const uintptr_t*>(oSet + 8u);
            while (node && node != sent) {
                uint32_t objId = *reinterpret_cast<const uint32_t*>(node + 0x10u);
                if (objId) {
                    uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                    if (obj) {
                        uintptr_t tmpl = *reinterpret_cast<const uintptr_t*>(obj + 0x04u);
                        if (tmpl) {
                            if (tmpCnt < PAR_PL_MAX_0F_OBJS) {
                                float ox = *reinterpret_cast<const float*>(obj + 0x38u);
                                float oy = *reinterpret_cast<const float*>(obj + 0x3Cu);
                                uint8_t uw = fnIsUndWtr(reinterpret_cast<void*>(terrainLog), ox, oy, 0u, 0u);
                                Temp0FItem& it = dst.tmp0F[tmpCnt++];
                                it.obj        = obj;
                                it.ctrlPlayer = fnGetCtrlPl(reinterpret_cast<void*>(obj));
                                it.tmplPtr    = tmpl;
                                it.layerBit   = uw ? 1u : 2u;
                            } else {
                                dst.s0fOk = false;
                                break;
                            }
                        }
                    }
                }
                node = fnNextNd(node);
            }
        }
        if (dst.s0fOk && tmpCnt > 0u) {
            std::sort(dst.tmp0F, dst.tmp0F + tmpCnt, [](const Temp0FItem& a, const Temp0FItem& b) {
                if (a.ctrlPlayer != b.ctrlPlayer) return a.ctrlPlayer < b.ctrlPlayer;
                return a.tmplPtr < b.tmplPtr;
            });
            uint32_t i = 0u;
            while (i < tmpCnt) {
                if (dst.bkt0FCnt >= PAR_PL_MAX_0F_BKTS) {
                    dst.s0fOk = false;
                    break;
                }
                uintptr_t cp = dst.tmp0F[i].ctrlPlayer;
                uintptr_t tp = dst.tmp0F[i].tmplPtr;
                uint32_t oStart = dst.obj0FCnt;
                uint8_t lMask = 0u;
                while (i < tmpCnt && dst.tmp0F[i].ctrlPlayer == cp && dst.tmp0F[i].tmplPtr == tp) {
                    dst.objs0F[dst.obj0FCnt++] = Cached0FObj{dst.tmp0F[i].obj, dst.tmp0F[i].layerBit, {0, 0, 0}};
                    lMask |= dst.tmp0F[i].layerBit;
                    ++i;
                }
                dst.bkts0F[dst.bkt0FCnt++] = Cached0FBucket{cp, tp, oStart, dst.obj0FCnt - oStart, lMask, {0, 0, 0}};
            }
        }
    }
}

static void parallelAIPrePassChunk(uint32_t chunkIdx, void* ctxPtr) {
    const auto& ctx = *reinterpret_cast<const ParAIPrePassCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx.count) / ctx.numChunks;
    uint32_t end   = ((chunkIdx + 1u) * ctx.count) / ctx.numChunks;
    if (start >= end) return;
    int64_t t0 = qpcNow();
    for (uint32_t i = start; i < end; ++i) {
        buildParPlayerSlot(g_parPlSlots[i], ctx.pids[i], ctx.partMgr, ctx.gameLogic, ctx.terrainLog);
    }
    g_mtWorkerTotalTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(end - start, std::memory_order_relaxed);
}

void runParallelAIPrePassImpl() {
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) return;
    // Adaptive 5-core threshold: only wake OS worker threads when previous tick's live AI snapshot demand >= 1400 entries
    // (~700 active units+structures across all players). Light maps build lazily on Main Thread with zero wakeup cost!
    if (g_lastTheAiSnapObjs < 1400u) return;

    uintptr_t plList     = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePlayerList);
    uintptr_t partMgr    = *reinterpret_cast<const uintptr_t*>(0x00CD8D08u);
    uintptr_t gameLogic  = *reinterpret_cast<const uintptr_t*>(ra3::PTR_TheGameLogic);
    uintptr_t terrainLog = *reinterpret_cast<const uintptr_t*>(0x00CE8F68u);
    if (!plList || !partMgr || !gameLogic) return;

    ensureSpatialRelCache();

    ParAIPrePassCtx ctx{};
    ctx.partMgr    = partMgr;
    ctx.gameLogic  = gameLogic;
    ctx.terrainLog = terrainLog;
    uint32_t activeSkirmishAIs = 0u;

    for (int32_t i = 0; i < 20; ++i) {
        uintptr_t p = g_spRelCache.valid ? g_spRelCache.plPtrs[i] : 0u;
        if (!p) continue;
        int32_t pid = *reinterpret_cast<const int32_t*>(p + 0x20u);
        if (pid < 0 || pid >= 20) continue;
        bool dup = false;
        for (uint32_t k = 0; k < ctx.count; ++k) {
            if (ctx.pids[k] == pid) { dup = true; break; }
        }
        if (dup) continue;
        ctx.pids[ctx.count++] = pid;

        uintptr_t sk = *reinterpret_cast<const uintptr_t*>(p + ra3::OFF_Player_SkirmishAI);
        if (sk && *reinterpret_cast<const uint8_t*>(sk + ra3::OFF_SkirmishAI_Disabled) == 0u) {
            activeSkirmishAIs++;
        }
    }

    if (activeSkirmishAIs == 0u || ctx.count < 2u) return;

    int64_t t0 = qpcNow();
    uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, ctx.count);
    ctx.numChunks = nChunks;
    if (nChunks >= 2u) {
        g_mtDispatches.fetch_add(1u, std::memory_order_relaxed);
        g_pool.parallelFor(nChunks, &parallelAIPrePassChunk, &ctx);
    } else {
        parallelAIPrePassChunk(0u, &ctx);
    }

    // Flatten disjoint per-player results into g_plSnaps & g_0fSnaps in deterministic player order!
    for (uint32_t i = 0; i < ctx.count; ++i) {
        const ParPlayerSlot& s = g_parPlSlots[i];
        if (s.compOk && g_plSnapCount < MAX_PL_CACHE_SLOTS &&
            g_plUnitCnt + s.unitCnt <= MAX_PL_UNIT_CACHE &&
            g_plStructCnt + s.structCnt <= MAX_PL_STRUCT_HIST) {
            uint32_t uOff = g_plUnitCnt;
            if (s.unitCnt > 0u) {
                std::memcpy(&g_plUnits[g_plUnitCnt], s.units, s.unitCnt * sizeof(CachedPlayerUnit));
                g_plUnitCnt += s.unitCnt;
            }
            uint32_t stOff = g_plStructCnt;
            if (s.structCnt > 0u) {
                std::memcpy(&g_plStructs[g_plStructCnt], s.structs, s.structCnt * sizeof(CachedPlayerStructHist));
                g_plStructCnt += s.structCnt;
            }
            PlayerCompSnap& cs = g_plSnaps[g_plSnapCount++];
            cs.playerId  = s.playerId;
            cs.unitOff   = uOff;
            cs.unitCnt   = s.unitCnt;
            cs.structOff = stOff;
            cs.structCnt = s.structCnt;
            cs.gen       = g_plSnapGen;
            g_reuseCompSnapBuilds++;
        }
        if (s.s0fOk && g_0fSnapCnt < MAX_PL_CACHE_SLOTS &&
            g_0fObjCnt + s.obj0FCnt <= MAX_0F_OBJS &&
            g_0fBktCnt + s.bkt0FCnt <= MAX_0F_BUCKETS) {
            uint32_t oBase = g_0fObjCnt;
            if (s.obj0FCnt > 0u) {
                std::memcpy(&g_0fObjs[g_0fObjCnt], s.objs0F, s.obj0FCnt * sizeof(Cached0FObj));
                g_0fObjCnt += s.obj0FCnt;
            }
            uint32_t bOff = g_0fBktCnt;
            for (uint32_t b = 0; b < s.bkt0FCnt; ++b) {
                Cached0FBucket nb = s.bkts0F[b];
                nb.objOff += oBase;
                g_0fBkts[g_0fBktCnt++] = nb;
            }
            Player0FSnap& os = g_0fSnaps[g_0fSnapCnt++];
            os.playerId = s.playerId;
            os.bktOff   = bOff;
            os.bktCnt   = s.bkt0FCnt;
            os.gen      = g_plSnapGen;
            g_reuse0FSnapBuilds++;
        }
    }
    recordSample(B_AI_PREPASS_MT_WALL, qpcNow() - t0);
}

// Lock-free Strat.Sub0 army centroid (0x0089D590, called at 0x008C9F90)
void __fastcall Hook_StratCentroid_89D590(void* selfPtr, void*) {
    OptFuncScope _of(OF_STRAT_CENT);
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x0089D590u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !selfPtr) {
        fnOrig(selfPtr);
        return;
    }

    uintptr_t ebx = reinterpret_cast<uintptr_t>(selfPtr);
    uintptr_t pl  = *reinterpret_cast<const uintptr_t*>(ebx + 0x14u);
    if (!pl) {
        fnOrig(selfPtr);
        return;
    }
    int32_t pid = *reinterpret_cast<const int32_t*>(pl + 0x20u);
    const PlayerCompSnap* snap = getOrBuildPlayerCompSnap(pid);
    if (!snap || g_plSnapOverflow) {
        fnOrig(selfPtr);
        return;
    }

    addOptFuncFastHit(OF_STRAT_CENT);
    uint32_t cnt = snap->unitCnt;
    float sumX = 0.0f, sumY = 0.0f, sumZ = 0.0f;
    if (cnt == 0u) {
        uintptr_t sk = *reinterpret_cast<const uintptr_t*>(pl + 0x90u);
        if (!sk) {
            fnOrig(selfPtr);
            return;
        }
        sumX = *reinterpret_cast<const float*>(sk + 0x494u);
        sumY = *reinterpret_cast<const float*>(sk + 0x498u);
        sumZ = *reinterpret_cast<const float*>(sk + 0x49Cu);
    } else {
        for (uint32_t i = 0; i < cnt; ++i) {
            const CachedPlayerUnit& cu = g_plUnits[snap->unitOff + i];
            sumX += cu.x;
            sumY += cu.y;
            sumZ += cu.z;
        }
        if (cnt > 1u) {
            // Exact x87 fild + fld1 + fdivrp + fmul parity matching 0x0089D6A6..0x0089D6CE!
            __asm {
                fild   dword ptr [cnt]
                fld1
                fdivrp st(1), st(0)
                fld    dword ptr [sumX]
                fmul   st(0), st(1)
                fstp   dword ptr [sumX]
                fld    dword ptr [sumY]
                fmul   st(0), st(1)
                fstp   dword ptr [sumY]
                fmul   dword ptr [sumZ]
                fstp   dword ptr [sumZ]
            }
        }
    }

    if (g_verifyEnabled) {
        fnOrig(selfPtr);
        uint32_t vx = *reinterpret_cast<const uint32_t*>(ebx + 0x50u);
        uint32_t vy = *reinterpret_cast<const uint32_t*>(ebx + 0x54u);
        uint32_t vz = *reinterpret_cast<const uint32_t*>(ebx + 0x58u);
        uint32_t ox = 0, oy = 0, oz = 0;
        std::memcpy(&ox, &sumX, 4);
        std::memcpy(&oy, &sumY, 4);
        std::memcpy(&oz, &sumZ, 4);
        g_verifyChecks++;
        g_verifyStratCentChk++;
        if (ox != vx || oy != vy || oz != vz) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] StratCent_89D590 pid=%d cnt=%u opt=(0x%08X,0x%08X,0x%08X) van=(0x%08X,0x%08X,0x%08X)\n",
                        pid, cnt, ox, oy, oz, vx, vy, vz);
                fflush(g_logFile);
            }
        }
        return;
    }

    *reinterpret_cast<float*>(ebx + 0x50u) = sumX;
    *reinterpret_cast<float*>(ebx + 0x54u) = sumY;
    *reinterpret_cast<float*>(ebx + 0x58u) = sumZ;
}

// 5-Core Parallel Read-Only Squad Sensor Pre-Gather + Zero-Alloc QtIterVec for AIMicroManager::gatherSensorInfo (0x008C6780)
constexpr uint32_t MAX_MICRO_SQUAD_UNITS = 128u;
constexpr uint32_t MAX_MICRO_UNIT_CANDS  = 256u;

struct MicroRawCand {
    uintptr_t obj;
    uintptr_t part;
};

struct MicroUnitPre {
    uintptr_t unitObj;
    float     pos[3];
    float     maxRadius;
    uint32_t  candCnt;
    bool      valid;
    bool      consumed;
};

struct QtResultPair {
    uintptr_t obj;
    float     distSq;
};

static MicroUnitPre g_microUnits[MAX_MICRO_SQUAD_UNITS];
static MicroRawCand g_microCands[MAX_MICRO_SQUAD_UNITS][MAX_MICRO_UNIT_CANDS];
static uint32_t     g_microUnitCount  = 0u;
static bool         g_microPreActive  = false;
static bool         g_microDirectMode = false;
static uint32_t     g_microDirectSlotMask = 0u;
static QtIterVec    g_microStaticIter{};
static QtResultPair g_microOutPairs[MAX_MICRO_UNIT_CANDS];

struct MicroGatherCtx {
    uintptr_t pm;
    int32_t   gridDim;
    float     fDim;
    float     invScale;
    float     worldMinX;
    float     worldMinY;
    uint32_t  slotMask;
    uint32_t  unitCount;
    uint32_t  numChunks;
};

static void qtGatherTreeRec(
    const QtImplicitNode* node, uint32_t childStride,
    int32_t minGX, int32_t minGY, int32_t maxGX, int32_t maxGY,
    int32_t nodeX, int32_t nodeY, int32_t nodeSize,
    const float* pos, float maxRad, float maxRadSq, FnQtDistLeaf fnDist1,
    MicroRawCand* outBuf, uint32_t& outCnt, bool& overflow)
{
    for (;;) {
        for (uintptr_t pn = node->head; pn != 0u; pn = *reinterpret_cast<const uintptr_t*>(pn + 0x14u)) {
            uintptr_t part = *reinterpret_cast<const uintptr_t*>(pn + 0x04u);
            if (!part) continue;
            // Distance check FIRST on hot PartitionData (matches 0x00996B23, skips 99% of cold Object* loads!)
            float d = fnDist1(pos, reinterpret_cast<void*>(part), maxRad);
            if (d > maxRadSq) continue;

            uintptr_t partVt = *reinterpret_cast<const uintptr_t*>(part);
            auto fnGetObj = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<const uintptr_t*>(partVt + 0x08u));
            uintptr_t cand = fnGetObj(reinterpret_cast<void*>(part));
            if (!cand) continue;
            // BEC210 (0x006DE870) is always in 0x008C6780's filter chain and rejects dead objects (+0x471 & 1)!
            if (*reinterpret_cast<const uint8_t*>(cand + 0x471u) & 1u) continue;
            // C1CBCC (0x006DE610) requires ENEMIES (rel==0); unowned teamless props are always NEUTRAL (rel==1)!
            if (*reinterpret_cast<const uintptr_t*>(cand + 0x418u) == 0u &&
                *reinterpret_cast<const uintptr_t*>(cand + 0x414u) == 0u) {
                continue;
            }
            if (outCnt < MAX_MICRO_UNIT_CANDS) {
                outBuf[outCnt++] = MicroRawCand{cand, part};
            } else {
                overflow = true;
                return;
            }
        }

        if (node->childObjCount == 0u || nodeSize <= 1) return;

        int32_t half = nodeSize >> 1;
        int32_t midX = nodeX + half;
        int32_t midY = nodeY + half;
        const QtImplicitNode* childBase = node + 1;
        uint32_t nextStride = childStride >> 2;

        bool doY0 = (minGY < midY);
        bool doY1 = (maxGY >= midY);
        bool doX0 = (minGX < midX);
        bool doX1 = (maxGX >= midX);

        if (doY0) {
            if (doX0) {
                if (!doX1 && !doY1) {
                    node = childBase; childStride = nextStride; nodeSize = half; continue;
                }
                qtGatherTreeRec(childBase, nextStride, minGX, minGY, maxGX, maxGY,
                                nodeX, nodeY, half, pos, maxRad, maxRadSq, fnDist1, outBuf, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                const QtImplicitNode* c1 = childBase + childStride;
                if (!doY1) {
                    node = c1; childStride = nextStride; nodeX = midX; nodeSize = half; continue;
                }
                qtGatherTreeRec(c1, nextStride, minGX, minGY, maxGX, maxGY,
                                midX, nodeY, half, pos, maxRad, maxRadSq, fnDist1, outBuf, outCnt, overflow);
                if (overflow) return;
            }
        }
        if (doY1) {
            if (doX0) {
                const QtImplicitNode* c2 = childBase + (childStride << 1);
                if (!doX1) {
                    node = c2; childStride = nextStride; nodeY = midY; nodeSize = half; continue;
                }
                qtGatherTreeRec(c2, nextStride, minGX, minGY, maxGX, maxGY,
                                nodeX, midY, half, pos, maxRad, maxRadSq, fnDist1, outBuf, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                node = childBase + childStride * 3u;
                childStride = nextStride; nodeX = midX; nodeY = midY; nodeSize = half; continue;
            }
        }
        return;
    }
}

static void gatherMicroUnitCands(uint32_t idx, const MicroGatherCtx& ctx, FnQtDistLeaf fnDist1) {
    MicroUnitPre& u = g_microUnits[idx];
    u.candCnt = 0u;
    if (!(u.maxRadius >= 0.0f)) { u.valid = false; return; }

    int32_t minGX = static_cast<int32_t>(((u.pos[0] - u.maxRadius) - ctx.worldMinX) * ctx.invScale * ctx.fDim);
    int32_t maxGX = static_cast<int32_t>(((u.pos[0] + u.maxRadius) - ctx.worldMinX) * ctx.invScale * ctx.fDim);
    int32_t minGY = static_cast<int32_t>(((u.pos[1] - u.maxRadius) - ctx.worldMinY) * ctx.invScale * ctx.fDim);
    int32_t maxGY = static_cast<int32_t>(((u.pos[1] + u.maxRadius) - ctx.worldMinY) * ctx.invScale * ctx.fDim);
    if (minGX < 0) minGX = 0; else if (minGX >= ctx.gridDim) minGX = ctx.gridDim - 1;
    if (maxGX < 0) maxGX = 0; else if (maxGX >= ctx.gridDim) maxGX = ctx.gridDim - 1;
    if (minGY < 0) minGY = 0; else if (minGY >= ctx.gridDim) minGY = ctx.gridDim - 1;
    if (maxGY < 0) maxGY = 0; else if (maxGY >= ctx.gridDim) maxGY = ctx.gridDim - 1;

    float maxRadSq = u.maxRadius * u.maxRadius;
    bool overflow = false;
    MicroRawCand* outBuf = g_microCands[idx];

    for (uint32_t slot = 0; slot < 21u && !overflow; ++slot) {
        if (((ctx.slotMask >> slot) & 1u) == 0u) continue;
        uintptr_t tree = ctx.pm + 0x18u + slot * 16u;
        uintptr_t beg  = *reinterpret_cast<const uintptr_t*>(tree + 0x00u);
        uintptr_t end  = *reinterpret_cast<const uintptr_t*>(tree + 0x04u);
        if (!beg || beg >= end) continue;
        const auto* root = reinterpret_cast<const QtImplicitNode*>(beg);
        if (root->childObjCount == 0u && root->head == 0u) continue;
        uint32_t stride = static_cast<uint32_t>((end - beg) >> 3) >> 2;
        qtGatherTreeRec(root, stride, minGX, minGY, maxGX, maxGY,
                        0, 0, ctx.gridDim, u.pos, u.maxRadius, maxRadSq, fnDist1, outBuf, u.candCnt, overflow);
    }

    // Slot 21 ([pm + 0x168]) is intentionally skipped: all 5 PartitionFilters in 0x008C6780 return false from vfn0C!
    u.valid = !overflow;
}

static void parallelMicroGatherChunk(uint32_t chunkIdx, void* ctxPtr) {
    const auto& ctx = *reinterpret_cast<const MicroGatherCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx.unitCount) / ctx.numChunks;
    uint32_t end   = ((chunkIdx + 1u) * ctx.unitCount) / ctx.numChunks;
    if (start >= end) return;
    int64_t t0 = qpcNow();
    FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
    for (uint32_t i = start; i < end; ++i) {
        gatherMicroUnitCands(i, ctx, fnDist1);
    }
    g_mtWorkerTotalTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(end - start, std::memory_order_relaxed);
}

void __fastcall Hook_MicroSensor_8C6780(void* microMgr, void*) {
    OptFuncScope _of(OF_MICRO_SENS);
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x008C6780u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !microMgr || g_microPreActive) {
        fnOrig(microMgr);
        return;
    }

    uintptr_t esi      = reinterpret_cast<uintptr_t>(microMgr);
    uintptr_t aiPl     = *reinterpret_cast<const uintptr_t*>(esi + 0x00u);
    uintptr_t team     = *reinterpret_cast<const uintptr_t*>(esi + 0x04u);
    uintptr_t cfg      = *reinterpret_cast<const uintptr_t*>(esi + 0x18u);
    uintptr_t outerPm  = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePartitionManager);
    uintptr_t pm       = outerPm ? *reinterpret_cast<const uintptr_t*>(outerPm + 0x28u) : 0u;
    int32_t   gridDim  = pm ? *reinterpret_cast<const int32_t*>(pm + 0x180u) : 0;

    if (!aiPl || !team || !cfg || !pm || gridDim <= 0) {
        fnOrig(microMgr);
        return;
    }

    int32_t aiPid = *reinterpret_cast<const int32_t*>(aiPl + 0x20u);
    if (aiPid < 0 || aiPid >= 20) {
        fnOrig(microMgr);
        return;
    }
    ensureSpatialRelCache();
    if (!g_spRelCache.valid) {
        fnOrig(microMgr);
        return;
    }

    auto* vec = reinterpret_cast<uintptr_t**>(
        reinterpret_cast<void*(__thiscall*)(void*)>(0x00839E80u)(reinterpret_cast<void*>(team)));
    if (!vec || vec[0] >= vec[1]) {
        fnOrig(microMgr);
        return;
    }

    size_t rawCnt = static_cast<size_t>(vec[1] - vec[0]);
    float maxScale = *reinterpret_cast<const float*>(esi + 0x274u);
    if (1.0f > maxScale) maxScale = 1.0f;
    uint32_t mode198 = *reinterpret_cast<const uint32_t*>(esi + 0x198u);
    if (mode198 == 1u) {
        float s48 = *reinterpret_cast<const float*>(cfg + 0x48u);
        if (s48 > maxScale) maxScale = s48;
    } else if (mode198 == 5u) {
        float s34 = *reinterpret_cast<const float*>(cfg + 0x34u);
        if (s34 > maxScale) maxScale = s34;
    }
    float cfg1C = *reinterpret_cast<const float*>(cfg + 0x1Cu);
    auto fnGetVis = reinterpret_cast<float(__thiscall*)(void*)>(0x006FCA80u);

    uint32_t uCnt = 0u;
    bool squadOverflow = false;
    for (size_t i = 0; i < rawCnt; ++i) {
        uintptr_t u = vec[0][i];
        // Exact 0x0084F110..0x0084F13E filter: alive, uncontained, not under construction, and mobile/selectable unit!
        if (!u || (*reinterpret_cast<const uint8_t*>(u + 0x471u) & 1u) != 0u) continue;
        if (*reinterpret_cast<const uintptr_t*>(u + 0x38Cu) != 0u) continue;
        if ((*reinterpret_cast<const uint32_t*>(u + 0x80u) >> 3) & 1u) continue;
        uintptr_t utmpl = *reinterpret_cast<const uintptr_t*>(u + 0x04u);
        if (!utmpl || ((*reinterpret_cast<const uint32_t*>(utmpl + 0xC0u) >> 1) & 1u) == 0u) continue;
        if (uCnt >= MAX_MICRO_SQUAD_UNITS) {
            squadOverflow = true;
            break;
        }
        MicroUnitPre& mu = g_microUnits[uCnt++];
        mu.unitObj   = u;
        mu.pos[0]    = *reinterpret_cast<const float*>(u + 0x38u);
        mu.pos[1]    = *reinterpret_cast<const float*>(u + 0x3Cu);
        mu.pos[2]    = *reinterpret_cast<const float*>(u + 0x40u);
        float vis    = fnGetVis(reinterpret_cast<void*>(u));
        mu.maxRadius = (vis * cfg1C * maxScale) + 0.01f;
        mu.candCnt   = 0u;
        mu.valid     = false;
        mu.consumed  = false;
    }

    if (uCnt == 0u || squadOverflow) {
        fnOrig(microMgr);
        return;
    }

    // 3-Regime Adaptive Zero-Alloc Strategy:
    //   Regime A (uCnt >= 4): 1-pass Squad Bounding Disk broadphase (~0.25us) marks entire marching squad empty!
    //   Regime B (!empty && uCnt >= 16): 5-core parallel pre-gather across worker threads!
    //   Regime C (!empty && uCnt < 16): Direct 1-pass zero-alloc QuadTree gather inside Hook_MicroSensor_Query_8C6AF5
    //             (eliminates malloc/free, C1CBCC::getPlayerMask, intermediate buffer copy, and double fnDist1!).
    bool squadAllEmpty = false;
    uint32_t enemyMask = g_spRelCache.rel4[aiPid];
    if (uCnt >= 4u) {
        float minX = g_microUnits[0].pos[0], maxX = minX;
        float minY = g_microUnits[0].pos[1], maxY = minY;
        for (uint32_t i = 1u; i < uCnt; ++i) {
            float ux = g_microUnits[i].pos[0];
            float uy = g_microUnits[i].pos[1];
            if (ux < minX) minX = ux; else if (ux > maxX) maxX = ux;
            if (uy < minY) minY = uy; else if (uy > maxY) maxY = uy;
        }
        float squadCenter[3] = { 0.5f * (minX + maxX), 0.5f * (minY + maxY), g_microUnits[0].pos[2] };
        float squadRad = 0.0f;
        bool radOk = true;
        for (uint32_t i = 0u; i < uCnt; ++i) {
            if (!(g_microUnits[i].maxRadius >= 0.0f)) { radOk = false; break; }
            float dx = g_microUnits[i].pos[0] - squadCenter[0];
            float dy = g_microUnits[i].pos[1] - squadCenter[1];
            float rNeed = std::sqrt(dx * dx + dy * dy) + g_microUnits[i].maxRadius;
            if (rNeed > squadRad) squadRad = rNeed;
        }
        squadRad += 0.25f;
        if (radOk && squadRad <= 1400.0f &&
            !qtHasAnyCandidate(squadCenter, squadRad, 1u, enemyMask, 0u, QTBM_MICRO_ENEMY)) {
            for (uint32_t i = 0u; i < uCnt; ++i) {
                g_microUnits[i].candCnt = 0u;
                g_microUnits[i].valid   = true;
            }
            squadAllEmpty = true;
        }
    }

    bool useDirectMode = false;
    if (!squadAllEmpty) {
        if (uCnt >= 16u) {
            MicroGatherCtx mctx{};
            mctx.pm        = pm;
            mctx.gridDim   = gridDim;
            mctx.fDim      = static_cast<float>(static_cast<uint32_t>(gridDim));
            mctx.invScale  = *reinterpret_cast<const float*>(pm + 0x17Cu);
            mctx.worldMinX = *reinterpret_cast<const float*>(pm + 0x00u);
            mctx.worldMinY = *reinterpret_cast<const float*>(pm + 0x04u);
            mctx.slotMask  = (enemyMask << 1) | 1u;
            mctx.unitCount = uCnt;
            uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, uCnt / 4u);
            mctx.numChunks = nChunks;
            int64_t tMt0 = qpcNow();
            if (nChunks >= 2u) {
                g_mtDispatches.fetch_add(1u, std::memory_order_relaxed);
                g_pool.parallelFor(nChunks, &parallelMicroGatherChunk, &mctx);
                recordSample(B_AI_PREPASS_MT_WALL, qpcNow() - tMt0);
            } else {
                FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
                for (uint32_t i = 0; i < uCnt; ++i) {
                    gatherMicroUnitCands(i, mctx, fnDist1);
                }
            }
        } else {
            useDirectMode = true;
        }
    }

    g_microDirectMode     = useDirectMode;
    g_microDirectSlotMask = (enemyMask << 1) | 1u;
    g_microUnitCount      = uCnt;
    g_microPreActive      = true;
    fnOrig(microMgr);
    g_microPreActive      = false;
    g_microDirectMode     = false;
    g_microUnitCount      = 0u;
}

static void qtDirectGatherRec(
    const QtImplicitNode* node, uint32_t childStride,
    int32_t minGX, int32_t minGY, int32_t maxGX, int32_t maxGY,
    int32_t nodeX, int32_t nodeY, int32_t nodeSize,
    const float* pos, float rad, float radSq, FnQtDistLeaf fnDist1,
    void* filters, uint32_t& outCnt, bool& overflow)
{
    auto fnApplyChain = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t)>(0x00994280u);
    for (;;) {
        for (uintptr_t pn = node->head; pn != 0u; pn = *reinterpret_cast<const uintptr_t*>(pn + 0x14u)) {
            uintptr_t part = *reinterpret_cast<const uintptr_t*>(pn + 0x04u);
            if (!part) continue;
            float d = fnDist1(pos, reinterpret_cast<void*>(part), rad);
            if (d > radSq) continue;

            uintptr_t partVt = *reinterpret_cast<const uintptr_t*>(part);
            auto fnGetObj = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<const uintptr_t*>(partVt + 0x08u));
            uintptr_t cand = fnGetObj(reinterpret_cast<void*>(part));
            if (!cand) continue;
            if (*reinterpret_cast<const uint8_t*>(cand + 0x471u) & 1u) continue;
            if (*reinterpret_cast<const uintptr_t*>(cand + 0x418u) == 0u &&
                *reinterpret_cast<const uintptr_t*>(cand + 0x414u) == 0u) continue;
            if (filters && !fnApplyChain(filters, cand)) continue;

            if (outCnt < MAX_MICRO_UNIT_CANDS) {
                g_microOutPairs[outCnt++] = QtResultPair{cand, d};
            } else {
                overflow = true;
                return;
            }
        }

        if (node->childObjCount == 0u || nodeSize <= 1) return;

        int32_t half = nodeSize >> 1;
        int32_t midX = nodeX + half;
        int32_t midY = nodeY + half;
        const QtImplicitNode* childBase = node + 1;
        uint32_t nextStride = childStride >> 2;

        bool doY0 = (minGY < midY);
        bool doY1 = (maxGY >= midY);
        bool doX0 = (minGX < midX);
        bool doX1 = (maxGX >= midX);

        if (doY0) {
            if (doX0) {
                if (!doX1 && !doY1) { node = childBase; childStride = nextStride; nodeSize = half; continue; }
                qtDirectGatherRec(childBase, nextStride, minGX, minGY, maxGX, maxGY,
                                  nodeX, nodeY, half, pos, rad, radSq, fnDist1, filters, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                const QtImplicitNode* c1 = childBase + childStride;
                if (!doY1) { node = c1; childStride = nextStride; nodeX = midX; nodeSize = half; continue; }
                qtDirectGatherRec(c1, nextStride, minGX, minGY, maxGX, maxGY,
                                  midX, nodeY, half, pos, rad, radSq, fnDist1, filters, outCnt, overflow);
                if (overflow) return;
            }
        }
        if (doY1) {
            if (doX0) {
                const QtImplicitNode* c2 = childBase + (childStride << 1);
                if (!doX1) { node = c2; childStride = nextStride; nodeY = midY; nodeSize = half; continue; }
                qtDirectGatherRec(c2, nextStride, minGX, minGY, maxGX, maxGY,
                                  nodeX, midY, half, pos, rad, radSq, fnDist1, filters, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                node = childBase + childStride * 3u;
                childStride = nextStride; nodeX = midX; nodeY = midY; nodeSize = half; continue;
            }
        }
        return;
    }
}

void* __fastcall Hook_MicroSensor_Query_8C6AF5(
    void* pmPtr, void*,
    void* outIter, const float* pos, float radius,
    uint32_t distMode, void* filters, uint32_t sortMode)
{
    using FnOrig = void*(__thiscall*)(void*, void*, const float*, float, uint32_t, void*, uint32_t);
    auto fnOrig = reinterpret_cast<FnOrig>(0x009977E0u);

    if (!g_microPreActive || !g_multiCoreEnabled.load(std::memory_order_relaxed) ||
        !pmPtr || !outIter || !pos || distMode != 1u || sortMode != 0u || !(radius >= 0.0f)) {
        return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
    }

    uintptr_t unitObj = reinterpret_cast<uintptr_t>(pos) - 0x38u;
    uint32_t outCnt = 0u;
    float dbgMaxRad = radius;

    if (g_microDirectMode) {
        uintptr_t pm = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(pmPtr) + 0x28u);
        int32_t gridDim = pm ? *reinterpret_cast<const int32_t*>(pm + 0x180u) : 0;
        FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
        if (!pm || gridDim <= 0 || !fnDist1) {
            return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        }
        float fDim      = static_cast<float>(static_cast<uint32_t>(gridDim));
        float invScale  = *reinterpret_cast<const float*>(pm + 0x17Cu);
        float worldMinX = *reinterpret_cast<const float*>(pm + 0x00u);
        float worldMinY = *reinterpret_cast<const float*>(pm + 0x04u);
        int32_t minGX = static_cast<int32_t>(((pos[0] - radius) - worldMinX) * invScale * fDim);
        int32_t maxGX = static_cast<int32_t>(((pos[0] + radius) - worldMinX) * invScale * fDim);
        int32_t minGY = static_cast<int32_t>(((pos[1] - radius) - worldMinY) * invScale * fDim);
        int32_t maxGY = static_cast<int32_t>(((pos[1] + radius) - worldMinY) * invScale * fDim);
        if (minGX < 0) minGX = 0; else if (minGX >= gridDim) minGX = gridDim - 1;
        if (maxGX < 0) maxGX = 0; else if (maxGX >= gridDim) maxGX = gridDim - 1;
        if (minGY < 0) minGY = 0; else if (minGY >= gridDim) minGY = gridDim - 1;
        if (maxGY < 0) maxGY = 0; else if (maxGY >= gridDim) maxGY = gridDim - 1;

        float radSq = radius * radius;
        bool overflow = false;
        for (uint32_t slot = 0; slot < 21u && !overflow; ++slot) {
            if (((g_microDirectSlotMask >> slot) & 1u) == 0u) continue;
            uintptr_t tree = pm + 0x18u + slot * 16u;
            uintptr_t beg  = *reinterpret_cast<const uintptr_t*>(tree + 0x00u);
            uintptr_t end  = *reinterpret_cast<const uintptr_t*>(tree + 0x04u);
            if (!beg || beg >= end) continue;
            const auto* root = reinterpret_cast<const QtImplicitNode*>(beg);
            if (root->childObjCount == 0u && root->head == 0u) continue;
            uint32_t stride = static_cast<uint32_t>((end - beg) >> 3) >> 2;
            qtDirectGatherRec(root, stride, minGX, minGY, maxGX, maxGY,
                              0, 0, gridDim, pos, radius, radSq, fnDist1, filters, outCnt, overflow);
        }
        if (overflow) {
            return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        }
        addOptFuncFastHit(OF_MICRO_SENS);
    } else {
        int matchIdx = -1;
        for (uint32_t i = 0; i < g_microUnitCount; ++i) {
            if (!g_microUnits[i].consumed && g_microUnits[i].unitObj == unitObj) {
                g_microUnits[i].consumed = true;
                if (g_microUnits[i].valid && radius <= g_microUnits[i].maxRadius) {
                    matchIdx = static_cast<int>(i);
                }
                break;
            }
        }
        if (matchIdx < 0) {
            return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        }
        addOptFuncFastHit(OF_MICRO_SENS);
        const MicroUnitPre& mu = g_microUnits[matchIdx];
        dbgMaxRad = mu.maxRadius;
        if (mu.candCnt > 0u) {
            FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
            auto fnApplyChain = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t)>(0x00994280u);
            float radiusSq = radius * radius;
            const MicroRawCand* cands = g_microCands[matchIdx];
            for (uint32_t c = 0; c < mu.candCnt; ++c) {
                float d = fnDist1(pos, reinterpret_cast<void*>(cands[c].part), radius);
                if (d > radiusSq) continue;
                if (filters && !fnApplyChain(filters, cands[c].obj)) continue;
                g_microOutPairs[outCnt++] = QtResultPair{cands[c].obj, d};
            }
        }
    }

    uintptr_t begPtr = (outCnt > 0u) ? reinterpret_cast<uintptr_t>(&g_microOutPairs[0]) : 0u;
    uintptr_t endPtr = (outCnt > 0u) ? reinterpret_cast<uintptr_t>(&g_microOutPairs[outCnt]) : 0u;
    g_microStaticIter.begin    = begPtr;
    g_microStaticIter.end      = endPtr;
    g_microStaticIter.cap      = endPtr;
    g_microStaticIter.pad0C    = 0u;
    g_microStaticIter.cur      = begPtr;
    g_microStaticIter.refCount = 0x3FFFFFFFu; // prevents 0x008C6E41 from calling free()!
    *reinterpret_cast<QtIterVec**>(outIter) = &g_microStaticIter;

    if (g_verifyEnabled) {
        QtIterVec* vanIv = nullptr;
        fnOrig(pmPtr, &vanIv, pos, radius, distMode, filters, sortMode);
        g_verifyChecks++;
        g_verifyMicroSensChk++;
        size_t vanCnt = (vanIv && vanIv->end >= vanIv->begin) ? ((vanIv->end - vanIv->begin) >> 3) : 0u;
        bool diff = (vanCnt != outCnt);
        if (!diff && vanCnt > 0u && vanIv) {
            const auto* vp = reinterpret_cast<const QtResultPair*>(vanIv->begin);
            for (size_t k = 0; k < vanCnt; ++k) {
                if (vp[k].obj != g_microOutPairs[k].obj) {
                    diff = true;
                    break;
                }
            }
        }
        if (diff) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] AIMicro_Sensor_8C6780 unit=0x%08X optCnt=%u vanCnt=%u rad=%.2f/%.2f\n",
                        static_cast<unsigned>(unitObj), outCnt, static_cast<unsigned>(vanCnt), radius, dbgMaxRad);
                fflush(g_logFile);
            }
        }
        if (vanIv) {
            auto fnFree = reinterpret_cast<void(__cdecl*)(void*)>(0x00416830u);
            if (vanIv->begin) fnFree(reinterpret_cast<void*>(vanIv->begin));
            fnFree(vanIv);
        }
    }

    return outIter;
}

// X-Ray-only Logic.P1 sub-call profiler (exposes Corona's 7.95% Logic.P1!)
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

void __fastcall Hook_AIUpd_70CAC0(void* self, void*) {
    OptFuncScope _of(OF_SQUAD_OPT);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        reinterpret_cast<FnVoidThiscall>(0x0070CAC0u)(self);
        return;
    }

    auto* base = reinterpret_cast<uint8_t*>(self);
    if (base[0x0B] != 0) {
        base[0x08] = 1;
        base[0x0B] = 0;
    }
    if (base[0x08] != 0 || base[0x0A] != 0) return;

    uintptr_t ai = *reinterpret_cast<uintptr_t*>(self);
    if (!ai) return;
    if (base[0x09] == 0) {
        uintptr_t vtAI = *reinterpret_cast<uintptr_t*>(ai);
        if (reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtAI + 0x208))(reinterpret_cast<void*>(ai)) &&
            *reinterpret_cast<uint8_t*>(ai + 0x449) == 0) {
            base[0x0B] = 1;
        }
        return;
    }

    uintptr_t obj = *reinterpret_cast<uintptr_t*>(ai + 0x08);
    if (!obj) return;
    uintptr_t team = *reinterpret_cast<uintptr_t*>(obj + 0x414);
    if (team && *reinterpret_cast<uint32_t*>(team + 0x1F8) == 0) {
        uintptr_t player = *reinterpret_cast<uintptr_t*>(obj + 0x418);
        team = player ? *reinterpret_cast<uintptr_t*>(player + 0xAC) : 0;
    }

    uint32_t curFrame = readSimFrameFast();
    if (curFrame != g_teamGrpCacheFrame) {
        g_teamGrpCacheFrame = curFrame;
        g_teamGrpCacheCount = 0;
    }

    if (team) {
        uintptr_t objGrp = *reinterpret_cast<uintptr_t*>(obj + 0x238);
        if (objGrp != 0) {
            for (uint32_t i = 0; i < g_teamGrpCacheCount; ++i) {
                if (g_teamGrpCache[i].team == team && g_teamGrpCache[i].group == objGrp) {
                    uintptr_t memList = *reinterpret_cast<uintptr_t*>(team + 0x10);
                    if (!memList) break;
                    auto* vec = reinterpret_cast<uintptr_t**>(
                        reinterpret_cast<void*(__thiscall*)(void*)>(0x008351E0u)(reinterpret_cast<void*>(memList)));
                    if (!vec) break;
                    uintptr_t vBytes = reinterpret_cast<uintptr_t>(vec[1]) - reinterpret_cast<uintptr_t>(vec[0]);
                    if (vBytes == g_teamGrpCache[i].vecBytes) {
                        uintptr_t theAI = *reinterpret_cast<uintptr_t*>(0x00CE8908u);
                        if (theAI) {
                            uint32_t nid = *reinterpret_cast<uint32_t*>(theAI + 0x38) + 1u;
                            *reinterpret_cast<uint32_t*>(theAI + 0x38) = nid;
                            *reinterpret_cast<uint32_t*>(objGrp + 0x18) = nid;
                        }
                        uintptr_t head = objGrp + 4;
                        uintptr_t node = *reinterpret_cast<uintptr_t*>(head);
                        bool ok = true;
                        while (node != head) {
                            uintptr_t m = *reinterpret_cast<uintptr_t*>(node + 8);
                            if (m) {
                                uintptr_t mAI = *reinterpret_cast<uintptr_t*>(m + 0x374);
                                if (mAI) {
                                    if (*reinterpret_cast<uint8_t*>(mAI + 0x449) != 0) { ok = false; break; }
                                    uintptr_t vtM = *reinterpret_cast<uintptr_t*>(mAI);
                                    if (!reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtM + 0x208))(reinterpret_cast<void*>(mAI)) &&
                                        (*reinterpret_cast<uint8_t*>(m + 0x471) & 1u) == 0) {
                                        ok = false; break;
                                    }
                                }
                            }
                            node = *reinterpret_cast<uintptr_t*>(node);
                        }
                        if (g_verifyEnabled) {
                            g_verifyChecks++;
                            g_verifySquadChk++;
                            bool vanOk = (reinterpret_cast<FnBoolThiscall>(0x00805410u)(reinterpret_cast<void*>(objGrp)) != 0) &&
                                         (reinterpret_cast<FnBoolThiscall>(0x00805460u)(reinterpret_cast<void*>(objGrp)) == 0);
                            if (vanOk != ok) {
                                g_verifyMismatches++;
                                if (g_logFile && g_verifyMismatchLogs < 32) {
                                    g_verifyMismatchLogs++;
                                    fprintf(g_logFile, "[VERIFY-MISMATCH] Squad70CAC0 ok=%d vanOk=%d grp=0x%08X\n",
                                            ok ? 1 : 0, vanOk ? 1 : 0, static_cast<unsigned>(objGrp));
                                    fflush(g_logFile);
                                }
                            }
                        }
                        if (ok) base[0x0B] = 1;
                        g_squad70CAC0FastHits++;
                        addOptFuncFastHit(OF_SQUAD_OPT);
                        return;
                    }
                    break;
                }
            }
        }
    }

    uintptr_t prevGrp = *reinterpret_cast<uintptr_t*>(obj + 0x238);
    g_squad70CAC0FullRuns++;
    reinterpret_cast<FnVoidThiscall>(0x0070CAC0u)(self);

    if (team && g_teamGrpCacheCount < TEAM_GRP_CACHE_CAP) {
        uintptr_t newGrp = *reinterpret_cast<uintptr_t*>(obj + 0x238);
        if (newGrp != 0 && newGrp != prevGrp) {
            uintptr_t memList = *reinterpret_cast<uintptr_t*>(team + 0x10);
            if (memList) {
                auto* vec = reinterpret_cast<uintptr_t**>(
                    reinterpret_cast<void*(__thiscall*)(void*)>(0x008351E0u)(reinterpret_cast<void*>(memList)));
                if (vec) {
                    uintptr_t vBytes = reinterpret_cast<uintptr_t>(vec[1]) - reinterpret_cast<uintptr_t>(vec[0]);
                    bool updated = false;
                    for (uint32_t i = 0; i < g_teamGrpCacheCount; ++i) {
                        if (g_teamGrpCache[i].team == team) {
                            g_teamGrpCache[i].group = newGrp;
                            g_teamGrpCache[i].vecBytes = vBytes;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated) {
                        g_teamGrpCache[g_teamGrpCacheCount++] = TeamGroupCacheEntry{team, newGrp, vBytes};
                    }
                }
            }
        }
    }
}

// AIUpdateInterface::update (0x007D9F10) inner X-Ray hooks (installed ONLY when RA3REVO_XRAY=1)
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

// Phase 4D + 4E: Bit-exact early-exit + per-object dedup + 69C160 short-circuit for 0x0069D240!
// In 0x0069D240:
//   0x0069D4C1 calls 0x0069C160(obj, ctx)
//   0x0069D4FA calls 0x00690680(obj, nullptr, &ctx[0], ctx[2], ctx[3], rPlus, 0, ctx[6])
//   Returns (69C160 != 0) && (690680 == 0).
// Running fast early-exit eval690680Fast FIRST short-circuits 85%+ of calls in ~0.5us,
// completely avoiding 0x0069C160 (1.8us) and avoiding any duplicate scan when passing!
using Fn690680 = int(__cdecl*)(void*, void*, int*, uint32_t, int, int, uint32_t, uint32_t);
using Fn69C160 = uint8_t(__cdecl*)(void*, void*);
using Fn6EF770 = uint32_t(__thiscall*)(void*, uint32_t);
using Fn68F330 = void(__cdecl*)(float*, void*, int*);
using Fn777A40 = float(__thiscall*)(void*, void*);

static int eval690680Fast(void* obj, int* goalXY, uint32_t layer, int rMinus, int rPlus, uint32_t ignoreId, bool* outSawBldgId) {
    if (outSawBldgId) *outSawBldgId = false;
    if (!obj || !goalXY) return 0;
    uintptr_t pathSys = *reinterpret_cast<uintptr_t*>(ra3::PTR_ThePathfindSystem);
    uintptr_t grid = pathSys ? *reinterpret_cast<uintptr_t*>(pathSys + 0x28) : 0;
    if (!grid || *reinterpret_cast<uint8_t*>(grid + 8) == 0) return 0;

    uintptr_t selfObj = reinterpret_cast<uintptr_t>(obj);
    uintptr_t selfAI  = *reinterpret_cast<uintptr_t*>(selfObj + 0x374);
    if (!selfAI) return 0;

    uint32_t prioEnemy = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(selfAI), 1u);
    uint32_t prioAlly  = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(selfAI), 0u);
    float cellCenter[3]{};
    reinterpret_cast<Fn68F330>(0x0068F330u)(cellCenter, obj, goalXY);
    float selfEta = *reinterpret_cast<const float*>(0x00BE6778u);

    int minX = *reinterpret_cast<int*>(grid + 0x0C);
    int minY = *reinterpret_cast<int*>(grid + 0x10);
    int maxX = *reinterpret_cast<int*>(grid + 0x14);
    int maxY = *reinterpret_cast<int*>(grid + 0x18);

    int x0 = (std::max)(goalXY[0] - rMinus, minX);
    int x1 = (std::min)(goalXY[0] + rPlus,  maxX + 1);
    int y0 = (std::max)(goalXY[1] - rMinus, minY);
    int y1 = (std::min)(goalXY[1] + rPlus,  maxY + 1);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;

    uintptr_t seenMov[32];  uint32_t nSeenMov  = 0;
    uintptr_t seenStat[32]; uint32_t nSeenStat = 0;
    uintptr_t seenGoal[32]; uint32_t nSeenGoal = 0;

    auto inSeen = [](const uintptr_t* arr, uint32_t n, uintptr_t v) -> bool {
        for (uint32_t i = 0; i < n; ++i) if (arr[i] == v) return true;
        return false;
    };

    uintptr_t cols = *reinterpret_cast<uintptr_t*>(grid + 4);
    if (!cols) return 0;
    bool useBridge = (layer - 2u) <= 0xDu;
    uintptr_t bridgeGrid = grid + layer * 0x3Cu + 0x14D38u;
    bool trackBldg = (outSawBldgId != nullptr && ignoreId == 0);

    for (int bx = x0; bx < x1; ++bx) {
        uintptr_t colBase = *reinterpret_cast<uintptr_t*>(cols + bx * 4);
        if (!colBase) continue;
        for (int by = y0; by < y1; ++by) {
            uintptr_t cell = 0;
            if (useBridge) {
                cell = reinterpret_cast<uintptr_t(__thiscall*)(void*, int, int)>(0x006886E0u)(
                    reinterpret_cast<void*>(bridgeGrid), bx, by);
            }
            if (!cell) cell = colBase + static_cast<uintptr_t>(by) * 0x30u;
            if (!cell) continue;
            uintptr_t info = *reinterpret_cast<uintptr_t*>(cell);
            if (!info) continue;
            if (trackBldg && *reinterpret_cast<uint32_t*>(info + 0x20) != 0) {
                *outSawBldgId = true;
            }

            // 1) Moving units list (info + 0x0C)
            for (uintptr_t node = *reinterpret_cast<uintptr_t*>(info + 0x0C); node; node = *reinterpret_cast<uintptr_t*>(node)) {
                uintptr_t oth = *reinterpret_cast<uintptr_t*>(node + 8);
                if (!oth || oth == selfObj || *reinterpret_cast<uint32_t*>(oth + 0xDC) == ignoreId) continue;
                if (inSeen(seenMov, nSeenMov, oth)) continue;
                if (reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetTransport)(reinterpret_cast<void*>(oth)) == obj) {
                    if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
                    continue;
                }
                uintptr_t othAI = *reinterpret_cast<uintptr_t*>(oth + 0x374);
                if (!othAI) {
                    if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
                    continue;
                }
                uint32_t isEnemy = (reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(obj, reinterpret_cast<void*>(oth)) == 0) ? 1u : 0u;
                uint32_t myPrio  = isEnemy ? prioEnemy : prioAlly;
                uint32_t othPrio = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(othAI), isEnemy);
                if (myPrio > othPrio ||
                    (myPrio == othPrio && reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                        reinterpret_cast<void*>(selfAI), reinterpret_cast<void*>(oth)))) {
                    if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
                    continue;
                }
                if (reinterpret_cast<FnBoolThiscall>(0x006DD350u)(reinterpret_cast<void*>(oth))) return -1;
                uintptr_t selfLoco = *reinterpret_cast<uintptr_t*>(selfAI + 0x21C);
                uintptr_t othLoco  = *reinterpret_cast<uintptr_t*>(othAI + 0x21C);
                if (!selfLoco || !othLoco) return 4;
                if (selfEta < 0.0f) {
                    float dx = *reinterpret_cast<const float*>(selfObj + 0x38) - cellCenter[0];
                    float dy = *reinterpret_cast<const float*>(selfObj + 0x3C) - cellCenter[1];
                    float dist = std::sqrt(dx * dx + dy * dy);
                    float spd  = reinterpret_cast<Fn777A40>(0x00777A40u)(reinterpret_cast<void*>(selfLoco), obj);
                    selfEta = dist / spd;
                }
                float odx = *reinterpret_cast<const float*>(oth + 0x38) - cellCenter[0];
                float ody = *reinterpret_cast<const float*>(oth + 0x3C) - cellCenter[1];
                float odist = std::sqrt(odx * odx + ody * ody);
                float ospd  = reinterpret_cast<Fn777A40>(0x00777A40u)(reinterpret_cast<void*>(othLoco), reinterpret_cast<void*>(oth));
                float othEta = odist / ospd;
                if (selfEta > othEta) return 2;
                if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
            }

            // 2) Stationary units list (info + 0x18)
            for (uintptr_t node = *reinterpret_cast<uintptr_t*>(info + 0x18); node; node = *reinterpret_cast<uintptr_t*>(node)) {
                uintptr_t oth = *reinterpret_cast<uintptr_t*>(node + 8);
                if (!oth || oth == selfObj || *reinterpret_cast<uint32_t*>(oth + 0xDC) == ignoreId) continue;
                if (inSeen(seenStat, nSeenStat, oth)) continue;
                if (reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetTransport)(reinterpret_cast<void*>(oth)) == obj) {
                    if (nSeenStat < 32) seenStat[nSeenStat++] = oth;
                    continue;
                }
                uintptr_t othAI = *reinterpret_cast<uintptr_t*>(oth + 0x374);
                if (!othAI) {
                    if (nSeenStat < 32) seenStat[nSeenStat++] = oth;
                    continue;
                }
                uint32_t isEnemy = (reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(obj, reinterpret_cast<void*>(oth)) == 0) ? 1u : 0u;
                uint32_t myPrio  = isEnemy ? prioEnemy : prioAlly;
                uint32_t othPrio = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(othAI), isEnemy);
                if (myPrio > othPrio ||
                    (myPrio == othPrio && reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                        reinterpret_cast<void*>(selfAI), reinterpret_cast<void*>(oth)))) {
                    if (nSeenStat < 32) seenStat[nSeenStat++] = oth;
                    continue;
                }
                return 4;
            }

            // 3) Goal-claiming units list (info + 0x1C)
            for (uintptr_t node = *reinterpret_cast<uintptr_t*>(info + 0x1C); node; node = *reinterpret_cast<uintptr_t*>(node)) {
                uintptr_t oth = *reinterpret_cast<uintptr_t*>(node + 8);
                if (!oth || oth == selfObj) continue;
                if (inSeen(seenGoal, nSeenGoal, oth)) continue;
                uintptr_t othAI = *reinterpret_cast<uintptr_t*>(oth + 0x374);
                if (!othAI) {
                    if (nSeenGoal < 32) seenGoal[nSeenGoal++] = oth;
                    continue;
                }
                uint32_t isEnemy = (reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(obj, reinterpret_cast<void*>(oth)) == 0) ? 1u : 0u;
                uint32_t myPrio  = isEnemy ? prioEnemy : prioAlly;
                uint32_t othPrio = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(othAI), isEnemy);
                if (myPrio <= othPrio) return -1;
                if (nSeenGoal < 32) seenGoal[nSeenGoal++] = oth;
            }
        }
    }
    return 0;
}

static uint8_t __cdecl Hook_69C160_ShortCircuit(void* obj, void* ctxPtr) {
    OptFuncScope _of(OF_PATH_69C160);
    uint64_t c0 = g_xrayEnabled ? rdtscNow() : 0;
    g_pass690680Ctx = nullptr;
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        uint8_t r = reinterpret_cast<Fn69C160>(0x0069C160u)(obj, ctxPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_69C160] += rdtscNow() - c0; g_aiuCalls[AIU_69C160]++; }
        return r;
    }

    auto* base = reinterpret_cast<uint8_t*>(ctxPtr);
    int* goalXY = reinterpret_cast<int*>(base);
    uint32_t layer  = *reinterpret_cast<uint32_t*>(base + 0x08);
    int rMinus      = *reinterpret_cast<int*>(base + 0x0C);
    int rPlus       = rMinus + (base[0x10] ? 1 : 0);
    uint32_t ignId  = *reinterpret_cast<uint32_t*>(base + 0x18);

    // Note: if ignoreId==0, 0x0069C160 might fill ctx+0x18 from 0x6F0360(ai) (already done by 0x0069D4AC!)
    // or from 0x699FC0(obj, cell) ONLY if cell->info->buildingId_0x20 != 0.
    bool sawBldg = false;
    int occ = eval690680Fast(obj, goalXY, layer, rMinus, rPlus, ignId, &sawBldg);
    if (occ != 0 && !sawBldg) {
        g_p69C160ShortCut++;
        addOptFuncFastHit(OF_PATH_69C160);
        if (g_verifyEnabled) {
            uint8_t ctxCopy[0x3C];
            std::memcpy(ctxCopy, ctxPtr, sizeof(ctxCopy));
            uint8_t vanC = reinterpret_cast<Fn69C160>(0x0069C160u)(obj, ctxCopy);
            uint32_t vanIgn = *reinterpret_cast<uint32_t*>(ctxCopy + 0x18);
            bool vanPass = (vanC != 0) &&
                (reinterpret_cast<Fn690680>(0x00690680u)(obj, nullptr, reinterpret_cast<int*>(ctxCopy), layer, rMinus, rPlus, 0, vanIgn) == 0);
            g_verifyChecks++;
            g_verify69C160Chk++;
            if (vanPass) {
                g_verifyMismatches++;
                if (g_logFile && g_verifyMismatchLogs < 32) {
                    g_verifyMismatchLogs++;
                    fprintf(g_logFile, "[VERIFY-MISMATCH] 69C160_ShortCircuit occ=%d ign=%u vanIgn=%u obj=0x%08X\n",
                            occ, ignId, vanIgn, static_cast<unsigned>(reinterpret_cast<uintptr_t>(obj)));
                    fflush(g_logFile);
                }
            }
        }
        if (g_xrayEnabled) { g_aiuCycles[AIU_69C160] += rdtscNow() - c0; g_aiuCalls[AIU_69C160]++; }
        return 0;
    }

    uint8_t r = reinterpret_cast<Fn69C160>(0x0069C160u)(obj, ctxPtr);
    if (r != 0 && occ == 0 && *reinterpret_cast<uint32_t*>(base + 0x18) == ignId) {
        g_pass690680Ctx = ctxPtr;
        g_pass690680Obj = obj;
        g_pass690680IgnoreId = ignId;
    }
    if (g_xrayEnabled) { g_aiuCycles[AIU_69C160] += rdtscNow() - c0; g_aiuCalls[AIU_69C160]++; }
    return r;
}

static int __cdecl Hook_690680_BoolOnly(void* obj, void* skipRect, int* goalXY, uint32_t layer,
                                        int rMinus, int rPlus, uint32_t flagByte, uint32_t ignoreId) {
    OptFuncScope _of(OF_PATH_690680);
    uint64_t c0 = g_xrayEnabled ? rdtscNow() : 0;
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || skipRect != nullptr || flagByte != 0) {
        int r = reinterpret_cast<Fn690680>(0x00690680u)(obj, skipRect, goalXY, layer, rMinus, rPlus, flagByte, ignoreId);
        if (g_xrayEnabled) { g_aiuCycles[AIU_690680] += rdtscNow() - c0; g_aiuCalls[AIU_690680]++; }
        return r;
    }

    int result = 0;
    if (g_pass690680Ctx == reinterpret_cast<void*>(goalXY) && g_pass690680Obj == obj && g_pass690680IgnoreId == ignoreId) {
        g_pass690680Ctx = nullptr;
        g_reuse69CHandoffHits++;
        addOptFuncFastHit(OF_PATH_690680);
        result = 0;
    } else {
        g_pass690680Ctx = nullptr;
        result = eval690680Fast(obj, goalXY, layer, rMinus, rPlus, ignoreId, nullptr);
    }

    if (g_verifyEnabled) {
        int van = reinterpret_cast<Fn690680>(0x00690680u)(obj, skipRect, goalXY, layer, rMinus, rPlus, flagByte, ignoreId);
        g_verifyChecks++;
        g_verify690680Chk++;
        if ((result == 0) != (van == 0)) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] Hook_690680_BoolOnly opt=%d van=%d obj=0x%08X xy=(%d,%d) r=(%d,%d)\n",
                        result, van, static_cast<unsigned>(reinterpret_cast<uintptr_t>(obj)),
                        goalXY[0], goalXY[1], rMinus, rPlus);
                fflush(g_logFile);
            }
        }
    }
    if (g_xrayEnabled) { g_aiuCycles[AIU_690680] += rdtscNow() - c0; g_aiuCalls[AIU_690680]++; }
    return result;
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

static void clearAllRuntimeCaches() {
    g_teamGrpCacheCount = 0;
    g_pass690680Ctx = nullptr;
    std::memset(g_goalPassCache, 0, sizeof(g_goalPassCache));
    resetZoneCandCache();
    invalidateBuildGridTickCache();
    g_bgStaticGrid = 0;
    clearPhase7ACaches();
    g_spRelCache.valid   = false;
    g_emptyTgtDisk.step  = 0u;
    g_lastTheAiSnapObjs  = 0u;
    g_microPreActive     = false;
    g_microDirectMode    = false;
    g_microUnitCount     = 0u;
    resetOptFuncCum();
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

static void stepAutoAbvStateMachine(int64_t nowQpc, uint64_t nowTsc) {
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

void __fastcall Hook_GameEngineUpdate(void* self, void*) {
    if (g_mainThreadId == 0) g_mainThreadId = GetCurrentThreadId();
    if (!g_affinityApplied.exchange(true)) applyThreadAffinity(g_affinityEnabled.load());
    if (!g_pathUnlockApplied && g_pathUnlockEnabled.load()) applyPathfindUnlock(true, false);
    if (!g_runtimeHooksInstalled) tryInstallRuntimeSingletonHooks();

    static bool f7WasDown = false;
    bool f7Down = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    if (f7Down && !f7WasDown) {
        bool next = !g_pathUnlockEnabled.load();
        g_pathUnlockEnabled.store(next);
        applyPathfindUnlock(next, true);
        playToneAsync(next ? 880 : 660, 55, next ? 1320 : 440, 70);
        updateWindowTitleHud();
    }
    f7WasDown = f7Down;

    static bool f8WasDown = false;
    bool f8Down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (f8Down && !f8WasDown) {
        bool next = !g_multiCoreEnabled.load();
        g_multiCoreEnabled.store(next);
        clearAllRuntimeCaches();
        playToneAsync(next ? 880 : 660, 55, next ? 1320 : 440, 70);
        updateWindowTitleHud();
        if (g_logFile) {
            fprintf(g_logFile, "[F8 MULTI-CORE] %s (%u Zen4 worker threads)\n",
                    next ? "ENABLED" : "DISABLED", g_pool.workerCount());
            fflush(g_logFile);
        }
    }
    f8WasDown = f8Down;

    // Automated rapid F7/F8 toggle stress test (enabled ONLY when RA3REVO_STRESS_TOGGLE=1)
    if (g_stressToggle) {
        static uint32_t lastToggleFrame = 0;
        static uint32_t toggleCount = 0;
        uint32_t sf = readSimFrame();
        if (sf > 0 && sf != lastToggleFrame) {
            lastToggleFrame = sf;
            if ((sf % 3u) == 0) {
                bool next = !g_multiCoreEnabled.load();
                g_multiCoreEnabled.store(next);
                g_teamGrpCacheCount = 0;
                g_pass690680Ctx = nullptr;
                std::memset(g_goalPassCache, 0, sizeof(g_goalPassCache));
                toggleCount++;
            }
            if ((sf % 5u) == 0) {
                bool next = !g_pathUnlockEnabled.load();
                g_pathUnlockEnabled.store(next);
                applyPathfindUnlock(next, false);
                toggleCount++;
            }
            if (g_logFile && (toggleCount % 25u) == 0 && toggleCount > 0) {
                fprintf(g_logFile, "[STRESS-TOGGLE] Frame=%u TotalToggles=%u (F7=%s F8=%s)\n",
                        sf, toggleCount,
                        g_pathUnlockEnabled.load() ? "ON" : "OFF",
                        g_multiCoreEnabled.load() ? "ON" : "OFF");
                fflush(g_logFile);
            }
        }
    }

    static bool f9WasDown = false;
    bool f9Down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (f9Down && !f9WasDown) {
        bool next = !g_affinityEnabled.load();
        g_affinityEnabled.store(next);
        applyThreadAffinity(next);
        playToneAsync(next ? 880 : 660, 55, next ? 1320 : 440, 70);
        updateWindowTitleHud();
    }
    f9WasDown = f9Down;

    int64_t t0 = qpcNow();
    g_origGameEngineUpdate(self);
    int64_t t1 = qpcNow();
    recordSample(B_GAME_ENGINE, t1 - t0);

    uint64_t r1 = rdtscNow();
    stepAutoAbvStateMachine(t1, r1);
    if (g_windowStartQpc == 0) {
        g_windowStartQpc = t1;
        g_windowStartRdtsc = r1;
        g_windowStartSimFrame = readSimFrame();
    } else {
        flushProfilerReport(t1, r1);
    }
}

void __fastcall Hook_GameLogicUpdate(void* self, void*, int phase) {
    ++g_updModStep;
    g_emptyTgtDisk.step = 0u;
    int64_t t0 = qpcNow();
    g_origGameLogicUpdate(self, phase);
    int64_t dt = qpcNow() - t0;
    recordSample(B_LOGIC_TOTAL, dt);
    if (phase >= 1 && phase <= 5) {
        recordSample(static_cast<BucketId>(B_LOGIC_P1 + (phase - 1)), dt);
    }
}

void __fastcall Hook_PartitionUpdate(void* self, void*) {
    ++g_updModStep;
    g_emptyTgtDisk.step = 0u;
    int64_t t0 = qpcNow();
    g_origPartitionUpdate(self);
    refreshSpatialRelCache();
    recordSample(B_PARTITION, qpcNow() - t0);
}

static uint64_t computeCollPosHashSafe(uintptr_t inner) {
    uint64_t h = 14695981039346656037ull;
    g_inSafeProbe++;
    __try {
        uintptr_t node = *reinterpret_cast<uintptr_t*>(inner);
        uint32_t guard = 0;
        while (node && guard++ < 50000) {
            uintptr_t coll = *reinterpret_cast<uintptr_t*>(node + 0x04);
            if (coll && *reinterpret_cast<uintptr_t*>(coll) == ra3::VT_Object_Collider) {
                uintptr_t obj = coll - 0x74;
                uint32_t id = *reinterpret_cast<uint32_t*>(obj + 0xDC);
                uint32_t fx = *reinterpret_cast<uint32_t*>(obj + 0x38);
                uint32_t fy = *reinterpret_cast<uint32_t*>(obj + 0x3C);
                uint32_t fz = *reinterpret_cast<uint32_t*>(obj + 0x40);
                h ^= id; h *= 1099511628211ull;
                h ^= fx; h *= 1099511628211ull;
                h ^= fy; h *= 1099511628211ull;
                h ^= fz; h *= 1099511628211ull;
            }
            node = *reinterpret_cast<uintptr_t*>(node + 0x10);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_inSafeProbe--;
    return h;
}

static bool collectCollJobsSafe(uintptr_t inner, uint32_t* outTotal, uint32_t* outNeedNarrow, uint32_t* outState1, uint32_t* outMaxChain) {
    uint32_t tot = 0, need = 0, s1 = 0, maxCh = 0;
    g_collJobCount = 0;
    g_objMetaCount = 0;
    g_objMetaGen++;
    if (g_objMetaGen == 0) {
        std::memset(g_objMetaHt, 0, sizeof(g_objMetaHt));
        g_objMetaGen = 1;
    }
    bool overflow = false;
    g_inSafeProbe++;
    __try {
        auto* buckets = reinterpret_cast<uintptr_t*>(inner + ra3::OFF_CollInner_Buckets);
        for (size_t b = 0; b < ra3::NUM_CollInner_Buckets; ++b) {
            uintptr_t node = buckets[b];
            uint32_t ch = 0;
            while (node) {
                ch++;
                tot++;
                uint32_t st = *reinterpret_cast<uint32_t*>(node + 0x10);
                if (st == 0) need++;
                else if (st == 1) s1++;
                if (st != 2) {
                    uintptr_t nA = *reinterpret_cast<uintptr_t*>(node + 0x00);
                    uintptr_t nB = *reinterpret_cast<uintptr_t*>(node + 0x04);
                    if (nA && nB) {
                        uintptr_t cA = *reinterpret_cast<uintptr_t*>(nA + 0x04);
                        uintptr_t cB = *reinterpret_cast<uintptr_t*>(nB + 0x04);
                        if (cA && cB) {
                            if (g_collJobCount < MAX_COLL_JOBS) {
                                CollJob& job = g_collJobs[g_collJobCount++];
                                job.pairNode = node;
                                job.nodeA = nA;
                                job.nodeB = nB;
                                job.collA = cA;
                                job.collB = cB;
                                job.initState = st;
                                job.flags = 0;
                                if (*reinterpret_cast<uintptr_t*>(cA) == ra3::VT_Object_Collider &&
                                    *reinterpret_cast<uintptr_t*>(cB) == ra3::VT_Object_Collider) {
                                    job.metaA = internObjMeta(cA);
                                    job.metaB = internObjMeta(cB);
                                } else {
                                    job.metaA = 0xFFFFu;
                                    job.metaB = 0xFFFFu;
                                }
                            } else {
                                overflow = true;
                            }
                        }
                    }
                }
                node = *reinterpret_cast<uintptr_t*>(node + 0x30);
                if (ch > 20000) break;
            }
            if (ch > maxCh) maxCh = ch;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_collJobCount = 0;
        overflow = true;
    }
    g_inSafeProbe--;
    *outTotal = tot;
    *outNeedNarrow = need;
    *outState1 = s1;
    *outMaxChain = maxCh;
    return !overflow;
}

struct MainDispatchCounters {
    uint64_t specSkp = 0;
    uint64_t flag1A9Skp = 0;
    uint64_t directRan = 0;
    uint64_t dirtyRe = 0;
    uint64_t fullRan = 0;
};

struct ObjCollSnap {
    uint32_t f80, f9A, f26C, px, py, pz;
    uint8_t  f471, a1A9;
    uintptr_t a150, a478, a224;
    void capture(uintptr_t obj) {
        f80  = *reinterpret_cast<uint32_t*>(obj + 0x80);
        f9A  = *reinterpret_cast<uint32_t*>(obj + 0x98);
        f26C = *reinterpret_cast<uint32_t*>(obj + 0x26C);
        px   = *reinterpret_cast<uint32_t*>(obj + 0x38);
        py   = *reinterpret_cast<uint32_t*>(obj + 0x3C);
        pz   = *reinterpret_cast<uint32_t*>(obj + 0x40);
        f471 = *reinterpret_cast<uint8_t*>(obj + 0x471);
        uintptr_t ai = *reinterpret_cast<uintptr_t*>(obj + 0x374);
        if (ai) {
            a1A9 = *reinterpret_cast<uint8_t*>(ai + 0x1A9);
            a150 = *reinterpret_cast<uintptr_t*>(ai + 0x150);
            a478 = *reinterpret_cast<uintptr_t*>(ai + 0x478);
            a224 = *reinterpret_cast<uintptr_t*>(ai + 0x224);
        } else {
            a1A9 = 0; a150 = a478 = a224 = 0;
        }
    }
    bool changed(uintptr_t obj) const {
        if (*reinterpret_cast<uint32_t*>(obj + 0x80) != f80 ||
            *reinterpret_cast<uint32_t*>(obj + 0x98) != f9A ||
            *reinterpret_cast<uint32_t*>(obj + 0x26C) != f26C ||
            *reinterpret_cast<uint32_t*>(obj + 0x38) != px ||
            *reinterpret_cast<uint32_t*>(obj + 0x3C) != py ||
            *reinterpret_cast<uint32_t*>(obj + 0x40) != pz ||
            *reinterpret_cast<uint8_t*>(obj + 0x471) != f471) return true;
        uintptr_t ai = *reinterpret_cast<uintptr_t*>(obj + 0x374);
        if (ai) {
            if (*reinterpret_cast<uint8_t*>(ai + 0x1A9) != a1A9 ||
                *reinterpret_cast<uintptr_t*>(ai + 0x150) != a150 ||
                *reinterpret_cast<uintptr_t*>(ai + 0x478) != a478 ||
                *reinterpret_cast<uintptr_t*>(ai + 0x224) != a224) return true;
        }
        return false;
    }
};

// Live shadow determinism verifier helpers (ONLY called when RA3REVO_VERIFY=1)
static void verifyAiSkipShadow(const char* tag, uintptr_t mod, uintptr_t selfObj, uintptr_t otherObj, void* pt, void* norm) {
    uintptr_t ai = mod - 0x28;
    uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
    uint8_t snapAI[0x540];
    uint8_t snapSelfPos[0x10], snapSelfFlags[0x40];
    uint32_t snapSelf26C = *reinterpret_cast<uint32_t*>(selfObj + 0x26C);
    uint8_t snapOtherAI[0x60]{};
    std::memcpy(snapAI, reinterpret_cast<const void*>(ai), sizeof(snapAI));
    std::memcpy(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos));
    std::memcpy(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags));
    if (otherAI) std::memcpy(snapOtherAI, reinterpret_cast<const void*>(otherAI + 0x150), sizeof(snapOtherAI));

    reinterpret_cast<FnObjOnCollide>(ra3::FN_AIUpdate_OnCollide)(
        reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);

    g_verifyChecks++;
    g_verifyAiSkipChk++;

    // Compare AIUpdateInterface (ignoring unread dead storage [ai+0x470..0x473] when written by cooldown no-op)
    bool only470 = false;
    int firstDiffOff = -1;
    const auto* curAI = reinterpret_cast<const uint8_t*>(ai);
    for (int off = 0; off < 0x540; ++off) {
        if (curAI[off] != snapAI[off]) {
            if (off >= 0x470 && off < 0x474) {
                only470 = true;
            } else {
                firstDiffOff = off;
                break;
            }
        }
    }
    bool selfDiff = (std::memcmp(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos)) != 0) ||
                    (std::memcmp(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags)) != 0) ||
                    (*reinterpret_cast<uint32_t*>(selfObj + 0x26C) != snapSelf26C);
    bool otherDiff = otherAI && (std::memcmp(snapOtherAI, reinterpret_cast<const void*>(otherAI + 0x150), sizeof(snapOtherAI)) != 0);

    if (firstDiffOff >= 0 || selfDiff || otherDiff) {
        g_verifyMismatches++;
        if (g_logFile && g_verifyMismatchLogs < 32) {
            g_verifyMismatchLogs++;
            fprintf(g_logFile, "[VERIFY-MISMATCH] AI_Skip(%s) aiOff=0x%X selfDiff=%d otherDiff=%d self=0x%08X other=0x%08X\n",
                    tag, firstDiffOff, selfDiff ? 1 : 0, otherDiff ? 1 : 0,
                    static_cast<unsigned>(selfObj), static_cast<unsigned>(otherObj));
            fflush(g_logFile);
        }
    } else if (only470) {
        g_verifyBenign470++;
    }
}

static void verifyCrushOr7C8940SkipShadow(const char* tag, uintptr_t fn, uintptr_t mod, uintptr_t selfObj, uintptr_t otherObj, void* pt, void* norm) {
    uint8_t snapSelfPos[0x10], snapSelfFlags[0x40], snapOtherFlags[0x40];
    uint32_t snapSelf26C = *reinterpret_cast<uint32_t*>(selfObj + 0x26C);
    uint8_t snapSelf471  = *reinterpret_cast<uint8_t*>(selfObj + 0x471);
    uint8_t snapMod[0x34];
    uintptr_t body = *reinterpret_cast<uintptr_t*>(selfObj + 0x378);
    uint8_t snapBodyE0 = body ? *reinterpret_cast<uint8_t*>(body + 0xE0) : 0;

    std::memcpy(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos));
    std::memcpy(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags));
    std::memcpy(snapOtherFlags, reinterpret_cast<const void*>(otherObj + 0x80), sizeof(snapOtherFlags));
    std::memcpy(snapMod, reinterpret_cast<const void*>(mod), sizeof(snapMod));

    reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);

    g_verifyChecks++;
    g_verifyCrushChk++;

    bool diff = (std::memcmp(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos)) != 0) ||
                (std::memcmp(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags)) != 0) ||
                (std::memcmp(snapOtherFlags, reinterpret_cast<const void*>(otherObj + 0x80), sizeof(snapOtherFlags)) != 0) ||
                (std::memcmp(snapMod, reinterpret_cast<const void*>(mod), sizeof(snapMod)) != 0) ||
                (*reinterpret_cast<uint32_t*>(selfObj + 0x26C) != snapSelf26C) ||
                (*reinterpret_cast<uint8_t*>(selfObj + 0x471) != snapSelf471) ||
                (body && *reinterpret_cast<uint8_t*>(body + 0xE0) != snapBodyE0);
    if (diff) {
        g_verifyMismatches++;
        if (g_logFile && g_verifyMismatchLogs < 32) {
            g_verifyMismatchLogs++;
            fprintf(g_logFile, "[VERIFY-MISMATCH] %s skip mutated state! self=0x%08X other=0x%08X mod=0x%08X\n",
                    tag, static_cast<unsigned>(selfObj), static_cast<unsigned>(otherObj), static_cast<unsigned>(mod));
            fflush(g_logFile);
        }
    }
}

static void dispatchDirV3(uintptr_t selfColl, uintptr_t otherObj, void* pt, void* norm,
                          const CollDirRes& dr, const ObjCollMeta& mSelf, const ObjCollMeta& mOther,
                          uint32_t curFrame, uint32_t repathWaitFrames, uint32_t b4BrakeWaitFrames, MainDispatchCounters& cnt) {
    uint32_t waitLim = mSelf.waitLim;
    uint8_t mode = dr.aiMode;
    uint8_t otherBits = dr.otherMods;
    if (!g_verifyEnabled && mode == 0 && otherBits == 0) return;

    uintptr_t selfObj = selfColl - 0x74;
    uintptr_t selfAI  = *reinterpret_cast<uintptr_t*>(selfObj + 0x374);
    const char* skipReason = (mode == 0) ? "Mode0Perm" : nullptr;

    // Monotonic 1ns fast-skip: if !bothAirHover && !status5 (guaranteed for mode 2 & 3) and [ai+0x1A9] != 0!
    if ((mode == 2 || mode == 3) && selfAI && *reinterpret_cast<uint8_t*>(selfAI + 0x1A9) != 0 &&
        ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C)) & 0x20u) == 0) {
        cnt.flag1A9Skp++;
        mode = 0;
        skipReason = "Flag1A9";
        if (!g_verifyEnabled && otherBits == 0) return;
    }

    // Live main-thread check for case 2 (0x00786368): no-op when !vehVsInf && waitOk && otherAI->waitCount<=0 && self wins prio!
    if (mode == 2 && dr.blockType == 2u && (dr.dirFlags & 0x08u) == 0 && selfAI &&
        *reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim && !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
        uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
        if (otherAI && *reinterpret_cast<int32_t*>(otherAI + 0x190) <= 0) {
            bool skipC2 = (dr.selfPrio > dr.otherPrio) ||
                (dr.selfPrio == dr.otherPrio &&
                 !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                     reinterpret_cast<void*>(otherAI), reinterpret_cast<void*>(selfObj)));
            if (skipC2) {
                cnt.specSkp++;
                mode = 0;
                skipReason = "Case2NoWait";
                if (!g_verifyEnabled && otherBits == 0) return;
            }
        }
    }

    // Live main-thread idempotent fast-path for blockType == 3 (0x007863B2 -> 0x0073B040(ai, repathWaitFrames))
    // Note: evalAIOnCollideMeta already verified !0x6F04D0(selfAI, otherObj) when !vehVsInf && waitOk!
    if (mode == 2 && dr.blockType == 3u && (dr.dirFlags & 0x08u) == 0 && selfAI &&
        *reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim &&
        !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
        if ((*reinterpret_cast<uint32_t*>(selfObj + 0x84) & 0x200000u) != 0 &&
            *reinterpret_cast<uint32_t*>(selfAI + 0x190) != 0 &&
            *reinterpret_cast<uint8_t*>(selfAI + 0x43A) != 0 &&
            *reinterpret_cast<uint32_t*>(selfAI + 0x1A4) == repathWaitFrames) {
            cnt.specSkp++;
            mode = 0;
            skipReason = "Case3Idemp";
            if (!g_verifyEnabled && otherBits == 0) return;
        }
    }

    // Live main-thread idempotent fast-path for blockType == 4 when otherBraking (119k calls -> 1ns skip!)
    // Non-braking speed-match (~150 calls/tick) runs cleanly via direct 0x00786210 on Main Thread (zero worker 0x75C8C0 calls!).
    if (mode == 2 && dr.blockType == 4u && (dr.dirFlags & 0x08u) == 0 && selfAI &&
        *reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim &&
        !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
        uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
        bool otherBraking = ((*reinterpret_cast<uint32_t*>(otherObj + 0x84) & ((1u << 21) | (1u << 19))) != 0) ||
                            (otherAI && *reinterpret_cast<int32_t*>(otherAI + 0x190) > 0);
        if (otherBraking) {
            if ((*reinterpret_cast<uint32_t*>(selfObj + 0x84) & 0x200000u) != 0 &&
                *reinterpret_cast<uint32_t*>(selfAI + 0x190) != 0 &&
                *reinterpret_cast<uint8_t*>(selfAI + 0x43A) != 0 &&
                *reinterpret_cast<uint32_t*>(selfAI + 0x1A4) == b4BrakeWaitFrames) {
                cnt.specSkp++;
                mode = 0;
                skipReason = "Case4BrakeIdemp";
                if (!g_verifyEnabled && otherBits == 0) return;
            }
        }
    }
    (void)mOther;

    // Live main-thread checks for case 5 & case 6 (when !vehVsInf):
    if (mode == 2 && (dr.blockType == 5u || dr.blockType == 6u) && (dr.dirFlags & 0x08u) == 0 && selfAI) {
        bool goesToCase5 = (dr.blockType == 5u);
        if (dr.blockType == 6u) {
            uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
            if (otherAI && *reinterpret_cast<int32_t*>(otherAI + 0x190) > 0) {
                goesToCase5 = true;
            } else if (dr.selfPrio > dr.otherPrio) {
                goesToCase5 = true;
            } else if (dr.selfPrio == dr.otherPrio && otherAI &&
                       !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                           reinterpret_cast<void*>(otherAI), reinterpret_cast<void*>(selfObj))) {
                goesToCase5 = true;
            }
        }
        if (goesToCase5) {
            if (*reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim) {
                // 1) Cooldown + ally fast-skip (case 6 with live otherAI->waitCount > 0)
                if ((dr.dirFlags & 0x06u) == 0x06u) {
                    cnt.specSkp++;
                    mode = 0;
                    skipReason = "Case6Cooldown";
                    if (!g_verifyEnabled && otherBits == 0) return;
                }
                // 2) Monotonicity Theorem cache on sub_69D240(selfObj, goalPos, 0):
                //    Only when [ai+0x180]==0 && [ai+0x184]==0 (so 0x78653A writes 0->0 and 0x6F0360 sees 0)
                else if (*reinterpret_cast<uint32_t*>(selfAI + 0x180) == 0 &&
                         *reinterpret_cast<uint32_t*>(selfAI + 0x184) == 0 &&
                         !isObjMutated(selfObj)) {
                    int cached = lookupGoalPass0(selfObj, g_goalPassGen);
                    if (cached == 1) {
                        g_b56PassCacheHit++;
                        cnt.specSkp++;
                        mode = 0;
                        skipReason = "GoalPassCache";
                        if (!g_verifyEnabled && otherBits == 0) return;
                    } else if (cached == -1) {
                        float gp[3]{};
                        reinterpret_cast<void*(__thiscall*)(void*, float*)>(0x006EF670u)(reinterpret_cast<void*>(selfAI), gp);
                        uint8_t p0 = reinterpret_cast<uint8_t(__cdecl*)(void*, float*, uint32_t)>(0x0069D240u)(
                            reinterpret_cast<void*>(selfObj), gp, 0u);
                        storeGoalPass0(selfObj, g_goalPassGen, p0 != 0);
                        if (p0 != 0) {
                            g_b56PassCacheHit++;
                            cnt.specSkp++;
                            mode = 0;
                            skipReason = "GoalPass0";
                            if (!g_verifyEnabled && otherBits == 0) return;
                        }
                    }
                }
            }
        }
    }

    bool isDirtyFallback = false;
    if (mode == 3) {
        if (!isObjMutated(selfObj) && !isObjMutated(otherObj)) {
            cnt.specSkp++;
            mode = 0;
            skipReason = "Mode3Spec";
            if (!g_verifyEnabled && otherBits == 0) return;
        } else {
            cnt.dirtyRe++;
            isDirtyFallback = true;
            mode = 1; // fallback to full 0x007B78D0
        }
    }

    uint32_t otherFlags = *reinterpret_cast<uint32_t*>(otherObj + 0x80);
    if (((otherFlags >> 4) & 1u) != 0) return;
    for (size_t m = 0;; ++m) {
        uintptr_t beg = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A0);
        uintptr_t end = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A4);
        if (end <= beg) break;
        size_t count = (end - beg) >> 2;
        if (m >= count) break;
        uint32_t selfFlags = *reinterpret_cast<uint32_t*>(selfColl + 0x0C);
        if (((selfFlags >> 4) & 1u) != 0) break;
        auto* mods = reinterpret_cast<uintptr_t*>(beg);
        uintptr_t mod = mods[m];
        if (!mod) continue;
        uintptr_t vt  = *reinterpret_cast<uintptr_t*>(mod);
        if (!vt) continue;
        uintptr_t fn  = *reinterpret_cast<uintptr_t*>(vt);
        if (fn == ra3::FN_AIUpdate_OnCollide) {
            if (mode == 0) {
                if (g_verifyEnabled && skipReason != nullptr) {
                    verifyAiSkipShadow(skipReason, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            uintptr_t ai = mod - 0x28;
            if (mode == 2 && *reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0 &&
                ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C)) & 0x20u) == 0) {
                cnt.flag1A9Skp++;
                if (g_verifyEnabled) {
                    verifyAiSkipShadow("Loop1A9", mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            if (mode == 2 && !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
                if (g_verifyEnabled) {
                    g_verifyChecks++;
                    g_verifyDir786Chk++;
                    uint32_t liveBt = reinterpret_cast<FnU32Ptr1>(ra3::FN_AI_FindBlockingAhead)(
                        reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj));
                    uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
                    uint8_t liveOM = otherAI ? reinterpret_cast<FnBoolU8>(ra3::FN_AI_IsMoving)(reinterpret_cast<void*>(otherAI), 0) : 0;
                    if (liveBt != dr.blockType || liveOM != (dr.dirFlags & 1u)) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] Dir786 args bt=%u/%u oMov=%u/%u self=0x%08X other=0x%08X\n",
                                    dr.blockType, liveBt, (dr.dirFlags & 1u), liveOM,
                                    static_cast<unsigned>(selfObj), static_cast<unsigned>(otherObj));
                            fflush(g_logFile);
                        }
                    }
                }
                uintptr_t b150 = *reinterpret_cast<uintptr_t*>(ai + 0x150);
                uintptr_t b478 = *reinterpret_cast<uintptr_t*>(ai + 0x478);
                uint32_t  b26C = *reinterpret_cast<uint32_t*>(selfObj + 0x26C);

                cnt.directRan++;
                if (g_xrayEnabled && dr.blockType <= 6u) g_dir786BlockCnt[dr.blockType]++;
                reinterpret_cast<FnHandleCollWithUnit>(ra3::FN_AI_HandleCollWithUnit)(
                    reinterpret_cast<void*>(ai),
                    reinterpret_cast<void*>(selfObj),
                    reinterpret_cast<void*>(otherObj),
                    dr.blockType, (dr.dirFlags & 1u), dr.selfPrio, dr.otherPrio);

                bool a1A9Set = (*reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0);
                if (a1A9Set) {
                    if (reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai)) != 0 ||
                        *reinterpret_cast<uint32_t*>(selfObj + 0x26C) != b26C) {
                        markObjMutated(selfObj);
                        bumpGoalPassGen();
                    }
                } else if (*reinterpret_cast<uint32_t*>(selfObj + 0x26C) != b26C ||
                           *reinterpret_cast<uintptr_t*>(ai + 0x150) != b150 ||
                           *reinterpret_cast<uintptr_t*>(ai + 0x478) != b478) {
                    markObjMutated(selfObj);
                    bumpGoalPassGen();
                }
            } else {
                if (mode == 2) { cnt.dirtyRe++; isDirtyFallback = true; }
                cnt.fullRan++;
                bumpGoalPassGen();
                ObjCollSnap sSelf{}, sOther{};
                sSelf.capture(selfObj);
                sOther.capture(otherObj);
                uint8_t b6EF = reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai));

                reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);

                if (isDirtyFallback) {
                    bool a1A9Set = (*reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0);
                    uint8_t a6EF = reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai));
                    if (a6EF != b6EF ||
                        *reinterpret_cast<uint32_t*>(selfObj + 0x26C) != sSelf.f26C ||
                        (!a1A9Set && (*reinterpret_cast<uintptr_t*>(ai + 0x150) != sSelf.a150 ||
                                      *reinterpret_cast<uintptr_t*>(ai + 0x478) != sSelf.a478))) {
                        markObjMutated(selfObj);
                    }
                } else {
                    if (sSelf.changed(selfObj)) markObjMutated(selfObj);
                    if (sOther.changed(otherObj)) markObjMutated(otherObj);
                }
            }
        } else if (fn == ra3::FN_CrushCollide_OnCollide) {
            if ((otherBits & 0x01u) == 0) {
                if (g_verifyEnabled) {
                    verifyCrushOr7C8940SkipShadow("CrushCollide", fn, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            ObjCollSnap sSelf{}, sOther{};
            sSelf.capture(selfObj);
            sOther.capture(otherObj);
            reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);
            g_s3OtherModCalls++;
            if (g_xrayEnabled) g_s3CrushRan++;
            if (sSelf.changed(selfObj)) { markObjMutated(selfObj); bumpGoalPassGen(); }
            if (sOther.changed(otherObj)) { markObjMutated(otherObj); bumpGoalPassGen(); }
        } else {
            if ((otherBits & 0x02u) == 0) {
                if (g_verifyEnabled && (fn == 0x007C8940u || fn == 0x006D40E0u || fn == 0x007CD250u)) {
                    const char* tag = (fn == 0x006D40E0u) ? "Mod6D40E0" : ((fn == 0x007CD250u) ? "Mod7CD250" : "Mod7C8940");
                    verifyCrushOr7C8940SkipShadow(tag, fn, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            if (fn == 0x007C8940u && *reinterpret_cast<uint8_t*>(mod + 0x1Cu) == 0) {
                if (g_verifyEnabled) {
                    verifyCrushOr7C8940SkipShadow("Mod7C8940Live", fn, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            ObjCollSnap sSelf{}, sOther{};
            sSelf.capture(selfObj);
            sOther.capture(otherObj);
            reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);
            g_s3OtherModCalls++;
            if (g_xrayEnabled) { g_s3NonCrushRan++; g_s3HotOtherFn = fn; }
            if (sSelf.changed(selfObj)) { markObjMutated(selfObj); bumpGoalPassGen(); }
            if (sOther.changed(otherObj)) { markObjMutated(otherObj); bumpGoalPassGen(); }
        }
    }
}

void __fastcall Hook_CollisionUpdate(void* self, void*) {
    ++g_updModStep;
    g_emptyTgtDisk.step = 0u;
    int64_t tAll0 = qpcNow();
    uintptr_t inner = 0;
    uintptr_t headObj = 0;
    if (safeReadPtr(reinterpret_cast<uintptr_t>(self) + ra3::OFF_CollMgr_Inner, &inner) && inner != 0 &&
        safeReadPtr(inner, &headObj) && headObj != 0) {
        *reinterpret_cast<uint8_t*>(inner + ra3::OFF_CollInner_InUpdate) = 1;

        bool runMT = g_multiCoreEnabled.load(std::memory_order_relaxed);
        static uint32_t s_lastCollPairs = 0;
        int64_t t1 = qpcNow();
        uint64_t cS1_0 = rdtscNow();
        if (runMT && s_lastCollPairs >= 1024u) {
            runParallelStage1Reset(inner);
            addOptFuncFastHit(OF_COLL_STAGE1);
        } else {
            reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage1_Reset)(reinterpret_cast<void*>(inner));
        }
        recordOptFunc(OF_COLL_STAGE1, rdtscNow() - cS1_0);
        int64_t t2 = qpcNow();
        recordSample(B_COLL_STAGE1_RESET, t2 - t1);

        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage2_SAP)(reinterpret_cast<void*>(inner));
        int64_t t3 = qpcNow();
        recordSample(B_COLL_STAGE2_SAP, t3 - t2);

        uint32_t totP = 0, needP = 0, s1P = 0, maxCh = 0;
        bool okCollect = collectCollJobsSafe(inner, &totP, &needP, &s1P, &maxCh);
        s_lastCollPairs = totP;
        g_collTel.totalPairsSum += totP;
        if (totP > g_collTel.totalPairsMax) g_collTel.totalPairsMax = totP;
        g_collTel.needNarrowSum += needP;
        if (needP > g_collTel.needNarrowMax) g_collTel.needNarrowMax = needP;
        g_collTel.state1Sum += s1P;
        if (s1P > g_collTel.state1Max) g_collTel.state1Max = s1P;
        if (maxCh > g_collTel.maxChainLen) g_collTel.maxChainLen = maxCh;
        g_collTel.samples++;

        uint32_t curFrame = readSimFrame();
        uint32_t repathWaitFrames = 0;
        uint32_t b4BrakeWaitFrames = 0;
        {
            uintptr_t gl = 0;
            if (safeReadPtr(ra3::PTR_TheGameLogic, &gl) && gl) {
                int32_t baseWait = *reinterpret_cast<const int32_t*>(0x00CAF9D0u);
                float speedScale = *reinterpret_cast<const float*>(gl + 0x1BC);
                float fpsScale   = *reinterpret_cast<const float*>(0x00CDBC58u);
                float mulConst   = *reinterpret_cast<const float*>(0x00BE6678u);
                repathWaitFrames  = static_cast<uint32_t>(static_cast<int64_t>(static_cast<double>(baseWait) * static_cast<double>(speedScale)));
                b4BrakeWaitFrames = static_cast<uint32_t>(static_cast<int64_t>(static_cast<double>(speedScale) * static_cast<double>(fpsScale) * static_cast<double>(mulConst)));
            }
        }

        uint64_t cS3_0 = rdtscNow();
        if (runMT && okCollect && g_collJobCount >= 256) {
            int64_t tm0 = qpcNow();
            uint32_t nJobs = g_collJobCount;
            uint32_t nMetas = g_objMetaCount;
            // Pre-warm Object lazy caches ([obj+0x48] bits 0/1/2: dir2D + terrain/water heights)
            // on Main Thread BEFORE waking workers (eliminates 0x7E2920/0x7DF6D0/0x7E2A90 cross-thread races!).
            for (uint32_t i = 0; i < nMetas; ++i) {
                prewarmObjectCachesMT(g_objMeta[i].obj);
            }
            uint32_t nMetaChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, (nMetas + 63u) / 64u);
            uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, (nJobs + 63u) / 64u);
            CollBatchCtx ctx{g_collJobs, g_objMeta, nJobs, nMetas, nMetaChunks, curFrame, repathWaitFrames, true};
            if (nMetas > 0) {
                if (nMetaChunks >= 2) {
                    g_pool.parallelFor(nMetaChunks, &parallelObjMetaChunk, &ctx);
                } else {
                    ctx.numChunks = 1;
                    parallelObjMetaChunk(0, &ctx);
                }
            }
            ctx.numChunks = nChunks;
            if (nChunks >= 2) {
                g_mtDispatches.fetch_add(1, std::memory_order_relaxed);
                g_pool.parallelFor(nChunks, &parallelCollStage3Chunk, &ctx);
            } else {
                ctx.numChunks = 1;
                parallelCollStage3Chunk(0, &ctx);
            }
            int64_t tm1 = qpcNow();
            recordSample(B_COLL_MT_NARROW_WALL, tm1 - tm0);

            // Deterministic Sequential Main-Thread Dispatch in EXACT original hash-bucket order!
            resetMutatedSet();
            bumpGoalPassGen();
            MainDispatchCounters cnt{};
            for (uint32_t i = 0; i < nJobs; ++i) {
                const CollJob& j = g_collJobs[i];
                uint8_t fl = j.flags;
                if (fl == 0) continue;

                if (fl & 0x80u) {
                    uintptr_t cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                    uintptr_t cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                    if (!cA || !cB) continue;
                    void* pt   = reinterpret_cast<void*>(j.pairNode + 0x14);
                    void* norm = reinterpret_cast<void*>(j.pairNode + 0x20);
                    if (*reinterpret_cast<uint32_t*>(j.pairNode + 0x10) == 0) {
                        uintptr_t vtA = *reinterpret_cast<uintptr_t*>(cA);
                        uintptr_t vtB = *reinterpret_cast<uintptr_t*>(cB);
                        void* otherRef = reinterpret_cast<void*(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtB + 0x0C))(reinterpret_cast<void*>(cB));
                        uint8_t hit = reinterpret_cast<FnObjCollTest>(*reinterpret_cast<uintptr_t*>(vtA + 0x20))(reinterpret_cast<void*>(cA), otherRef, pt, norm);
                        *reinterpret_cast<uint32_t*>(j.pairNode + 0x10) = hit ? 1u : 2u;
                    }
                    if (*reinterpret_cast<uint32_t*>(j.pairNode + 0x10) == 1u) {
                        uintptr_t vtA = *reinterpret_cast<uintptr_t*>(cA);
                        uintptr_t vtB = *reinterpret_cast<uintptr_t*>(cB);
                        void* objB = reinterpret_cast<void*(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtB + 0x0C))(reinterpret_cast<void*>(cB));
                        reinterpret_cast<FnObjOnCollide>(*reinterpret_cast<uintptr_t*>(vtA + 0x24))(reinterpret_cast<void*>(cA), objB, pt, norm);
                        bumpGoalPassGen();
                        cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                        cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                        if (cA && cB) {
                            float negN[3] = {
                                -reinterpret_cast<float*>(norm)[0],
                                -reinterpret_cast<float*>(norm)[1],
                                -reinterpret_cast<float*>(norm)[2]
                            };
                            vtA = *reinterpret_cast<uintptr_t*>(cA);
                            vtB = *reinterpret_cast<uintptr_t*>(cB);
                            void* objA = reinterpret_cast<void*(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtA + 0x0C))(reinterpret_cast<void*>(cA));
                            reinterpret_cast<FnObjOnCollide>(*reinterpret_cast<uintptr_t*>(vtB + 0x24))(reinterpret_cast<void*>(cB), objA, pt, negN);
                        }
                    }
                    continue;
                }

                // Skip immediately if both directions are permanently no-op!
                if (!g_verifyEnabled && j.dirA.aiMode == 0 && j.dirA.otherMods == 0 && j.dirB.aiMode == 0 && j.dirB.otherMods == 0) continue;

                // Re-verify both colliders still alive (exact match to 0x998154 / 0x9981CA)
                uintptr_t cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                uintptr_t cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                if (!cA || !cB) continue;

                void* pt   = reinterpret_cast<void*>(j.pairNode + 0x14);
                void* norm = reinterpret_cast<void*>(j.pairNode + 0x20);
                const ObjCollMeta& mA = g_objMeta[j.metaA];
                const ObjCollMeta& mB = g_objMeta[j.metaB];

                if (g_verifyEnabled || j.dirA.aiMode != 0 || j.dirA.otherMods != 0) {
                    dispatchDirV3(cA, cB - 0x74, pt, norm, j.dirA, mA, mB, curFrame, repathWaitFrames, b4BrakeWaitFrames, cnt);
                    cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                    cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                    if (!cA || !cB) continue;
                }
                if (g_verifyEnabled || j.dirB.aiMode != 0 || j.dirB.otherMods != 0) {
                    float negN[3] = {
                        -reinterpret_cast<float*>(norm)[0],
                        -reinterpret_cast<float*>(norm)[1],
                        -reinterpret_cast<float*>(norm)[2]
                    };
                    dispatchDirV3(cB, cA - 0x74, pt, negN, j.dirB, mB, mA, curFrame, repathWaitFrames, b4BrakeWaitFrames, cnt);
                }
            }
            g_aiCollSpecSkipped.fetch_add(cnt.specSkp, std::memory_order_relaxed);
            g_aiCollFlag1A9Skip.fetch_add(cnt.flag1A9Skp, std::memory_order_relaxed);
            g_aiCollDirectRan.fetch_add(cnt.directRan, std::memory_order_relaxed);
            g_aiCollDirtyFallback.fetch_add(cnt.dirtyRe, std::memory_order_relaxed);
            g_aiCollDispatched.fetch_add(cnt.fullRan, std::memory_order_relaxed);
            addOptFuncFastHit(OF_COLL_STAGE3);
            recordOptFunc(OF_COLL_STAGE3, rdtscNow() - cS3_0);
            recordSample(B_COLL_STAGE3_NARROW, qpcNow() - tm1);
        } else {
            int64_t t4 = qpcNow();
            reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage3_Narrow)(reinterpret_cast<void*>(inner));
            recordOptFunc(OF_COLL_STAGE3, rdtscNow() - cS3_0);
            recordSample(B_COLL_STAGE3_NARROW, qpcNow() - t4);
        }

        *reinterpret_cast<uint8_t*>(inner + ra3::OFF_CollInner_InUpdate) = 0;

        // Deterministic checkpoint every 50 frames (hashes exact X/Y/Z IEEE-754 bits + TheAI->m_nextGroupID!)
        if (curFrame >= 50 && (curFrame % 50) == 0 && curFrame != g_lastDetCheckFrame && g_logFile) {
            g_lastDetCheckFrame = curFrame;
            uint32_t lCnt[4]{};
            readUpdateModuleCounts(lCnt);
            uint32_t totM = lCnt[0] + lCnt[1] + lCnt[2] + lCnt[3];
            uint64_t posHash = computeCollPosHashSafe(inner);
            uintptr_t theAI = 0;
            uint32_t nextGrpId = 0;
            if (safeReadPtr(ra3::PTR_TheAI, &theAI) && theAI) safeReadU32(theAI + 0x38, &nextGrpId);
            fprintf(g_logFile, "[DET-CHECK] Frame=%u MultiCore=%d UpdMods=%u [%u/%u/%u/%u] CollPairs=%u NextGrpID=%u PosHash=0x%016llX\n",
                    curFrame, runMT ? 1 : 0, totM, lCnt[0], lCnt[1], lCnt[2], lCnt[3], totP, nextGrpId,
                    static_cast<unsigned long long>(posHash));
            fflush(g_logFile);
        }
    } else {
        g_origCollisionUpdate(self);
    }
    recordSample(B_COLLISION, qpcNow() - tAll0);
}

void __fastcall Hook_ShroudUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origShroudUpdate(self);
    recordSample(B_SHROUD, qpcNow() - t0);
}

void __fastcall Hook_TheAIUpdate(void* self, void*) {
    ++g_updModStep;
    g_emptyTgtDisk.step = 0u;
    g_curPlayerSlot = 0;
    resetZoneCandCache();
    clearBldScoreCaches();
    int64_t t0 = qpcNow();
    runParallelAIPrePass();
    g_origTheAIUpdate(self);
    g_lastTheAiSnapObjs = g_plUnitCnt + g_plStructCnt + g_0fObjCnt;
    g_prePass.count = 0;
    clearBldScoreCaches();
    recordSample(B_THE_AI, qpcNow() - t0);
}

void __fastcall Hook_PathfindUpdate(void* self, void*) {
    ++g_updModStep;
    g_emptyTgtDisk.step = 0u;
    if (g_pathUnlockEnabled.load(std::memory_order_relaxed)) {
        uintptr_t ps = 0;
        uint32_t curCap = 0;
        if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps &&
            safeReadU32(ps + ra3::OFF_PathSettings_MaxCells, &curCap) && curCap > 0 && curCap <= 4000) {
            applyPathfindUnlock(true, true);
        }
    }

    uintptr_t qMgr = 0;
    uint32_t q1H = 0, q1T = 0, q2H = 0, q2T = 0;
    bool hasQ = safeReadPtr(reinterpret_cast<uintptr_t>(self) + ra3::OFF_PathSys_QueueMgr, &qMgr) && qMgr != 0;
    if (hasQ) {
        safeReadU32(qMgr + ra3::OFF_PathQ_Q1Head, &q1H);
        safeReadU32(qMgr + ra3::OFF_PathQ_Q1Tail, &q1T);
        safeReadU32(qMgr + ra3::OFF_PathQ_Q2Head, &q2H);
        safeReadU32(qMgr + ra3::OFF_PathQ_Q2Tail, &q2T);
        uint32_t q1D = (q1T - q1H) & 0x1FFu;
        uint32_t q2D = (q2T - q2H) & 0x1FFu;
        g_pathQ.q1Sum += q1D;
        if (q1D > g_pathQ.q1Max) g_pathQ.q1Max = q1D;
        g_pathQ.q2Sum += q2D;
        if (q2D > g_pathQ.q2Max) g_pathQ.q2Max = q2D;
    }

    int64_t t0 = qpcNow();
    g_origPathfindUpdate(self);
    recordSample(B_PATHFIND, qpcNow() - t0);

    if (hasQ) {
        uint32_t done = 0;
        safeReadU32(qMgr + ra3::OFF_PathQ_DoneThisFrame, &done);
        g_pathQ.doneSum += done;
        if (done > g_pathQ.doneMax) g_pathQ.doneMax = done;
        g_pathQ.samples++;

        uintptr_t ps = 0;
        uint32_t cap = 0;
        if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps && safeReadU32(ps + ra3::OFF_PathSettings_MaxCells, &cap)) {
            g_pathQ.lastCap = cap;
        }
    }
}

void __fastcall Hook_ScriptEngineUpdate(void* self, void*) {
    ++g_updModStep;
    g_emptyTgtDisk.step = 0u;
    int64_t t0 = qpcNow();
    g_origScriptEngUpdate(self);
    recordSample(B_SCRIPT_ENG, qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// Initialization
// ---------------------------------------------------------------------------
bool verifyTargetBinary() {
    auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(base) != ra3::EXPECTED_IMAGE_BASE) return false;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    if (nt->FileHeader.TimeDateStamp != ra3::EXPECTED_TIMESTAMP) return false;
    if (nt->OptionalHeader.SizeOfImage != ra3::EXPECTED_IMAGE_SIZE) return false;
    return true;
}

std::wstring getModuleDirectory(HMODULE hMod) {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(hMod, buf, MAX_PATH);
    std::wstring path(buf);
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
}

DWORD WINAPI InitThread(LPVOID) {
    QueryPerformanceFrequency(&g_qpcFreq);
    g_qpcToMs = 1000.0 / static_cast<double>(g_qpcFreq.QuadPart);

    g_dllDir = getModuleDirectory(g_selfModule);
    std::wstring logPath = g_dllDir + L"\\ra3revo_profile.log";
    std::wstring csvPath = g_dllDir + L"\\ra3revo_frames.csv";

    g_logFile = _wfsopen(logPath.c_str(), L"w", _SH_DENYNO);
    g_csvFile = _wfsopen(csvPath.c_str(), L"w", _SH_DENYNO);

    if (g_logFile) {
        fprintf(g_logFile, "==================================================================\n");
        fprintf(g_logFile, " RA3RevoEngine Phase 4 - Deterministic Multi-Core + Zero-Waste Engine\n");
        fprintf(g_logFile, " Hotkeys: [F7] Pathfind Unlock (16000 cells, Repath 32 - NO NERF)\n");
        fprintf(g_logFile, "          [F8] Multi-Core Deterministic Engine (5-Core Coll + PathOpt + SquadOpt)\n");
        fprintf(g_logFile, "          [F9] Core-0 Exclusive Main Thread Affinity\n");
        fprintf(g_logFile, "==================================================================\n");
        fflush(g_logFile);
    }

    if (!verifyTargetBinary()) {
        if (g_logFile) {
            fprintf(g_logFile, "[ERROR] Target binary is NOT ra3_1.12.game. Aborting.\n");
            fflush(g_logFile);
        }
        return 1;
    }

    // Allow automated A/B testing & verification via env vars OR flag files next to DLL (for CoronaLauncher --launch)
    auto hasFlag = [](const wchar_t* envName, const wchar_t* flagFile) -> bool {
        wchar_t envBuf[16]{};
        if (GetEnvironmentVariableW(envName, envBuf, 16) > 0 && envBuf[0] == L'1') return true;
        std::wstring fp = g_dllDir + L"\\" + flagFile;
        return GetFileAttributesW(fp.c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    if (hasFlag(L"RA3REVO_NO_MT", L"ra3revo_no_mt.flag")) {
        g_multiCoreEnabled.store(false);
    }
    if (hasFlag(L"RA3REVO_NO_F7", L"ra3revo_no_f7.flag")) {
        g_pathUnlockEnabled.store(false);
    }
    if (hasFlag(L"RA3REVO_VERIFY", L"ra3revo_verify.flag")) {
        g_verifyEnabled = true;
    }
    if (hasFlag(L"RA3REVO_XRAY", L"ra3revo_xray.flag")) {
        g_xrayEnabled = true;
    }
    if (hasFlag(L"RA3REVO_STRESS_TOGGLE", L"ra3revo_stress_toggle.flag")) {
        g_stressToggle = true;
    }
    if (hasFlag(L"RA3REVO_AUTO_ABV", L"ra3revo_auto_abv.flag")) {
        g_autoAbvEnabled = true;
        g_abvState = ABV_WAIT_SIM;
        // Optional custom duration in flag file (default 20s per phase)
        std::wstring fp = g_dllDir + L"\\ra3revo_auto_abv.flag";
        FILE* ff = _wfsopen(fp.c_str(), L"r", _SH_DENYNO);
        if (ff) {
            unsigned sec = 0;
            if (fscanf_s(ff, "%u", &sec) == 1 && sec >= 5 && sec <= 180) {
                g_autoAbvSec = sec;
            }
            fclose(ff);
        }
    }

    g_vehHandle = AddVectoredExceptionHandler(1, &CrashVehHandler);

    g_pool.start(4);
    if (g_logFile) {
        fprintf(g_logFile, "[POOL] Started %u physical-core worker threads (C6-friendly WaitOnAddress, F8=%s)\n",
                g_pool.workerCount(), g_multiCoreEnabled.load() ? "ON" : "OFF");
        fflush(g_logFile);
    }

    if (g_csvFile) {
        fprintf(g_csvFile, "Report,SimFrame,RenderFPS,SimHz,UpdMods,Affinity,PathUnlock,MultiCore,PathQ1Max,PathQ2Max,PathCellsMax");
        for (int i = 0; i < B_COUNT; ++i) fprintf(g_csvFile, ",B%02d", i);
        fprintf(g_csvFile, "\n");
        fflush(g_csvFile);
    }

    timeBeginPeriod(1);

    auto installStatic = [](const char* name, uintptr_t slot, uintptr_t expFn, void* hookFn, auto* outOrig) {
        uintptr_t orig = 0;
        bool ok = patchVtableSlot(slot, expFn, reinterpret_cast<uintptr_t>(hookFn), &orig);
        if (ok && outOrig && !(*outOrig)) {
            *outOrig = reinterpret_cast<std::remove_reference_t<decltype(*outOrig)>>(orig);
        }
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] Static  %-24s slot=0x%08X -> %s\n",
                    name, static_cast<unsigned>(slot), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    };

    installStatic("GameEngine::update(v1)",  ra3::VTSLOT_GameEngine_Update_1, ra3::FN_GameEngine_Update,   reinterpret_cast<void*>(&Hook_GameEngineUpdate), &g_origGameEngineUpdate);
    installStatic("GameEngine::update(v2)",  ra3::VTSLOT_GameEngine_Update_2, ra3::FN_GameEngine_Update,   reinterpret_cast<void*>(&Hook_GameEngineUpdate), &g_origGameEngineUpdate);
    installStatic("GameLogic::update(v1)",   ra3::VTSLOT_GameLogic_Update_1,  ra3::FN_GameLogic_Update,    reinterpret_cast<void*>(&Hook_GameLogicUpdate),  &g_origGameLogicUpdate);
    installStatic("GameLogic::update(v2)",   ra3::VTSLOT_GameLogic_Update_2,  ra3::FN_GameLogic_Update,    reinterpret_cast<void*>(&Hook_GameLogicUpdate),  &g_origGameLogicUpdate);
    installStatic("PartitionManager::upd",   ra3::VTSLOT_PartitionMgr_Update, ra3::FN_PartitionMgr_Update, reinterpret_cast<void*>(&Hook_PartitionUpdate),  &g_origPartitionUpdate);
    installStatic("CollisionManager::upd",   ra3::VTSLOT_CollisionMgr_Update, ra3::FN_CollisionMgr_Update, reinterpret_cast<void*>(&Hook_CollisionUpdate),  &g_origCollisionUpdate);
    installStatic("ShroudManager::upd",      ra3::VTSLOT_ShroudMgr_Update,    ra3::FN_ShroudMgr_Update,    reinterpret_cast<void*>(&Hook_ShroudUpdate),     &g_origShroudUpdate);
    installStatic("TheAI::update",           ra3::VTSLOT_TheAI_Update,        ra3::FN_TheAI_Update,        reinterpret_cast<void*>(&Hook_TheAIUpdate),      &g_origTheAIUpdate);
    installStatic("PathfindSystem::update",  ra3::VTSLOT_Pathfind_Update,     ra3::FN_Pathfind_Update,     reinterpret_cast<void*>(&Hook_PathfindUpdate),   &g_origPathfindUpdate);
    installStatic("ScriptEngine::update",    ra3::VTSLOT_ScriptEngine_Update, ra3::FN_ScriptEngine_Update, reinterpret_cast<void*>(&Hook_ScriptEngineUpdate), &g_origScriptEngUpdate);

    // AI / Player / Build sub-manager vtables
    installStatic("AIPlayer::update",        ra3::VTSLOT_AIPlayer_Update,      ra3::FN_AIPlayer_Update,      reinterpret_cast<void*>(&Hook_AIPlayerUpdate),      &g_origAIPlayerUpdate);
    installStatic("AIBuildMgr::update",      ra3::VTSLOT_AIBuildMgr_Update,    ra3::FN_AIBuildMgr_Update,    reinterpret_cast<void*>(&Hook_AIBuildMgr_Update),    &g_origAIBuildMgrUpd);
    installStatic("AIStrategyMgr::update",   ra3::VTSLOT_AIStrategyMgr_Update, ra3::FN_AIStrategyMgr_Update, reinterpret_cast<void*>(&Hook_AIStrategyMgr_Update), &g_origAIStrategyMgrUpd);
    installStatic("AIEconomyMgr::update",    ra3::VTSLOT_AIEconomyMgr_Update,  ra3::FN_AIEconomyMgr_Update,  reinterpret_cast<void*>(&Hook_AIEconomyMgr_Update),  &g_origAIEconomyMgrUpd);
    installStatic("AIEmergMgr::update",      ra3::VTSLOT_AIEmergMgr_Update,    ra3::FN_AIEmergMgr_Update,    reinterpret_cast<void*>(&Hook_AIEmergMgr_Update),    &g_origAIEmergMgrUpd);
    installStatic("AIBaseBuilder::update",   0x00C5F910u,                      0x008CCDC0u,                  reinterpret_cast<void*>(&Hook_AIBaseBuilder_Update), &g_origAIBaseBldrUpd);
    installStatic("AIUpgSci::update",        0x00C5F390u,                      0x008D8A10u,                  reinterpret_cast<void*>(&Hook_AIUpgSci_Update),      &g_origAIUpgSciUpd);
    installStatic("AIBuildState::update",    0x00C60324u,                      0x008899F0u,                  reinterpret_cast<void*>(&Hook_AIBuildState_Update),  &g_origAIBuildStateUpd);
    installStatic("AIBuildStruct::vfn5C",    0x00C60294u,                      0x008D7390u,                  reinterpret_cast<void*>(&Hook_AIBuildStruct5C),      &g_origAIBuildStruct5C);
    installStatic("AIPwrAdvHeur(89AE70)",    0x00C5E8C0u,                      0x0089AE70u,                  reinterpret_cast<void*>(&Hook_PwrAdv_89AE70),        &g_origPwrAdv89AE70);
    installStatic("AIHasObjHeur(89B9F0)",    0x00C5E8E8u,                      0x0089B9F0u,                  reinterpret_cast<void*>(&Hook_HasObj_89B9F0),        &g_origHasObj89B9F0);
    if (g_xrayEnabled) {
        installStatic("WeaponSetUpd(XRay)",  0x00C458D4u,                      0x006F7B30u,                  reinterpret_cast<void*>(&Hook_WeaponSetUpd_XRay),    &g_origWeaponSetUpd);
    }
    installStatic("AIStrat->Target(8C8E60)", 0x00C60DE4u,                      0x008C8E60u,                  reinterpret_cast<void*>(&Hook_Strat_8C8E60),         &g_origStrat8C8E60);
    // Note: ObjColl::TestNarrow & ObjColl::OnCollide vtable hooks intentionally removed (zero 1M-call RDTSC overhead!)

    // UpdateModule RDTSC X-Ray
    {
        const uint8_t exp[8] = {0x8B, 0x16, 0x8B, 0x02, 0x8B, 0xCE, 0xFF, 0xD0};
        uint8_t rep[8] = {0x8B, 0xCE, 0xE8, 0, 0, 0, 0, 0x90};
        int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_CallUpdateModule) - (ra3::SITE_UpdateModule_Call + 2 + 5));
        std::memcpy(rep + 3, &rel, 4);
        bool ok = applyBytesPatch(ra3::SITE_UpdateModule_Call, exp, rep, 8);
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] CallSite %-23s site=0x%08X -> %s\n",
                    "UpdateModule::update", static_cast<unsigned>(ra3::SITE_UpdateModule_Call), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    }

    auto installCall = [](const char* name, uintptr_t site, uintptr_t expTgt, void* hookFn) {
        bool ok = patchCallSiteE8(site, expTgt, hookFn);
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] CallSite %-23s site=0x%08X -> %s\n",
                    name, static_cast<unsigned>(site), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    };

    // Player::update FULL X-Ray (exposing P2's 85.9ms!)
    installCall("PlayerList->Player::upd", ra3::SITE_PlayerList_PlayerUpd, ra3::FN_Player_Update,      reinterpret_cast<void*>(&Hook_PlayerUpdate));
    installCall("Player->TeamList1",       ra3::SITE_Player_TeamList1,     ra3::FN_Player_TeamList,    reinterpret_cast<void*>(&Hook_Player_TeamList1));
    installCall("Player->SkirmishAI::upd", ra3::SITE_Player_8CC130,        ra3::FN_Player_8CC130,      reinterpret_cast<void*>(&Hook_Player_8CC130));
    installCall("Player->sub_849940",      ra3::SITE_Player_849940,        ra3::FN_Player_849940,      reinterpret_cast<void*>(&Hook_Player_849940));
    installCall("Player->TeamList2",       ra3::SITE_Player_TeamList2,     ra3::FN_Player_TeamList,    reinterpret_cast<void*>(&Hook_Player_TeamList2));
    installCall("Player->sub_859690",      ra3::SITE_Player_859690,        ra3::FN_Player_859690,      reinterpret_cast<void*>(&Hook_Player_859690));
    // Note: SITE_Player_ShroudShare_Jmp (0x00859DFC) intentionally NOT hooked —
    // RA3BattleNet's NativeDll.dll (pause_base_markers.ixx) patches 0x00859DFD and FailFast-aborts on mismatch.

    // TeamList::update internals + SSE2 fast-skip!
    installCall("TeamList->Team(SSE2)",    ra3::SITE_TeamList_TeamUpd,     ra3::FN_Team_Update,        reinterpret_cast<void*>(&Hook_Team_Update));
    installCall("TeamList->MicroMgr",      ra3::SITE_TeamList_MicroMgr,    ra3::FN_Team_MicroMgr,      reinterpret_cast<void*>(&Hook_Team_MicroMgr));

    // AISkirmishPlayer parallel pre-pass skips
    installCall("AI::TargetMgr(MT-skip)",  ra3::SITE_AI_TargetMgr_8A2E40,  ra3::FN_AI_TargetMgr_8A2E40,reinterpret_cast<void*>(&Hook_AI_TargetMgr_8A2E40));
    installCall("AI::EnemyScan(MT-skip)",  ra3::SITE_AI_EnemyScan_8A9A00,  ra3::FN_AI_EnemyScan_8A9A00,reinterpret_cast<void*>(&Hook_AI_EnemyScan_8A9A00));

    // AIBuildMgr::update FULL X-Ray (exposing 35.8ms spike!)
    installCall("AIBuild->sub_887F70",     ra3::SITE_AIBuild_887F70,       ra3::FN_AIBuild_887F70,     reinterpret_cast<void*>(&Hook_AIBuild_887F70));
    installCall("AIBuild->sub_8A3480",     ra3::SITE_AIBuild_8A3480,       ra3::FN_AIBuild_8A3480,     reinterpret_cast<void*>(&Hook_AIBuild_8A3480));
    installCall("AIBuild->sub_894D10",     ra3::SITE_AIBuild_894D10,       ra3::FN_AIBuild_894D10,     reinterpret_cast<void*>(&Hook_AIBuild_894D10));
    installCall("AIBuild->sub_8C4FB0",     ra3::SITE_AIBuild_8C4FB0,       ra3::FN_AIBuild_8C4FB0,     reinterpret_cast<void*>(&Hook_AIBuild_8C4FB0));
    installCall("AIBuild->Score1(8939C0)", 0x008C5086u,                    0x008939C0u,                reinterpret_cast<void*>(&Hook_BldScore_8939C0));
    installCall("AIBuild->Score2(8939C0)", 0x008C513Fu,                    0x008939C0u,                reinterpret_cast<void*>(&Hook_BldScore_8939C0));
    installCall("AIBuild->sub_88DFA0",     ra3::SITE_AIBuild_88DFA0,       ra3::FN_AIBuild_88DFA0,     reinterpret_cast<void*>(&Hook_AIBuild_88DFA0));
    installCall("AIBuild->sub_8C5490",     ra3::SITE_AIBuild_8C5490,       ra3::FN_AIBuild_8C5490,     reinterpret_cast<void*>(&Hook_AIBuild_8C5490));
    installCall("AIBuild->PlaceScan1",     ra3::SITE_AIBuild_8D5BB0,       ra3::FN_AIBuild_8D5BB0,     reinterpret_cast<void*>(&Hook_AIBuild_8D5BB0));
    installCall("AIBuild->PlaceScan2",     ra3::SITE_AIBuild_8D5BB0_2,     ra3::FN_AIBuild_8D5BB0,     reinterpret_cast<void*>(&Hook_AIBuild_8D5BB0));
    installCall("AIBuildState->Eval",      0x00889A3Cu,                    0x00889960u,                reinterpret_cast<void*>(&Hook_AIBuildState_Eval889960));
    installCall("BuildGrid->4E7950_1",     0x008848B2u,                    0x004E7950u,                reinterpret_cast<void*>(&Hook_BuildGrid_4E7950));
    installCall("BuildGrid->4E7950_2",     0x008C2FF8u,                    0x004E7950u,                reinterpret_cast<void*>(&Hook_BuildGrid_4E7950));
    installCall("FireWeap->79F9F0_1",      0x007AA832u,                    0x0079F9F0u,                reinterpret_cast<void*>(&Hook_FireWeap_79F9F0));
    installCall("FireWeap->79F9F0_2",      0x007AA84Fu,                    0x0079F9F0u,                reinterpret_cast<void*>(&Hook_FireWeap_79F9F0));
    installCall("FW->Nuggets(714170)",     0x00790EA8u,                    0x00714170u,                reinterpret_cast<void*>(&Hook_FW_Nuggets_714170));
    installCall("FW->sub_75A5D0",          0x00790ECCu,                    0x0075A5D0u,                reinterpret_cast<void*>(&Hook_FW_75A5D0));

    // AIStrategyMgr & GameEngine (RenderWait / FXParticles) X-Ray
    installCall("AIStrat->sub_89D720",     ra3::SITE_AIStrat_89D720,       ra3::FN_AIStrat_89D720,     reinterpret_cast<void*>(&Hook_AIStrat_89D720));
    installCall("AIStrat->sub_8D0300",     ra3::SITE_AIStrat_8D0300,       ra3::FN_AIStrat_8D0300,     reinterpret_cast<void*>(&Hook_AIStrat_8D0300));
    installCall("Eng->RenderWait(99F970)", ra3::SITE_Eng_RenderWait,       ra3::FN_Eng_RenderWait,     reinterpret_cast<void*>(&Hook_Eng_RenderWait));
    installCall("Eng->FXParticles(6D1B)",  ra3::SITE_Eng_FXParticles,      ra3::FN_Eng_FXParticles,    reinterpret_cast<void*>(&Hook_Eng_FXParticles));

    // AIUpdateInterface::update (0x007D9F10) — O(N^2) AIGroup thrashing fix (52x faster, bit-exact!)
    installCall("AIUpd->SquadOpt(70CAC0)", 0x007DA152u, 0x0070CAC0u, reinterpret_cast<void*>(&Hook_AIUpd_70CAC0));
    // Pathfind::isGoalCellPassable (0x0069D240) — Short-circuit 69C160 + early-exit 690680 (13x faster, bit-exact!)
    installCall("Path->69C160(ShortCut)",  0x0069D4C1u, 0x0069C160u, reinterpret_cast<void*>(&Hook_69C160_ShortCircuit));
    installCall("Path->690680(EarlyExit)", 0x0069D4FAu, 0x00690680u, reinterpret_cast<void*>(&Hook_690680_BoolOnly));

    // Phase 7A: Pure-positive Corona & Vanilla Deterministic Engine Optimizations
    installCall("7A9->FlagDiff(6EF5A0)",  0x007A9878u, 0x006EF5A0u, reinterpret_cast<void*>(&Hook_FlagDiff_6EF5A0));
    installCall("Locom->Pick(73ABC0)",    0x007DD065u, 0x0073ABC0u, reinterpret_cast<void*>(&Hook_LocomPick_73ABC0));
    installCall("NugEvt->Tpl(56E900)",    0x00726760u, 0x0056E900u, reinterpret_cast<void*>(&Hook_Nugget726740_FindTpl));
    installCall("NugEvt->Query(9977E0)",  0x007267E4u, 0x009977E0u, reinterpret_cast<void*>(&Hook_Nugget726740_Query));

    // Phase 8A (Direction 4): Zero-Alloc Implicit Per-Player QuadTree Broadphase & Target Wakeup
    installCall("Tgt->Find1(836A80)",     0x00837968u, 0x00836A80u, reinterpret_cast<void*>(&Hook_TgtFind_836A80));
    installCall("Tgt->Find2(836A80)",     0x008379B1u, 0x00836A80u, reinterpret_cast<void*>(&Hook_TgtFind_836A80));
    installCall("Tgt->Find3(836A80)",     0x008379D3u, 0x00836A80u, reinterpret_cast<void*>(&Hook_TgtFind_836A80));
    installCall("Tgt->SuppHeal(835770)",  0x008368C8u, 0x00835770u, reinterpret_cast<void*>(&Hook_TgtSupp_835770));
    installCall("Tgt->SuppAlt1(835930)",  0x00837A81u, 0x00835930u, reinterpret_cast<void*>(&Hook_TgtAlt_835930));
    installCall("Tgt->SuppAlt2(835930)",  0x00837B8Bu, 0x00835930u, reinterpret_cast<void*>(&Hook_TgtAlt_835930));

    // Phase 8B (Direction 3): 5-Core AIMicro_Sensor_8C6780 + Lock-Free AIStrat_Cent_89D590
    installCall("Micro->Sens(8C6780)",    0x008CDBA8u, 0x008C6780u, reinterpret_cast<void*>(&Hook_MicroSensor_8C6780));
    installCall("Micro->Query(9977E0)",   0x008C6AF5u, 0x009977E0u, reinterpret_cast<void*>(&Hook_MicroSensor_Query_8C6AF5));
    installCall("Strat0->Cent(89D590)",   0x008C9F90u, 0x0089D590u, reinterpret_cast<void*>(&Hook_StratCentroid_89D590));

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

    if (g_logFile) {
        fprintf(g_logFile, "[READY] Phase 4 (Deterministic Multi-Core%s%s) active! Waiting for frames...\n",
                g_verifyEnabled ? " + SHADOW-VERIFY" : "",
                g_xrayEnabled ? " + X-RAY" : "");
        fflush(g_logFile);
    }
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        HANDLE h = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_unloading.store(true);
        if (g_vehHandle) { RemoveVectoredExceptionHandler(g_vehHandle); g_vehHandle = nullptr; }
        g_pool.shutdown();
        restoreAllPatches();
        timeEndPeriod(1);
        if (g_logFile) { fclose(g_logFile); g_logFile = nullptr; }
        if (g_csvFile) { fclose(g_csvFile); g_csvFile = nullptr; }
    }
    return TRUE;
}
