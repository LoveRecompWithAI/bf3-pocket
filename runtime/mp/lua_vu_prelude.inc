// Lua source of the Venice Unleashed compatibility layer (pure Lua part). Included by lua_host.cpp.
// Anything not implemented yet is a logging stub: calls return nil and are listed by lua::Unresolved().
R"LUA(
local unresolved = {}
function __unresolved() return unresolved end
function __mark(n) unresolved[n] = true end
local function stub(path)
  return setmetatable({}, {
    __index = function(_, k) local p = path .. ':' .. tostring(k); unresolved[p] = true; return stub(p) end,
    __call = function() unresolved[path .. '()'] = true; return nil end,
    __tostring = function() return 'stub<' .. path .. '>' end,
  })
end
local function enum(names)
  local t, i = {}, 0
  for _, n in ipairs(names) do t[n] = i; i = i + 1 end
  return t
end
-- namespaces that are not backed by the engine yet
for _, n in ipairs({ 'ResourceManager', 'ChatManager',
  'Net', 'Entity', 'ServerSettings', 'ServerManager' }) do
  _G[n] = stub(n)
end


-- enums whose numeric value never reaches the engine yet: stable per-name numbers, usage is logged
local function autoenum(name)
  return setmetatable({}, { __index = function(t, k)
    unresolved['enum:' .. name .. '.' .. tostring(k)] = true
    local v = __fnv(name .. '.' .. tostring(k)) % 100000
    rawset(t, k, v); return v end })
end
for _, n in ipairs({ 'HealthStateAction', 'EntryInputFlags', 'StatEvent', 'TeamAssignMode',
  'RemoteCommandFlag', 'ResourceCompartment', 'InputDeviceKeys' }) do _G[n] = autoenum(n) end
-- Frostbite 2 MaterialFlags (top byte of MaterialContainerPair::flagsAndIndex, verified in sub_83C96AE0)
MaterialFlags = {
  MfSeeThrough = 0x01000000,
  MfClientDestructible = 0x02000000,
  MfNoCollisionResponse = 0x04000000,
  MfPenetrable = 0x08000000,
  MfBashable = 0x10000000,
  MfNoCollisionResponseCombined = 0x20000000,
}
MaterialContainerPair = function(m) return m end
SquadId = { SquadNone = 0, SquadIdCount = 9 }
for i = 1, 8 do SquadId['Squad' .. i] = i end
WeaponSlot = { WeaponSlot_Count = 10 }
for i = 0, 9 do WeaponSlot['WeaponSlot_' .. i] = i end
TeamId = { TeamNeutral = 0, TeamIdCount = 17 }
for i = 1, 16 do TeamId['Team' .. i] = i end
CharacterPoseType = {
  Stand = 0, Crouch = 1, Prone = 2,
  CharacterPoseType_Stand = 0, CharacterPoseType_Crouch = 1, CharacterPoseType_Prone = 2,
}
-- EntryInputActionEnum is filled in by the host from the game's own name table (see lua_host.cpp)
EntryInputActionEnum = {}

-- ---- SharedUtils (engine-independent parts) -----------------------------------------------------------------
local boot_ns, boot_unix = __now_ns(), os.time()
SharedUtils = {
  GetTime = function() return boot_unix + (__now_ns() - boot_ns) / 1e9 end,   -- sub-second precision, like VU
  GetTimeNS = function() return __now_ns() end,
  GetLevelName = function() local l = __cfg('level'); return (l and l ~= '') and ('Levels/' .. l .. '/' .. l) or nil end,
  GetCurrentGameMode = function() return __cfg('gamemode') end,
  IsClientModule = function() return false end,
  IsServerModule = function() return true end,
  GetContentPackage = function() return 0 end,
}

-- Collision/detailed raycasts go to the game's own Havok server raycast (bots.cpp) with real Frostbite 2
-- MaterialFlags (pass-through) and RayCastFlags (DontCheckCharacter, DontCheckRagdoll, DontCheckWater, ...).
local mat_mt = { __index = { Is = function(_, n) return n == 'MaterialContainerPair' end } }
local rb_mt  = { __index = { Is = function(_, n) return n == 'PhysicsEntityBase' or n == 'PhysicsEntity' end } }
local function engine_raycast(detailed)
  return function(_, from, to, max_hits, material_flags, raycast_flags)
    local r = __eng_raycast(from.x, from.y, from.z, to.x, to.y, to.z, max_hits or 1, material_flags or 0, raycast_flags or 0, detailed)
    if not r then return {} end
    local out = {}
    for _, h in ipairs(r) do
      local mat = (h[8] and h[8] ~= 0) and setmetatable({ flagsAndIndex = h[8] }, mat_mt) or nil
      local rb  = (h[9] and h[9] ~= 0) and setmetatable({ _ptr = h[9] }, rb_mt) or nil
      out[#out + 1] = { position = Vec3(h[1], h[2], h[3]), normal = Vec3(h[4], h[5], h[6]), fraction = h[7], rigidBody = rb, material = mat }
    end
    return out
  end
end
RaycastManager = {
  CollisionRaycast = engine_raycast(false),
  DetailedRaycast = engine_raycast(true),
  Raycast = function(self, from, to, raycast_flags) return self:CollisionRaycast(from, to, 1, 0, raycast_flags or 0)[1] end,
}
-- no VU entity tree exists in this engine: iterators are empty (spawn entities, capture points, vehicles)
EntityManager = { GetIterator = function() return { Next = function() return nil end } end,
  TraverseAllEntities = function() end, CreateEntitiesFromBlueprint = function() return nil end,
  CreateEntity = function() return nil end }
-- no remote console: the few values the scripts ask for
local rcon_answers = { ['vars.maxPlayers'] = { 'OK', '16' }, ['vars.playerRespawnTime'] = { 'OK', '100' }, ['modlist.ListRunning'] = { 'OK' } }
RCON = { SendCommand = function(_, cmd) return rcon_answers[cmd] or { 'OK' } end, RegisterCommand = function() end }
ServerUtils = { GetTickrate = function() return 30 end, GetCustomGameModeName = function() return nil end }
SharedUtils.GetTickrate = ServerUtils.GetTickrate

-- ---- class (veniceext/middleclass-like) ------------------------------------------------------------
local function instantiate(cls, ...)
  local o = setmetatable({}, cls)
  if cls.__init then cls.__init(o, ...) end
  return o
end
function class(name, base)
  local c = { __name = name, __base = base }
  c.__index = c
  if base then
    for k, v in pairs(base) do if type(k) == 'string' and k:sub(1, 2) == '__' and k ~= '__index' and k ~= '__name' and k ~= '__base' then c[k] = v end end
    setmetatable(c, { __index = base, __call = instantiate, __tostring = function() return 'class ' .. name end })
  else
    setmetatable(c, { __call = instantiate, __tostring = function() return 'class ' .. name end })
  end
  return c
end

-- ---- events / hooks ---------------------------------------------------------------------------------
local function make_bus()
  local bus, subs = {}, {}
  function bus:Subscribe(name, a, b)
    local fn = a
    if b ~= nil then local ctx = a; fn = function(...) return b(ctx, ...) end end
    local s = { name = name, fn = fn, active = true }
    function s:Unsubscribe() self.active = false end
    subs[name] = subs[name] or {}
    table.insert(subs[name], s)
    return s
  end
  function bus:Unsubscribe(name) subs[name] = nil end
  function bus:Dispatch(name, ...)
    local list = subs[name]
    if not list then return end
    for i = 1, #list do local s = list[i]; if s.active then s.fn(...) end end
  end
  bus.DispatchLocal = bus.Dispatch
  bus.__subs = subs
  return bus
end
Events = make_bus()
NetEvents = make_bus()
for _, m in ipairs({ 'SendTo', 'SendToLocal', 'SendUnreliableToLocal', 'Broadcast', 'BroadcastLocal', 'SendUnreliable', 'BroadcastUnreliable', 'Send' }) do
  NetEvents[m] = function() end   -- no remote client exists: the UI/editor channel is disabled
end
Hooks = { __hooks = {} }
function Hooks:Install(name, prio, a, b)
  local fn = a
  if b ~= nil then local ctx = a; fn = function(...) return b(ctx, ...) end end
  self.__hooks[name] = self.__hooks[name] or {}
  table.insert(self.__hooks[name], { prio = prio, fn = fn })
  return { Uninstall = function() end }
end
function Hooks:Uninstall(name) self.__hooks[name] = nil end

-- ---- math ---------------------------------------------------------------------------------------------
MathUtils = {
  GetRandomInt = function(_, a, b) return math.random(a, b) end,
  GetRandom = function(_, a, b) return a + math.random() * (b - a) end,
  Clamp = function(_, v, a, b) return v < a and a or (v > b and b or v) end,
  Lerp = function(_, a, b, t) return a + (b - a) * t end,
  DegToRad = function(_, d) return d * math.pi / 180 end,
  RadToDeg = function(_, r) return r * 180 / math.pi end,
  FNVHash = function(_, s) return __fnv(s) end,
}
local V3 = {}
V3.__index = V3
local function v3(x, y, z) return setmetatable({ x = x or 0, y = y or 0, z = z or 0 }, V3) end
Vec3 = setmetatable({}, { __call = function(_, x, y, z) return v3(x, y, z) end })
V3.__add = function(a, b) return v3(a.x + b.x, a.y + b.y, a.z + b.z) end
V3.__sub = function(a, b) return v3(a.x - b.x, a.y - b.y, a.z - b.z) end
V3.__mul = function(a, b)
  if type(a) == 'number' then return v3(a * b.x, a * b.y, a * b.z) end
  if type(b) == 'number' then return v3(a.x * b, a.y * b, a.z * b) end
  return v3(a.x * b.x, a.y * b.y, a.z * b.z)
end
V3.__div = function(a, b) return v3(a.x / b, a.y / b, a.z / b) end
V3.__unm = function(a) return v3(-a.x, -a.y, -a.z) end
V3.__eq = function(a, b) return a.x == b.x and a.y == b.y and a.z == b.z end
V3.__tostring = function(a) return string.format('(%g, %g, %g)', a.x, a.y, a.z) end
function V3:Clone() return v3(self.x, self.y, self.z) end
function V3:Dot(o) return self.x * o.x + self.y * o.y + self.z * o.z end
function V3:Cross(o) return v3(self.y * o.z - self.z * o.y, self.z * o.x - self.x * o.z, self.x * o.y - self.y * o.x) end
function V3:MagnitudeSquared() return self:Dot(self) end
function V3:Length() return math.sqrt(self:Dot(self)) end
function V3:Distance(o) return (self - o):Length() end
function V3:Normalize() local l = self:Length(); if l == 0 then return v3() end; return self / l end
function V3:Lerp(o, t) return self + (o - self) * t end
Vec3.zero = v3(0, 0, 0); Vec3.one = v3(1, 1, 1); Vec3.up = v3(0, 1, 0); Vec3.forward = v3(0, 0, 1); Vec3.right = v3(1, 0, 0)
Vec2 = setmetatable({}, { __call = function(_, x, y) return { x = x or 0, y = y or 0 } end })
Vec4 = setmetatable({}, { __call = function(_, x, y, z, w) return { x = x or 0, y = y or 0, z = z or 0, w = w or 0 } end })
Quat = Vec4
local LT = {}
LT.__index = LT
local function lt(l, u, f, t) return setmetatable({ left = l or v3(1, 0, 0), up = u or v3(0, 1, 0), forward = f or v3(0, 0, 1), trans = t or v3() }, LT) end
function LT:Clone() return lt(self.left:Clone(), self.up:Clone(), self.forward:Clone(), self.trans:Clone()) end
function LT:ToLinearTransform() return self end
-- VU: places the transform at `from`, facing `to` (yaw and pitch), up stays world-up-ish
function LT:LookAtTransform(from, to)
  local f = (to - from):Normalize()
  if f:Length() == 0 then f = v3(0, 0, 1) end
  local l = v3(0, 1, 0):Cross(f):Normalize()
  if l:Length() == 0 then l = v3(1, 0, 0) end
  self.forward, self.left, self.up, self.trans = f, l, f:Cross(l), from:Clone()
  return self
end
LinearTransform = setmetatable({}, { __call = function(_, l, u, f, t) return lt(l, u, f, t) end })

-- ---- enums / misc globals ------------------------------------------------------------------------------
-- Frostbite 2 PhysicsRayCaster::RayCastFlags (verified in sub_83862FF8 / sub_833AAB10 / sub_836B6AE0)
RayCastFlags = {
  DefaultFlags = 0,
  CheckDetailMesh = 0x01,
  IsAsyncRaycast = 0x02,
  DontCheckWater = 0x04,
  DontCheckTerrain = 0x08,
  DontCheckRagdoll = 0x10,
  DontCheckCharacter = 0x20,
  DontCheckGroup = 0x40,
  DontCheckPhantoms = 0x80,
}
Realm = enum({ 'Realm_Client', 'Realm_Server', 'Realm_ClientAndServer', 'Realm_None' })
UpdatePass = enum({ 'UpdatePass_PreSim', 'UpdatePass_PostSim', 'UpdatePass_PreFrame', 'UpdatePass_PostFrame' })
Guid = function(s) return s end
-- ---- module loader: VU's require('__shared/X') / require('X') ----------------------------------------------
local loaded, loading = {}, {}
local function find(name)
  local rel, base = name, 'Server/'
  if name:sub(1, 9) == '__shared/' then rel = name:sub(10); base = 'Shared/' end
  for _, cand in ipairs({ base .. rel .. '.lua', base .. rel .. '/__init__.lua' }) do
    local src = __readfile(cand)
    if src then return src, cand end
  end
  if base == 'Server/' then    -- shared modules are also reachable without the prefix
    for _, cand in ipairs({ 'Shared/' .. rel .. '.lua' }) do
      local src = __readfile(cand); if src then return src, cand end
    end
  end
end
function require(name)
  if name:sub(-4) == '.lua' then name = name:sub(1, -5) end
  if loaded[name] ~= nil then return loaded[name] end
  if loading[name] then error('circular require: ' .. name) end
  local src, path = find(name)
  if not src then error("module '" .. name .. "' not found") end
  loading[name] = true
  local fn, err = load(src, '@' .. path, 't')
  if not fn then loading[name] = nil; error(err) end
  local r = fn(name)
  loading[name] = nil
  if r == nil then r = true end
  loaded[name] = r
  return r
end
function __run_entry(path)
  local src = __readfile(path)
  if not src then error('entry not found: ' .. path) end
  local fn, err = load(src, '@' .. path, 't')
  if not fn then error(err) end
  return fn()
end
function __dispatch(name, ...)
  local ok, err = xpcall(function(...) Events:Dispatch(name, ...) end, debug.traceback, ...)
  if not ok then __log('[lua] error in event ' .. name .. ': ' .. tostring(err)) end
  return ok, err
end
print = function(...)
  local t = {}
  for i = 1, select('#', ...) do t[i] = tostring((select(i, ...))) end
  __log(table.concat(t, ' '))
end
)LUA"
