#include "engine_core.h"
#include "shared_ai.h"
#include "profiler_xray.h"

namespace ra3revo {

namespace {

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
            fprintf(g_logFile, "[F8 MULTI-CORE] %s (%u worker threads)\n",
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
                OptRegistry::instance().clearAllCaches();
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
    OptRegistry::instance().onSimPhaseBoundary();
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
    OptRegistry::instance().onSimPhaseBoundary();
    int64_t t0 = qpcNow();
    g_origPartitionUpdate(self);
    refreshSpatialRelCache();
    recordSample(B_PARTITION, qpcNow() - t0);
}

void __fastcall Hook_ShroudUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origShroudUpdate(self);
    recordSample(B_SHROUD, qpcNow() - t0);
}

void __fastcall Hook_TheAIUpdate(void* self, void*) {
    ++g_updModStep;
    OptRegistry::instance().onSimPhaseBoundary();
    g_curPlayerSlot = 0;
    int64_t t0 = qpcNow();
    OptRegistry::instance().onTheAIUpdateBegin();
    g_origTheAIUpdate(self);
    OptRegistry::instance().onTheAIUpdateEnd();
    recordSample(B_THE_AI, qpcNow() - t0);
}

void __fastcall Hook_PathfindUpdate(void* self, void*) {
    ++g_updModStep;
    OptRegistry::instance().onSimPhaseBoundary();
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
    OptRegistry::instance().onSimPhaseBoundary();
    int64_t t0 = qpcNow();
    g_origScriptEngUpdate(self);
    recordSample(B_SCRIPT_ENG, qpcNow() - t0);
}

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

    auto hasFlag = [](const wchar_t* envName, const wchar_t* flagFile) -> bool {
        wchar_t envBuf[16]{};
        if (GetEnvironmentVariableW(envName, envBuf, 16) > 0 && envBuf[0] == L'1') return true;
        std::wstring fp = g_dllDir + L"\\" + flagFile;
        return GetFileAttributesW(fp.c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    if (hasFlag(L"RA3REVO_NO_MT", L"ra3revo_no_mt.flag"))             g_multiCoreEnabled.store(false);
    if (hasFlag(L"RA3REVO_NO_F7", L"ra3revo_no_f7.flag"))             g_pathUnlockEnabled.store(false);
    if (hasFlag(L"RA3REVO_VERIFY", L"ra3revo_verify.flag"))           g_verifyEnabled = true;
    if (hasFlag(L"RA3REVO_XRAY", L"ra3revo_xray.flag"))               g_xrayEnabled = true;
    if (hasFlag(L"RA3REVO_STRESS_TOGGLE", L"ra3revo_stress_toggle.flag")) g_stressToggle = true;
    if (hasFlag(L"RA3REVO_AUTO_ABV", L"ra3revo_auto_abv.flag")) {
        g_autoAbvEnabled = true;
        g_abvState = ABV_WAIT_SIM;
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

    PatchContext ctx{};
    // Core top-level engine lifecycle vtables
    ctx.installVtable("GameEngine::update(v1)",  ra3::VTSLOT_GameEngine_Update_1, ra3::FN_GameEngine_Update,   reinterpret_cast<void*>(&Hook_GameEngineUpdate), &g_origGameEngineUpdate);
    ctx.installVtable("GameEngine::update(v2)",  ra3::VTSLOT_GameEngine_Update_2, ra3::FN_GameEngine_Update,   reinterpret_cast<void*>(&Hook_GameEngineUpdate), &g_origGameEngineUpdate);
    ctx.installVtable("GameLogic::update(v1)",   ra3::VTSLOT_GameLogic_Update_1,  ra3::FN_GameLogic_Update,    reinterpret_cast<void*>(&Hook_GameLogicUpdate),  &g_origGameLogicUpdate);
    ctx.installVtable("GameLogic::update(v2)",   ra3::VTSLOT_GameLogic_Update_2,  ra3::FN_GameLogic_Update,    reinterpret_cast<void*>(&Hook_GameLogicUpdate),  &g_origGameLogicUpdate);
    ctx.installVtable("PartitionManager::upd",   ra3::VTSLOT_PartitionMgr_Update, ra3::FN_PartitionMgr_Update, reinterpret_cast<void*>(&Hook_PartitionUpdate),  &g_origPartitionUpdate);
    ctx.installVtable("ShroudManager::upd",      ra3::VTSLOT_ShroudMgr_Update,    ra3::FN_ShroudMgr_Update,    reinterpret_cast<void*>(&Hook_ShroudUpdate),     &g_origShroudUpdate);
    ctx.installVtable("TheAI::update",           ra3::VTSLOT_TheAI_Update,        ra3::FN_TheAI_Update,        reinterpret_cast<void*>(&Hook_TheAIUpdate),      &g_origTheAIUpdate);
    ctx.installVtable("PathfindSystem::update",  ra3::VTSLOT_Pathfind_Update,     ra3::FN_Pathfind_Update,     reinterpret_cast<void*>(&Hook_PathfindUpdate),   &g_origPathfindUpdate);
    ctx.installVtable("ScriptEngine::update",    ra3::VTSLOT_ScriptEngine_Update, ra3::FN_ScriptEngine_Update, reinterpret_cast<void*>(&Hook_ScriptEngineUpdate), &g_origScriptEngUpdate);

    // Install all registered deterministic optimization modules (`engine/src/opt_*.cpp`)
    OptRegistry::instance().installAll(ctx);

    // Install lightweight telemetry profiler hooks + optional deep X-Ray probes
    installProfilerHooks(ctx);
    if (g_xrayEnabled) {
        installXRayHooks(ctx);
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
} // namespace ra3revo

BOOL WINAPI DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        ra3revo::g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        HANDLE h = CreateThread(nullptr, 0, &ra3revo::InitThread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    } else if (reason == DLL_PROCESS_DETACH) {
        ra3revo::g_unloading.store(true);
        if (ra3revo::g_vehHandle) { RemoveVectoredExceptionHandler(ra3revo::g_vehHandle); ra3revo::g_vehHandle = nullptr; }
        ra3revo::g_pool.shutdown();
        ra3revo::restoreAllPatches();
        timeEndPeriod(1);
        if (ra3revo::g_logFile) { fclose(ra3revo::g_logFile); ra3revo::g_logFile = nullptr; }
        if (ra3revo::g_csvFile) { fclose(ra3revo::g_csvFile); ra3revo::g_csvFile = nullptr; }
    }
    return TRUE;
}
