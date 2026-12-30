//------------------------------------------------------------------------------------------------
//! Cops and Robbers - prototype core (v0.12)
//!
//! Hooks SCR_BaseGameMode (replicated). Script-only: runs on any scenario whose game mode
//! derives from SCR_BaseGameMode (vanilla Everon scenarios included).
//!
//! v0.12: "clean" mission support
//!  - fixed spawn points: the scenario's SCR_SpawnPoint entities (Missions/CnR_CleanEveron.conf)
//!    are snapped to the terrain at game start and picked at random (never the same twice in a row);
//!    fallback: the built-in Everon town list
//!  - spawn spot validation: a point occupied by a vehicle or a character is skipped
//!    (fixes "spawned directly inside a car")
//!  - AI purge: every 10 s non-player characters are deleted, so PvE scenarios (Combat Ops)
//!    stay enemy-free too; the clean scenario has no AI to begin with
//!
//! v0.11: role check in the 1 Hz tick - a reconnect into a persisted character does not raise
//! OnPlayerSpawned, so roles (and the town teleport) are ensured there as well.
//!
//! v0.10 scope (after an Antigravity code review):
//!  - role bookkeeping: first player to spawn = robber, everyone else = police; disconnect of the
//!    robber resets the role (next spawner takes over)
//!  - server -> all clients chat broadcasts via RPC (roles, kills, crimes, upgrade tiers)
//!  - kill hooks: OnPlayerKilled (player victims, suicide-aware) + OnControllableDestroyed (AI kills)
//!    => police win message / murder heat + dispatch
//!  - crime detection: 1 Hz server poll of the robber's vehicle (SCR_CompartmentAccessComponent
//!    .GetVehicle() -> Vehicle.Cast, only while piloting, character alive) => vehicle theft heat
//!  - speeding: horizontal physics speed > 80 km/h => [DISPATCH] + heat, re-alert every 30 s
//!  - crime messages carry a coarse region instead of a grid: "south of Montignac" / "in Kermovan"
//!    (2D distance to the nearest of 22 Everon locations)
//!  - town spawn: every player is teleported to a RANDOM anchor beside a mission vehicle via an
//!    owner-client RPC (SCR_Global.TeleportLocalPlayer) - the client owns character movement
//!  - robber gets an M9 pistol + 3 magazines (TrySpawnPrefabToStorage) if his loadout has no M9
//!  - heat counter + upgrade tier thresholds 10 / 25 / 50
//! No own scenario, loadouts or economy yet.
//------------------------------------------------------------------------------------------------
modded class SCR_BaseGameMode
{
	// Server state. No static/const members in modded classes (has broken the Game module before).
	protected int m_iCnRRobberId;
	protected ref array<int> m_aCnRCops;
	protected int m_iCnRHeat;
	protected int m_iCnRTier;
	protected IEntity m_pCnRLastVehicle;

	// Speeding (km/h limit, re-alert cooldown in poll ticks i.e. seconds).
	protected float m_fCnRSpeedLimitKmh;
	protected int m_iCnRSpeedCooldown;

	// Fixed spawn points: last used index, spot validation for the teleport and AI purge state.
	protected int m_iCnRLastSpawnIdx;
	protected bool m_bCnRSpawnBlocked;
	protected int m_iCnRPurgeCooldown;
	protected int m_iCnRSnapVehicles;
	protected IEntity m_pCnRIgnoreChar;

	// Everon locations for the coarse position text ("south of Montignac").
	protected ref array<string> m_aCnRLocNames;
	protected ref array<vector> m_aCnRLocPos;

	//------------------------------------------------------------------------------------------------
	override void OnGameStart()
	{
		super.OnGameStart();

		if (!Replication.IsServer())
			return;

		m_iCnRRobberId = 0;
		m_aCnRCops = {};
		m_iCnRHeat = 0;
		m_iCnRTier = 0;
		m_pCnRLastVehicle = null;
		m_fCnRSpeedLimitKmh = 80.0;
		m_iCnRSpeedCooldown = 0;
		m_iCnRLastSpawnIdx = -1;
		m_bCnRSpawnBlocked = false;
		m_iCnRPurgeCooldown = 3;  // first AI sweep 3 s after start
		m_iCnRSnapVehicles = 0;
		m_pCnRIgnoreChar = null;
		CnR_InitLocations();

		GetOnPlayerSpawned().Insert(CnR_OnPlayerSpawned);
		GetOnPlayerKilled().Insert(CnR_OnPlayerKilled);
		GetOnControllableDestroyed().Insert(CnR_OnControllableDestroyed);
		GetOnPlayerDisconnected().Insert(CnR_OnPlayerDisconnected);
		GetOnGameEnd().Insert(CnR_OnGameEnd);

		// Server-side crime polling (vehicle theft, speeding). 1 Hz is plenty for car swaps.
		GetGame().GetCallqueue().CallLater(CnR_Tick, 1000, true);

		// Snap the mission's fixed spawn points to the terrain right away (before the first spawn).
		CnR_InitSpawnPoints();

		Print("[CnR] GameMode started (v0.12).", LogLevel.NORMAL);
	}

	//------------------------------------------------------------------------------------------------
	//! Stop the polling when the game mode ends.
	protected void CnR_OnGameEnd()
	{
		GetGame().GetCallqueue().Remove(CnR_Tick);
		GetGame().GetCallqueue().Remove(CnR_TeleportToTown);
	}

	//------------------------------------------------------------------------------------------------
	protected void CnR_OnPlayerSpawned(int playerId, IEntity controlledEntity)
	{
		if (!Replication.IsServer())
			return;

		// Move every player to a random spawn anchor next to a mission vehicle shortly after spawning.
		GetGame().GetCallqueue().CallLater(CnR_TeleportToTown, 1500, false, playerId);

		CnR_AssignRole(playerId);
	}

	//------------------------------------------------------------------------------------------------
	//! Role assignment, shared by the spawn event and the 1 Hz role check.
	protected void CnR_AssignRole(int playerId)
	{
		if (!Replication.IsServer())
			return;

		string playerName = GetGame().GetPlayerManager().GetPlayerName(playerId);

		if (m_iCnRRobberId == 0)
		{
			m_iCnRRobberId = playerId;
			// A cop can be promoted to robber after the old robber disconnected - drop the cop entry.
			m_aCnRCops.RemoveItem(playerId);
			Print("[CnR] Robber: player " + playerId + " (" + playerName + ")", LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] %1 is the robber. Everyone else is police.", playerName));
			return;
		}

		if (playerId == m_iCnRRobberId)
			return;

		if (m_aCnRCops.Contains(playerId))
			return;

		m_aCnRCops.Insert(playerId);
		Print("[CnR] Cop: player " + playerId + " (" + playerName + ")", LogLevel.NORMAL);
		CnR_Broadcast(string.Format("[DISPATCH] %1 joined the police. Police tier %2, heat %3.", playerName, m_iCnRTier, m_iCnRHeat));
	}

	//------------------------------------------------------------------------------------------------
	//! Catches players whose spawn did not raise OnPlayerSpawned (e.g. a reconnect into a persisted
	//! character). Runs once per second before the crime tick.
	protected void CnR_EnsureRoles()
	{
		PlayerManager pm = GetGame().GetPlayerManager();
		if (!pm)
			return;

		array<int> players = {};
		int count = pm.GetPlayers(players);
		for (int i = 0; i < count; i++)
		{
			int pid = players[i];
			if (pid == m_iCnRRobberId || m_aCnRCops.Contains(pid))
				continue;

			if (!pm.GetPlayerControlledEntity(pid))
				continue;

			Print("[CnR] Role check: player " + pid + " had no role yet (no spawn event).", LogLevel.NORMAL);
			CnR_AssignRole(pid);
			GetGame().GetCallqueue().CallLater(CnR_TeleportToTown, 500, false, pid);
		}
	}

	//------------------------------------------------------------------------------------------------
	protected void CnR_OnPlayerKilled(SCR_InstigatorContextData instigatorContextData)
	{
		if (!Replication.IsServer())
			return;

		if (!instigatorContextData)
			return;

		if (m_iCnRRobberId == 0)
			return;

		int victimId = instigatorContextData.GetVictimPlayerID();
		int killerId = instigatorContextData.GetKillerPlayerID();

		if (victimId == m_iCnRRobberId)
		{
			if (killerId == victimId)
			{
				Print("[CnR] Robber died (suicide).", LogLevel.NORMAL);
				CnR_Broadcast("[DISPATCH] The robber has died. Police win the round.");
				return;
			}

			string killerName = "unknown";
			if (killerId > 0)
				killerName = GetGame().GetPlayerManager().GetPlayerName(killerId);

			Print("[CnR] Robber killed by player " + killerId + " (" + killerName + ")", LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] The robber was killed by %1. Police win the round.", killerName));
			// Round reset / new robber election needs round state (v1.x).
			return;
		}

		if (killerId == m_iCnRRobberId)
		{
			IEntity victimEntity = instigatorContextData.GetVictimEntity();
			string place = CnR_GetLocationText(victimEntity);
			Print("[CnR] Robber killed victim (playerId " + victimId + ") - " + place, LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] The robber has killed someone, %1.", place));
			CnR_AddHeat(3, "murder");
		}
	}

	//------------------------------------------------------------------------------------------------
	//! AI / non-player kills: GetOnPlayerKilled only fires for player victims.
	protected void CnR_OnControllableDestroyed(SCR_InstigatorContextData instigatorContextData)
	{
		if (!Replication.IsServer())
			return;

		if (!instigatorContextData)
			return;

		if (m_iCnRRobberId == 0)
			return;

		// Player victims are handled by CnR_OnPlayerKilled.
		if (instigatorContextData.GetVictimPlayerID() > 0)
			return;

		if (instigatorContextData.GetKillerPlayerID() != m_iCnRRobberId)
			return;

		IEntity victimEntity = instigatorContextData.GetVictimEntity();
		if (!ChimeraCharacter.Cast(victimEntity))
			return;  // vehicle / prop, not a person

		string place = CnR_GetLocationText(victimEntity);
		Print("[CnR] Robber killed an AI - " + place, LogLevel.NORMAL);
		CnR_Broadcast(string.Format("[DISPATCH] The robber has killed someone, %1.", place));
		CnR_AddHeat(3, "murder");
	}

	//------------------------------------------------------------------------------------------------
	protected void CnR_OnPlayerDisconnected(int playerId, KickCauseCode cause, int timeout)
	{
		if (!Replication.IsServer())
			return;

		m_aCnRCops.RemoveItem(playerId);

		if (playerId != m_iCnRRobberId)
			return;

		Print("[CnR] Robber (player " + playerId + ") disconnected - next player to spawn becomes the robber.", LogLevel.NORMAL);
		CnR_Broadcast("[DISPATCH] The robber left. The next player to spawn takes over as the robber.");
		m_iCnRRobberId = 0;
		m_pCnRLastVehicle = null;
		m_iCnRSpeedCooldown = 0;
	}

	//------------------------------------------------------------------------------------------------
	//! Server-only 1 Hz poll. Reports each vehicle the robber climbs into as a theft and
	//! watches the speed of the vehicle the robber is currently in.
	protected void CnR_Tick()
	{
		if (!Replication.IsServer())
			return;

		CnR_EnsureRoles();

		// Every 10 s: delete non-player characters (AI) a PvE scenario may have spawned.
		if (m_iCnRPurgeCooldown > 0)
		{
			m_iCnRPurgeCooldown--;
		}
		else
		{
			m_iCnRPurgeCooldown = 10;
			CnR_PurgeAI();
		}

		if (m_iCnRRobberId == 0)
			return;

		IEntity robberEntity = GetGame().GetPlayerManager().GetPlayerControlledEntity(m_iCnRRobberId);
		ChimeraCharacter robberChar = ChimeraCharacter.Cast(robberEntity);
		if (!robberChar || (robberChar.GetCharacterController() && robberChar.GetCharacterController().IsDead()))
		{
			m_pCnRLastVehicle = null;
			m_iCnRSpeedCooldown = 0;
			return;
		}

		SCR_CompartmentAccessComponent access = SCR_CompartmentAccessComponent.Cast(robberChar.FindComponent(SCR_CompartmentAccessComponent));
		if (!access)
			return;

		// GetVehicle() also returns static turrets etc. - only real vehicles count.
		IEntity vehicleEntity = access.GetVehicle();
		Vehicle vehicle = Vehicle.Cast(vehicleEntity);
		if (!vehicle)
		{
			m_pCnRLastVehicle = null;
			m_iCnRSpeedCooldown = 0;
			return;
		}

		// Only while the robber is driving (not as a passenger in a cop/AI vehicle).
		BaseCompartmentSlot compartment = access.GetCompartment();
		if (compartment && !compartment.IsPiloting())
		{
			m_pCnRLastVehicle = null;
			m_iCnRSpeedCooldown = 0;
			return;
		}

		// Theft: first tick the robber is in this vehicle.
		if (vehicleEntity != m_pCnRLastVehicle)
		{
			m_pCnRLastVehicle = vehicleEntity;
			EntityPrefabData prefabData = vehicle.GetPrefabData();
			string vehicleName = "vehicle";
			if (prefabData && prefabData.GetPrefabName())
				vehicleName = FilePath.StripPath(prefabData.GetPrefabName().GetPath());
			string theftPlace = CnR_GetLocationText(vehicleEntity);
			Print("[CnR] Robber entered vehicle " + vehicleName + " - " + theftPlace, LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] Vehicle theft! The robber took a %1, %2.", vehicleName, theftPlace));
			CnR_AddHeat(5, "vehicle theft");
		}

		// Speeding: 1 Hz check, re-alert every 30 s while still over the limit.
		if (m_iCnRSpeedCooldown > 0)
			m_iCnRSpeedCooldown--;

		if (m_iCnRSpeedCooldown <= 0)
		{
			float speedKmh = CnR_GetVehicleSpeedKmh(vehicleEntity);
			if (speedKmh > m_fCnRSpeedLimitKmh)
			{
				int speedInt = Math.Round(speedKmh);
				string speedPlace = CnR_GetLocationText(vehicleEntity);
				Print("[CnR] Robber speeding: " + speedInt + " km/h (limit " + Math.Round(m_fCnRSpeedLimitKmh) + ") - " + speedPlace, LogLevel.NORMAL);
				CnR_Broadcast(string.Format("[DISPATCH] Speeding! The robber is doing %1 km/h (limit %2), %3.", speedInt, Math.Round(m_fCnRSpeedLimitKmh), speedPlace));
				CnR_AddHeat(2, "speeding");
				m_iCnRSpeedCooldown = 30;
			}
		}
	}

	//------------------------------------------------------------------------------------------------
	//! Teleports a freshly spawned player to a random FIXED spawn point: the mission's SCR_SpawnPoint
	//! entities if present (clean Everon scenario, where SCR_AutoSpawnLogic already spawns on one of
	//! them - then the teleport is skipped), otherwise the built-in Everon town list.
	protected void CnR_TeleportToTown(int playerId)
	{
		if (!Replication.IsServer())
			return;

		IEntity ent = GetGame().GetPlayerManager().GetPlayerControlledEntity(playerId);
		ChimeraCharacter chr = ChimeraCharacter.Cast(ent);
		if (!chr || (chr.GetCharacterController() && chr.GetCharacterController().IsDead()))
		{
			Print("[CnR] Town spawn: no live character for player " + playerId + ".", LogLevel.WARNING);
			return;
		}

		// Always hand out the pistol, even if no teleport follows.
		if (playerId == m_iCnRRobberId)
			CnR_GiveRobberPistol(playerId);

		// The clean scenario has SCR_SpawnPoint entities: the vanilla spawn logic spawns natively on
		// one of them, no teleport needed (and a teleport could move a car the player already entered).
		if (CnR_IsOnSpawnPoint(ent.GetOrigin()))
		{
			Print(string.Format("[CnR] Player %1 already spawned on a mission spawn point (%2).", playerId, CnR_DescribePosition(ent.GetOrigin())), LogLevel.NORMAL);
			return;
		}

		vector pos = CnR_PickSpawnPos(ent);
		if (pos == "0 0 0")
		{
			Print("[CnR] Town spawn: no spawn points available.", LogLevel.WARNING);
			return;
		}

		// The client owns its character movement, so the teleport has to run on the owning client (RPC).
		CnR_TeleportPlayer(playerId, pos);

		Print(string.Format("[CnR] Player %1 teleport to %2 (%3 %4 %5).", playerId, CnR_DescribePosition(pos), Math.Round(pos[0]), Math.Round(pos[1]), Math.Round(pos[2])), LogLevel.NORMAL);
	}

	//------------------------------------------------------------------------------------------------
	//! Server only: ask the owning client to teleport its character (client-side movement authority).
	void CnR_TeleportPlayer(int playerId, vector pos)
	{
		if (!Replication.IsServer())
			return;

		Rpc(RpcDo_CnR_Teleport, playerId, pos);

		// Listen-server host: the local player is not reached by the broadcast RPC.
		if (SCR_PlayerController.GetLocalPlayerId() == playerId)
			SCR_Global.TeleportLocalPlayer(pos);
	}

	//------------------------------------------------------------------------------------------------
	//! Client side: teleport only when this is our own player.
	[RplRpc(RplChannel.Reliable, RplRcver.Broadcast)]
	void RpcDo_CnR_Teleport(int playerId, vector pos)
	{
		if (SCR_PlayerController.GetLocalPlayerId() != playerId)
			return;

		SCR_Global.TeleportLocalPlayer(pos);
	}

	//------------------------------------------------------------------------------------------------
	//! Called shortly after game start: snaps the mission's spawn points to the terrain surface (the
	//! layer only carries X/Z) and logs how many fixed spawn points are available.
	protected void CnR_InitSpawnPoints()
	{
		if (!Replication.IsServer())
			return;

		BaseWorld world = GetGame().GetWorld();
		if (!world)
			return;

		int missionPoints = 0;
		array<SCR_SpawnPoint> spawnPoints = SCR_SpawnPoint.GetSpawnPoints();
		if (spawnPoints)
		{
			foreach (SCR_SpawnPoint sp : spawnPoints)
			{
				if (!sp)
					continue;

				vector p = sp.GetOrigin();
				p[1] = world.GetSurfaceY(p[0], p[2]) + 0.2;
				sp.SetOrigin(p);
				missionPoints++;
			}
		}

		Print(string.Format("[CnR] Fixed spawn points: %1 mission SCR_SpawnPoint entities, %2 town fallback points.", missionPoints, m_aCnRLocPos.Count()), LogLevel.NORMAL);

		// Terrain heights for the built-in town list (useful to bake real Y values into layers later).
		string heights = "";
		foreach (vector loc : m_aCnRLocPos)
		{
			if (!heights.IsEmpty())
				heights += ", ";
			heights += string.Format("%1", Math.Round(world.GetSurfaceY(loc[0], loc[2])));
		}
		Print("[CnR] Town surface heights: " + heights, LogLevel.NORMAL);

		// Vehicles placed in the mission layers only carry X/Z too - lift them onto the terrain.
		m_iCnRSnapVehicles = 0;
		world.QueryEntitiesBySphere("6400 150 6400", 12000, CnR_SnapVehicleCallback, null, EQueryEntitiesFlags.DYNAMIC);
		if (m_iCnRSnapVehicles > 0)
			Print("[CnR] Snapped " + m_iCnRSnapVehicles + " vehicle(s) onto the terrain.", LogLevel.NORMAL);
	}

	//------------------------------------------------------------------------------------------------
	protected bool CnR_SnapVehicleCallback(IEntity entity)
	{
		if (!entity)
			return true;

		Vehicle vehicle = Vehicle.Cast(entity);
		if (!vehicle)
			return true;

		BaseWorld world = GetGame().GetWorld();
		if (!world)
			return true;

		vector p = vehicle.GetOrigin();
		float surfaceY = world.GetSurfaceY(p[0], p[2]);
		// Only lift vehicles that are below the terrain (layer files carry X/Z only); leave normal
		// mission vehicles (bridges, helipads, coastal) untouched.
		if (p[1] < surfaceY - 0.5)
		{
			p[1] = surfaceY + 0.8;
			vehicle.SetOrigin(p);
			Physics physics = vehicle.GetPhysics();
			if (physics)
			{
				physics.SetVelocity(vector.Zero);
				physics.SetAngularVelocity(vector.Zero);
			}
			m_iCnRSnapVehicles++;
		}
		return true;
	}

	//------------------------------------------------------------------------------------------------
	//! True when the position is at one of the mission's SCR_SpawnPoint entities (within 5 m).
	protected bool CnR_IsOnSpawnPoint(vector pos)
	{
		array<SCR_SpawnPoint> spawnPoints = SCR_SpawnPoint.GetSpawnPoints();
		if (!spawnPoints)
			return false;

		foreach (SCR_SpawnPoint sp : spawnPoints)
		{
			if (sp && vector.DistanceSqXZ(pos, sp.GetOrigin()) < 5.0 * 5.0)
				return true;
		}
		return false;
	}

	//------------------------------------------------------------------------------------------------
	//! Picks a random fixed spawn point (not the previous one), moved to a free terrain position
	//! (no vehicle / character at the spot).
	protected vector CnR_PickSpawnPos(IEntity playerEntity)
	{
		array<vector> candidates = {};

		array<SCR_SpawnPoint> spawnPoints = SCR_SpawnPoint.GetSpawnPoints();
		if (spawnPoints)
		{
			foreach (SCR_SpawnPoint sp : spawnPoints)
			{
				if (sp)
					candidates.Insert(sp.GetOrigin());
			}
		}

		if (candidates.IsEmpty() && m_aCnRLocPos)
		{
			foreach (vector loc : m_aCnRLocPos)
				candidates.Insert(loc);
		}

		int count = candidates.Count();
		if (count == 0)
			return "0 0 0";

		m_pCnRIgnoreChar = playerEntity;
		BaseWorld world = GetGame().GetWorld();
		int start = Math.RandomInt(0, count);
		vector fallback = "0 0 0";

		for (int attempt = 0; attempt < count; attempt++)
		{
			int i = (start + attempt) % count;
			vector p = candidates[i];
			if (world)
				p[1] = world.GetSurfaceY(p[0], p[2]) + 0.3;

			// Move off static geometry (walls, rocks): 8 m search radius around the point.
			vector safePos;
			if (!SCR_WorldTools.FindEmptyTerrainPosition(safePos, p, 8.0, 0.7, 2.0))
				safePos = p;

			if (fallback == "0 0 0")
				fallback = safePos;

			if (!CnR_IsSpawnSpotFree(safePos))
				continue;

			// Do not repeat the previous spawn point if another free one exists.
			if (i != m_iCnRLastSpawnIdx || count == 1)
			{
				m_iCnRLastSpawnIdx = i;
				return safePos;
			}
		}

		return fallback;
	}

	//------------------------------------------------------------------------------------------------
	//! True when no vehicle or character (other than the teleporting player) occupies the spot.
	protected bool CnR_IsSpawnSpotFree(vector pos)
	{
		BaseWorld world = GetGame().GetWorld();
		if (!world)
			return false;

		m_bCnRSpawnBlocked = false;
		world.QueryEntitiesBySphere(pos + Vector(0, 1.0, 0), 2.5, CnR_SpawnBlockCallback, null, EQueryEntitiesFlags.DYNAMIC);
		return !m_bCnRSpawnBlocked;
	}

	//------------------------------------------------------------------------------------------------
	protected bool CnR_SpawnBlockCallback(IEntity entity)
	{
		if (!entity)
			return true;

		if (entity == m_pCnRIgnoreChar)
			return true;

		if (Vehicle.Cast(entity) || ChimeraCharacter.Cast(entity))
		{
			m_bCnRSpawnBlocked = true;
			return false;  // stop the query
		}

		return true;
	}

	//------------------------------------------------------------------------------------------------
	//! Removes non-player characters (AI) a PvE scenario may have spawned - "clean" mission behaviour.
	//! Uses the AI agent list (never touches disconnected players' bodies or player corpses).
	protected void CnR_PurgeAI()
	{
		if (!Replication.IsServer())
			return;

		AIWorld aiWorld = GetGame().GetAIWorld();
		if (!aiWorld)
			return;

		array<AIAgent> agents = {};
		aiWorld.GetAIAgents(agents);

		array<IEntity> toDelete = {};
		foreach (AIAgent agent : agents)
		{
			if (!agent)
				continue;

			IEntity entity = agent.GetControlledEntity();
			ChimeraCharacter ch = ChimeraCharacter.Cast(entity);
			if (!ch)
				continue;

			CharacterControllerComponent ctrl = ch.GetCharacterController();
			if (ctrl && ctrl.IsPlayerControlled())
				continue;

			toDelete.Insert(entity);
		}

		foreach (IEntity entity : toDelete)
			RplComponent.DeleteRplEntity(entity, false);

		if (!toDelete.IsEmpty())
			Print(string.Format("[CnR] Clean mission: removed %1 AI character(s).", toDelete.Count()), LogLevel.NORMAL);
	}

	//------------------------------------------------------------------------------------------------
	//! Gives the robber a vanilla M9 pistol and three magazines.
	protected void CnR_GiveRobberPistol(int playerId)
	{
		ChimeraCharacter robberChar = ChimeraCharacter.Cast(GetGame().GetPlayerManager().GetPlayerControlledEntity(playerId));
		if (!robberChar)
		{
			Print("[CnR] Robber pistol: no character.", LogLevel.WARNING);
			return;
		}

		SCR_InventoryStorageManagerComponent inventory = SCR_InventoryStorageManagerComponent.Cast(robberChar.FindComponent(SCR_InventoryStorageManagerComponent));
		if (!inventory)
		{
			Print("[CnR] Robber pistol: no inventory component.", LogLevel.WARNING);
			return;
		}

		string pistolPath = "{1353C6EAD1DCFE43}Prefabs/Weapons/Handguns/M9/Handgun_M9.et";
		string magPath = "{9C05543A503DB80E}Prefabs/Weapons/Magazines/Magazine_9x19_M9_15rnd_Ball.et";

		// The mission loadout may already hand out an M9 + magazines - do not duplicate it then.
		int existingM9 = inventory.CountItem(SCR_ResourceNamePredicate(pistolPath), EStoragePurpose.PURPOSE_ANY);
		if (existingM9 > 0)
		{
			Print("[CnR] Robber pistol: loadout already has an M9, skipping the grant.", LogLevel.NORMAL);
			return;
		}

		// TrySpawnPrefabToStorage spawns and inserts in one step and reports success.
		bool gotPistol = inventory.TrySpawnPrefabToStorage(pistolPath, null, -1, EStoragePurpose.PURPOSE_ANY);
		bool gotMags = inventory.TrySpawnPrefabToStorage(magPath, null, -1, EStoragePurpose.PURPOSE_ANY, null, 3);

		Print(string.Format("[CnR] Robber pistol grant: pistol=%1 mags=%2", gotPistol, gotMags), LogLevel.NORMAL);
	}

	//------------------------------------------------------------------------------------------------
	//! Everon locations for the coarse position text (game coordinates x east, z north, metres).
	protected void CnR_InitLocations()
	{
		m_aCnRLocNames = {
			"Saint-Philippe", "Montignac", "Entre-Deux", "Meaux", "Saint-Pierre",
			"Morton", "Figari", "Lamentin", "Chotain", "Levie",
			"Durras", "Camurac", "Provins", "Andres Beacon", "Kermovan",
			"Gravette", "Quarry", "Regina", "Villeneuve", "Tyrone",
			"Airport", "Powerplant"
		};
		m_aCnRLocPos = {
			"4501 0 10776", "4776 0 7087", "5761 0 7062", "4518 0 9468", "9689 0 1558",
			"5137 0 4009", "5256 0 5341", "1281 0 5947", "7088 0 6012", "7457 0 4737",
			"8826 0 2746", "6594 0 3117", "5488 0 6083", "6844 0 8191", "6359 0 9669",
			"4128 0 7792", "8787 0 3913", "7188 0 2312", "2847 0 6340", "4949 0 9076",
			"4893 0 11801", "5827 0 9787"
		};
	}

	//------------------------------------------------------------------------------------------------
	//! Coarse position text for an entity, e.g. "south of Montignac" or "in Kermovan".
	protected string CnR_GetLocationText(IEntity entity)
	{
		if (!entity)
			return "somewhere on Everon";

		return CnR_DescribePosition(entity.GetOrigin());
	}

	//------------------------------------------------------------------------------------------------
	//! Coarse position text for a world position: nearest Everon location plus compass octant.
	protected string CnR_DescribePosition(vector pos)
	{
		int count = m_aCnRLocNames.Count();
		if (count == 0 || count != m_aCnRLocPos.Count())
			return "somewhere on Everon";

		int best = 0;
		float bestDistSq = float.MAX;
		for (int i = 0; i < count; i++)
		{
			float d = vector.DistanceSqXZ(pos, m_aCnRLocPos[i]);
			if (d < bestDistSq)
			{
				bestDistSq = d;
				best = i;
			}
		}

		string name = m_aCnRLocNames[best];
		if (bestDistSq < 150.0 * 150.0)
			return "in " + name;

		// Bearing from the location to the position: 0 deg = north (+Z), positive towards east (+X).
		float dx = pos[0] - m_aCnRLocPos[best][0];
		float dz = pos[2] - m_aCnRLocPos[best][2];
		float deg = Math.Atan2(dx, dz) * Math.RAD2DEG;

		string dir = "north";
		if (deg >= -22.5 && deg < 22.5)
			dir = "north";
		else if (deg >= 22.5 && deg < 67.5)
			dir = "north-east";
		else if (deg >= 67.5 && deg < 112.5)
			dir = "east";
		else if (deg >= 112.5 && deg < 157.5)
			dir = "south-east";
		else if (deg >= 157.5 || deg < -157.5)
			dir = "south";
		else if (deg >= -157.5 && deg < -112.5)
			dir = "south-west";
		else if (deg >= -112.5 && deg < -67.5)
			dir = "west";
		else
			dir = "north-west";

		return dir + " of " + name;
	}

	//------------------------------------------------------------------------------------------------
	//! Current speed of a vehicle in km/h (0 when the entity has no physics).
	protected float CnR_GetVehicleSpeedKmh(IEntity vehicle)
	{
		if (!vehicle)
			return 0.0;

		Physics physics = vehicle.GetPhysics();
		if (!physics)
			return 0.0;

		// GetVelocity() is in m/s; horizontal part only (vertical falling/diving is not road speed).
		vector v = physics.GetVelocity();
		return Math.Sqrt(v[0] * v[0] + v[2] * v[2]) * 3.6;
	}

	//------------------------------------------------------------------------------------------------
	//! Server only: raise heat. Thresholds: 10 / 25 / 50 -> police tier 1 / 2 / 3.
	void CnR_AddHeat(int amount, string reason)
	{
		if (!Replication.IsServer())
			return;

		if (amount <= 0)
			return;

		m_iCnRHeat += amount;

		int newTier = 0;
		if (m_iCnRHeat >= 50)
			newTier = 3;
		else if (m_iCnRHeat >= 25)
			newTier = 2;
		else if (m_iCnRHeat >= 10)
			newTier = 1;

		Print("[CnR] Heat +" + amount + " (" + reason + ") -> " + m_iCnRHeat + ", tier " + m_iCnRTier + " -> " + newTier, LogLevel.NORMAL);

		if (newTier > m_iCnRTier)
		{
			m_iCnRTier = newTier;
			CnR_Broadcast(string.Format("[DISPATCH] Heat %1 (%2). Police upgrade tier %3 unlocked: %4", m_iCnRHeat, reason, m_iCnRTier, CnR_TierName(m_iCnRTier)));
		}
	}

	//------------------------------------------------------------------------------------------------
	protected string CnR_TierName(int tier)
	{
		if (tier == 1)
			return "better sidearms";
		if (tier == 2)
			return "patrol vehicles";
		if (tier == 3)
			return "helicopter support";

		return "standard issue";
	}

	//------------------------------------------------------------------------------------------------
	//! Server -> all clients. When called from server this runs everywhere but on the server.
	[RplRpc(RplChannel.Reliable, RplRcver.Broadcast)]
	void RpcDo_CnR_Broadcast(string text)
	{
		SCR_ChatPanelManager panel = SCR_ChatPanelManager.GetInstance();
		if (!panel)
			return;

		panel.OnNewMessage(text);
	}

	//------------------------------------------------------------------------------------------------
	void CnR_Broadcast(string text)
	{
		if (!Replication.IsServer())
			return;

		Rpc(RpcDo_CnR_Broadcast, text);
		// The broadcast RPC skips the sender - also show it locally (listen host / SP).
		RpcDo_CnR_Broadcast(text);
	}
}
