// P130 - PK points, LOG-ONLY first stage (UNTESTED, not compiled).
// Shadow PK points per character name: +kill on free-battle player kill, -1 per DecayMinutes of ONLINE time,
// persisted to ConfigSet\pk_points_<exe>.txt (name=points). NO gameplay change, NO packets sent. Mode is always log-only.
// Hooks: shared P73 user tick (P130_OnUserTick), P73 conn flag (P130_OnConnFlag),
// death point 0x004CB5D8 owned by P44 (needs [P44_ExchangeIntegrity] DeathCancelExchange=1; P44 stub calls P130_OnDeath).
// Stage 3: P131_PkNameSync reads the shadow map and receives change/enter events via
// P130_PkSetCallbacks / P130_PkForEach (declared in Patches.h); P130 itself stays log-only.
#include "Patches.h"
#include "../SrvApi.h"
#include "../Hook.h"
#include "../Log.h"
#include "../Config.h"
#include <map>
#include <string>
#include <vector>
#include <utility>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <string.h>

namespace
{
    const wchar_t* kSec = L"P130_PkPointsLog";
    constexpr int kSlots = 0x226;
    constexpr int kOffBattle = 0x3E8D2;     // bit1 duel, bit2 free battle, bit4 war (see hostile-target-guard-p92.md)
    constexpr int kOffUserIdx = 0x174;

    volatile LONG g_enabled = 0;
    int  g_decayMin = 6;
    int  g_ptKill = 10;
    int  g_ptEnemy = 5;
    bool g_logTicks = false;

    struct Slot { char name[24]; int secs; DWORD last; };
    Slot g_slot[kSlots];
    std::map<std::string, int>* g_pts = nullptr;
    CRITICAL_SECTION g_cs;
    bool g_csReady = false;
    bool g_dirty = false;
    DWORD g_lastSave = 0;
    wchar_t g_file[MAX_PATH] = L"";

    void LoadFile()
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, g_file, L"r") != 0 || !f) { return; }
        char line[128];
        while (fgets(line, sizeof(line), f))
        {
            char* eq = strchr(line, '=');
            if (!eq) { continue; }
            *eq = 0;
            (*g_pts)[line] = atoi(eq + 1);
        }
        fclose(f);
    }
    void SaveFileLocked()
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, g_file, L"w") != 0 || !f) { return; }
        for (std::map<std::string, int>::const_iterator it = g_pts->begin(); it != g_pts->end(); ++it)
        {
            if (it->second > 0) { fprintf(f, "%s=%d\n", it->first.c_str(), it->second); }
        }
        fclose(f);
        g_dirty = false;
    }
    void CopyName(char* dst, const BYTE* user)
    {
        memcpy(dst, user + Srv::kOffCharName, 20);
        dst[20] = 0;
    }

    // P131 (stage 3, name colours) hooks in here: change/enter events, read API.
    PFN_P130_PkChange g_onChange = nullptr;
    PFN_P130_PkEnter  g_onEnter  = nullptr;
}

extern "C" void __stdcall P130_PkSetCallbacks(PFN_P130_PkChange onChange, PFN_P130_PkEnter onEnter)
{
    g_onChange = onChange;
    g_onEnter = onEnter;
}

extern "C" int __stdcall P130_PkActive()
{
    return (int)g_enabled;
}

extern "C" int __stdcall P130_PkQuery(const char* name)
{
    if (!name || !g_csReady || !g_pts) { return 0; }
    EnterCriticalSection(&g_cs);
    int v = 0;
    std::map<std::string, int>::const_iterator it = g_pts->find(name);
    if (it != g_pts->end()) { v = it->second; }
    LeaveCriticalSection(&g_cs);
    return v;
}

// Snapshot under the lock, invoke the visitor AFTER it (send code may be slow).
extern "C" int __stdcall P130_PkForEach(PFN_P130_PkVisit cb, void* ctx)
{
    if (!cb || !g_csReady || !g_pts) { return 0; }
    std::vector<std::pair<std::string, int> > snap;
    EnterCriticalSection(&g_cs);
    snap.reserve(g_pts->size());
    for (std::map<std::string, int>::const_iterator it = g_pts->begin(); it != g_pts->end(); ++it)
    {
        snap.push_back(*it);
    }
    LeaveCriticalSection(&g_cs);
    for (size_t i = 0; i < snap.size(); ++i)
    {
        cb(snap[i].first.c_str(), snap[i].second, ctx);
    }
    return (int)snap.size();
}

extern "C" void __stdcall P130_OnConnFlag(int slot, int flag)
{
    (void)flag;
    if (!g_enabled || slot < 0 || slot >= kSlots) { return; }
    EnterCriticalSection(&g_cs);
    memset(&g_slot[slot], 0, sizeof(g_slot[slot]));
    LeaveCriticalSection(&g_cs);
}

extern "C" void __stdcall P130_OnUserTick(void* mgr, int userNum, BYTE* user)
{
    if (!g_enabled || !user || userNum < 0 || userNum >= kSlots) { return; }
    bool held = false;
    bool entered = false;      // fresh login / slot reuse: P131 wants a full sync to this user
    int  changedTo = -1;       // decay moved points: P131 wants a broadcast
    char nm[24] = "";
    __try
    {
        if (*(const DWORD*)(user + Srv::kOffOnlineState) != 1) { return; }   // offline time does not count
        CopyName(nm, user);
        if (!nm[0]) { return; }
        const DWORD now = GetTickCount();
        EnterCriticalSection(&g_cs); held = true;
        Slot& s = g_slot[userNum];
        if (strcmp(s.name, nm) != 0 || s.last == 0)
        {
            strcpy_s(s.name, nm); s.secs = 0; s.last = now;
            entered = true;
        }
        else
        {
            DWORD el = (now - s.last) / 1000;
            if (el > 0)
            {
                s.last += el * 1000;
                if (el > 5) { el = 5; }     // do not credit gaps (stalled tick)
                s.secs += (int)el;
                if (g_decayMin > 0 && s.secs >= g_decayMin * 60)
                {
                    s.secs -= g_decayMin * 60;
                    int& p = (*g_pts)[nm];
                    if (p > 0)
                    {
                        const int before = p; p--; g_dirty = true; changedTo = p;
                        Log::Line(L"P130 PK DECAY (log-only, shadow) char=%hs slot=%d %d -> %d", nm, userNum, before, p);
                    }
                }
            }
        }
        if (g_dirty && now - g_lastSave > 60000) { g_lastSave = now; SaveFileLocked(); }
        LeaveCriticalSection(&g_cs); held = false;
        // P131 notifications OUTSIDE the critical section (send code may block).
        if (entered && g_onEnter) { g_onEnter(mgr, userNum, nm); }
        if (changedTo >= 0 && g_onChange) { g_onChange(mgr, nm, changedTo); }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        // never let log-only code crash the game server
        if (held) { LeaveCriticalSection(&g_cs); }
    }
}

// Called from the P44 death stub (site 0x004CB5D8) with the caller frame EBP of SendCharDead (sub_4CB480).
extern "C" void __stdcall P130_OnDeath(BYTE* ebp)
{
    if (!g_enabled || !ebp) { return; }
    __try
    {
        const int victim = *(const short*)(ebp + 0x08);
        const int killer = *(const short*)(ebp + 0x10);
        void* mgr = *(void* const*)(ebp - 0x464);
        BYTE* vu = *(BYTE* const*)(ebp - 0x438);
        char vn[24] = "?";
        if (vu) { CopyName(vn, vu); }
        typedef BYTE* (__fastcall *PFN_GetUser)(void* self, void* edx, int userNum);
        BYTE* ku = nullptr;
        if (killer >= 0 && killer < kSlots && mgr) { ku = ((PFN_GetUser)Srv::kGetUser)(mgr, nullptr, killer); }
        const bool kLive = ku && *(const DWORD*)(ku + Srv::kOffOnlineState) == 1;
        if (!kLive || killer == victim)
        {
            Log::Line(L"P130 DEATH victim=%d(%hs) killerId=%d killerIsLivePlayer=0 -> NO PK (monster/self/none)", victim, vn, killer);
            return;
        }
        char kn[24]; CopyName(kn, ku);
        const BYTE mode = *(const BYTE*)(ku + kOffBattle);
        const bool duel = (mode & 1) != 0, freeb = (mode & 2) != 0, war = (mode & 4) != 0;
        if (duel || war)
        {
            Log::Line(L"P130 DEATH victim=%d(%hs) killer=%d(%hs) mode=0x%02X -> EXCLUDED (%hs), no points", victim, vn, killer, kn, mode, duel ? "duel" : "war");
            return;
        }
        if (!freeb)
        {
            Log::Line(L"P130 DEATH victim=%d(%hs) killer=%d(%hs) mode=0x%02X -> NOT COUNTED (killer not in free battle; killerId may be a monster index that collides with a player slot)", victim, vn, killer, kn, mode);
            return;
        }
        // enemy-list (+5) is not implemented in this stage: always g_ptKill
        EnterCriticalSection(&g_cs);
        int& p = (*g_pts)[kn];
        const int before = p; p += g_ptKill; g_dirty = true;
        const int after = p;
        LeaveCriticalSection(&g_cs);
        Log::Line(L"P130 DEATH victim=%d(%hs) killer=%d(%hs) mode=0x%02X -> PK +%d (log-only, shadow) %d -> %d", victim, vn, killer, kn, mode, g_ptKill, before, after);
        if (g_onChange) { g_onChange(mgr, kn, after); }   // P131: outside the critical section
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        Log::Line(L"P130 DEATH: exception caught (log-only, ignored)");
    }
}

PatchResult P130_PkPointsLog()
{
    InterlockedExchange(&g_enabled, 0);
    if (!Config::GetBool(kSec, L"Enabled", true)) { return PatchResult::Disabled; }
    g_decayMin = Config::GetInt(kSec, L"DecayMinutes", 6);
    g_ptKill   = Config::GetInt(kSec, L"PointsPerKill", 10);
    g_ptEnemy  = Config::GetInt(kSec, L"PointsEnemyKill", 5);
    (void)g_ptEnemy;
    if (!g_csReady) { InitializeCriticalSection(&g_cs); g_csReady = true; }
    if (!g_pts) { g_pts = new std::map<std::string, int>(); }
    memset(g_slot, 0, sizeof(g_slot));
    wchar_t exe[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* base = wcsrchr(exe, L'\\'); base = base ? base + 1 : exe;
    wchar_t stem[64]; wcsncpy_s(stem, base, _TRUNCATE);
    wchar_t* dot = wcsrchr(stem, L'.'); if (dot) { *dot = 0; }
    _snwprintf_s(g_file, MAX_PATH, _TRUNCATE, L"%sConfigSet\\pk_points_%s.txt", Config::BaseDir(), stem);
    LoadFile();
    if (!P73_UserTickInstall())
    {
        Log::Line(L"    P130: [ERROR] shared UserTick 0x526CEB not installed - decay not running, patch off");
        return PatchResult::Mismatch;
    }
    if (*(const BYTE*)0x004CB5D8 != 0xE9)
    {
        Log::Line(L"    P130: [WARN] death site 0x004CB5D8 has no P44 jmp (DeathCancelExchange=0 or P44 off) - kills will NOT be logged, decay only");
    }
    InterlockedExchange(&g_enabled, 1);
    Log::Line(L"    P130: PK points LOG-ONLY (no gameplay change): kill +%d, decay -1/%d min online, file %s", g_ptKill, g_decayMin, g_file);
    return PatchResult::Applied;
}
