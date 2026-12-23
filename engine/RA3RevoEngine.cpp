#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <intrin.h>
#include <emmintrin.h>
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
    // Full Player::update breakdown (exposing P2's 85.9ms spike!)
    B_PL_AIPLAYER_UPD,     // 0x82FAF0 (AIPlayer::update)
    B_PL_TEAMLIST1,        // 0x852FD0 (#1 on AIPlayer+0xC)
    B_PL_TEAMLIST2,        // 0x852FD0 (#2 on Player+0xA8)
    B_TEAM_UPDATE,         // 0x842D90 (inside TeamList)
    B_TEAM_MICROMGR,       // 0x8D98D0 (inside TeamList)
    B_PL_849940,           // 0x849940
    B_PL_859690,           // 0x859690
    B_PL_SHROUDSHARE,      // 0x83BEE0
    // Full AISkirmishPlayer & AIBuildMgr breakdown (exposing 35.8ms spike!)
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
    B_BLD_PLACESCAN,       // 0x8D5BB0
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
    "      AI.PrePass_MT (Wall)",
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

std::atomic<bool> g_unloading{false};
std::atomic<bool> g_affinityEnabled{true};
std::atomic<bool> g_affinityApplied{false};
std::atomic<bool> g_multiCoreEnabled{true};   // F8
std::atomic<bool> g_pathUnlockEnabled{true};  // F7 (full 16000 cells + Q2Cap 32, NO throttling!)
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

// ---------------------------------------------------------------------------
// Safe memory helpers & reversible patching
// ---------------------------------------------------------------------------
static bool safeReadPtr(uintptr_t addr, uintptr_t* out) {
    __try {
        *out = *reinterpret_cast<uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool safeReadU32(uintptr_t addr, uint32_t* out) {
    __try {
        *out = *reinterpret_cast<uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool safeWriteU32(uintptr_t addr, uint32_t val) {
    __try {
        *reinterpret_cast<uint32_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void safeReadPlayerName(uintptr_t player, char outBuf[32]) {
    outBuf[0] = '\0';
    __try {
        const char* p = *reinterpret_cast<const char**>(player + ra3::OFF_Player_NameAsciiPtr);
        if (!p) return;
        for (int i = 0; i < 31; ++i) {
            char c = p[i];
            if (c == '\0') { outBuf[i] = '\0'; return; }
            outBuf[i] = (c >= 32 && c < 127) ? c : '?';
        }
        outBuf[31] = '\0';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
    }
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
using FnU32_4         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnU32_6         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
using FnIntThiscall   = void(__thiscall*)(void*, int);
using FnPtrThiscall   = void(__thiscall*)(void*, void*);
using FnBoolThiscall  = uint8_t(__thiscall*)(void*);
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

bool g_runtimeHooksInstalled = false;

// ---------------------------------------------------------------------------
// Phase 2 Multi-Core Parallel AI Pre-Pass
// ---------------------------------------------------------------------------
void parallelAIPrePassTask(uint32_t idx, void* ctx) {
    auto* state = reinterpret_cast<PrePassState*>(ctx);
    void* ai = state->aiList[idx];
    if (!ai) return;

    int64_t t0 = qpcNow();
    __try {
        void* targetMgr = reinterpret_cast<uint8_t*>(ai) + ra3::OFF_SkirmishAI_TargetMgr;
        reinterpret_cast<FnPtrThiscall>(ra3::FN_AI_TargetMgr_8A2E40)(targetMgr, ai);
        state->ranTargetMgr[idx] = true;

        uint8_t disabled = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(ai) + ra3::OFF_SkirmishAI_Disabled);
        if (disabled == 0) {
            void* ownerPlayer = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(ai) + ra3::OFF_SkirmishAI_OwnerPlayer);
            if (ownerPlayer && !reinterpret_cast<FnBoolThiscall>(ra3::FN_Player_IsDefeated)(ownerPlayer)) {
                reinterpret_cast<FnVoidThiscall>(ra3::FN_AI_EnemyScan_8A9A00)(ai);
                state->ranEnemyScan[idx] = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        state->ranTargetMgr[idx] = false;
        state->ranEnemyScan[idx] = false;
    }
    int64_t dt = qpcNow() - t0;
    g_mtWorkerTotalTicks.fetch_add(dt, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(1, std::memory_order_relaxed);
}

void runParallelAIPrePass() {
    g_prePass.count = 0;
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) return;

    uintptr_t scriptEng = 0;
    if (safeReadPtr(ra3::PTR_TheScriptEngine, &scriptEng) && scriptEng) {
        if (reinterpret_cast<FnBoolThiscall>(ra3::FN_ScriptEngine_IsPaused)(reinterpret_cast<void*>(scriptEng))) {
            return;
        }
    }

    uintptr_t playerList = 0;
    if (!safeReadPtr(ra3::PTR_ThePlayerList, &playerList) || !playerList) return;

    uint32_t cnt = 0;
    for (int i = 0; i < 20; ++i) {
        uintptr_t pl = 0;
        if (!safeReadPtr(playerList + ra3::OFF_PlayerList_Players + i * 4, &pl) || !pl) continue;
        uintptr_t ai = 0;
        if (!safeReadPtr(pl + ra3::OFF_Player_SkirmishAI, &ai) || !ai) continue;
        g_prePass.aiList[cnt] = reinterpret_cast<void*>(ai);
        g_prePass.ranTargetMgr[cnt] = false;
        g_prePass.ranEnemyScan[cnt] = false;
        cnt++;
    }
    if (cnt < 2) return;

    g_prePass.count = cnt;
    g_mtDispatches.fetch_add(1, std::memory_order_relaxed);

    int64_t t0 = qpcNow();
    g_pool.parallelFor(cnt, &parallelAIPrePassTask, &g_prePass);
    recordSample(B_AI_PREPASS_MT_WALL, qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// Hook Wrappers
// ---------------------------------------------------------------------------
uint32_t __fastcall Hook_CallUpdateModule(void* mod, void*) {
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
    auto* base = reinterpret_cast<const uint8_t*>(team);
    if (base[ra3::OFF_Team_HasScriptConds] == 0) {
        g_teamFastSkipped++;
        return 0;
    }
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags));
    __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags + 16));
    __m128i any = _mm_or_si128(v0, v1);
    __m128i z = _mm_setzero_si128();
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(any, z)) == 0xFFFF) {
        g_teamFastSkipped++;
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

void __fastcall Hook_AIStrategyMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIStrategyMgrUpd(mgr, ai);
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
uint32_t __fastcall Hook_AIBuild_8D5BB0(void* self, void*, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_4>(ra3::FN_AIBuild_8D5BB0)(self, a1, a2, a3, a4);
    recordSample(B_BLD_PLACESCAN, qpcNow() - t0);
    return r;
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
    if (dCycles > 0) g_rdtscToMs = windowMs / static_cast<double>(dCycles);

    uint32_t curSimFrame = readSimFrame();
    uint32_t dSimFrames = (curSimFrame >= g_windowStartSimFrame) ? (curSimFrame - g_windowStartSimFrame) : 0;
    double renderFps = g_stats[B_GAME_ENGINE].calls / (windowMs / 1000.0);
    double simHz     = dSimFrames / (windowMs / 1000.0);

    uint32_t modCounts[4]{};
    readUpdateModuleCounts(modCounts);
    uint32_t totalMods = modCounts[0] + modCounts[1] + modCounts[2] + modCounts[3];

    int64_t mtWorkTicks = g_mtWorkerTotalTicks.exchange(0, std::memory_order_relaxed);
    uint32_t mtDisp     = g_mtDispatches.exchange(0, std::memory_order_relaxed);
    uint32_t mtItems    = g_mtItemsExecuted.exchange(0, std::memory_order_relaxed);

    g_reportIndex++;

    if (g_logFile) {
        fprintf(g_logFile,
                "\n================ [RA3Revo Phase2v2 #%u | %.2fs] ================\n"
                "RenderFPS: %5.1f | SimHz: %5.1f (frame=%u, +%u) | UpdMods: %u [%u/%u/%u/%u]\n"
                "Controls: [F7_PathUnlock=%s] [F8_MultiCore(%uW)=%s] [F9_Core0Aff=%s] | TeamSSE2Skip=%u/%u\n"
                "%-30s %7s %8s %8s %7s\n",
                g_reportIndex, windowMs / 1000.0,
                renderFps, simHz, curSimFrame, dSimFrames,
                totalMods, modCounts[0], modCounts[1], modCounts[2], modCounts[3],
                g_pathUnlockEnabled.load() ? "ON" : "OFF",
                g_pool.workerCount(), g_multiCoreEnabled.load() ? "ON" : "OFF",
                g_affinityEnabled.load() ? "ON" : "OFF",
                g_teamFastSkipped, g_teamFastSkipped + g_teamFullRan,
                "Subsystem", "Calls", "Avg(ms)", "Max(ms)", "%Wall");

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
            fprintf(g_logFile, "MT-Pool: disp=%u items=%u | Wall=%.2fms vs CoreCPU=%.2fms (%.2fx)\n",
                    mtDisp, mtItems, mtWallMs, mtCpuMs, speedup);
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
    for (int i = 0; i < 20; ++i) {
        g_playerStats[i].ticks = 0;
        g_playerStats[i].maxTicks = 0;
        g_playerStats[i].calls = 0;
    }
    std::memset(&g_pathQ, 0, sizeof(g_pathQ));
    g_teamFastSkipped = 0;
    g_teamFullRan = 0;
    g_windowStartQpc = nowQpc;
    g_windowStartRdtsc = nowRdtsc;
    g_windowStartSimFrame = curSimFrame;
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
    }
    f7WasDown = f7Down;

    static bool f8WasDown = false;
    bool f8Down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (f8Down && !f8WasDown) {
        bool next = !g_multiCoreEnabled.load();
        g_multiCoreEnabled.store(next);
        if (g_logFile) {
            fprintf(g_logFile, "[F8 MULTI-CORE] %s (%u Zen4 worker threads)\n",
                    next ? "ENABLED" : "DISABLED", g_pool.workerCount());
            fflush(g_logFile);
        }
    }
    f8WasDown = f8Down;

    static bool f9WasDown = false;
    bool f9Down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (f9Down && !f9WasDown) {
        bool next = !g_affinityEnabled.load();
        g_affinityEnabled.store(next);
        applyThreadAffinity(next);
    }
    f9WasDown = f9Down;

    int64_t t0 = qpcNow();
    g_origGameEngineUpdate(self);
    int64_t t1 = qpcNow();
    recordSample(B_GAME_ENGINE, t1 - t0);

    uint64_t r1 = rdtscNow();
    if (g_windowStartQpc == 0) {
        g_windowStartQpc = t1;
        g_windowStartRdtsc = r1;
        g_windowStartSimFrame = readSimFrame();
    } else {
        flushProfilerReport(t1, r1);
    }
}

void __fastcall Hook_GameLogicUpdate(void* self, void*, int phase) {
    int64_t t0 = qpcNow();
    g_origGameLogicUpdate(self, phase);
    int64_t dt = qpcNow() - t0;
    recordSample(B_LOGIC_TOTAL, dt);
    if (phase >= 1 && phase <= 5) {
        recordSample(static_cast<BucketId>(B_LOGIC_P1 + (phase - 1)), dt);
    }
}

void __fastcall Hook_PartitionUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origPartitionUpdate(self);
    recordSample(B_PARTITION, qpcNow() - t0);
}

void __fastcall Hook_CollisionUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origCollisionUpdate(self);
    recordSample(B_COLLISION, qpcNow() - t0);
}

void __fastcall Hook_ShroudUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origShroudUpdate(self);
    recordSample(B_SHROUD, qpcNow() - t0);
}

void __fastcall Hook_TheAIUpdate(void* self, void*) {
    g_curPlayerSlot = 0;
    int64_t t0 = qpcNow();
    runParallelAIPrePass();
    g_origTheAIUpdate(self);
    g_prePass.count = 0;
    recordSample(B_THE_AI, qpcNow() - t0);
}

void __fastcall Hook_PathfindUpdate(void* self, void*) {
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
        fprintf(g_logFile, " RA3RevoEngine Phase 2 v2 - Target#1 Deep X-Ray + SSE2 + 6-Core\n");
        fprintf(g_logFile, " Hotkeys: [F7] Pathfind Unlock (16000 cells, Repath 32 - NO NERF)\n");
        fprintf(g_logFile, "          [F8] Multi-Core Worker Pool (6 Zen4 Physical Cores)\n");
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

    g_pool.start(6);
    if (g_logFile) {
        fprintf(g_logFile, "[POOL] Started %u Zen4 physical-core worker threads\n", g_pool.workerCount());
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
    {
        bool ok = patchJmpSiteE9(ra3::SITE_Player_ShroudShare_Jmp, ra3::FN_Player_ShroudShare, reinterpret_cast<void*>(&Hook_Player_ShroudShare));
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] TailJmp  %-23s site=0x%08X -> %s\n",
                    "Player->ShroudShare", static_cast<unsigned>(ra3::SITE_Player_ShroudShare_Jmp), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    }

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
    installCall("AIBuild->sub_88DFA0",     ra3::SITE_AIBuild_88DFA0,       ra3::FN_AIBuild_88DFA0,     reinterpret_cast<void*>(&Hook_AIBuild_88DFA0));
    installCall("AIBuild->sub_8C5490",     ra3::SITE_AIBuild_8C5490,       ra3::FN_AIBuild_8C5490,     reinterpret_cast<void*>(&Hook_AIBuild_8C5490));
    installCall("AIBuild->PlaceScan",      ra3::SITE_AIBuild_8D5BB0,       ra3::FN_AIBuild_8D5BB0,     reinterpret_cast<void*>(&Hook_AIBuild_8D5BB0));

    if (g_logFile) {
        fprintf(g_logFile, "[READY] Phase 2 v2 active! Waiting for frames...\n");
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
        g_pool.shutdown();
        restoreAllPatches();
        timeEndPeriod(1);
        if (g_logFile) { fclose(g_logFile); g_logFile = nullptr; }
        if (g_csvFile) { fclose(g_csvFile); g_csvFile = nullptr; }
    }
    return TRUE;
}
