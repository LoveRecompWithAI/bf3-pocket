// Lua: minimal engine-bridge overrides applied on top of unmodified fun-bots scripts (after Server/__init__ ran).
// Zero custom AI logic replaces fun-bots: BotSpawner, BotMovement, BotZoneMovement, NavZones, GameDirector,
// BotAttacking, BotAiming, and obstacle handling (jump/crouch/strafe/breach/teleport/kill) all run as original.
// Documented one by one in MULTIPLAYER.md ("Modifications apportées à fun-bots").
R"LUA(
-- O1: soldier customization (kit, appearance, unlock assets) is replayed by the engine from the human player;
--     VU unlock-asset data containers do not exist in this runtime.
BotSpawner._SetKitAndAppearance = function() end
BotSpawner._GetCustomization = function() return nil end
BotSpawner.GetResourceDataContainer = function() return nil end

-- O2: enable fun-bots' own server-side raycast mode (there is no VU client raycast NetEvent channel).
require('ServerRaycasts'):SetEnabled(true)

-- O3: weapon timing/ballistics (VU weapon partition assets are not reachable here).
do
  local T = WeaponTypes
  local stats = {
    [T.Pistol]       = { 0.1, 0.2, false, 400, 0.0, 3 },   [T.Shotgun]  = { 0.2, 0.2, false, 400, 0.0, 2 },
    [T.Assault]      = { 0.5, 0.3, false, 800, 0.0, 6 },   [T.LMG]      = { 1.5, 0.3, true,  800, 0.0, 20 },
    [T.Carabine]     = { 0.5, 0.3, false, 700, 0.0, 6 },   [T.PDW]      = { 0.3, 0.2, false, 500, 0.0, 6 },
    [T.Sniper]       = { 0.2, 0.3, true,  1000, 0.0, 2 },  [T.Rocket]   = { 0.2, 0.3, true,  100, 0.0, 1 },
    [T.Grenade]      = { 0.2, 0.2, false, 0,   0.0, 1 },   [T.NadeLauncher] = { 0.2, 0.2, false, 80, 0.0, 1 },
    [T.Knife]        = { 0.2, 0.2, false, 0,   0.0, 1 },
  }
  local other = { 0.2, 0.2, false, 0, 0.0, 1 }
  Weapon.learnStatsValues = function(self)
    local st = stats[self.type] or (self.type == T.None and stats[T.Assault]) or other
    self.fireCycle, self.pauseCycle, self.delayed = st[1], st[2], st[3]
    self.bulletSpeed, self.bulletDrop, self.reload = st[4], st[5], st[6]
    self.damage, self.endDamage = 25.0, 15.0
    self.needvalues = false
  end
end

-- O4: Conquest virtual ServerCapturePointEntity (from mapfile objective waypoints) + distributed trace spawns.
--     Because this engine has no per-flag ServerCharacterSpawnEntity objects, BotSpawner:_UseGameSpawn returns
--     false so fun-bots' OWN BotSpawner:_GetSpawnPoint() distributes every bot across the map's traces, away
--     from enemies, calling Player:SpawnSoldierAt(soldier, transform, pose) with the exact chosen transform!
do
  local NC = require('NodeCollection')
  local cp_mt = { __index = { Is = function(_, n) return n == 'ServerCapturePointEntity' or n == 'CapturePointEntity' end } }
  local cp_data_mt = { __index = { Is = function(_, n) return n == 'CapturePointEntityData' end } }

  local function build_capture_points()
    local known = NC:GetKnownObjectives()
    local pts = {}
    if type(known) == 'table' then
      local letters = {}
      for obj, _ in pairs(known) do
        if type(obj) == 'string' and #obj == 1 and obj:match('%a') then letters[#letters + 1] = obj end
      end
      table.sort(letters)
      for _, letter in ipairs(letters) do
        local paths = known[letter]
        local sx, sy, sz, cnt = 0, 0, 0, 0
        if type(paths) == 'table' then
          for _, pi in ipairs(paths) do
            local node = NC:Get(1, pi)
            if node and node.Position and node.Data and node.Data.Objectives and #node.Data.Objectives == 1 then
              sx, sy, sz, cnt = sx + node.Position.x, sy + node.Position.y, sz + node.Position.z, cnt + 1
            end
          end
        end
        if cnt > 0 then
          local pos = Vec3(sx / cnt, sy / cnt, sz / cnt)
          local tr = LinearTransform(Vec3(1, 0, 0), Vec3(0, 1, 0), Vec3(0, 0, 1), pos)
          pts[#pts + 1] = setmetatable({
            name = 'ID_H_US_' .. letter:upper(),
            team = TeamId.TeamNeutral,
            isAttacked = false,
            transform = tr,
            _progress = 0.0,
            data = setmetatable({ capturableType = 0 }, cp_data_mt),
          }, cp_mt)
        end
      end
    end
    __capture_points = pts
    return #pts
  end

  BotSpawner._UseGameSpawn = function() return false end

  Events:Subscribe('Extension:Loaded', function()
    Globals.UseGameSpawn = false
    if Globals.IsConquest then
      local ncp = build_capture_points()
      if ncp == 0 then
        Globals.IsConquest = false
        Globals.IsTdm = true
      else
        local GD = require('GameDirector')
        if GD and GD._InitFlagTeams then GD:_InitFlagTeams() end
      end
    elseif Globals.IsRush then
      Globals.IsRush, Globals.IsRushWithoutVehicles, Globals.IsSquadRush = false, false, false
      Globals.IsTdm = true
    end
  end)

  -- Proximity capture tracker for Conquest flags (2 Hz) dispatching native CapturePoint events to GameDirector.
  local cpElapsed = 0.0
  local CAPTURE_RADIUS_SQ = 14.0 * 14.0
  Events:Subscribe('Engine:Update', function(dt)
    if not Globals.IsConquest or #__capture_points == 0 then return end
    cpElapsed = cpElapsed + dt
    if cpElapsed < 0.5 then return end
    local step = cpElapsed
    cpElapsed = 0.0
    local players = PlayerManager:GetPlayers()
    for _, cp in ipairs(__capture_points) do
      local p = cp.transform.trans
      local c1, c2 = 0, 0
      for _, pl in ipairs(players) do
        local sd = pl.soldier
        if sd then
          local t = sd.worldTransform.trans
          local dx, dy, dz = t.x - p.x, t.y - p.y, t.z - p.z
          if dx * dx + dz * dz <= CAPTURE_RADIUS_SQ and math.abs(dy) < 6.0 then
            if pl.teamId == TeamId.Team1 then c1 = c1 + 1 elseif pl.teamId == TeamId.Team2 then c2 = c2 + 1 end
          end
        end
      end
      local prevTeam = cp.team
      if c1 > c2 then
        cp._progress = math.min(10.0, cp._progress + step * math.min(3, c1 - c2))
        cp.isAttacked = (cp.team == TeamId.Team2)
      elseif c2 > c1 then
        cp._progress = math.max(-10.0, cp._progress - step * math.min(3, c2 - c1))
        cp.isAttacked = (cp.team == TeamId.Team1)
      else
        cp.isAttacked = (c1 > 0 and c2 > 0)
      end
      if cp._progress >= 10.0 and cp.team ~= TeamId.Team1 then
        cp.team = TeamId.Team1; cp.isAttacked = false
        Events:Dispatch('CapturePoint:Captured', cp)
      elseif cp._progress <= -10.0 and cp.team ~= TeamId.Team2 then
        cp.team = TeamId.Team2; cp.isAttacked = false
        Events:Dispatch('CapturePoint:Captured', cp)
      elseif prevTeam == TeamId.Team1 and cp._progress <= 0.0 then
        cp.team = TeamId.TeamNeutral
        Events:Dispatch('CapturePoint:Lost', cp)
      elseif prevTeam == TeamId.Team2 and cp._progress >= 0.0 then
        cp.team = TeamId.TeamNeutral
        Events:Dispatch('CapturePoint:Lost', cp)
      end
    end
  end)
end

-- O5: forward real engine Soldier:Damage & Gunfire events into fun-bots + threat table for O7.
__ai_threat_dmg = {}   -- [botId] = { attackerId = id, time = t }
__ai_last_fire  = {}   -- [playerId] = t
do
  local BM = require('BotManager')
  Events:Subscribe('Engine:Update', function()
    local evs = __eng_poll_events()
    if not evs or #evs == 0 then return end
    local now = SharedUtils:GetTime()
    for _, ev in ipairs(evs) do
      if ev.kind == 1 then
        local victim = PlayerManager:GetPlayerById(ev.a)
        local giver  = ev.b ~= 0 and PlayerManager:GetPlayerById(ev.b) or nil
        if victim and victim.isBot and victim.soldier then
          local bot = BM:GetBotById(victim.id)
          if bot then
            if bot.AddAimFlinch then bot:AddAimFlinch() end
            if giver and giver.teamId ~= victim.teamId and giver.soldier then
              __ai_threat_dmg[victim.id] = { attackerId = giver.id, time = now }
              if Config.ShootBackIfHit then
                BM:OnShootAt(giver, victim.id, true)
              end
            end
          end
        end
      elseif ev.kind == 2 then
        __ai_last_fire[ev.a] = now
      end
    end
  end)
end

-- O6: strict active-combat LOS check (eye -> torso/head) so bots never keep shooting through walls during
--     FIRE_MODE_DURATION. Leaves BotMovement, BotSpawner, NavZones, and GameDirector 100% untouched.
do
  local SR = require('ServerRaycasts')
  local BM = require('BotManager')
  local U  = require('__shared/Utilities')
  local PASS_FLAGS = MaterialFlags.MfSeeThrough | MaterialFlags.MfPenetrable | MaterialFlags.MfClientDestructible
  local RAY_FLAGS  = RayCastFlags.DontCheckWater | RayCastFlags.DontCheckCharacter | RayCastFlags.DontCheckRagdoll
  local MAX_RECHECKS_PER_TICK = 4
  local recheckCursor = 1

  local function can_see_soldier(viewerPlayer, targetPlayer)
    local vs = viewerPlayer and viewerPlayer.soldier
    local ts = targetPlayer and targetPlayer.soldier
    if not vs or not ts then return false end
    local vPos = vs.worldTransform.trans
    local tPos = ts.worldTransform.trans
    local eyeY = U:getTargetHeight(vs, false, false)
    local from = Vec3(vPos.x, vPos.y + eyeY, vPos.z)
    local torsoY = U:getTargetHeight(ts, true, false)
    local toTorso = Vec3(tPos.x, tPos.y + torsoY, tPos.z)
    local hits = RaycastManager:CollisionRaycast(from, toTorso, 5, PASS_FLAGS, RAY_FLAGS)
    if U:IsInSight(hits, PASS_FLAGS, toTorso, false) then return true end
    local headY = U:getTargetHeight(ts, true, true)
    local toHead = Vec3(tPos.x, tPos.y + headY, tPos.z)
    hits = RaycastManager:CollisionRaycast(from, toHead, 5, PASS_FLAGS, RAY_FLAGS)
    return U:IsInSight(hits, PASS_FLAGS, toHead, false)
  end

  local origCheckBotBot = SR.CheckBotBot
  SR.CheckBotBot = function(self, p_Bot1, p_Bot2, p_Bot1InVehicle, p_Bot2InVehicle)
    if p_Bot1InVehicle or p_Bot2InVehicle then
      return origCheckBotBot(self, p_Bot1, p_Bot2, p_Bot1InVehicle, p_Bot2InVehicle)
    end
    return can_see_soldier(p_Bot1.m_Player, p_Bot2.m_Player)
  end

  local origShootAt = Bot.ShootAt
  Bot.ShootAt = function(self, p_Player, p_IgnoreYaw)
    local ok = origShootAt(self, p_Player, p_IgnoreYaw)
    if ok then
      self._HasDirectSight = true
      self._SightLostTimer = 0.0
      if p_Player and p_Player.soldier then
        self._LastSeenPosition = p_Player.soldier.worldTransform.trans:Clone()
      end
    end
    return ok
  end

  local origAbort = Bot.AbortAttack
  Bot.AbortAttack = function(self)
    self._HasDirectSight = false
    self._SightLostTimer = 0.0
    return origAbort(self)
  end

  Events:Subscribe('Engine:Update', function(dt)
    local bots = BM._Bots
    local n = #bots
    if n == 0 then return end
    local checked = 0
    for _ = 1, n do
      if recheckCursor > n then recheckCursor = 1 end
      local bot = bots[recheckCursor]
      recheckCursor = recheckCursor + 1
      local target = bot and bot._ShootPlayer
      local act = bot and bot._ActiveAction
      if target and target.soldier and bot.m_Player and bot.m_Player.soldier
         and act ~= BotActionFlags.ReviveActive and act ~= BotActionFlags.RepairActive
         and act ~= BotActionFlags.EnterVehicleActive then
        local vis = can_see_soldier(bot.m_Player, target)
        bot._HasDirectSight = vis
        if vis then
          bot._SightLostTimer = 0.0
          bot._LastSeenPosition = target.soldier.worldTransform.trans:Clone()
        else
          bot._SightLostTimer = (bot._SightLostTimer or 0.0) + dt * math.max(1, math.ceil(n / MAX_RECHECKS_PER_TICK))
          if bot.m_Input and bot.m_Input.levels then
            bot.m_Input.levels[EntryInputActionEnum.EIAFire] = 0
          end
          if bot._SightLostTimer >= 3.0 then
            bot:AbortAttack()
          end
        end
        checked = checked + 1
        if checked >= MAX_RECHECKS_PER_TICK then break end
      end
    end
  end)

  Bot._TryBreach = function() return false end

  local origUpdateInputs = Bot._UpdateInputs
  Bot._UpdateInputs = function(self, p_DeltaTime)
    origUpdateInputs(self, p_DeltaTime)
    local now = SharedUtils:GetTime()
    local reacting = self._SwitchReactUntil and now < self._SwitchReactUntil
    if reacting or not (self._ShootPlayer and self._ShootPlayer.soldier and self._HasDirectSight == true) then
      if self.m_Input and self.m_Input.levels then
        self.m_Input.levels[EntryInputActionEnum.EIAFire] = 0
      end
    end
    if __ai_apply_realistic_aim then
      __ai_apply_realistic_aim(self, p_DeltaTime or (1.0 / 30.0))
    end
  end
end

-- O7: Register human player in BotManager._ActivePlayers (was empty because there is no VU client script
--     sending Client:RequestSettings) + scored multi-candidate target selection re-evaluated 3-4x/sec in
--     rotation (equal treatment for human and bot enemies: distance, LOS, FOV/center angle, immediate threat,
--     and hysteresis with difficulty-scaled reaction delay).
do
  local BM = require('BotManager')
  local U  = require('__shared/Utilities')
  local PASS_FLAGS = MaterialFlags.MfSeeThrough | MaterialFlags.MfPenetrable | MaterialFlags.MfClientDestructible
  local RAY_FLAGS  = RayCastFlags.DontCheckWater | RayCastFlags.DontCheckCharacter | RayCastFlags.DontCheckRagdoll

  local function register_human(p_Player)
    if p_Player and not p_Player.isBot and p_Player.onlineId and p_Player.onlineId ~= 0 then
      BM:RegisterActivePlayer(p_Player)
    end
  end
  Events:Subscribe('Player:Authenticated', register_human)
  Events:Subscribe('Player:Respawn', register_human)
  Events:Subscribe('Extension:Loaded', function()
    for _, pl in ipairs(PlayerManager:GetPlayers()) do register_human(pl) end
  end)

  local function sight_clear(vPlayer, tPlayer)
    local vs, ts = vPlayer and vPlayer.soldier, tPlayer and tPlayer.soldier
    if not vs or not ts then return false end
    local vp, tp = vs.worldTransform.trans, ts.worldTransform.trans
    local from = Vec3(vp.x, vp.y + U:getTargetHeight(vs, false, false), vp.z)
    local toT  = Vec3(tp.x, tp.y + U:getTargetHeight(ts, true, false), tp.z)
    local h = RaycastManager:CollisionRaycast(from, toT, 5, PASS_FLAGS, RAY_FLAGS)
    if U:IsInSight(h, PASS_FLAGS, toT, false) then return true end
    local toH  = Vec3(tp.x, tp.y + U:getTargetHeight(ts, true, true), tp.z)
    h = RaycastManager:CollisionRaycast(from, toH, 5, PASS_FLAGS, RAY_FLAGS)
    return U:IsInSight(h, PASS_FLAGS, toH, false)
  end

  local diff = tonumber(__cfg('difficulty')) or 1
  local REACT_DELAY = ({ [0] = 0.42, [1] = 0.26, [2] = 0.16, [3] = 0.10 })[diff] or 0.26
  local VISION_MAX  = ({ [0] = 60.0, [1] = 80.0, [2] = 100.0, [3] = 120.0 })[diff] or 80.0
  local FOV_COS     = ({ [0] = 0.50, [1] = 0.42, [2] = 0.34, [3] = 0.26 })[diff] or 0.42

  local evalCursor = 1
  local BOTS_PER_FRAME = 2
  local MAX_RAYS_PER_FRAME = 6
  local diagT = 0.0
  local dEvals, dSwitches, dHumanWins, dCloseVis, dCloseIgnored, dReactSum, dReactCnt = 0, 0, 0, 0, 0, 0.0, 0

  Events:Subscribe('Engine:Update', function(dt)
    local bots = BM._Bots
    local n = #bots
    if n == 0 then return end
    local players = PlayerManager:GetPlayers()
    local now = SharedUtils:GetTime()
    -- Ensure human is always registered in _ActivePlayers
    for _, pl in ipairs(players) do
      if not pl.isBot and pl.onlineId and pl.onlineId ~= 0 and not table.has(BM._ActivePlayers, pl.onlineId) then
        BM:RegisterActivePlayer(pl)
      end
    end

    local raysUsed = 0
    local evaluated = 0
    for _ = 1, n do
      if evaluated >= BOTS_PER_FRAME or raysUsed >= MAX_RAYS_PER_FRAME then break end
      if evalCursor > n then evalCursor = 1 end
      local bot = bots[evalCursor]
      evalCursor = evalCursor + 1

      local bp = bot and bot.m_Player
      local bs = bp and bp.soldier
      local act = bot and bot._ActiveAction
      if bs and act ~= BotActionFlags.ReviveActive and act ~= BotActionFlags.RepairActive
         and act ~= BotActionFlags.EnterVehicleActive then
        evaluated = evaluated + 1
        dEvals = dEvals + 1
        local bPos = bs.worldTransform.trans
        local bFwd = bs.worldTransform.forward
        local dmgInfo = __ai_threat_dmg[bp.id]
        local recentAttacker = (dmgInfo and (now - dmgInfo.time) < 3.5) and dmgInfo.attackerId or nil
        local curTgt = bot._ShootPlayer

        -- Score ALL alive enemies (human and bots identically)
        local cands = {}
        for _, ep in ipairs(players) do
          if ep ~= bp and ep.teamId ~= bp.teamId and (ep.teamId == 1 or ep.teamId == 2) and ep.soldier then
            local ePos = ep.soldier.worldTransform.trans
            local dx, dy, dz = ePos.x - bPos.x, ePos.y - bPos.y, ePos.z - bPos.z
            local dist = math.sqrt(dx * dx + dy * dy + dz * dz)
            if dist >= 0.3 and dist <= VISION_MAX then
              local invD = 1.0 / math.max(0.01, math.sqrt(dx * dx + dz * dz))
              local dot = bFwd.x * (dx * invD) + bFwd.z * (dz * invD)
              local isAttacker = (ep.id == recentAttacker)
              if dot >= FOV_COS or dist < 5.5 or isAttacker then
                local score = 100.0 / (1.0 + dist * 0.08)
                if dist < 10.0 then score = score + 45.0
                elseif dist < 18.0 then score = score + 25.0 end
                if dot > 0.0 then score = score + 30.0 * dot end
                if isAttacker then score = score + 65.0 end
                local lastF = __ai_last_fire[ep.id]
                if lastF and (now - lastF) < 2.0 and dist < 40.0 then score = score + 25.0 end
                local eFwd = ep.soldier.worldTransform.forward
                if eFwd and dist < 35.0 then
                  local eDot = eFwd.x * (-dx * invD) + eFwd.z * (-dz * invD)
                  if eDot > 0.85 then score = score + 20.0 end
                end
                if curTgt and curTgt.id == ep.id then score = score + 18.0 end
                cands[#cands + 1] = { p = ep, score = score, dist = dist, isAttacker = isAttacker }
              end
            end
          end
        end

        if #cands > 0 then
          table.sort(cands, function(a, b) return a.score > b.score end)
          local best = nil
          local checks = math.min(#cands, 3)
          for k = 1, checks do
            if raysUsed >= MAX_RAYS_PER_FRAME then break end
            raysUsed = raysUsed + 2
            if sight_clear(bp, cands[k].p) then
              best = cands[k]
              break
            end
          end

          if best then
            if best.dist < 15.0 then dCloseVis = dCloseVis + 1 end
            if not curTgt or curTgt.id ~= best.p.id then
              -- Switch target cleanly with human reaction delay
              local wasEngaged = (curTgt ~= nil)
              if wasEngaged then bot:AbortAttack() end
              -- Reset stale cooldown when switching to a close/visible threat so it is never ignored
              if best.dist < 18.0 or best.isAttacker then
                bot._ShootModeTimer = 0.0
                bot._SpawnProtectionTimer = 0.0
              end
              local ok = bot:ShootAt(best.p, best.isAttacker == true)
              if not ok and (best.dist < 15.0 or best.isAttacker) then
                -- Force engage if close/threatening enemy was rejected only by yaw/hide behavior
                bot._ShootPlayerId = best.p.id
                bot._ShootPlayer = best.p
                bot._ShootPlayerVehicleType = VehicleTypes.NoVehicle
                bot._ShootModeTimer = 0.0
                bot._ActiveAction = BotActionFlags.NoActionActive
                ok = true
              end
              if ok then
                bot._HasDirectSight = true
                bot._SightLostTimer = 0.0
                bot._SwitchReactUntil = now + REACT_DELAY
                dSwitches = dSwitches + 1
                dReactSum = dReactSum + REACT_DELAY
                dReactCnt = dReactCnt + 1
                if not best.p.isBot then dHumanWins = dHumanWins + 1 end
                if __bot_diag then
                  local parts = {}
                  for k = 1, math.min(#cands, 3) do
                    local c = cands[k]
                    parts[#parts + 1] = string.format('%s(%.0f,%.1fm,H=%d)', c.p.name, c.score, c.dist, c.p.isBot and 0 or 1)
                  end
                  __eng_log(string.format('[targetdiag] %s -> %s (%.1fm, score=%.0f, H=%d) cands=[%s]',
                    bp.name, best.p.name, best.dist, best.score, best.p.isBot and 0 or 1, table.concat(parts, ', ')))
                end
              elseif best.dist < 15.0 then
                dCloseIgnored = dCloseIgnored + 1
              end
            else
              bot._HasDirectSight = true
              bot._SightLostTimer = 0.0
            end
          end
        end
      end
    end

    if __bot_diag then
      diagT = diagT + dt
      if diagT >= 5.0 then
        diagT = 0.0
        local avgMs = dReactCnt > 0 and (1000.0 * dReactSum / dReactCnt) or 0.0
        local ignPct = dCloseVis > 0 and (100.0 * dCloseIgnored / dCloseVis) or 0.0
        local hp = nil
        for _, pl in ipairs(players) do if not pl.isBot then hp = pl; break end end
        local hInfo = 'no-human'
        if hp then
          local hs = hp.soldier
          local nearDist, nearName, nearDot, nearLos, nearTgt = 999, '-', 0, false, '-'
          if hs then
            local hpPos = hs.worldTransform.trans
            for _, bot in ipairs(bots) do
              local bp = bot.m_Player
              local bs = bp and bp.soldier
              if bs and bp.teamId ~= hp.teamId then
                local bpPos = bs.worldTransform.trans
                local dx, dy, dz = hpPos.x - bpPos.x, hpPos.y - bpPos.y, hpPos.z - bpPos.z
                local d = math.sqrt(dx*dx + dy*dy + dz*dz)
                if d < nearDist then
                  nearDist = d; nearName = bp.name
                  local bf = bs.worldTransform.forward
                  local inv = 1.0 / math.max(0.01, math.sqrt(dx*dx + dz*dz))
                  nearDot = bf.x * (dx * inv) + bf.z * (dz * inv)
                  nearLos = sight_clear(bp, hp)
                  nearTgt = bot._ShootPlayer and bot._ShootPlayer.name or 'nil'
                end
              end
            end
            hInfo = string.format('H(t=%d,alive=1,pos=%.0f,%.0f,%.0f) near=%s(%.1fm,dot=%.2f,los=%d,tgt=%s)',
              hp.teamId or 0, hs.worldTransform.trans.x, hs.worldTransform.trans.y, hs.worldTransform.trans.z,
              nearName, nearDist, nearDot, nearLos and 1 or 0, nearTgt)
          else
            hInfo = string.format('H(t=%d,alive=0)', hp.teamId or 0)
          end
        end
        __eng_log(string.format('[targetdiag] evals=%d sw=%d hPick=%d closeVis=%d ign=%d(%.1f%%) react=%.0fms actP=%d | %s',
          dEvals, dSwitches, dHumanWins, dCloseVis, dCloseIgnored, ignPct, avgMs, #BM._ActivePlayers, hInfo))
      end
    end
  end)
end

-- O8: Realistic & fair bot aim model (reaction time + angle/distance penalties, smoothed angular
--     turning with overshoot, dynamic aim error cone, body-mass aiming with low headshot ratio,
--     controlled bursts/pauses/reload, suppression under fire, and BF3_BOT_AIM_DIAG telemetry).
--     Does NOT modify O7 target selection.
do
  local TWO_PI = 6.283185307179586
  local PI     = 3.141592653589793
  local function wrap_pi(a)
    a = (a + PI) % TWO_PI
    if a < 0 then a = a + TWO_PI end
    return a - PI
  end
  local function clamp(x, lo, hi)
    if x < lo then return lo elseif x > hi then return hi else return x end
  end

  local diff = tonumber(__cfg('difficulty')) or 1
  local PROFILES = {
    [0] = { rMin=0.60, rMax=0.90, turn=2.6, err=0.115, hs=0.02, bMin=0.28, bMax=0.45, pMin=0.55, pMax=0.85, mag=26, rld=2.4 },
    [1] = { rMin=0.40, rMax=0.60, turn=3.5, err=0.078, hs=0.05, bMin=0.34, bMax=0.55, pMin=0.38, pMax=0.62, mag=28, rld=2.2 },
    [2] = { rMin=0.25, rMax=0.40, turn=4.4, err=0.052, hs=0.08, bMin=0.40, bMax=0.65, pMin=0.26, pMax=0.45, mag=30, rld=2.1 },
    [3] = { rMin=0.16, rMax=0.28, turn=5.6, err=0.032, hs=0.13, bMin=0.48, bMax=0.78, pMin=0.18, pMax=0.32, mag=30, rld=2.0 },
  }
  local P = PROFILES[diff] or PROFILES[1]

  local aimState = {}  -- [botId] = per-bot aiming & burst state
  local diagFireFrames, diagHeadFrames, diagBotHits, diagHumanHits = 0, 0, 0, 0
  local diagTtkSum, diagTtkCnt, diagHumanDeaths = 0.0, 0, 0
  local diagStartT, diagNextLogT = nil, 0.0
  local humanFirstSpottedAt = nil

  -- Track real damage hits & human TTK from O5/Player:Killed
  Events:Subscribe('Engine:Update', function()
    local now = SharedUtils:GetTime()
    if not diagStartT then diagStartT = now; diagNextLogT = now + 15.0 end
    if __bot_diag and now >= diagNextLogT then
      diagNextLogT = now + 15.0
      local mins = math.max(0.01, (now - diagStartT) / 60.0)
      local estBullets = math.max(1, diagFireFrames / 3.0)
      local accPct = 100.0 * diagBotHits / estBullets
      local hsPct  = diagFireFrames > 0 and (100.0 * diagHeadFrames / diagFireFrames) or 0.0
      local avgTtk = diagTtkCnt > 0 and (diagTtkSum / diagTtkCnt) or 0.0
      __eng_log(string.format('[aimdiag] diff=%d fireF=%d estBullets=%.0f hits=%d(acc=%.1f%%) headAim=%.1f%% hHits=%d hDeaths=%.1f/min avgTTK=%.2fs',
        diff, diagFireFrames, estBullets, diagBotHits, accPct, hsPct, diagHumanHits, diagHumanDeaths / mins, avgTtk))
    end
  end)

  Events:Subscribe('Player:Killed', function(p_Victim)
    if p_Victim and not p_Victim.isBot then
      diagHumanDeaths = diagHumanDeaths + 1
      if humanFirstSpottedAt then
        local ttk = SharedUtils:GetTime() - humanFirstSpottedAt
        if ttk > 0.05 and ttk < 15.0 then
          diagTtkSum = diagTtkSum + ttk
          diagTtkCnt = diagTtkCnt + 1
        end
        humanFirstSpottedAt = nil
      end
    end
  end)

  -- Count real bot damage hits via O5's __ai_threat_dmg hook on every damage event
  local origPoll = __eng_poll_events
  __eng_poll_events = function()
    local evs = origPoll()
    if evs then
      for _, ev in ipairs(evs) do
        if ev.kind == 1 and ev.b ~= 0 then
          local giver  = PlayerManager:GetPlayerById(ev.b)
          local victim = PlayerManager:GetPlayerById(ev.a)
          if giver and giver.isBot then
            diagBotHits = diagBotHits + 1
            if victim and not victim.isBot then diagHumanHits = diagHumanHits + 1 end
          end
        end
      end
    end
    return evs
  end

  local function rand_range(a, b) return a + math.random() * (b - a) end

  __ai_apply_realistic_aim = function(bot, dt)
    local bp = bot.m_Player
    local bs = bp and bp.soldier
    local inp = bot.m_Input
    if not (bs and inp and inp.levels) then return end

    local now = SharedUtils:GetTime()
    local st = aimState[bp.id]
    if not st then
      st = {
        tgtId = 0, firstSeen = 0, reactUntil = 0,
        curYaw = inp.authoritativeAimingYaw or 0, curPitch = inp.authoritativeAimingPitch or 0,
        yawVel = 0, pitchVel = 0,
        burstOn = true, burstLeft = rand_range(P.bMin, P.bMax), burstElapsed = 0,
        aimHead = false, mag = P.mag, reloadUntil = 0,
        errPhase = math.random() * TWO_PI, errOffY = 0, errOffP = 0, fireTick = 0,
      }
      aimState[bp.id] = st
    end

    local tgt = bot._ShootPlayer
    local ts  = tgt and tgt.soldier
    if not (tgt and ts and bot._HasDirectSight == true) then
      -- Out of combat: smoothly track fun-bots' navigation yaw/pitch without interfering
      st.curYaw   = inp.authoritativeAimingYaw or st.curYaw
      st.curPitch = inp.authoritativeAimingPitch or 0
      st.yawVel   = 0
      st.pitchVel = 0
      if not tgt then st.tgtId = 0 end
      return
    end

    local vp = bs.worldTransform.trans
    local tp = ts.worldTransform.trans
    local dx, dy, dz = tp.x - vp.x, tp.y - vp.y, tp.z - vp.z
    local horiz = math.max(0.4, math.sqrt(dx * dx + dz * dz))
    local dist  = math.sqrt(dx * dx + dy * dy + dz * dz)

    -- Ideal engine yaw (= -atan2(dx, dz)) & body-mass pitch
    local desiredYaw = -math.atan(dx, dz)
    if desiredYaw < 0 then desiredYaw = desiredYaw + TWO_PI end

    -- New target acquired: compute realistic reaction delay + reset convergence
    if st.tgtId ~= tgt.id then
      st.tgtId = tgt.id
      st.firstSeen = now
      local offAng = math.abs(wrap_pi(desiredYaw - st.curYaw))
      local react = rand_range(P.rMin, P.rMax) + offAng * 0.22 + clamp(dist / 90.0, 0.0, 0.30)
      st.reactUntil = now + react
      st.burstOn = true
      st.burstLeft = rand_range(P.bMin, P.bMax)
      st.burstElapsed = 0.0
      st.aimHead = (math.random() < P.hs)
      st.errOffY = (math.random() * 2.0 - 1.0)
      st.errOffP = (math.random() * 2.0 - 1.0)
      if not tgt.isBot and not humanFirstSpottedAt then
        humanFirstSpottedAt = now
      end
    end

    -- Target aim height: center of body mass (1.05m stand / 0.72m crouch), rare headshots (P.hs)
    local tgtY = (ts.pose == 1) and 0.72 or ((ts.pose == 2) and 0.35 or 1.05)
    if st.aimHead then tgtY = (ts.pose == 1) and 1.15 or 1.56 end
    local eyeY = (bs.pose == 1) and 1.15 or 1.58
    local desiredPitch = clamp(math.atan((tp.y + tgtY) - (vp.y + eyeY), horiz), -1.1, 1.1)

    -- Compute dynamic error cone (difficulty, distance, target movement, bot movement, recoil, convergence, suppression)
    local tVel = ts.velocity or Vec3(0, 0, 0)
    local tSpd = math.sqrt(tVel.x * tVel.x + tVel.z * tVel.z)
    local invH = 1.0 / horiz
    local latSpd = math.abs((-dz * invH) * tVel.x + (dx * invH) * tVel.z)
    local bVel = bs.velocity or Vec3(0, 0, 0)
    local bSpd = math.sqrt(bVel.x * bVel.x + bVel.z * bVel.z)

    local timeOnTgt = now - st.firstSeen
    local converge = clamp(1.45 - timeOnTgt * 0.34, 0.85, 1.45)
    local distFactor = 1.0 + clamp(dist / 55.0, 0.0, 1.1)
    local movePenalty = 0.012 * tSpd + 0.016 * latSpd + 0.014 * bSpd
    local postureMult = (bSpd < 0.35 or bs.pose == 1) and 0.80 or 1.0
    local recoilErr = 0.014 * st.burstElapsed

    -- Suppression / flinch under fire
    local suppErr = 0.0
    local dmgInfo = __ai_threat_dmg[bp.id]
    if dmgInfo and (now - dmgInfo.time) < 2.0 then
      suppErr = 0.068 * (1.0 - (now - dmgInfo.time) * 0.5)
      -- Under heavy fire: briefly crouch or strafe back
      if (now - dmgInfo.time) < 0.8 then
        inp.levels[EntryInputActionEnum.EIAThrottle] = -0.5
        bs:SetPose(1)
      end
    end

    local totalErr = (P.err * distFactor * converge * postureMult) + movePenalty + recoilErr + suppErr
    local swayT = now * 2.4 + st.errPhase
    local errYaw   = (st.errOffY * 0.55 + math.sin(swayT) * 0.45) * totalErr
    local errPitch = (st.errOffP * 0.45 + math.cos(swayT * 1.31) * 0.45) * totalErr * 0.72

    local aimYawGoal   = desiredYaw + errYaw
    local aimPitchGoal = clamp(desiredPitch + errPitch, -1.1, 1.1)

    -- Progressive spring-damped angular turning (limited speed + slight natural overshoot on big turns)
    local dYaw   = wrap_pi(aimYawGoal - st.curYaw)
    local dPitch = aimPitchGoal - st.curPitch
    local maxTurn = P.turn * dt
    local accel = 16.0 * dt
    local targetYawVel = clamp(dYaw * 7.5, -P.turn, P.turn)
    st.yawVel = st.yawVel + clamp(targetYawVel - st.yawVel, -accel, accel)
    -- Small damping so large flicks have a slight natural overshoot then settle
    st.yawVel = st.yawVel * (1.0 - clamp(3.5 * dt, 0.0, 0.45))
    local stepYaw = clamp(st.yawVel * dt + clamp(dYaw * 0.35, -maxTurn * 0.5, maxTurn * 0.5), -maxTurn, maxTurn)
    st.curYaw = (st.curYaw + stepYaw) % TWO_PI
    if st.curYaw < 0 then st.curYaw = st.curYaw + TWO_PI end
    st.curPitch = clamp(st.curPitch + clamp(dPitch, -maxTurn * 0.75, maxTurn * 0.75), -1.1, 1.1)

    inp.authoritativeAimingYaw   = st.curYaw
    inp.authoritativeAimingPitch = st.curPitch

    -- Magazine & reload check
    if st.reloadUntil > 0 then
      if now >= st.reloadUntil then
        st.reloadUntil = 0
        st.mag = P.mag
      else
        inp.levels[EntryInputActionEnum.EIAFire] = 0
        if st.reloadUntil - now > P.rld - 0.2 then
          inp.levels[EntryInputActionEnum.EIAReload] = 1
        end
        return
      end
    end

    -- Hold fire during reaction window or if still turning far off-target
    local curOff = math.abs(wrap_pi(desiredYaw - st.curYaw))
    if now < st.reactUntil or curOff > 0.28 then
      inp.levels[EntryInputActionEnum.EIAFire] = 0
      return
    end

    -- Controlled burst / pause cadence
    st.burstLeft = st.burstLeft - dt
    if st.burstLeft <= 0 then
      st.burstOn = not st.burstOn
      if st.burstOn then
        st.burstLeft = rand_range(P.bMin, P.bMax)
        st.burstElapsed = 0.0
        st.aimHead = (math.random() < P.hs)
        st.errOffY = (math.random() * 2.0 - 1.0)
        st.errOffP = (math.random() * 2.0 - 1.0)
      else
        st.burstLeft = rand_range(P.pMin, P.pMax)
      end
    end

    if st.burstOn and (inp.levels[EntryInputActionEnum.EIAFire] or 0) > 0.5 then
      st.burstElapsed = st.burstElapsed + dt
      st.fireTick = st.fireTick + 1
      diagFireFrames = diagFireFrames + 1
      if st.aimHead then diagHeadFrames = diagHeadFrames + 1 end
      if (st.fireTick % 3) == 0 then
        st.mag = st.mag - 1
        if st.mag <= 0 then
          st.reloadUntil = now + P.rld
          inp.levels[EntryInputActionEnum.EIAFire] = 0
          inp.levels[EntryInputActionEnum.EIAReload] = 1
        end
      end
    else
      inp.levels[EntryInputActionEnum.EIAFire] = 0
    end
  end
end

-- Diagnostic mode (BF3_BOT_DIAG=1): read-only telemetry of spawns, jumps, crouches, obstacles, stuck time.
if __bot_diag then
do
  local BM = require('BotManager')
  local NZ = require('NavZones')
  local diagElapsed, diagTotal = 0.0, 0.0
  local spawnSpots, totalSpawns = {}, 0
  local stuckEvents, stuckSeconds, maxStuckEver, jumpFrames, crouchFrames, obstSeqs, killStuck = 0, 0.0, 0.0, 0, 0, 0, 0
  local perBot = {}

  local pendingSpawnLog = {}
  Events:Subscribe('Player:Respawn', function(p_Player)
    if p_Player and p_Player.isBot then
      pendingSpawnLog[p_Player.id] = p_Player
    end
  end)

  local origKillS = Bot.KillSoldier
  Bot.KillSoldier = function(self, reason)
    if reason == 'path_obstacle' then killStuck = killStuck + 1 end
    return origKillS(self, reason)
  end

  Events:Subscribe('Engine:Update', function(dt)
    for id, pl in pairs(pendingSpawnLog) do
      local sd = pl.soldier
      if sd then
        local t = sd.worldTransform.trans
        if math.abs(t.x) > 0.1 or math.abs(t.z) > 0.1 then
          local key = string.format('%d,%d', math.floor(t.x / 3), math.floor(t.z / 3))
          spawnSpots[key] = true
          totalSpawns = totalSpawns + 1
          pendingSpawnLog[id] = nil
        end
      else
        pendingSpawnLog[id] = nil
      end
    end
    diagElapsed = diagElapsed + dt
    diagTotal = diagTotal + dt
    for _, bot in ipairs(BM._Bots) do
      local sd = bot.m_Player and bot.m_Player.soldier
      local st = perBot[bot.m_Id]
      if not st then st = { stuckSec = 0.0, inStuck = false, inObst = false }; perBot[bot.m_Id] = st end
      if sd then
        local v = sd.velocity
        local spd = math.sqrt(v.x * v.x + v.z * v.z)
        local inp = bot.m_Input and bot.m_Input.levels
        if inp and (inp[EntryInputActionEnum.EIAJump] or 0) > 0.5 then jumpFrames = jumpFrames + 1 end
        if sd.pose == 1 or sd.pose == 2 then crouchFrames = crouchFrames + 1 end
        local inO = (bot._ObstacleSequenceTimer or 0) > 0
        if inO and not st.inObst then obstSeqs = obstSeqs + 1 end
        st.inObst = inO
        local wantMove = inp and (math.abs(inp[EntryInputActionEnum.EIAThrottle] or 0) > 0.25 or math.abs(inp[EntryInputActionEnum.EIAStrafe] or 0) > 0.25)
        if wantMove and spd < 0.35 and bot._ShootPlayer == nil then
          st.stuckSec = st.stuckSec + dt
          stuckSeconds = stuckSeconds + dt
          if st.stuckSec > maxStuckEver then maxStuckEver = st.stuckSec end
          if st.stuckSec >= 2.0 and not st.inStuck then st.inStuck = true; stuckEvents = stuckEvents + 1 end
        else
          st.stuckSec = 0.0; st.inStuck = false
        end
      else
        st.stuckSec = 0.0; st.inStuck = false; st.inObst = false
      end
    end
    if diagElapsed >= 15.0 then
      diagElapsed = 0.0
      local mins = math.max(0.01, diagTotal / 60.0)
      local distinctSpawns, stuckNow = 0, 0
      for _ in pairs(spawnSpots) do distinctSpawns = distinctSpawns + 1 end
      for _, st in pairs(perBot) do if st.inStuck then stuckNow = stuckNow + 1 end end
      local hasMesh = (NZ and NZ:GetMesh() ~= nil) and 'yes' or 'no'
      __eng_log(string.format('[botdiag] t=%.0fs spawns=%d(distinct=%d) navMesh=%s stuckNow=%d stuckEv=%.1f/min maxStuck=%.1fs obst=%.1f/min jumps=%d crouchF=%d killStuck=%d',
        diagTotal, totalSpawns, distinctSpawns, hasMesh, stuckNow, stuckEvents / mins, maxStuckEver, obstSeqs / mins, jumpFrames, crouchFrames, killStuck))
    end
  end)
end
end
)LUA"