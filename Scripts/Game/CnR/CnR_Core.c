//------------------------------------------------------------------------------------------------
//! Cops and Robbers - prototype core (v0.9)
//!
//! Hooks SCR_BaseGameMode (replicated). Script-only: runs on any scenario whose game mode
//! derives from SCR_BaseGameMode (vanilla Everon scenarios included).
//!
//! v0.9 scope:
//!  - role bookkeeping: first player to spawn = robber, everyone else = police
//!  - server -> all clients chat broadcasts via RPC (roles, kills, crimes, upgrade tiers)
//!  - kill hook: robber killed => police win message; robber kills an AI => murder heat
//!  - crime detection: 1 Hz server poll of the robber's vehicle (SCR_CompartmentAccessComponent
//!    .GetVehicle()) => vehicle theft heat + [DISPATCH] broadcast
//!  - speeding: while the robber is in a vehicle, physics speed > 80 km/h => [DISPATCH]
//!    broadcast + heat, re-alerted every 30 s while still speeding
//!  - crime messages carry a coarse region instead of a grid: "south of Montignac" / "in Kermovan"
//!  - town spawn: every player is teleported to a RANDOM anchor beside a mission vehicle
//!    (4 spots around each of the map's vehicles; SCR_Global.TeleportPlayer)
//!  - robber gets an M9 pistol + 3 magazines if his loadout has no handgun yet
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
		m_fCnRScanRadius = 9000.0;
		CnR_InitLocations();

		GetOnPlayerSpawned().Insert(CnR_OnPlayerSpawned);
		GetOnPlayerKilled().Insert(CnR_OnPlayerKilled);

		// Server-side crime polling (vehicle theft, speeding). 1 Hz is plenty for car swaps.
		GetGame().GetCallqueue().CallLater(CnR_Tick, 1000, true);

		// Collect the town spawn anchors (mission vehicles) once the scenario has placed them.
		GetGame().GetCallqueue().CallLater(CnR_BuildTownAnchors, 8000, false);

		Print("[CnR] GameMode started (v0.9).", LogLevel.NORMAL);
		CnR_Broadcast("[CnR] Cops and Robbers v0.9 - first player to spawn is the robber, everyone else is police.");
	}

	//------------------------------------------------------------------------------------------------
	protected void CnR_OnPlayerSpawned(int playerId, IEntity controlledEntity)
	{
		if (!Replication.IsServer())
			return;

		string playerName = GetGame().GetPlayerManager().GetPlayerName(playerId);

		// Every player is moved into the town (mission-placed cars stand there) shortly after spawning.
		GetGame().GetCallqueue().CallLater(CnR_TeleportToTown, 1500, false, controlledEntity, playerId);

		if (m_iCnRRobberId == 0)
		{
			m_iCnRRobberId = playerId;
			Print("[CnR] Robber: player " + playerId + " (" + playerName + ")", LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] %1 is the robber. Everyone else is police.", playerName));
			return;
		}

		if (playerId == m_iCnRRobberId)
			return;

		if (!m_aCnRCops.Contains(playerId))
			m_aCnRCops.Insert(playerId);

		Print("[CnR] Cop: player " + playerId + " (" + playerName + ")", LogLevel.NORMAL);
		CnR_Broadcast(string.Format("[DISPATCH] %1 joined the police. Police tier %2, heat %3.", playerName, m_iCnRTier, m_iCnRHeat));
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
			string killerName = "unknown";
			if (killerId > 0)
				killerName = GetGame().GetPlayerManager().GetPlayerName(killerId);

			Print("[CnR] Robber killed by player " + killerId + " (" + killerName + ")", LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] The robber was killed by %1. Police win the round.", killerName));
			// Round reset / new robber election is v0.5 (needs round state).
			return;
		}

		if (killerId == m_iCnRRobberId)
		{
			IEntity robberEntity = GetGame().GetPlayerManager().GetPlayerControlledEntity(m_iCnRRobberId);
			string place = CnR_GetLocationText(robberEntity);
			Print("[CnR] Robber killed victim (playerId " + victimId + ") - " + place, LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] The robber has killed someone, %1.", place));
			CnR_AddHeat(3, "murder");
		}
	}

	//------------------------------------------------------------------------------------------------
	//! Server-only 1 Hz poll. Reports each vehicle the robber climbs into as a theft and
	//! watches the speed of the vehicle the robber is currently in.
	protected void CnR_Tick()
	{
		if (!Replication.IsServer())
			return;

		if (m_iCnRRobberId == 0)
			return;

		IEntity robberEntity = GetGame().GetPlayerManager().GetPlayerControlledEntity(m_iCnRRobberId);
		ChimeraCharacter robberChar = ChimeraCharacter.Cast(robberEntity);
		if (!robberChar)
		{
			m_pCnRLastVehicle = null;
			m_iCnRSpeedCooldown = 0;
			return;
		}

		SCR_CompartmentAccessComponent access = SCR_CompartmentAccessComponent.Cast(robberChar.FindComponent(SCR_CompartmentAccessComponent));
		if (!access)
			return;

		IEntity vehicle = access.GetVehicle();
		if (!vehicle)
		{
			m_pCnRLastVehicle = null;
			m_iCnRSpeedCooldown = 0;
			return;
		}

		// Theft: first tick the robber is in this vehicle.
		if (vehicle != m_pCnRLastVehicle)
		{
			m_pCnRLastVehicle = vehicle;
			string vehicleName = FilePath.StripPath(vehicle.GetPrefabData().GetPrefabName().GetPath());
			string theftPlace = CnR_GetLocationText(vehicle);
			Print("[CnR] Robber entered vehicle " + vehicleName + " - " + theftPlace, LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] Vehicle theft! The robber took a %1, %2.", vehicleName, theftPlace));
			CnR_AddHeat(5, "vehicle theft");
		}

		// Speeding: 1 Hz check, re-alert every 30 s while still over the limit.
		if (m_iCnRSpeedCooldown > 0)
			m_iCnRSpeedCooldown--;

		if (m_iCnRSpeedCooldown <= 0)
		{
			float speedKmh = CnR_GetVehicleSpeedKmh(vehicle);
			if (speedKmh > m_fCnRSpeedLimitKmh)
			{
				int speedInt = Math.Round(speedKmh);
				string speedPlace = CnR_GetLocationText(vehicle);
				Print("[CnR] Robber speeding: " + speedInt + " km/h (limit " + Math.Round(m_fCnRSpeedLimitKmh) + ") - " + speedPlace, LogLevel.NORMAL);
				CnR_Broadcast(string.Format("[DISPATCH] Speeding! The robber is doing %1 km/h (limit %2), %3.", speedInt, Math.Round(m_fCnRSpeedLimitKmh), speedPlace));
				CnR_AddHeat(2, "speeding");
				m_iCnRSpeedCooldown = 30;
			}
		}
	}

	//------------------------------------------------------------------------------------------------
	//! Teleports a freshly spawned player into the town, next to a mission-placed vehicle.
	protected void CnR_TeleportToTown(IEntity playerEntity, int playerId)
	{
		if (!Replication.IsServer())
			return;

		IEntity ent = playerEntity;
		if (!ent)
			ent = GetGame().GetPlayerManager().GetPlayerControlledEntity(playerId);
		if (!ent)
		{
			Print("[CnR] Town spawn: no entity for player " + playerId + ".", LogLevel.WARNING);
			return;
		}

		if (m_aCnRTownAnchors.IsEmpty())
			CnR_BuildTownAnchors();

		if (m_aCnRTownAnchors.IsEmpty())
		{
			Print("[CnR] Town spawn: no anchors available.", LogLevel.WARNING);
			return;
		}

		// Random anchor every spawn (not a fixed order) - avoid the same spot twice in a row.
		int count = m_aCnRTownAnchors.Count();
		int idx = Math.RandomInt(0, count - 1);
		if (count > 1 && idx == m_iCnRLastAnchor)
			idx = (idx + 1) % count;
		m_iCnRLastAnchor = idx;
		vector pos = m_aCnRTownAnchors[idx];

		// entity.SetOrigin alone gets overwritten by the owning client - TeleportPlayer is the engine-safe way.
		bool teleported = SCR_Global.TeleportPlayer(playerId, pos);
		if (!teleported)
		{
			ent.SetOrigin(pos);
			Print("[CnR] Town spawn: TeleportPlayer failed, used SetOrigin fallback.", LogLevel.WARNING);
		}

		Print("[CnR] Player " + playerId + " teleported to town near grid " + CnR_GetGridLabel(ent), LogLevel.NORMAL);

		if (playerId == m_iCnRRobberId)
			CnR_GiveRobberPistol(playerId);
	}

	//------------------------------------------------------------------------------------------------
	//! Collects spawn anchors across the map: for every mission vehicle four spots 3 m around it
	//! (one is picked at random per spawn). Fallback: a small ring around the Kermovan centre.
	protected void CnR_BuildTownAnchors()
	{
		m_aCnRTownAnchors = {};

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
			return true;

		Vehicle vehicle = Vehicle.Cast(entity);
		if (!vehicle)
			return true;

		vector mat[4];
		vehicle.GetWorldTransform(mat);

		BaseWorld world = GetGame().GetWorld();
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

		Resource pistolPrefab = Resource.Load("{1353C6EAD1DCFE43}Prefabs/Weapons/Handguns/M9/Handgun_M9.et");
		Resource magPrefab = Resource.Load("{9C05543A503DB80E}Prefabs/Weapons/Magazines/Magazine_9x19_M9_15rnd_Ball.et");
		if (!pistolPrefab || !magPrefab)
		{
			Print("[CnR] Robber pistol: prefab could not be loaded.", LogLevel.WARNING);
			return;
		}

		// The mission loadout may already hand out an M9 + magazines - do not duplicate it then.
		int existingM9 = inventory.CountItem(SCR_ResourceNamePredicate("{1353C6EAD1DCFE43}Prefabs/Weapons/Handguns/M9/Handgun_M9.et"), EStoragePurpose.PURPOSE_ANY);
		if (existingM9 > 0)
		{
			Print("[CnR] Robber pistol: loadout already has an M9, skipping the grant.", LogLevel.NORMAL);
			return;
		}

		inventory.InsertItem(GetGame().SpawnEntityPrefab(pistolPrefab));
		for (int i = 0; i < 3; i++)
			inventory.InsertItem(GetGame().SpawnEntityPrefab(magPrefab));

		Print("[CnR] Robber got an M9 pistol + 3 magazines.", LogLevel.NORMAL);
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
			float d = vector.DistanceSq(pos, m_aCnRLocPos[i]);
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

		// GetVelocity() is in m/s.
		return physics.GetVelocity().Length() * 3.6;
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
	}
}
