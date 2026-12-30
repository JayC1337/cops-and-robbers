//------------------------------------------------------------------------------------------------
//! Cops and Robbers - prototype core (v0.7)
//!
//! Hooks SCR_BaseGameMode (replicated). Script-only: runs on any scenario whose game mode
//! derives from SCR_BaseGameMode (vanilla Everon scenarios included).
//!
//! v0.7 scope:
//!  - role bookkeeping: first player to spawn = robber, everyone else = police
//!  - server -> all clients chat broadcasts via RPC (roles, kills, crimes, upgrade tiers)
//!  - kill hook: robber killed => police win message; robber kills an AI => murder heat
//!  - crime detection: 1 Hz server poll of the robber's vehicle (SCR_CompartmentAccessComponent
//!    .GetVehicle()) => vehicle theft heat + [DISPATCH] broadcast
//!  - speeding: while the robber is in a vehicle, physics speed > 80 km/h => [DISPATCH]
//!    broadcast + heat, re-alerted every 30 s while still speeding
//!  - crime messages carry an approximate map grid (100 m, SCR_MapEntity.GetGridLabel)
//!  - town spawn: every player is teleported to Montignac, next to the mission-placed vehicles
//!  - robber gets an M9 pistol + 3 magazines after the town teleport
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

	// Town spawn anchors (collected from mission-placed vehicles near the town centre).
	protected ref array<vector> m_aCnRTownAnchors;
	protected int m_iCnRAnchorCursor;
	protected int m_iCnRAnchorLimit;
	protected float m_fCnRTownRadius;

	// Temporary diagnostic counter (vehicle scan on game start).
	protected int m_iCnRDiagCount;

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
		m_iCnRAnchorCursor = 0;
		m_iCnRAnchorLimit = 12;
		// Montignac (Everon) town centre, game coordinates (x east, z north) in metres.
		m_fCnRTownRadius = 220.0;

		GetOnPlayerSpawned().Insert(CnR_OnPlayerSpawned);
		GetOnPlayerKilled().Insert(CnR_OnPlayerKilled);

		// Server-side crime polling (vehicle theft, speeding). 1 Hz is plenty for car swaps.
		GetGame().GetCallqueue().CallLater(CnR_Tick, 1000, true);

		// Collect the town spawn anchors (mission vehicles) once the scenario has placed them.
		GetGame().GetCallqueue().CallLater(CnR_BuildTownAnchors, 8000, false);

		// TEMP diagnostic: where are the mission vehicles on the map?
		m_iCnRDiagCount = 0;
		GetGame().GetCallqueue().CallLater(CnR_DiagScanVehicles, 12000, false);

		Print("[CnR] GameMode started (v0.7).", LogLevel.NORMAL);
		CnR_Broadcast("[CnR] Cops and Robbers v0.7 - first player to spawn is the robber, everyone else is police.");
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
			string grid = CnR_GetGridLabel(robberEntity);
			Print("[CnR] Robber killed victim (playerId " + victimId + ") near grid " + grid, LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] The robber has killed someone near grid %1.", grid));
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
			string theftGrid = CnR_GetGridLabel(vehicle);
			Print("[CnR] Robber entered vehicle " + vehicleName + " near grid " + theftGrid, LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] Vehicle theft! The robber took a %1 near grid %2.", vehicleName, theftGrid));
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
				string speedGrid = CnR_GetGridLabel(vehicle);
				Print("[CnR] Robber speeding: " + speedInt + " km/h (limit " + Math.Round(m_fCnRSpeedLimitKmh) + ") near grid " + speedGrid, LogLevel.NORMAL);
				CnR_Broadcast(string.Format("[DISPATCH] Speeding! The robber is doing %1 km/h (limit %2) near grid %3.", speedInt, Math.Round(m_fCnRSpeedLimitKmh), speedGrid));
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

		int idx = m_iCnRAnchorCursor % m_aCnRTownAnchors.Count();
		m_iCnRAnchorCursor++;
		vector pos = m_aCnRTownAnchors[idx];

		ent.SetOrigin(pos);
		Print("[CnR] Player " + playerId + " spawned in town near grid " + CnR_GetGridLabel(ent), LogLevel.NORMAL);

		if (playerId == m_iCnRRobberId)
			CnR_GiveRobberPistol(playerId);
	}

	//------------------------------------------------------------------------------------------------
	//! Collects spawn anchors around the town centre: for every mission-placed vehicle within
	//! m_fCnRTownRadius one spot ~2.8 m beside the car. Fallback: a small ring around the centre.
	protected void CnR_BuildTownAnchors()
	{
		m_aCnRTownAnchors = {};

		BaseWorld world = GetGame().GetWorld();
		if (!world)
			return;

		vector centre = "4775 0 7094";  // Montignac, Everon (x east, z north, metres)
		centre[1] = world.GetSurfaceY(centre[0], centre[2]);

		world.QueryEntitiesBySphere(centre, m_fCnRTownRadius, CnR_CollectTownAnchor, null, EQueryEntitiesFlags.DYNAMIC);

		if (!m_aCnRTownAnchors.IsEmpty())
		{
			Print("[CnR] Town spawn: " + m_aCnRTownAnchors.Count() + " anchors from vehicles near grid " + SCR_MapEntity.GetGridLabel(centre), LogLevel.NORMAL);
			return;
		}

		Print("[CnR] Town spawn: no vehicles within " + m_fCnRTownRadius + " m of grid " + SCR_MapEntity.GetGridLabel(centre) + ", using centre fallback.", LogLevel.WARNING);
		for (int i = 0; i < 8; i++)
		{
			float ang = i * 0.7853982;  // 45 degree steps
			vector p = centre;
			p[0] = centre[0] + Math.Cos(ang) * 6.0;
			p[2] = centre[2] + Math.Sin(ang) * 6.0;
			p[1] = world.GetSurfaceY(p[0], p[2]) + 0.3;
			m_aCnRTownAnchors.Insert(p);
		}
	}

	//------------------------------------------------------------------------------------------------
	//! QueryEntitiesBySphere callback: one spawn anchor beside every vehicle, capped.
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
		vector pos = mat[3] + mat[0] * 2.8;  // beside the car (local X axis)
		pos[1] = GetGame().GetWorld().GetSurfaceY(pos[0], pos[2]) + 0.3;
		m_aCnRTownAnchors.Insert(pos);
		return true;
	}

	//------------------------------------------------------------------------------------------------
	//! TEMP diagnostic: scan the whole Everon map for vehicles and log them with grid labels.
	protected void CnR_DiagScanVehicles()
	{
		if (!Replication.IsServer())
			return;

		BaseWorld world = GetGame().GetWorld();
		if (!world)
			return;

		m_iCnRDiagCount = 0;
		vector centre = "6400 0 6400";
		centre[1] = world.GetSurfaceY(centre[0], centre[2]);
		world.QueryEntitiesBySphere(centre, 9000.0, CnR_DiagVehicle, null, EQueryEntitiesFlags.DYNAMIC);
		Print("[CnR] DIAG vehicles total: " + m_iCnRDiagCount, LogLevel.NORMAL);
	}

	//------------------------------------------------------------------------------------------------
	protected bool CnR_DiagVehicle(IEntity entity)
	{
		Vehicle vehicle = Vehicle.Cast(entity);
		if (!vehicle)
			return true;

		m_iCnRDiagCount++;
		if (m_iCnRDiagCount <= 80)
		{
			string nm = FilePath.StripPath(vehicle.GetPrefabData().GetPrefabName().GetPath());
			Print("[CnR] DIAG vehicle " + nm + " grid " + CnR_GetGridLabel(vehicle), LogLevel.NORMAL);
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
