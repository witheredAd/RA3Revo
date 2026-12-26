#include "engine_core.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "synchronization.lib")

namespace ra3revo {

// ---------------------------------------------------------------------------
// Timers & Global State Definitions
// ---------------------------------------------------------------------------
LARGE_INTEGER g_qpcFreq{};
double g_qpcToMs = 0.0;
double g_rdtscToMs = 0.0;

const char* const kBucketNames[B_COUNT] = {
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

BucketStats g_stats[B_COUNT]{};

const char* const kOptFuncNames[OF_COUNT] = {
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

OptFuncStat g_optFuncWin[OF_COUNT]{};
OptFuncStat g_optFuncCum[OF_COUNT]{};
uint64_t g_cumRdtscCycles = 0;
double   g_cumWallMs      = 0.0;

ModVtableStat g_modStats[MOD_HT_SIZE]{};
ModVtableStat g_collModStats[MOD_HT_SIZE]{};
PlayerStat g_playerStats[20]{};
int g_curPlayerSlot = 0;
PathQueueTelemetry g_pathQ{};
CollTelemetry g_collTel{};
PrePassState g_prePass{};

const char* const kAiuNames[AIU_COUNT] = {
    "7560C0", "7558B0", "837E90(TgtH)", "4E8BF0", "830320",
    "7A9870(Loc)", "73AEA0", "7215B0", "70CAC0(Grp)", "69D240(Pass)",
    "69C160", "690680", "S1:8A71E0", "S1:8D3D50", "S1:8C95A0", "S1:8D0390",
    "S1:8C9290", "S1:8BE330", "S1:Vfn2C",
    "7A9:FlagDiff", "7A9:SMUpd", "7A9:Vfn2A0",
    "WS:Turret", "WS:7768A0", "WS:TgtChk", "WS:BestWeap", "WS:78B5F0", "WS:CanFire"
};
uint64_t g_aiuCycles[AIU_COUNT]{};
uint32_t g_aiuCalls[AIU_COUNT]{};

ra3::WorkerPool g_pool;
std::atomic<int64_t>  g_mtWorkerTotalTicks{0};
std::atomic<uint32_t> g_mtDispatches{0};
std::atomic<uint32_t> g_mtItemsExecuted{0};

std::atomic<bool> g_unloading{false};
std::atomic<bool> g_affinityEnabled{false};
std::atomic<bool> g_affinityApplied{false};
std::atomic<bool> g_multiCoreEnabled{true};
std::atomic<bool> g_pathUnlockEnabled{true};
bool g_pathUnlockApplied = false;
uint32_t g_origMaxCellsPerFrame = 0;
bool g_savedOrigMaxCells = false;

bool g_verifyEnabled  = false;
bool g_xrayEnabled    = false;
bool g_stressToggle   = false;
bool g_autoAbvEnabled = false;
uint32_t g_autoAbvSec = 20;
HWND g_gameHwnd       = nullptr;
double g_lastRenderFps = 0.0;
PVOID g_vehHandle     = nullptr;
DWORD g_mainThreadId  = 0;
HMODULE g_selfModule  = nullptr;
FILE* g_logFile       = nullptr;
FILE* g_csvFile       = nullptr;
std::wstring g_dllDir;
bool g_runtimeHooksInstalled = false;
uint32_t g_updModStep        = 1u;
uint32_t g_lastTheAiSnapObjs = 0u;
uint32_t g_lastDetCheckFrame = 0u;
thread_local int g_inSafeProbe = 0;

uint32_t g_collJobCount = 0;
uint32_t g_objMetaCount = 0;
std::atomic<uint64_t> g_aiCollFilteredOut{0};
std::atomic<uint64_t> g_aiCollSpecSkipped{0};
std::atomic<uint64_t> g_aiCollFlag1A9Skip{0};
std::atomic<uint64_t> g_aiCollDirectRan{0};
std::atomic<uint64_t> g_aiCollDispatched{0};
std::atomic<uint64_t> g_aiCollDirtyFallback{0};
std::atomic<uint64_t> g_crushFilteredOut{0};
std::atomic<uint64_t> g_aiMode1Reasons[5]{};
uint64_t g_dirtySrc[4]{};
uint64_t g_dir786BlockCnt[7]{};
uint64_t g_s3CrushRan = 0;
uint64_t g_s3NonCrushRan = 0;
uint64_t g_s3B4InlineRan = 0;
uint64_t g_s3OtherModCalls = 0;
uintptr_t g_s3HotOtherFn = 0;
uint64_t g_b56PassCacheHit = 0;

uint32_t g_teamFastSkipped = 0;
uint32_t g_teamFullRan = 0;
uint64_t g_squad70CAC0FastHits = 0;
uint64_t g_squad70CAC0FullRuns = 0;
uint64_t g_p69C160ShortCut = 0;
uint64_t g_stratTgtSearches = 0;
uint64_t g_stratTgtMtDisps = 0;
uint64_t g_pwrAdvHits = 0;
uint64_t g_pwrAdvMisses = 0;
uint64_t g_hasObjCalls = 0;
uint64_t g_hasObjMemoHits = 0;
uint64_t g_bgMemoHits = 0;
uint64_t g_bgMemoMisses = 0;
uint64_t g_nugEvtRawTested = 0;
uint64_t g_nugEvtPassed = 0;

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

uint64_t g_verifyChecks       = 0;
uint64_t g_verifyMismatches   = 0;
uint64_t g_verifyBenign470    = 0;
uint64_t g_verifyAiSkipChk    = 0;
uint64_t g_verifyDir786Chk    = 0;
uint64_t g_verifyCrushChk     = 0;
uint64_t g_verifySquadChk     = 0;
uint64_t g_verifyTeamChk      = 0;
uint64_t g_verifyS1Chk        = 0;
uint64_t g_verify690680Chk    = 0;
uint64_t g_verify69C160Chk    = 0;
uint64_t g_verifyB4FastChk    = 0;
uint64_t g_verifyStratTgtChk  = 0;
uint64_t g_verifyBldScoreChk  = 0;
uint64_t g_verifyPwrAdvChk    = 0;
uint64_t g_verifyHasObjChk    = 0;
uint64_t g_verifyBldGridChk   = 0;
uint64_t g_verifyFlagDiffChk  = 0;
uint64_t g_verifyLocomChk     = 0;
uint64_t g_verifyNugEvtChk    = 0;
uint64_t g_verifyTgtFindChk   = 0;
uint64_t g_verifyTgtSuppChk   = 0;
uint64_t g_verifyMicroSensChk = 0;
uint64_t g_verifyStratCentChk = 0;
uint32_t g_verifyMismatchLogs = 0;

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
FnHeurEval     g_origPwrAdv89AE70      = nullptr;
FnHeurEval     g_origHasObj89B9F0      = nullptr;
FnU32_0        g_origWeaponSetUpd      = nullptr;
FnVoidThiscall g_origStrat8C8E60       = nullptr;
FnObjCollTest  g_origObjCollTest       = nullptr;
FnObjOnCollide g_origObjOnCollide      = nullptr;

void resetOptFuncCum() {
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

void resetVerifyCounters() {
    g_verifyChecks       = 0;
    g_verifyMismatches   = 0;
    g_verifyBenign470    = 0;
    g_verifyAiSkipChk    = 0;
    g_verifyDir786Chk    = 0;
    g_verifyCrushChk     = 0;
    g_verifySquadChk     = 0;
    g_verifyTeamChk      = 0;
    g_verifyS1Chk        = 0;
    g_verify690680Chk    = 0;
    g_verify69C160Chk    = 0;
    g_verifyB4FastChk    = 0;
    g_verifyStratTgtChk  = 0;
    g_verifyBldScoreChk  = 0;
    g_verifyPwrAdvChk    = 0;
    g_verifyHasObjChk    = 0;
    g_verifyBldGridChk   = 0;
    g_verifyFlagDiffChk  = 0;
    g_verifyLocomChk     = 0;
    g_verifyNugEvtChk    = 0;
    g_verifyTgtFindChk   = 0;
    g_verifyTgtSuppChk   = 0;
    g_verifyMicroSensChk = 0;
    g_verifyStratCentChk = 0;
    g_verifyMismatchLogs = 0;
}

void clearAllRuntimeCaches() {
    OptRegistry::instance().clearAllCaches();
    g_lastTheAiSnapObjs = 0u;
    resetOptFuncCum();
}

// ---------------------------------------------------------------------------
// Audio / Window Helpers
// ---------------------------------------------------------------------------
namespace {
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

BOOL CALLBACK EnumGameHwndProc(HWND hwnd, LPARAM lParam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
        *reinterpret_cast<HWND*>(lParam) = hwnd;
        return FALSE;
    }
    return TRUE;
}

std::atomic<bool> g_crashLogged{false};

struct BytePatch {
    uintptr_t addr = 0;
    uint8_t orig[16]{};
    size_t len = 0;
    bool active = false;
};

std::vector<BytePatch> g_bytePatches;
std::mutex g_patchMutex;
} // namespace

void playToneAsync(uint32_t f1, uint32_t d1, uint32_t f2, uint32_t d2, uint32_t f3, uint32_t d3) {
    if (g_stressToggle) return;
    auto* a = new ToneArgs{f1, d1, f2, d2, f3, d3};
    HANDLE h = CreateThread(nullptr, 0, &ToneThreadProc, a, 0, nullptr);
    if (h) CloseHandle(h);
    else delete a;
}

HWND getGameMainHwnd() {
    if (g_gameHwnd && IsWindow(g_gameHwnd)) return g_gameHwnd;
    g_gameHwnd = nullptr;
    EnumWindows(&EnumGameHwndProc, reinterpret_cast<LPARAM>(&g_gameHwnd));
    return g_gameHwnd;
}

// ---------------------------------------------------------------------------
// Crash Diagnostic VEH Handler
// ---------------------------------------------------------------------------
LONG CALLBACK CrashVehHandler(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (g_inSafeProbe > 0) return EXCEPTION_CONTINUE_SEARCH;

    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_PRIV_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW &&
        code != 0xC0000409u) {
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
// Safe Memory Helpers & Reversible Patching
// ---------------------------------------------------------------------------
bool safeReadPtr(uintptr_t addr, uintptr_t* out) {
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

bool safeReadU32(uintptr_t addr, uint32_t* out) {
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

bool safeWriteU32(uintptr_t addr, uint32_t val) {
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

void safeReadPlayerName(uintptr_t player, char outBuf[32]) {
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

static bool patchRel32Opcode(uintptr_t siteAddr, uint8_t opcode, uintptr_t expectedTarget, void* hookFn) {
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
// F7 Pathfinding Throttle Unlock & F9 Thread Affinity
// ---------------------------------------------------------------------------
void applyPathfindUnlock(bool enable, bool logChange) {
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

} // namespace ra3revo
