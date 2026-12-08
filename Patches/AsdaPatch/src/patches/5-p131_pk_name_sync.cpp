// P131 - PK stage 3: send PK points to clients so the client colours names (UNTESTED, not compiled).
// Rules doc: Docs/GameServer/PK-SYSTEM-RULES.md (stage 3: packet + client name colours;
// white 0..29, red 30..99, black 100+). Points source is the P130 shadow map (log-only stage 2).
// This patch installs NO hooks: it registers callbacks with P130 (P130_PkSetCallbacks) and sends
// packets from them:
//   - login / slot reuse (P130_PkEnterCb): full sync of every char with points > 0 to that user;
//   - points change (P130_PkChangeCb): broadcast to all online in-game users, but ONLY when the
//     colour band changed (decay inside the same band would spam every player every DecayMinutes).
// Packet: opcode 6562 (0x19A2, unused by the stock protocol; old clients drop it in their audit log).
//   body: WORD count, then count records of 24 bytes: char[20] name cp1251, int16 points, int16 reserved(0).
//   Frame limit is 700 (OpLen::kFrameMax): 2 + 25*24 = 602 with the default 25 records/packet.
// Config (patches.ini, section [P131_PkNameSync]):
//   Enabled=1            master switch
//   Mode=0               0 = log only (default, nothing is sent), 1 = actually send packets
//   MaxRecordsPerPacket=25
//   RuntimeLog=1         [pk131] lines in PatchLog
#include "Patches.h"
#include "../SrvApi.h"
#include "../Log.h"
#include "../Config.h"
#include <map>
#include <string>
#include <vector>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

namespace
{
    const wchar_t* kSec = L"P131_PkNameSync";
    constexpr WORD kOpPkSync = 6562;          // 0x19A2
    constexpr int  kRecSize  = 24;            // char[20] + int16 + int16
    constexpr int  kRecMax   = 28;            // 2 + 28*24 = 674 <= 700 frame limit

    typedef int   (__cdecl    *FnIsValidUserIdx)(short idx);
    typedef BYTE* (__thiscall *FnGetUser)(void* mgr, short idx);
    typedef int   (__thiscall *FnGetUserIdxAt)(void* mgr, int i);
    typedef char  (__thiscall *FnIsUserInGame)(void* mgr, short idx);
    typedef int   (__thiscall *FnSendPacket)(void* net, short op, short len, short idx,
                                             void* body, short a6, int a7);

    const FnIsValidUserIdx SrvIsValidUserIdx = (FnIsValidUserIdx)Srv::kIsValidUserIdx;
    const FnGetUser        SrvGetUser        = (FnGetUser)Srv::kGetUser;
    const FnGetUserIdxAt   SrvGetUserIdxAt   = (FnGetUserIdxAt)Srv::kGetUserIdxAt;
    const FnIsUserInGame   SrvIsUserInGame   = (FnIsUserInGame)Srv::kIsUserInGame;
    const FnSendPacket     SrvSendPacket     = (FnSendPacket)Srv::kSendPacket;

    volatile LONG g_enabled = 0;
    int  g_mode     = 0;                       // 0 log only, 1 send
    int  g_maxRec   = 25;
    bool g_rtLog    = true;

    CRITICAL_SECTION g_logLock;
    bool g_logLockReady = false;

    // Last band broadcast per char (0 white, 1 red, 2 black); suppresses decay spam inside a band.
    // Packet handlers can run on several threads (p13 note) -> own critical section.
    std::map<std::string, int> g_sentBand;
    CRITICAL_SECTION g_bandLock;
    bool g_bandLockReady = false;

    int BandOf(int points);   // fwd

    void __stdcall CollectPositive(const char* name, int points, void* ctx)
    {
        if (points > 0 && name && name[0])
        {
            ((std::vector<std::pair<std::string, int> >*)ctx)->push_back(std::make_pair(std::string(name), points));
        }
    }

    void RtLog(const wchar_t* fmt, ...)
    {
        if (!g_rtLog) { return; }
        wchar_t buf[1024];
        va_list ap;
        va_start(ap, fmt);
        _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
        va_end(ap);
        if (g_logLockReady) { EnterCriticalSection(&g_logLock); }
        Log::Line(L"%s", buf);
        if (g_logLockReady) { LeaveCriticalSection(&g_logLock); }
    }

    int BandOf(int points)
    {
        if (points >= 100) { return 2; }
        if (points >= 30)  { return 1; }
        return 0;
    }

    // Serialize records into out (count + n*kRecSize). Returns bytes written.
    int BuildBody(const std::vector<std::pair<std::string, int> >& recs, size_t first, int n, BYTE* out)
    {
        *(WORD*)out = (WORD)n;
        BYTE* p = out + 2;
        for (int i = 0; i < n; ++i)
        {
            const std::pair<std::string, int>& r = recs[first + i];
            memset(p, 0, kRecSize);
            const size_t len = r.first.size() < 20 ? r.first.size() : 20;
            memcpy(p, r.first.c_str(), len);
            *(short*)(p + 20) = (short)r.second;
            p += kRecSize;
        }
        return 2 + n * kRecSize;
    }

    void SendToUser(void* net, short idx, const BYTE* body, int bodyLen)
    {
        SrvSendPacket(net, kOpPkSync, (short)bodyLen, idx, (void*)body, 0, 0);
    }

    // Full sync to one user (login): every char with points > 0, chunked.
    void FullSyncToUser(void* mgr, int userNum)
    {
        void* net = *(void**)((BYTE*)mgr + 4);
        if (!net)
        {
            RtLog(L"[pk131] full sync: *(mgr+4) == NULL, cannot send");
            return;
        }
        // Snapshot the P130 map (points > 0 only; 0 = white = client default).
        std::vector<std::pair<std::string, int> > recs;
        P130_PkForEach(&CollectPositive, &recs);
        if (recs.empty())
        {
            RtLog(L"[pk131] full sync -> user=%d: no PK records yet, nothing to send", userNum);
            return;
        }
        BYTE body[2 + kRecMax * kRecSize];
        size_t pos = 0;
        int packets = 0;
        while (pos < recs.size())
        {
            const int n = (int)((recs.size() - pos) < (size_t)g_maxRec ? (recs.size() - pos) : (size_t)g_maxRec);
            const int len = BuildBody(recs, pos, n, body);
            SendToUser(net, (short)userNum, body, len);
            pos += n;
            ++packets;
        }
        RtLog(L"[pk131] full sync -> user=%d: %d record(s) in %d packet(s)", userNum, (int)recs.size(), packets);
    }

    // Broadcast one record to every online in-game user.
    void BroadcastOne(void* mgr, const char* name, int points)
    {
        void* net = *(void**)((BYTE*)mgr + 4);
        if (!net)
        {
            RtLog(L"[pk131] broadcast: *(mgr+4) == NULL, cannot send");
            return;
        }
        std::vector<std::pair<std::string, int> > recs;
        recs.push_back(std::make_pair(std::string(name), points));
        BYTE body[2 + kRecSize];
        const int len = BuildBody(recs, 0, 1, body);
        int iter = 0, sent = 0;
        for (;;)
        {
            if (iter > 1000) { break; }    // loop guard (p13 pattern)
            const short idx = (short)SrvGetUserIdxAt(mgr, iter++);
            if (!SrvIsValidUserIdx(idx)) { break; }
            BYTE* u = SrvGetUser(mgr, idx);
            if (!u) { continue; }
            if (*(const DWORD*)(u + Srv::kOffOnlineState) != 1) { continue; }
            if (!SrvIsUserInGame(mgr, idx)) { continue; }
            SendToUser(net, idx, body, len);
            ++sent;
        }
        RtLog(L"[pk131] broadcast 6562 char=%hs points=%d band=%d recipients=%d", name, points, BandOf(points), sent);
    }

    // ── P130 callbacks (called outside the P130 critical section) ─────────────
    void __stdcall OnEnter(void* mgr, int userNum, const char* name)
    {
        if (!g_enabled || !mgr || userNum < 0) { return; }
        __try
        {
            if (g_mode != 1)
            {
                RtLog(L"[pk131] enter user=%d char=%hs (log only, Mode=0)", userNum, name ? name : "?");
                return;
            }
            FullSyncToUser(mgr, userNum);
            // New login must not inherit a stale band cache for the same char name.
            if (name && name[0])
            {
                if (g_bandLockReady) { EnterCriticalSection(&g_bandLock); }
                g_sentBand.erase(name);
                if (g_bandLockReady) { LeaveCriticalSection(&g_bandLock); }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            RtLog(L"[pk131] enter: exception caught (ignored)");
        }
    }

    void __stdcall OnChange(void* mgr, const char* name, int points)
    {
        if (!g_enabled || !mgr || !name || !name[0]) { return; }
        __try
        {
            const int band = BandOf(points);
            bool bandChanged;
            if (g_bandLockReady) { EnterCriticalSection(&g_bandLock); }
            std::map<std::string, int>::iterator it = g_sentBand.find(name);
            bandChanged = (it == g_sentBand.end()) || (it->second != band);
            if (bandChanged && g_mode == 1) { g_sentBand[name] = band; }
            if (g_bandLockReady) { LeaveCriticalSection(&g_bandLock); }
            if (g_mode != 1)
            {
                RtLog(L"[pk131] change char=%hs points=%d band=%d%s (log only, Mode=0)",
                      name, points, band, bandChanged ? L" (band changed)" : L"");
                return;
            }
            if (!bandChanged)
            {
                RtLog(L"[pk131] change char=%hs points=%d band=%d unchanged -> no send", name, points, band);
                return;
            }
            BroadcastOne(mgr, name, points);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            RtLog(L"[pk131] change: exception caught (ignored)");
        }
    }
}

PatchResult P131_PkNameSync()
{
    InterlockedExchange(&g_enabled, 0);
    if (!Config::GetBool(kSec, L"Enabled", true)) { return PatchResult::Disabled; }
    g_mode   = Config::GetInt(kSec, L"Mode", 0);
    g_maxRec = Config::GetInt(kSec, L"MaxRecordsPerPacket", 25);
    if (g_maxRec < 1) { g_maxRec = 1; }
    if (g_maxRec > kRecMax) { g_maxRec = kRecMax; }
    g_rtLog  = Config::GetBool(kSec, L"RuntimeLog", true);
    if (!g_logLockReady) { InitializeCriticalSection(&g_logLock); g_logLockReady = true; }
    if (!g_bandLockReady) { InitializeCriticalSection(&g_bandLock); g_bandLockReady = true; }
    if (!P130_PkActive())
    {
        Log::Line(L"    P131: [ERROR] P130 shadow points not active (disabled or failed) - PK sync off");
        return PatchResult::Disabled;
    }
    g_sentBand.clear();
    P130_PkSetCallbacks(&OnChange, &OnEnter);
    InterlockedExchange(&g_enabled, 1);
    Log::Line(L"    P131: PK name sync (opcode %d): Mode=%d (%s), %d records/packet - %s",
              (int)kOpPkSync, g_mode, g_mode == 1 ? L"SEND" : L"log only", g_maxRec,
              g_mode == 1 ? L"clients get PK points for name colours" : L"nothing is sent");
    return PatchResult::Applied;
}
