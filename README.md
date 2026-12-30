# Cops and Robbers – Reforger prototype

A rebuild of the classic Operation Flashpoint multiplayer mode **Cops and Robbers** (5.x, ~2003)
for **Arma Reforger** (Enfusion, C#).
Target: **one robber against everyone else as police**, vanilla content, server announces crimes
(vehicle theft, robbery, murder) and the police unlock better gear as heat rises.

## Status

| Version | Content | Status |
|---|---|---|
| v0.1 | Smoke mod: chat broadcast on game start, role bookkeeping stub | **published as 1.0.0**, load + compile verified on a test instance |
| v0.2 | Role election (first spawn = robber, rest police), kill hook (robber killed → police win), heat counter + tier thresholds 10/25/50, `CnR_AddHeat(amount, reason)` | uploaded as 1.0.1 – but still contained v0.1 code |
| v0.3 | + crime detection: 1 Hz poll of the robber's vehicle (`SCR_CompartmentAccessComponent.GetVehicle()`) → `[DISPATCH] Vehicle theft!` + heat 5; robber kills an AI → murder heat 3 | **published as 1.0.0** on the new item |
| **v0.4** | + speeding: 1 Hz physics speed poll (`IEntity.GetPhysics().GetVelocity().Length() * 3.6`), over 80 km/h → `[DISPATCH] Speeding! … km/h` + heat 2, re-alert every 30 s | **published as 1.0.1**, live on the server |
| **v0.5** | + approximate position in every crime message (`SCR_MapEntity.GetGridLabel`, 100 m grid) → `… near grid 045 123` | **published as 1.0.2**, live on the server |
| **v0.6** | + getaway car: `M151A2_transport_MERDC` spawned 3 m beside the robber's spawn point (`GetGame().SpawnEntityPrefab`), not announced in chat | **published as 1.0.4**, live on the server |
| **v0.7** | + town spawn (every player teleported to Kermovan beside mission trucks, 4 anchors per vehicle, 1.5 s after spawn) + robber gets M9 pistol + 3 mags; getaway-car spawn removed | **published as 1.0.8**, live on the server |
| **v0.8** | fix: town teleport via `SCR_Global.TeleportPlayer` (plain `SetOrigin` was overwritten by the owning client); M9 grant skipped when the loadout already has an M9 | **published as 1.0.9**, live on the server |
| **v0.9** | random spawn anchor per spawn out of 4 spots around every mission vehicle (whole-map scan, 28 anchors); crime messages use a coarse region ("south of Montignac" / "in Kermovan") instead of the 100 m grid | superseded by 1.0.10 |
| **v0.10** | fixes from an Antigravity (`agy`) code review: AI kills via `OnControllableDestroyed` + suicide handling, client-side teleport via `RpcDo_CnR_Teleport` → `SCR_Global.TeleportLocalPlayer`, `CnR_Broadcast` local echo, M9 via `TrySpawnPrefabToStorage` + `CountItem`, 2D region distance (`vector.DistanceSqXZ`), `Math.RandomInt(0, count)` upper bound, driver-only + `Vehicle.Cast` + alive check in `CnR_Tick`, robber disconnect reset, callback cleanup on game end, horizontal-only speed | **published as 1.0.10**, live on the server |
| **v0.11** | fix: role check in the 1 Hz tick (`PlayerManager.GetPlayers`) — a reconnect into a persisted character skips `OnPlayerSpawned`, so missing roles + town teleport are ensured there | **published as 1.0.11**, live on the server |
| v0.12 | own GameMode prefab + Everon scenario (spawns, loadouts), police upgrades after heat, jail / win conditions, round reset | planned |

**Addon GUID: `BAB0628772521366`** · ID `CopsAndRobbers` · base dependency `58D0FB3206B6F859`.

## Files

```
CnR.gproj                       GameProject (GUID as above)
Scripts/Game/CnR/CnR_Core.c     modded SCR_BaseGameMode: roles, crime detection, heat, RPC broadcast
WORKSHOP.md                     English Workshop page text (title, summary, description)
docs/ofp-cnr-5.1d.md            Original 2003 OFP mission description (reference)
```

## What the mod does (v0.10)

- `modded class SCR_BaseGameMode`, hooks `OnGameStart()`.
- Server side: `GetOnPlayerSpawned().Insert(...)` → first player to spawn becomes the **robber**
  (player id stored), every other player is tracked as **police**; `[CnR]` log lines.
- `GetOnPlayerKilled()` hook: robber killed → `[DISPATCH] The robber was killed by … Police win
  the round.`; robber kills an AI → `[DISPATCH] The robber has killed someone.` + heat 3.
- `CnR_Tick()` — 1 Hz poll via `GetGame().GetCallqueue().CallLater(CnR_Tick, 1000, true)`:
  `GetGame().GetPlayerManager().GetPlayerControlledEntity(robberId)` → `ChimeraCharacter.Cast` →
  `SCR_CompartmentAccessComponent` → `GetVehicle()`. New vehicle → `[DISPATCH] Vehicle theft!
  The robber took a <prefab>.` + heat 5. Getting out resets the marker.
- While the robber is in a vehicle, `CnR_Tick()` also reads `IEntity.GetPhysics().GetVelocity().Length() * 3.6`
  (m/s → km/h): above `m_fCnRSpeedLimitKmh` (80.0) → `[DISPATCH] Speeding! The robber is doing <n> km/h (limit 80).`
  + heat 2, then a 30 s re-alert cooldown while still speeding.
- Every crime message (theft, speeding, murder) ends with `near grid <label>`, computed from the entity origin via
  `SCR_MapEntity.GetGridLabel(pos)` (static pure function, default 100 m resolution).
- Town spawn: 1.5 s after a player spawns, `CnR_TeleportToTown` moves the player with
  `SCR_Global.TeleportPlayer(playerId, pos)` (the engine helper used by editor/GM teleports — plain
  `SetOrigin` was overwritten by the owning client) to an anchor beside a mission-placed vehicle in
  **Kermovan** (Everon centre `6359, 9668`, radius 220 m, collected at game start via
  `BaseWorld.QueryEntitiesBySphere(..., EQueryEntitiesFlags.DYNAMIC)` + `Vehicle.Cast`).
  Per vehicle 4 anchors (3 m right / left / rear / front, y from `BaseWorld.GetSurfaceY`), capped at 12 —
  in Combat Ops Everon that is the two Ural trucks at Kermovan → 8 anchors. Fallback: an 8-point 6 m ring
  around the centre. The robber also gets an **M9 + 3× 15rd magazines**
  (`Prefabs/Weapons/Handguns/M9/Handgun_M9.et`, `Prefabs/Weapons/Magazines/Magazine_9x19_M9_15rnd_Ball.et`,
  inserted with `SCR_InventoryStorageManagerComponent.InsertItem`).
- Chat output to all clients via broadcast RPC (`RplRcver.Broadcast`), displayed with
  `SCR_ChatPanelManager.GetInstance().OnNewMessage(text)`.
- No prefabs, no assets, no configs → runs on **any** scenario whose game mode derives from
  `SCR_BaseGameMode` (currently hosted on vanilla *Combat Ops: Everon*).

## API facts (from the SDK `gorillatools-org/arma-reforger-sdk`, not guessed)

- `SCR_BaseGameMode` is replicated (uses `[RplProp()]` itself) → `[RplRpc(...)]` methods in a
  `modded class` are allowed. Pattern: `scripts/Game/Network/RplTestComponent.c`.
- `Rpc(RpcDo_Foo, arg)` sends from the server; `[RplRpc(RplChannel.Reliable, RplRcver.Broadcast)]`
  runs on all clients, not on the server.
- Events: `GetOnPlayerSpawned()` → `ScriptInvokerBase<SCR_BaseGameMode_PlayerIdAndEntity>`,
  callback `void Foo(int playerId, IEntity controlledEntity)` (pattern: `SCR_SeizingComponent.c`).
- `GetGame().GetPlayerManager().GetPlayerName(playerId)`, `string.Format` with `%1`…`%9`.
- Chat: `SCR_ChatPanelManager.GetInstance().OnNewMessage(string)`.

## Workflow (git → Workbench → server)

1. Pull this repo on the Workbench machine (`git pull`).
2. Open `CnR.gproj` in the Enfusion Workbench (Platform PC), let it recompile, publish to the
   existing Workshop item `BAB0628772521366` with a new version number.
3. Update `game.mods[0].version` in the server config to the new version, restart the LGSM
   instance (`./armarserver restart`), check the log for `[CnR]` lines and `SCRIPT (E)`.

## Open points

- Role election is not yet coupled to spawn points/teleport/loadouts (v0.3 = bookkeeping + broadcast).
- Crime broadcast goes to all players; the original only alerted police.
- Robbery/bank, economy, own scenario = v0.5+.
