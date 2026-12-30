//------------------------------------------------------------------------------------------------
//! Cops and Robbers - prototype core (v0.11)
//!
//! Hooks SCR_BaseGameMode (replicated). Script-only: runs on any scenario whose game mode
//! derives from SCR_BaseGameMode (vanilla Everon scenarios included).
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

	// Town spawn anchors (collected from mission-placed vehicles across the map).
	protected ref array<vector> m_aCnRTownAnchors;
	protected int m_iCnRAnchorLimit;
	protected int m_iCnRLastAnchor;
	protected float m_fCnRScanRadius;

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
		m_aCnRTownAnchors = {};
		m_iCnRAnchorLimit = 32;
		m_iCnRLastAnchor = -1;
		// Whole-map scan for mission vehicles (Everon is roughly 12.8 x 12.8 km).
		m_fCnRScanRadius = 9200.0;
		CnR_InitLocations();

		GetOnPlayerSpawned().Insert(CnR_OnPlayerSpawned);
		GetOnPlayerKilled().Insert(CnR_OnPlayerKilled);
		GetOnControllableDestroyed().Insert(CnR_OnControllableDestroyed);
		GetOnPlayerDisconnected().Insert(CnR_OnPlayerDisconnected);
		GetOnGameEnd().Insert(CnR_OnGameEnd);

		// Server-side crime polling (vehicle theft, speeding). 1 Hz is plenty for car swaps.
		GetGame().GetCallqueue().CallLater(CnR_Tick, 1000, true);

		// Collect the town spawn anchors (mission vehicles) once the scenario has placed them.
		GetGame().GetCallqueue().CallLater(CnR_BuildTownAnchors, 8000, false);

		Print("[CnR] GameMode started (v0.11).", LogLevel.NORMAL);
	}

	//------------------------------------------------------------------------------------------------
	//! Stop the polling when the game mode ends.
	protected void CnR_OnGameEnd()
	{
		GetGame().GetCallqueue().Remove(CnR_Tick);
		GetGame().GetCallqueue().Remove(CnR_BuildTownAnchors);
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
	//! Teleports a freshly spawned player to a random spawn anchor next to a mission vehicle.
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

		if (m_aCnRTownAnchors.IsEmpty())
			CnR_BuildTownAnchors();

		if (m_aCnRTownAnchors.IsEmpty())
		{
			Print("[CnR] Town spawn: no anchors available.", LogLevel.WARNING);
			return;
		}

		// Random anchor every spawn - avoid the same spot twice in a row.
		int count = m_aCnRTownAnchors.Count();
		int idx = Math.RandomInt(0, count);
		if (count > 1 && idx == m_iCnRLastAnchor)
			idx = (idx + 1) % count;
		m_iCnRLastAnchor = idx;
		vector pos = m_aCnRTownAnchors[idx];

		// The client owns its character movement, so the teleport has to run on the owning client (RPC).
		CnR_TeleportPlayer(playerId, pos);

		Print("[CnR] Player " + playerId + " teleport to " + CnR_DescribePosition(pos) + " (anchor " + idx + "/" + count + ").", LogLevel.NORMAL);

		if (playerId == m_iCnRRobberId)
			CnR_GiveRobberPistol(playerId);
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
	//! Collects spawn anchors across the map: for every mission vehicle four spots 3 m around it
	//! (one is picked at random per spawn). Fallback: a small ring around the Kermovan centre.
	protected void CnR_BuildTownAnchors()
	{
		m_aCnRTownAnchors = {};
		m_iCnRLastAnchor = -1;

		BaseWorld world = GetGame().GetWorld();
		if (!world)
			return;

		vector centre = "6400 0 6400";  // map centre for the whole-Everon scan
		centre[1] = world.GetSurfaceY(centre[0], centre[2]);

		world.QueryEntitiesBySphere(centre, m_fCnRScanRadius, CnR_CollectTownAnchor, null, EQueryEntitiesFlags.DYNAMIC);

		if (!m_aCnRTownAnchors.IsEmpty())
		{
			Print("[CnR] Town spawn: " + m_aCnRTownAnchors.Count() + " anchors from mission vehicles (random pick per spawn).", LogLevel.NORMAL);
			return;
		}

		vector town = "6359 0 9668";  // Kermovan, Everon (x east, z north, metres)
		town[1] = world.GetSurfaceY(town[0], town[2]);
		Print("[CnR] Town spawn: no vehicles found on the map, using Kermovan centre fallback.", LogLevel.WARNING);
		for (int i = 0; i < 8; i++)
		{
			float ang = i * 0.7853982;  // 45 degree steps
			vector p = town;
			p[0] = town[0] + Math.Cos(ang) * 6.0;
			p[2] = town[2] + Math.Sin(ang) * 6.0;
			p[1] = world.GetSurfaceY(p[0], p[2]) + 0.3;
			m_aCnRTownAnchors.Insert(p);
		}
	}

	//------------------------------------------------------------------------------------------------
	//! QueryEntitiesBySphere callback: spawn anchors around every vehicle (right, left, rear, front), capped.
	protected bool CnR_CollectTownAnchor(IEntity entity)
	{
		if (!entity)
			return true;

		if (m_aCnRTownAnchors.Count() >= m_iCnRAnchorLimit)
			return false;

		Vehicle vehicle = Vehicle.Cast(entity);
		if (!vehicle)
			return true;

		BaseWorld world = GetGame().GetWorld();
		if (!world)
			return false;

		vector mat[4];
		vehicle.GetWorldTransform(mat);

		vector pos;
		// 3 m around the car: right, left, behind, front (local X right, Z forward).
		for (int i = 0; i < 4; i++)
		{
			if (m_aCnRTownAnchors.Count() >= m_iCnRAnchorLimit)
				break;

			pos = mat[3];
			if (i == 0)
				pos = pos + mat[0] * 3.0;
			else if (i == 1)
				pos = pos - mat[0] * 3.0;
			else if (i == 2)
				pos = pos - mat[2] * 3.0;
			else
				pos = pos + mat[2] * 3.0;

			pos[1] = world.GetSurfaceY(pos[0], pos[2]) + 0.3;
			m_aCnRTownAnchors.Insert(pos);
		}
		return true;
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
	//! Approximate map grid (100 m precision) of an entity's position, e.g. "045 123".
	protected string CnR_GetGridLabel(IEntity entity)
	{
		if (!entity)
			return "unknown";

		return SCR_MapEntity.GetGridLabel(entity.GetOrigin());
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
