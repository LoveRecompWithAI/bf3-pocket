// C++20, runtime/mp/lua_host.cpp, Linux x86_64 & iOS ARM64
// See lua_host.h. Lua 5.4 interpreter embedding; the VU API layer lives in lua_vu_prelude.inc.
#include "lua_host.h"

extern "C"
{
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <initializer_list>
#include <utility>
#include <fstream>
#include <sstream>

namespace mp::lua
{
    namespace
    {
        lua_State*  g_L = nullptr;
        Paths       g_paths;
        std::string g_error;

        const char kPrelude[] =
#include "lua_vu_prelude.inc"
        ;
        const char kWorld[] =
#include "lua_vu_world.inc"
        ;
        const char kOverrides[] =
#include "lua_overrides.inc"
        ;
        EngineApi g_api;

        int l_log(lua_State* L)
        {
            std::fprintf(stderr, "%s\n", luaL_checkstring(L, 1));
            return 0;
        }

        // Scripts may only read below the fun-bots ext root: no absolute paths, no "..".
        int l_readfile(lua_State* L)
        {
            const std::string rel = luaL_checkstring(L, 1);
            if (rel.empty() || rel[0] == '/' || rel.find("..") != std::string::npos) { lua_pushnil(L); return 1; }
            std::ifstream f(g_paths.extRoot + "/" + rel, std::ios::binary);
            if (!f) { lua_pushnil(L); return 1; }
            std::ostringstream ss; ss << f.rdbuf();
            const std::string s = ss.str();
            lua_pushlstring(L, s.data(), s.size());
            return 1;
        }

        int l_fnv(lua_State* L)   // 32-bit FNV-1a
        {
            uint32_t h = 2166136261u;
            for (const char* p = luaL_checkstring(L, 1); *p; ++p) { h ^= uint8_t(*p); h *= 16777619u; }
            lua_pushnumber(L, double(h));
            return 1;
        }

        bool Fail(const char* what)
        {
            g_error = std::string(what) + ": " + (g_L && lua_gettop(g_L) && lua_isstring(g_L, -1) ? lua_tostring(g_L, -1) : "?");
            if (g_L) lua_settop(g_L, 0);
            std::fprintf(stderr, "[lua] %s\n", g_error.c_str());
            return false;
        }

        // Calls a global Lua function under a traceback handler. args are strings.
        bool CallGlobal(const char* fn, std::initializer_list<const char*> args)
        {
            lua_getglobal(g_L, "debug");
            lua_getfield(g_L, -1, "traceback");
            lua_remove(g_L, -2);
            const int handler = lua_gettop(g_L);
            lua_getglobal(g_L, fn);
            for (const char* a : args) lua_pushstring(g_L, a);
            if (lua_pcall(g_L, int(args.size()), 0, handler) != 0) return Fail(fn);
            lua_settop(g_L, 0);
            return true;
        }


        // ---- engine natives (__eng_*) ------------------------------------------------------------------------
        int l_eng_players(lua_State* L)
        {
            std::vector<PlayerSnapshot> v;
            if (g_api.players) g_api.players(v);
            lua_createtable(L, int(v.size()), 0);
            int i = 1;
            for (const PlayerSnapshot& p : v)
            {
                lua_createtable(L, 0, 8);
                lua_pushinteger(L, lua_Integer(p.id));           lua_setfield(L, -2, "id");
                lua_pushlstring(L, p.name.data(), p.name.size()); lua_setfield(L, -2, "name");
                lua_pushinteger(L, p.team);                      lua_setfield(L, -2, "team");
                lua_pushboolean(L, p.human);                     lua_setfield(L, -2, "human");
                lua_pushboolean(L, p.alive);                     lua_setfield(L, -2, "alive");
                lua_pushnumber(L, p.x); lua_setfield(L, -2, "x");
                lua_pushnumber(L, p.y); lua_setfield(L, -2, "y");
                lua_pushnumber(L, p.z); lua_setfield(L, -2, "z");
                lua_pushnumber(L, p.yaw); lua_setfield(L, -2, "yaw");
                lua_rawseti(L, -2, i++);
            }
            return 1;
        }
        int l_eng_create_bot(lua_State* L)
        {
            const uint32_t id = g_api.create_bot ? g_api.create_bot(luaL_checkstring(L, 1), int(luaL_checkinteger(L, 2))) : 0;
            if (id) lua_pushinteger(L, lua_Integer(id)); else lua_pushnil(L);
            return 1;
        }
        int l_eng_spawn(lua_State* L)
        {
            const uint32_t id = uint32_t(luaL_checkinteger(L, 1));
            const bool hasTr = lua_gettop(L) >= 4 && lua_isnumber(L, 2) && lua_isnumber(L, 3) && lua_isnumber(L, 4);
            const float x = hasTr ? float(lua_tonumber(L, 2)) : 0.f;
            const float y = hasTr ? float(lua_tonumber(L, 3)) : 0.f;
            const float z = hasTr ? float(lua_tonumber(L, 4)) : 0.f;
            const float yaw = (hasTr && lua_isnumber(L, 5)) ? float(lua_tonumber(L, 5)) : 0.f;
            lua_pushboolean(L, g_api.spawn && g_api.spawn(id, hasTr, x, y, z, yaw));
            return 1;
        }
        int l_eng_input(lua_State* L)
        {
            if (!g_api.set_input) return 0;
            float levels[128] = {};
            int n = 0;
            luaL_checktype(L, 2, LUA_TTABLE);
            lua_pushnil(L);
            while (lua_next(L, 2))
            {
                if (lua_isinteger(L, -2) && lua_isnumber(L, -1))
                {
                    const lua_Integer k = lua_tointeger(L, -2);
                    if (k >= 0 && k < 128) { levels[k] = float(lua_tonumber(L, -1)); n = std::max(n, int(k) + 1); }
                }
                lua_pop(L, 1);
            }
            g_api.set_input(uint32_t(luaL_checkinteger(L, 1)), levels, n, float(luaL_checknumber(L, 3)), float(luaL_checknumber(L, 4)));
            return 0;
        }
        int l_eng_set_team(lua_State* L) { if (g_api.set_team) g_api.set_team(uint32_t(luaL_checkinteger(L, 1)), int(luaL_checkinteger(L, 2))); return 0; }
        int l_eng_kill(lua_State* L)     { if (g_api.kill) g_api.kill(uint32_t(luaL_checkinteger(L, 1))); return 0; }
        int l_eng_destroy(lua_State* L)  { if (g_api.destroy_bot) g_api.destroy_bot(uint32_t(luaL_checkinteger(L, 1))); return 0; }
        int l_eng_log(lua_State* L)
        {
            const char* s = luaL_checkstring(L, 1);
            std::fprintf(stderr, "%s\n", s);
            std::fflush(stderr);
            return 0;
        }
        // __eng_raycast(fx,fy,fz, tx,ty,tz, maxHits, materialFlags, rayCastFlags, detailed)
        //   -> nil (unavailable) or { {x,y,z,nx,ny,nz,f,matFlags,rigidBody}, ... }
        int l_eng_raycast(lua_State* L)
        {
            if (!g_api.raycast) { lua_pushnil(L); return 1; }
            const float from[3] = { float(luaL_checknumber(L, 1)), float(luaL_checknumber(L, 2)), float(luaL_checknumber(L, 3)) };
            const float to[3] = { float(luaL_checknumber(L, 4)), float(luaL_checknumber(L, 5)), float(luaL_checknumber(L, 6)) };
            const int maxHits = std::clamp(int(luaL_optinteger(L, 7, 1)), 1, 5);
            const uint32_t matFlags = uint32_t(luaL_optinteger(L, 8, 0));
            const uint32_t rayFlags = uint32_t(luaL_optinteger(L, 9, 0));
            const bool detailed = lua_toboolean(L, 10) != 0;
            EngineApi::RayHit out[5];
            const int n = g_api.raycast(from, to, maxHits, matFlags, rayFlags, detailed, out);
            if (n < 0) { lua_pushnil(L); return 1; }
            lua_createtable(L, n, 0);
            for (int i = 0; i < n; ++i)
            {
                lua_createtable(L, 9, 0);
                lua_pushnumber(L, out[i].px);               lua_rawseti(L, -2, 1);
                lua_pushnumber(L, out[i].py);               lua_rawseti(L, -2, 2);
                lua_pushnumber(L, out[i].pz);               lua_rawseti(L, -2, 3);
                lua_pushnumber(L, out[i].nx);               lua_rawseti(L, -2, 4);
                lua_pushnumber(L, out[i].ny);               lua_rawseti(L, -2, 5);
                lua_pushnumber(L, out[i].nz);               lua_rawseti(L, -2, 6);
                lua_pushnumber(L, out[i].fraction);         lua_rawseti(L, -2, 7);
                lua_pushinteger(L, lua_Integer(out[i].materialFlags)); lua_rawseti(L, -2, 8);
                lua_pushinteger(L, lua_Integer(out[i].rigidBody));     lua_rawseti(L, -2, 9);
                lua_rawseti(L, -2, i + 1);
            }
            return 1;
        }
        int l_eng_tickets(lua_State* L)  { lua_pushinteger(L, g_api.tickets ? g_api.tickets(int(luaL_checkinteger(L, 1))) : -1); return 1; }
        int l_eng_poll_events(lua_State* L)
        {
            std::vector<EngineApi::SimEvent> evs;
            if (g_api.poll_events) g_api.poll_events(evs);
            lua_createtable(L, int(evs.size()), 0);
            for (size_t i = 0; i < evs.size(); ++i)
            {
                lua_createtable(L, 0, 3);
                lua_pushinteger(L, evs[i].kind); lua_setfield(L, -2, "kind");
                lua_pushinteger(L, lua_Integer(evs[i].a)); lua_setfield(L, -2, "a");
                lua_pushinteger(L, lua_Integer(evs[i].b)); lua_setfield(L, -2, "b");
                lua_rawseti(L, -2, int(i + 1));
            }
            return 1;
        }

        // mapfiles/<name>.map, name restricted to [A-Za-z0-9_]
        int l_readmap(lua_State* L)
        {
            const std::string name = luaL_checkstring(L, 1);
            for (char c : name) if (!(std::isalnum(uint8_t(c)) || c == '_')) { lua_pushnil(L); return 1; }
            std::ifstream f(g_paths.mapRoot + "/" + name + ".map", std::ios::binary);
            if (g_paths.mapRoot.empty() || !f) { lua_pushnil(L); return 1; }
            std::ostringstream ss; ss << f.rdbuf();
            const std::string s = ss.str();
            lua_pushlstring(L, s.data(), s.size());
            return 1;
        }

        // navzones/<name>.json, name restricted to [A-Za-z0-9_] (falls back ConquestSmall0 -> ConquestLarge0)
        int l_readnavzone(lua_State* L)
        {
            std::string name = luaL_checkstring(L, 1);
            for (char c : name) if (!(std::isalnum(uint8_t(c)) || c == '_')) { lua_pushnil(L); return 1; }
            if (g_paths.mapRoot.empty()) { lua_pushnil(L); return 1; }
            std::filesystem::path navDir = std::filesystem::path(g_paths.mapRoot).parent_path() / "navzones";
            std::ifstream f(navDir / (name + ".json"), std::ios::binary);
            if (!f)
            {
                const size_t pos = name.find("ConquestSmall0");
                if (pos != std::string::npos)
                {
                    std::string alt = name;
                    alt.replace(pos, 14, "ConquestLarge0");
                    f.open(navDir / (alt + ".json"), std::ios::binary);
                }
            }
            if (!f) { lua_pushnil(L); return 1; }
            std::ostringstream ss; ss << f.rdbuf();
            const std::string s = ss.str();
            lua_pushlstring(L, s.data(), s.size());
            return 1;
        }

        int l_now_ns(lua_State* L)
        {
            lua_pushinteger(L, lua_Integer(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count()));
            return 1;
        }
        int l_cfg(lua_State* L)
        {
            const std::string k = luaL_checkstring(L, 1);
            if (k == "level") lua_pushstring(L, g_paths.levelName.c_str());
            else if (k == "gamemode") lua_pushstring(L, g_paths.gameMode.c_str());
            else if (k == "difficulty") lua_pushinteger(L, g_paths.difficulty >= 0 ? g_paths.difficulty : 1);
            else lua_pushnil(L);
            return 1;
        }
        int l_clock(lua_State* L) { lua_pushnumber(L, double(std::clock()) / CLOCKS_PER_SEC); return 1; }
        int l_time(lua_State* L)  { lua_pushnumber(L, double(std::time(nullptr))); return 1; }
    }

    bool Init(const Paths& paths)
    {
        Shutdown();
        g_paths = paths; g_error.clear();
        g_L = luaL_newstate();
        if (!g_L) { g_error = "luaL_newstate failed"; return false; }
        // base, table, string, math, debug only: no io, no package, no os file access for the scripts
        const std::pair<const char*, lua_CFunction> libs[] = { { LUA_GNAME, luaopen_base }, { LUA_TABLIBNAME, luaopen_table },
            { LUA_STRLIBNAME, luaopen_string }, { LUA_MATHLIBNAME, luaopen_math }, { LUA_DBLIBNAME, luaopen_debug }, { LUA_UTF8LIBNAME, luaopen_utf8 } };
        for (const auto& [name, open] : libs) { luaL_requiref(g_L, name[0] ? name : LUA_GNAME, open, 1); lua_pop(g_L, 1); }
        lua_pushcfunction(g_L, l_log);      lua_setglobal(g_L, "__log");
        lua_pushcfunction(g_L, l_readfile); lua_setglobal(g_L, "__readfile");
        lua_pushcfunction(g_L, l_fnv);      lua_setglobal(g_L, "__fnv");
        lua_pushcfunction(g_L, l_now_ns);   lua_setglobal(g_L, "__now_ns");
        lua_pushcfunction(g_L, l_cfg);      lua_setglobal(g_L, "__cfg");
        const luaL_Reg engine[] = { { "__eng_players", l_eng_players }, { "__eng_create_bot", l_eng_create_bot },
            { "__eng_spawn", l_eng_spawn }, { "__eng_input", l_eng_input }, { "__eng_set_team", l_eng_set_team },
            { "__eng_kill", l_eng_kill }, { "__eng_destroy", l_eng_destroy }, { "__eng_tickets", l_eng_tickets }, { "__eng_raycast", l_eng_raycast },
            { "__eng_poll_events", l_eng_poll_events }, { "__eng_log", l_eng_log }, { "__readmap", l_readmap }, { "__readnavzone", l_readnavzone }, { nullptr, nullptr } };
        lua_pushglobaltable(g_L); luaL_setfuncs(g_L, engine, 0); lua_pop(g_L, 1);
        lua_pushboolean(g_L, std::getenv("BF3_BOT_DIAG") != nullptr); lua_setglobal(g_L, "__bot_diag");
        lua_newtable(g_L);                                   // os = { clock, time }
        lua_pushcfunction(g_L, l_clock); lua_setfield(g_L, -2, "clock");
        lua_pushcfunction(g_L, l_time);  lua_setfield(g_L, -2, "time");
        lua_setglobal(g_L, "os");
        if (luaL_loadbuffer(g_L, kPrelude, sizeof(kPrelude) - 1, "=vu_prelude") != 0 || lua_pcall(g_L, 0, 0, 0) != 0)
        { const bool r = Fail("prelude"); Shutdown(); return r; }
        {   // EntryInputActionEnum.<name> = index in the engine's EntryInputAction enum (generated table)
            static const char* const kEia[] = {
#include "lua_eia.inc"
            };
            lua_getglobal(g_L, "EntryInputActionEnum");
            for (size_t i = 0; i < sizeof(kEia) / sizeof(kEia[0]); ++i) { lua_pushinteger(g_L, lua_Integer(i)); lua_setfield(g_L, -2, kEia[i]); }
            lua_settop(g_L, 0);
        }
        if (luaL_loadbuffer(g_L, kWorld, sizeof(kWorld) - 1, "=vu_world") != 0 || lua_pcall(g_L, 0, 0, 0) != 0)
        { const bool r = Fail("world"); Shutdown(); return r; }
        // VU runs the shared entry point first, then the server one
        if (!CallGlobal("__run_entry", { "Shared/__init__.lua" }) || !CallGlobal("__run_entry", { "Server/__init__.lua" })) { Shutdown(); return false; }
        {   // menu settings -> the mod's own Config (names and meaning are the mod's: see Shared/Config.lua)
            static const char* const kAim[] = { "12.0", "6.0", "3.0", "1.5" };          // BotAimError, mrad
            static const char* const kReaction[] = { "0.5", "0.25", "0.12", "0.05" };   // ReactionTime, s
            static const char* const kFirstShot[] = { "0.45", "0.2", "0.1", "0.05" };   // BotFirstShotDelay, s
            static const char* const kFov[] = { "120", "135", "150", "160" };           // FovForShooting, deg
            static const char* const kDist[] = { "60", "75", "90", "110" };             // MaxShootDistance, m
            std::string cfg;
            if (g_paths.bots >= 0)
                cfg += "Config.SpawnMode = SpawnModes.fixed_number\nConfig.SpawnInBothTeams = true\nConfig.InitNumberOfBots = " + std::to_string(g_paths.bots) + "\n";
            if (g_paths.difficulty >= 0 && g_paths.difficulty <= 3)
            {
                const size_t d = size_t(g_paths.difficulty);
                cfg += std::string("Config.BotAimError = ") + kAim[d] + "\nConfig.ReactionTime = " + kReaction[d]
                     + "\nConfig.BotFirstShotDelay = " + kFirstShot[d] + "\nConfig.FovForShooting = " + kFov[d]
                     + "\nConfig.MaxShootDistance = " + kDist[d] + "\n";
            }
            if (!cfg.empty() && (luaL_loadstring(g_L, cfg.c_str()) != 0 || lua_pcall(g_L, 0, 0, 0) != 0))
            { const bool r = Fail("settings"); Shutdown(); return r; }
        }
        if (luaL_loadbuffer(g_L, kOverrides, sizeof(kOverrides) - 1, "=vu_overrides") != 0 || lua_pcall(g_L, 0, 0, 0) != 0)
        { const bool r = Fail("overrides"); Shutdown(); return r; }
        return CallGlobal("__dispatch", { "Extension:Loaded" });
    }

    void Shutdown()
    {
        if (g_L) { lua_close(g_L); g_L = nullptr; }
    }

    void SetEngine(const EngineApi& api) { g_api = api; }

    void LevelLoaded()
    {
        if (g_L) CallGlobal("__level_loaded", {});
    }

    bool Running() { return g_L != nullptr; }
    const std::string& LastError() { return g_error; }

    void Dispatch(const char* event)
    {
        if (g_L) CallGlobal("__dispatch", { event });
    }

    void Tick(float dt)
    {
        if (!g_L) return;
        lua_getglobal(g_L, "debug"); lua_getfield(g_L, -1, "traceback"); lua_remove(g_L, -2);
        lua_getglobal(g_L, "__tick");
        lua_pushnumber(g_L, dt);
        if (lua_pcall(g_L, 1, 0, -3) != 0) Fail("tick");
        lua_settop(g_L, 0);
    }

    std::vector<std::string> Unresolved()
    {
        std::vector<std::string> out;
        if (!g_L) return out;
        lua_getglobal(g_L, "__unresolved");
        if (lua_pcall(g_L, 0, 1, 0) == 0 && lua_istable(g_L, -1))
        {
            lua_pushnil(g_L);
            while (lua_next(g_L, -2)) { lua_pop(g_L, 1); if (lua_type(g_L, -1) == LUA_TSTRING) out.emplace_back(lua_tostring(g_L, -1)); }
        }
        lua_settop(g_L, 0);
        std::sort(out.begin(), out.end());
        return out;
    }

    bool Eval(const char* chunk)
    {
        if (!g_L) return false;
        if (luaL_loadstring(g_L, chunk) != 0 || lua_pcall(g_L, 0, 0, 0) != 0) return Fail("eval");
        return true;
    }
}
