#ifndef LUAX_CAPI_HPP
#define LUAX_CAPI_HPP

#include "lua_object.hpp"
#include "lua.h"

#include <string>

// Runtime-side bridge used by package.loadlib/searchers. The public module ABI
// remains the standard Lua 5.4 C API declared in lua.h.
LuaValue luax_capi_loadlib(
	const std::string& path, const std::string& symbol, std::string& error);
LuaSmallResults luax_capi_require(const std::string& module_name);
lua_State* luax_capi_main_state();
void luax_capi_shutdown() noexcept;

#endif
