# Lua 5.4.7 (MIT, see doc/readme.html licence block) interpreter only: no LuaJIT, no stand-alone lua.c/luac.c.
# Chosen over 5.1 because the fun-bots scripts use goto/labels and the bitwise operators (& | >>).
file(GLOB LUA54_SRC CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/src/*.c)
list(FILTER LUA54_SRC EXCLUDE REGEX ".*/(lua|luac)\\.c$")
add_library(lua54 STATIC ${LUA54_SRC})
target_include_directories(lua54 PUBLIC ${CMAKE_CURRENT_LIST_DIR}/src)
target_compile_options(lua54 PRIVATE -w -O2)
if(APPLE)
  target_compile_definitions(lua54 PRIVATE LUA_USE_IOS)   # os.execute stubbed: system() is unavailable on iOS (and unused here)
endif()
