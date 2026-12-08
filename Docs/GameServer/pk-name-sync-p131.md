# P131 — PK stage 3: PK points sync to clients (name colours)

Status: UNTESTED (not compiled, not run). Built on top of stage 2 (`feature/pk-points-log`, P130).
Rules: [PK-SYSTEM-RULES.md](PK-SYSTEM-RULES.md) section 2 and stage 3 of section 9.

## What it does

P130 keeps the shadow PK points map per character name. P131 sends those points to
clients so the client can colour overhead names:

| PK points | Name colour |
|---|---|
| 0 to 29 | white (default, nothing sent) |
| 30 to 99 | red |
| 100 and more | black |

P131 installs no hooks. It registers two callbacks with P130:

- **Login / slot reuse** (`P130_PkEnterCb`, fired from `P130_OnUserTick` when a slot
  gets a fresh name): full sync — every character with points > 0, chunked into
  packets of `MaxRecordsPerPacket` records (default 25).
- **Points change** (`P130_PkChangeCb`, fired from `P130_OnDeath` after a kill and
  from `P130_OnUserTick` after a decay step): broadcast to every online in-game
  user, but ONLY when the colour band (white/red/black) changed. Decay inside the
  same band is logged but not sent, otherwise every online player would get a
  broadcast per player per DecayMinutes.

## Packet

Opcode **6562 (0x19A2)** server -> client. Unused by the stock protocol; the stock
client drops it in its audit log, the ported client ignores unknown opcodes the
same way, so a server with P131 and a client without the stage-3 update is safe.

Body:

```
+0   WORD   count
+2   count x 24 bytes:
       +0   char[20]  character name (cp1251, NUL-padded)
       +20  int16     PK points
       +22  int16     reserved (0)
```

Sent via the stock `SendPacket` (sub_4C28F0), same call shape as P13's 6561
broadcast. Frame limit 700 bytes (`OpLen::kFrameMax`): 2 + 25*24 = 602 with the
default chunk size.

## Config (patches.ini)

```ini
[P131_PkNameSync]
Enabled=1
Mode=0                  ; 0 = log only (default, nothing is sent), 1 = send packets
MaxRecordsPerPacket=25
RuntimeLog=1
```

P131 needs P130 applied first (it is registered right after P130). If P130 is
disabled or failed, P131 logs an error and stays off.

## Test notes (Windows)

1. Build the DLL: `Patches/AsdaPatch/build.bat` (VS 2022 x86 toolset).
2. Keep `Mode=0` first: PatchLog should show `[pk131] enter` / `[pk131] change`
   lines (log only).
3. Set `Mode=1`, restart the server, log in two characters. The login full sync
   sends the current PK file contents to each.
4. A kill (free battle, not duel/war) should log `P130 DEATH ... -> PK +10` and,
   once the killer crosses 30 / 100, `[pk131] broadcast 6562 ... band=1/2`.
   The name colour change itself happens in the client (branch
   `feature/pk-name-colors`, opcode 6562 handler). Both stages must be tested
   together; stage 2 remains untested as of this writing.
5. Decay: after `DecayMinutes` online (default 6), `[pk131] change ... band ...`
   lines appear; a send happens only when the band changes.

## Known limits

- Points are keyed by character NAME, not char id (P130 design). Renamed chars
  start fresh; two eras of the same name share points. Same as stage 2.
- The full sync sends points of every character ever recorded (>0), including
  offline ones. The file is small (one line per killer); revisit if it grows.
- Band cache (`g_sentBand`) lives per server process; a server restart re-sends
  bands on the next change of each char. Clients are always corrected by the
  login full sync.
- Indun server runs its own copy (per-exe `pk_points_<exe>.txt`), same as P130.
