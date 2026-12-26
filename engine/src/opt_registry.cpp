#include "engine_core.h"

#include <algorithm>

namespace ra3revo {

bool PatchContext::installVtableRaw(const char* name, uintptr_t slot, uintptr_t expectedFn,
                                    void* hookFn, uintptr_t* outOrig) {
    uintptr_t orig = 0;
    bool ok = patchVtableSlot(slot, expectedFn, reinterpret_cast<uintptr_t>(hookFn), &orig);
    if (ok && outOrig) *outOrig = orig;
    if (g_logFile) {
        fprintf(g_logFile, "[HOOK] Static  %-24s slot=0x%08X -> %s\n",
                name, static_cast<unsigned>(slot), ok ? "OK" : "SKIPPED");
        fflush(g_logFile);
    }
    return ok;
}

bool PatchContext::installCall(const char* name, uintptr_t callSite, uintptr_t expectedTarget, void* hookFn) {
    bool ok = patchCallSiteE8(callSite, expectedTarget, hookFn);
    if (g_logFile) {
        fprintf(g_logFile, "[HOOK] CallSite %-23s site=0x%08X -> %s\n",
                name, static_cast<unsigned>(callSite), ok ? "OK" : "SKIPPED");
        fflush(g_logFile);
    }
    return ok;
}

bool PatchContext::installBytes(const char* name, uintptr_t addr,
                                const uint8_t* expectedOrig, const uint8_t* newBytes, size_t len) {
    bool ok = applyBytesPatch(addr, expectedOrig, newBytes, len);
    if (g_logFile) {
        fprintf(g_logFile, "[HOOK] Bytes   %-24s addr=0x%08X (%uB) -> %s\n",
                name, static_cast<unsigned>(addr), static_cast<unsigned>(len), ok ? "OK" : "SKIPPED");
        fflush(g_logFile);
    }
    return ok;
}

OptRegistry& OptRegistry::instance() {
    static OptRegistry s_inst;
    return s_inst;
}

void OptRegistry::registerModule(const OptModuleDesc* desc) {
    if (!desc || m_count >= MAX_MODULES) return;
    m_modules[m_count++] = desc;
    m_sorted = false;
}

void OptRegistry::ensureSorted() {
    if (m_sorted) return;
    std::stable_sort(m_modules, m_modules + m_count,
                     [](const OptModuleDesc* a, const OptModuleDesc* b) {
                         return a->priority < b->priority;
                     });
    m_sorted = true;
}

void OptRegistry::installAll(PatchContext& ctx) {
    ensureSorted();
    if (g_logFile) {
        fprintf(g_logFile, "[REG] Installing %u registered optimization modules...\n",
                static_cast<unsigned>(m_count));
        fflush(g_logFile);
    }
    for (size_t i = 0; i < m_count; ++i) {
        const OptModuleDesc* m = m_modules[i];
        if (!m || !m->install) continue;
        bool ok = m->install(ctx);
        if (g_logFile) {
            fprintf(g_logFile, "[REG] Module   %-24s prio=%d -> %s\n",
                    m->name ? m->name : "<unnamed>", m->priority, ok ? "OK" : "PARTIAL/FAILED");
            fflush(g_logFile);
        }
    }
}

void OptRegistry::clearAllCaches() {
    ensureSorted();
    for (size_t i = 0; i < m_count; ++i) {
        if (m_modules[i] && m_modules[i]->clearCaches) {
            m_modules[i]->clearCaches();
        }
    }
}

void OptRegistry::onSimPhaseBoundary() {
    ensureSorted();
    for (size_t i = 0; i < m_count; ++i) {
        if (m_modules[i] && m_modules[i]->onSimPhaseBoundary) {
            m_modules[i]->onSimPhaseBoundary();
        }
    }
}

void OptRegistry::onTheAIUpdateBegin() {
    ensureSorted();
    for (size_t i = 0; i < m_count; ++i) {
        if (m_modules[i] && m_modules[i]->onTheAIUpdateBegin) {
            m_modules[i]->onTheAIUpdateBegin();
        }
    }
}

void OptRegistry::onTheAIUpdateEnd() {
    ensureSorted();
    for (size_t i = 0; i < m_count; ++i) {
        if (m_modules[i] && m_modules[i]->onTheAIUpdateEnd) {
            m_modules[i]->onTheAIUpdateEnd();
        }
    }
}

} // namespace ra3revo
