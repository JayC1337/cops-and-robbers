//------------------------------------------------------------------------------------------------
//! Cops and Robbers - prototype core (v0.6)
//!
//! Hooks SCR_BaseGameMode (replicated). Script-only: runs on any scenario whose game mode
//! derives from SCR_BaseGameMode (vanilla Everon scenarios included).
//!
//! v0.6 scope:
//!  - role bookkeeping: first player to spawn = robber, everyone else = police
//!  - server -> all clients chat broadcasts via RPC (roles, kills, crimes, upgrade tiers)
//!  - kill hook: robber killed => police win message; robber kills an AI => murder heat
//!  - crime detection: 1 Hz server poll of the robber's vehicle (SCR_CompartmentAccessComponent
//!    .GetVehicle()) => vehicle theft heat + [DISPATCH] broadcast
//!  - speeding: while the robber is in a vehicle, physics speed > 80 km/h => [DISPATCH]
//!    broadcast + heat, re-alerted every 30 s while still speeding
//!  - crime messages carry an approximate map grid (100 m, SCR_MapEntity.GetGridLabel)
//!  - getaway car: a vanilla jeep (M151A2) is spawned next to the robber's spawn point
//!  - heat counter + upgrade tier thresholds 10 / 25 / 50
//! No spawns, teleports, loadouts, economy or own scenario yet (only the getaway car prefab).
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

		GetOnPlayerSpawned().Insert(CnR_OnPlayerSpawned);
		GetOnPlayerKilled().Insert(CnR_OnPlayerKilled);

		// Server-side crime polling (vehicle theft, speeding). 1 Hz is plenty for car swaps.
		GetGame().GetCallqueue().CallLater(CnR_Tick, 1000, true);

		Print("[CnR] GameMode started (v0.6).", LogLevel.NORMAL);
		CnR_Broadcast("[CnR] Cops and Robbers v0.6 - first player to spawn is the robber, everyone else is police.");
	}

	//------------------------------------------------------------------------------------------------
	protected void CnR_OnPlayerSpawned(int playerId, IEntity controlledEntity)
	{
		if (!Replication.IsServer())
			return;

		string playerName = GetGame().GetPlayerManager().GetPlayerName(playerId);

		if (m_iCnRRobberId == 0)
		{
			m_iCnRRobberId = playerId;
			Print("[CnR] Robber: player " + playerId + " (" + playerName + ")", LogLevel.NORMAL);
			CnR_Broadcast(string.Format("[DISPATCH] %1 is the robber. Everyone else is police.", playerName));
			// Give the robber a getaway car a moment after his spawn was processed.
			GetGame().GetCallqueue().CallLater(CnR_SpawnRobberCar, 1500, false);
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
	//! Spawns a vanilla jeep next to the robber's spawn position (getaway car).
	protected void CnR_SpawnRobberCar()
	{
		if (!Replication.IsServer())
			return;

		if (m_iCnRRobberId == 0)
			return;

		ChimeraCharacter robberChar = ChimeraCharacter.Cast(GetGame().GetPlayerManager().GetPlayerControlledEntity(m_iCnRRobberId));
		if (!robberChar)
		{
			Print("[CnR] Getaway car: robber has no character yet.", LogLevel.WARNING);
			return;
		}

		Resource carPrefab = Resource.Load("{94DE32169691AC34}Prefabs/Vehicles/Wheeled/M151A2/M151A2_transport_MERDC.et");
		if (!carPrefab)
		{
			Print("[CnR] Getaway car: prefab could not be loaded.", LogLevel.WARNING);
			return;
		}

		vector mat[4];
		robberChar.GetWorldTransform(mat);
		// Park it 3 m to the side (local X axis) of the spawn point, same heading.
		mat[3] = mat[3] + mat[0] * 3.0;

		EntitySpawnParams params = EntitySpawnParams();
		params.TransformMode = ETransformMode.WORLD;
		params.Transform = mat;

		IEntity car = GetGame().SpawnEntityPrefab(carPrefab, GetGame().GetWorld(), params);
		if (!car)
		{
			Print("[CnR] Getaway car: spawn failed.", LogLevel.WARNING);
			return;
		}

		string grid = CnR_GetGridLabel(car);
		Print("[CnR] Getaway car spawned near grid " + grid, LogLevel.NORMAL);
		CnR_Broadcast(string.Format("[CnR] A getaway car is parked near the robber's spawn (grid %1).", grid));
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
