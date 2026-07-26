#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>

#include <cassert>
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <thread>

namespace {

int double_value(lua_State* state) {
	lua_pushinteger(state, luaL_checkinteger(state, 1) * 2);
	return 1;
}

void get_function(lua_State* state, int module, const char* name) {
	lua_getfield(state, module, name);
	assert(lua_isfunction(state, -1));
}

} // namespace

int main(int argc, char** argv) {
	assert(argc == 2);
	void* module_handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	assert(module_handle);
	auto open_module = reinterpret_cast<lua_CFunction>(
		dlsym(module_handle, "luaopen_luaxfixture"));
	auto finalized = reinterpret_cast<int (*)()>(
		dlsym(module_handle, "luax_fixture_finalized_count"));
	assert(open_module && finalized && finalized() == 0);

	lua_State* state = luaL_newstate();
	assert(state);
	luaL_openlibs(state);
	assert(open_module(state) == 1);
	const int module = lua_absindex(state, -1);

	get_function(state, module, "make_adder");
	lua_pushinteger(state, 10);
	lua_call(state, 1, 1);
	lua_pushinteger(state, 5);
	lua_call(state, 1, 1);
	assert(lua_tointeger(state, -1) == 15);
	lua_pop(state, 1);

	lua_newtable(state);
	lua_pushinteger(state, 4);
	lua_setfield(state, -2, "value");
	get_function(state, module, "table");
	lua_pushvalue(state, -2);
	lua_call(state, 1, 1);
	lua_getfield(state, -1, "value");
	assert(lua_tointeger(state, -1) == 5);
	lua_pop(state, 3);

	get_function(state, module, "userdata");
	lua_pushinteger(state, 8);
	lua_call(state, 1, 1);
	get_function(state, module, "userdata_value");
	lua_pushvalue(state, -2);
	lua_call(state, 1, 1);
	assert(lua_tointeger(state, -1) == 16);
	lua_pop(state, 2);

	get_function(state, module, "failure");
	lua_pushliteral(state, "expected");
	assert(lua_pcall(state, 1, 0, 0) == LUA_ERRRUN);
	assert(std::strstr(lua_tostring(state, -1), "fixture failure: expected"));
	lua_pop(state, 1);

	get_function(state, module, "reference");
	lua_pushliteral(state, "registry-ok");
	lua_call(state, 1, 1);
	assert(std::strcmp(lua_tostring(state, -1), "registry-ok") == 0);
	lua_pop(state, 1);

	get_function(state, module, "buffer");
	lua_pushliteral(state, "ok");
	lua_call(state, 1, 1);
	assert(std::strcmp(lua_tostring(state, -1), "buffer:ok") == 0);
	lua_pop(state, 1);

	get_function(state, module, "nested");
	lua_pushcfunction(state, double_value);
	lua_call(state, 1, 1);
	assert(lua_tointeger(state, -1) == 42);
	lua_pop(state, 1);

	std::atomic<bool> foreign_thread_rejected{false};
	std::thread foreign_thread([&] {
		try {
			(void)lua_gettop(state);
		} catch (...) {
			foreign_thread_rejected.store(true, std::memory_order_relaxed);
		}
	});
	foreign_thread.join();
	assert(foreign_thread_rejected.load(std::memory_order_relaxed));

	lua_close(state);
	assert(finalized() == 1);
	dlclose(module_handle);
}
