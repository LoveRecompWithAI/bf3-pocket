// Lua source of the VU world model: players, soldiers, input, SQL-over-mapfiles, json. Included by lua_host.cpp.
R"LUA(
-- ---- json (decode/encode subset used by fun-bots node data) ------------------------------------------
json = {}
do
  local function skip(s, i) return s:find('[^ \t\r\n]', i) or #s + 1 end
  local esc = { ['"'] = '"', ['\\'] = '\\', ['/'] = '/', b = '\b', f = '\f', n = '\n', r = '\r', t = '\t' }
  local parse
  local function pstr(s, i)
    local out, j = {}, i + 1
    while true do
      local c = s:sub(j, j)
      if c == '' then error('json: unterminated string') end
      if c == '"' then return table.concat(out), j + 1 end
      if c == '\\' then
        local n = s:sub(j + 1, j + 1)
        if n == 'u' then out[#out + 1] = utf8.char(tonumber(s:sub(j + 2, j + 5), 16)); j = j + 6
        else out[#out + 1] = esc[n] or n; j = j + 2 end
      else out[#out + 1] = c; j = j + 1 end
    end
  end
  parse = function(s, i)
    i = skip(s, i)
    local c = s:sub(i, i)
    if c == '{' then
      local t = {}; i = skip(s, i + 1)
      if s:sub(i, i) == '}' then return t, i + 1 end
      while true do
        i = skip(s, i); local k; k, i = pstr(s, i); i = skip(s, i)
        if s:sub(i, i) ~= ':' then error('json: ":" expected') end
        local v; v, i = parse(s, i + 1); t[k] = v; i = skip(s, i)
        local d = s:sub(i, i); i = i + 1
        if d == '}' then return t, i elseif d ~= ',' then error('json: "," expected') end
      end
    elseif c == '[' then
      local t = {}; i = skip(s, i + 1)
      if s:sub(i, i) == ']' then return t, i + 1 end
      while true do
        local v; v, i = parse(s, i); t[#t + 1] = v; i = skip(s, i)
        local d = s:sub(i, i); i = i + 1
        if d == ']' then return t, i elseif d ~= ',' then error('json: "," expected') end
      end
    elseif c == '"' then return pstr(s, i)
    elseif s:sub(i, i + 3) == 'true' then return true, i + 4
    elseif s:sub(i, i + 4) == 'false' then return false, i + 5
    elseif s:sub(i, i + 3) == 'null' then return nil, i + 4
    else
      local num = s:match('^-?%d+%.?%d*[eE]?[+-]?%d*', i)
      if not num or num == '' then error('json: unexpected character at ' .. i) end
      return tonumber(num), i + #num
    end
  end
  function json.decode(s) if s == nil or s == '' then return nil end; local v = parse(s, 1); return v end
  local function enc(v)
    local t = type(v)
    if t == 'table' then
      if #v > 0 or next(v) == nil then
        local a = {}; for i = 1, #v do a[i] = enc(v[i]) end; return '[' .. table.concat(a, ',') .. ']'
      end
      local a = {}
      for k, x in pairs(v) do a[#a + 1] = enc(tostring(k)) .. ':' .. enc(x) end
      table.sort(a); return '{' .. table.concat(a, ',') .. '}'
    elseif t == 'string' then
      return '"' .. v:gsub('[%c"\\]', function(c) return string.format('\\u%04x', c:byte()) end) .. '"'
    elseif t == 'number' or t == 'boolean' then return tostring(v)
    else return 'null' end
  end
  json.encode = enc
end

-- VU extends string/table with a few helpers
function string.split(s, sep)
  local out, i = {}, 1
  while true do
    local a, b = s:find(sep, i, true)
    if not a then out[#out + 1] = s:sub(i); break end
    out[#out + 1] = s:sub(i, a - 1); i = b + 1
  end
  return out
end
if not table.has then function table.has(t, v) for _, x in pairs(t) do if x == v then return true end end return false end end
if not table.unpack then table.unpack = unpack end
unpack = unpack or table.unpack

-- ---- SQL: the only queries fun-bots issues for waypoints, answered from mapfiles/<name>.map --------------
-- (the mod ships its traces as ';'-separated text: pathIndex;pointIndex;transX;transY;transZ;inputVar;data)
do
  local maps = {}
  local function load_map(name)
    if maps[name] ~= nil then return maps[name] or nil end
    local txt = __readmap(name)
    if not txt then maps[name] = false; return nil end
    local rows = {}
    local first = true
    for line in txt:gmatch('[^\r\n]+') do
      if first then first = false else
        local a, b, x, y, z, iv, data = line:match('^(%-?%d+);(%-?%d+);([^;]+);([^;]+);([^;]+);(%-?%d+);?(.*)$')
        if a then
          rows[#rows + 1] = { pathIndex = tonumber(a), pointIndex = tonumber(b), transX = tonumber(x), transY = tonumber(y),
            transZ = tonumber(z), inputVar = math.tointeger(tonumber(iv)) or 0, data = data }
        end
      end
    end
    maps[name] = rows
    return rows
  end
  local navzones = {}
  local function load_navzone(name)
    if navzones[name] ~= nil then return navzones[name] or nil end
    local txt = __readnavzone and __readnavzone(name) or nil
    navzones[name] = txt or false
    return txt
  end
  local last_error = ''
  SQL = {
    Open = function() return true end, Close = function() end, Error = function() return last_error end,
    LastInsertId = function() return 0 end,
    Escape = function(_, s) return (tostring(s):gsub("'", "''")) end,
    Query = function(_, q)
      last_error = ''
      local name = q:match("^select name from sqlite_master where type='table' and name='([%w_]+)_table'")
      if name then if load_map(name) then return { { name = name .. '_table' } } else return {} end end
      local nzName = q:match("name='([%w_]+)_navzones'")
      if nzName then if load_navzone(nzName) then return { { name = nzName .. '_navzones' } } else return {} end end
      local nzSel = q:match("FROM%s+([%w_]+)_navzones")
      if nzSel then
        local txt = load_navzone(nzSel)
        if txt then return { { name = '@mesh', data = txt } } else return {} end
      end
      local tname, lim, off = q:match('^SELECT %* FROM ([%w_]+)_table ORDER BY pathIndex, pointIndex ASC LIMIT (%d+) OFFSET (%d+)')
      if tname then
        local rows = load_map(tname)
        if not rows then last_error = 'no such table'; return nil end
        local out = {}
        for i = tonumber(off) + 1, math.min(#rows, tonumber(off) + tonumber(lim)) do out[#out + 1] = rows[i] end
        return out
      end
      -- writes (saving traces) and everything else: accepted and ignored, nothing persists
      return {}
    end,
  }
end

-- ---- input object ---------------------------------------------------------------------------------------------
local Input = {}
Input.__index = Input
function Input:SetLevel(a, v) self.levels[a] = v end
function Input:GetLevel(a) return self.levels[a] or 0 end
EntryInput = setmetatable({}, { __call = function()
  return setmetatable({ levels = {}, deltaTime = 1 / 30, flags = 0, authoritativeAimingYaw = 0, authoritativeAimingPitch = 0, zoomLevel = 0 }, Input)
end })

-- ---- soldiers / players ---------------------------------------------------------------------------------------
-- engine type casts: the objects here are dynamic, a cast returns its argument
for _, n in ipairs({ 'PhysicsEntity', 'SoldierEntity', 'ServerSoldierEntity', 'SpatialEntity', 'ControllableEntity',
  'SoldierWeapon', 'CharacterPhysicsEntity', 'CapturePointEntity', 'CapturePointEntityData' }) do _G[n] = function(x) return x end end

-- The engine's weapon state is not mapped yet: constant, never-empty weapons in the slots the scripts read
-- (1 primary, 2 pistol, 3 launcher, ... 7 grenade). The game reloads on its own.
local function fake_weapons()
  local w = {}
  for i = 1, 9 do w[i] = { name = 'Slot' .. i, primaryAmmo = 30, secondaryAmmo = 90, type = 0 } end
  return w
end

-- Spawn entities: the mod fires a "Spawn" ServerPlayerEvent at the level's CharacterSpawnReference entity of the
-- bot's team (BotSpawner:_DeathMatchSpawn). Here that entity asks the engine to spawn the bot at its team's start.
ServerPlayerEvent = function(name, player, ...) return { name = name, player = player } end
local spawn_entity_mt = { __index = {
  Is = function() return true end,
  FireEvent = function(self, ev)
    if ev and ev.name == 'Spawn' and ev.player and ev.player.isBot then
      if __eng_spawn(ev.player.id) then __refresh() end
    end
  end } }
local spawn_entities = {
  setmetatable({ team = 1, data = { team = 1, Is = function() return true end } }, spawn_entity_mt),
  setmetatable({ team = 2, data = { team = 2, Is = function() return true end } }, spawn_entity_mt),
}
__capture_points = {}
EntityManager.GetIterator = function(_, kind)
  local i = 0
  local items = {}
  if kind == 'ServerCharacterSpawnEntity' then items = spawn_entities
  elseif kind == 'ServerCapturePointEntity' then items = __capture_points end
  return { Next = function() i = i + 1; return items[i] end }
end
CharacterSpawnReferenceObjectData = function(d) return d end

local Soldier = {}
Soldier.__index = function(t, k)
  if k == 'transform' then return rawget(t, 'worldTransform') end
  return Soldier[k]
end
function Soldier:Is(n) return n == 'ServerSoldierEntity' or n == 'SoldierEntity' or n == 'ServerControllableEntity' or n == 'ControllableEntity' end
function Soldier:SetPose(p_Pose)
  if p_Pose == nil then return end
  self._targetPose = p_Pose
end
-- applies the owner's current input frame to the engine (VU: one simulation step of the controlled entry)
function Soldier:SingleStepEntry()
  local p = self.player
  local inp = p and rawget(p, 'input')
  if p and p.isBot and inp then
    -- Drive real Frostbite 2 crouch/prone inputs when fun-bots calls Soldier:SetPose(...)
    local tp = self._targetPose
    if tp ~= nil and tp ~= self.pose then
      if tp == 1 then -- Crouch
        inp.levels[EntryInputActionEnum.EIAChangePose] = 1
        self.pose = 1
      elseif tp == 2 then -- Prone
        inp.levels[EntryInputActionEnum.EIAProne] = 1
        self.pose = 2
      elseif tp == 0 then -- Stand
        if self.pose == 2 then inp.levels[EntryInputActionEnum.EIAProne] = 1
        else inp.levels[EntryInputActionEnum.EIAChangePose] = 1 end
        self.pose = 0
      end
    end
    -- the weapon the script selected is taken as the current one (the engine switches on EIASelectWeaponN)
    for n = 1, 9 do
      if (inp.levels[EntryInputActionEnum['EIASelectWeapon' .. n]] or 0) ~= 0 then self.weaponsComponent.currentWeaponSlot = n - 1 end
    end
    __eng_input(p.id, inp.levels, inp.authoritativeAimingYaw or 0, inp.authoritativeAimingPitch or 0) end
end
function Soldier:SetTransform(tr)
  local p = self.player
  if not (p and p.isBot and tr and tr.trans) then return end
  -- Relocate cleanly by destroying the old soldier entity and respawning at the exact LinearTransform
  local t = tr.trans
  local f = tr.forward
  local yaw = f and math.atan(f.x, f.z) or 0
  __eng_kill(p.id)
  if __eng_spawn(p.id, t.x, t.y, t.z, yaw) then __refresh() end
end
function Soldier:ApplyCustomization() end
function Soldier:Kill() if self.player then __eng_kill(self.player.id) end end
function Soldier:FireEvent() end
function Soldier:Destroy() end
local function new_transform(x, y, z, yaw)
  local s, c = math.sin(yaw), math.cos(yaw)
  return LinearTransform(Vec3(c, 0, -s), Vec3(0, 1, 0), Vec3(s, 0, c), Vec3(x, y, z))
end

local Player = {}
local PlayerMT = {}
PlayerMT.__index = function(t, k)
  if k == 'teamId' then return rawget(t, '_team') end
  if k == 'controlledControllable' then return rawget(t, 'soldier') end
  if k == 'alive' then return rawget(t, 'soldier') ~= nil end
  return Player[k]
end
PlayerMT.__newindex = function(t, k, v)
  if k == 'teamId' then
    rawset(t, '_team', v); if rawget(t, 'isBot') then __eng_set_team(t.id, v) end
  else rawset(t, k, v) end
end
PlayerMT.__tostring = function(t) return 'Player(' .. tostring(t.name) .. ')' end
function Player:CreateSoldier(kit, transform) return setmetatable({ player = self, maxHealth = 100, health = 100, pending = true, pose = 0,
  worldTransform = transform, velocity = Vec3(0, 0, 0), weaponsComponent = { weapons = fake_weapons(), currentWeaponSlot = 0 } }, Soldier) end
function Player:SpawnSoldierAt(soldier, transform, pose)
  if not self.isBot then return end
  local ok
  if transform and transform.trans then
    local t = transform.trans
    local f = transform.forward
    local yaw = f and math.atan(f.x, f.z) or 0
    ok = __eng_spawn(self.id, t.x, t.y, t.z, yaw)
  else
    ok = __eng_spawn(self.id)
  end
  if ok then
    __refresh()
    local sd = rawget(self, 'soldier')
    if sd and pose ~= nil then sd:SetPose(pose) end
  end
end
function Player:Kill() __eng_kill(self.id) end
function Player:SelectUnlockAssets() end
function Player:EnterVehicle() __mark('Player:EnterVehicle') end
function Player:ExitVehicle() end
function Player:SetSquadLeader() end
function Player:Is(n) return n == 'ServerPlayer' or n == 'Player' end

local by_id, list = {}, {}
local human_announced = {}
local function new_player(id, name, team, is_bot)
  local p = setmetatable({}, PlayerMT)
  rawset(p, 'id', id); rawset(p, 'name', name); rawset(p, '_team', team); rawset(p, 'squadId', 0)
  rawset(p, 'onlineId', is_bot and 0 or id); rawset(p, 'isBot', is_bot); rawset(p, 'controlledEntryId', 0)
  rawset(p, 'guid', 'player-' .. tostring(id)); rawset(p, 'isAllowedToSpawnOn', false)
  by_id[id] = p; list[#list + 1] = p
  return p
end

PlayerManager = {
  GetPlayers = function() local r = {}; for i, p in ipairs(list) do r[i] = p end; return r end,
  GetPlayerCount = function() return #list end,
  GetPlayerById = function(_, id) return by_id[id] end,
  GetPlayerByOnlineId = function(_, id) for _, p in ipairs(list) do if p.onlineId == id and not p.isBot then return p end end end,
  GetPlayerByName = function(_, n) for _, p in ipairs(list) do if p.name == n then return p end end end,
  GetPlayersByTeam = function(_, t) local r = {}; for _, p in ipairs(list) do if p.teamId == t then r[#r + 1] = p end end; return r end,
  GetPlayersBySquad = function(_, t, sq) local r = {}; for _, p in ipairs(list) do if p.teamId == t and p.squadId == sq then r[#r + 1] = p end end; return r end,
  CreatePlayer = function(_, name, team, squad)
    local id = __eng_create_bot(name, team)
    if not id then return nil end
    local p = new_player(id, name, team, true); rawset(p, 'squadId', squad or 0)
    return p
  end,
  DeletePlayer = function(_, p)
    if not p or not by_id[p.id] then return end
    __eng_destroy(p.id); by_id[p.id] = nil
    for i, q in ipairs(list) do if q == p then table.remove(list, i); break end end
    Events:Dispatch('Player:Left', p)
  end,
}

-- reads the engine's players, creates/updates the Lua objects and fires the player events
function __refresh()
  local snap = __eng_players()
  local seen = {}
  for _, s in ipairs(snap) do
    local p = by_id[s.id]
    if not p then
      p = new_player(s.id, s.name, s.team, not s.human)
      if s.human and not human_announced[s.id] then
        human_announced[s.id] = true
        Events:Dispatch('Player:Joining', s.name, p.guid, '127.0.0.1', p.guid)
        Events:Dispatch('Player:Authenticated', p)
      end
    end
    seen[s.id] = true
    rawset(p, '_team', s.team)
    local had = rawget(p, 'soldier')
    if s.alive then
      local tr = new_transform(s.x, s.y, s.z, s.yaw)
      if had then
        local d = tr.trans - had.worldTransform.trans
        had.velocity = d * 30
        had.worldTransform = tr; had.pending = false
      else
        local sd = setmetatable({ player = p, maxHealth = 100, health = 100, pose = 0, worldTransform = tr, velocity = Vec3(0, 0, 0),
          weaponsComponent = { weapons = fake_weapons(), currentWeaponSlot = 0 } }, Soldier)
        rawset(p, 'soldier', sd)
        Events:Dispatch('Player:Respawn', p)
      end
    elseif had then
      rawset(p, 'soldier', nil)
      Events:Dispatch('Player:Killed', p, nil, had.worldTransform.trans, '', false, false, false, nil)
    end
  end
  for id, p in pairs(by_id) do   -- players the engine no longer lists
    if not seen[id] and not p.isBot then
      by_id[id] = nil
      for i, q in ipairs(list) do if q == p then table.remove(list, i); break end end
      Events:Dispatch('Player:Left', p)
    end
  end
end

TeamSquadManager = {
  GetSquadPlayerCount = function(_, team, squad)
    local n = 0
    for _, p in ipairs(list) do if p.teamId == team and p.squadId == squad then n = n + 1 end end
    return n
  end,
  GetSquadLeader = function() return nil end,
  GetSquadPrivacy = function() return false end,
}
TicketManager = {
  GetTicketCount = function(_, team) local n = __eng_tickets(team); return n >= 0 and n or 100 end,
  SetTicketCount = function() end,
  GetCurrentRound = function() return 1 end,
  GetRoundCount = function() return 1 end,
}

local tick_n = 0
function __tick(dt)
  __refresh()
  tick_n = tick_n + 1
  Events:Dispatch('Engine:Update', dt, dt)
  for pass = 0, 3 do Events:Dispatch('UpdateManager:Update', dt, pass) end
end

function __level_loaded()
  Events:Dispatch('Level:Loaded', __cfg('level'), __cfg('gamemode'), 1, 1)
end
)LUA"
