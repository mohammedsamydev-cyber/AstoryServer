# PK system rules (PROPOSAL, Conquer Online style)

Status: proposal only. Nothing here is implemented or tested. Values are Conquer Online defaults used as a starting point.
Items marked OPEN need a decision from the server owner before the matching stage is built.

## 1. PK points
- Kill a player: +10 PK points.
- Kill a player who is on the killer's enemy list: +5 instead of +10 (OPEN: an enemy list does not exist in the code today; needs a design, see section 8).
- Decay: -1 point for every 6 minutes online. Offline time does not count. Minimum 0.
- Points are saved per character and survive relog.
- Same victim farming: OPEN (suggest no points after 3 kills of the same victim in 1 hour).

## 2. Name colour (what other players see)
| PK points | Name colour | Status |
|---|---|---|
| 0 to 29 | white | normal |
| 30 to 99 | red | criminal |
| 100 and more | black | murderer |

A player who attacks a white or red name (and is not in a duel, war or a legal PK situation) gets the BLUE FLASH state for a few minutes (proposal: 3 minutes, OPEN). Their name flashes blue.

## 3. PK modes (per player, switchable)
| Mode | Can attack |
|---|---|
| Peace | nobody (players). Monsters only. |
| Team | everyone except own party, clan, soulmate and friends |
| PK | everyone except own party. Attacking white or red names gives blue flash and PK points on kill. |
| Capture | only red, black and blue-flashing names. Killing them gives no PK points and no penalty. |

Existing code maps to this: Peace = battle mode 0, Team and PK = free battle (bit 2), war = bit 4, duel = bit 1.
Capture is new.

## 4. Kill consequences
- Victim is white or red: killer gets PK points (+10, or +5 per section 1).
- Victim is black, or blue-flashing, or the killer is in Capture mode against a legal target: no points.
- Duel and war kills never give PK points.

## 5. Guards
- Town guards attack red and black names on sight (OPEN: needs NpcServer AI change, large).

## 6. Death penalty
- Black name dies to a player: drops gear (OPEN, see section 8).
- Red name: lower chance or item-only (OPEN).
- White name: no drop.

## 7. Jail
- Criminals above a PK limit, or on request of an admin, can be sent to jail (OPEN: jail map, duration, how to leave).

## 8. OPEN items (owner must decide)
1. Maps where player attacks are allowed. Suggest: all field maps allow it, towns and the start map are Peace only.
2. Newbie protection: no attacks on players below level N (suggest 30) and players below level N cannot attack (to avoid abuse).
3. Level gap rule: attacks on a player more than M levels below you count as extra bad (suggest M = 20, +20 points).
4. Enemy list: who is on it (suggest: anyone who killed you, max 50 names).
5. Blue flash duration: suggest 3 minutes. Does hitting a monster reset it? Suggest no.
6. Death drops: what drops (suggest 1 random unequipped item, or 1 equipped item at 10%), is it safe-listed for bound items, does it drop on the ground or go to the killer.
7. Jail map: which existing map and coordinates, duration (suggest 1 minute per 10 PK points above 100), release rule.
8. PK points cap (suggest 1000).
9. Do points persist after death. Suggest killer's points persist; victim loses nothing.
10. Guards: which maps have guards that attack red/black.

## 9. Build stages
1. This rules document.
2. PK points storage, decay, save/load. Log-only: no change to gameplay, no colours.
3. Packet and client name colours.
4. Capture mode and blue flash rules.
5. Death drop.
6. Jail and guards.
Each stage ships behind its own config switch (Mode=0 means log only) like the other AsdaPatch patches.
