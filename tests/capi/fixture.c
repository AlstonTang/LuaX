#include <lua.h>
#include <lauxlib.h>

typedef struct FixtureUserdata {
	int value;
} FixtureUserdata;

static int finalized_count;

int luax_fixture_finalized_count(void) {
	return finalized_count;
}

static int fixture_finalize(lua_State* L) {
	(void)luaL_checkudata(L, 1, "luax.fixture");
	++finalized_count;
	return 0;
}

static int fixture_add(lua_State* L) {
	lua_Integer base = lua_tointeger(L, lua_upvalueindex(1));
	lua_pushinteger(L, base + luaL_checkinteger(L, 1));
	return 1;
}

static int fixture_make_adder(lua_State* L) {
	lua_pushinteger(L, luaL_checkinteger(L, 1));
	lua_pushcclosure(L, fixture_add, 1);
	return 1;
}

static int fixture_table(lua_State* L) {
	luaL_checktype(L, 1, LUA_TTABLE);
	lua_getfield(L, 1, "value");
	lua_Integer value = luaL_checkinteger(L, -1);
	lua_pop(L, 1);
	lua_pushinteger(L, value + 1);
	lua_setfield(L, 1, "value");
	lua_pushvalue(L, 1);
	return 1;
}

static int fixture_userdata(lua_State* L) {
	FixtureUserdata* value = (FixtureUserdata*)lua_newuserdatauv(L, sizeof(*value), 1);
	value->value = (int)luaL_checkinteger(L, 1);
	luaL_setmetatable(L, "luax.fixture");
	lua_newtable(L);
	lua_pushinteger(L, value->value);
	lua_setfield(L, -2, "value");
	lua_setiuservalue(L, -2, 1);
	return 1;
}

static int fixture_userdata_value(lua_State* L) {
	FixtureUserdata* value = (FixtureUserdata*)luaL_checkudata(L, 1, "luax.fixture");
	lua_getiuservalue(L, 1, 1);
	lua_getfield(L, -1, "value");
	lua_pushinteger(L, value->value + luaL_checkinteger(L, -1));
	return 1;
}

static int fixture_failure(lua_State* L) {
	return luaL_error(L, "fixture failure: %s", luaL_checkstring(L, 1));
}

static int fixture_reference(lua_State* L) {
	lua_newtable(L);
	lua_pushvalue(L, 1);
	int reference = luaL_ref(L, -2);
	lua_rawgeti(L, -1, reference);
	luaL_unref(L, -2, reference);
	lua_remove(L, -2);
	return 1;
}

static int fixture_buffer(lua_State* L) {
	size_t length;
	const char* value = luaL_checklstring(L, 1, &length);
	luaL_Buffer buffer;
	luaL_buffinit(L, &buffer);
	luaL_addliteral(&buffer, "buffer:");
	luaL_addlstring(&buffer, value, length);
	luaL_pushresult(&buffer);
	return 1;
}

static int fixture_nested(lua_State* L) {
	luaL_checktype(L, 1, LUA_TFUNCTION);
	lua_pushvalue(L, 1);
	lua_pushinteger(L, 21);
	lua_call(L, 1, 1);
	return 1;
}

static int fixture_continuation(lua_State* L, int status, lua_KContext context) {
	lua_pushinteger(L, status);
	lua_pushinteger(L, (lua_Integer)context);
	lua_pushliteral(L, "resumed");
	return 3;
}

static int fixture_yield_once(lua_State* L) {
	lua_pushliteral(L, "yielded-from-c");
	return lua_yieldk(L, 1, 77, fixture_continuation);
}

static const luaL_Reg fixture_functions[] = {
	{"make_adder", fixture_make_adder},
	{"table", fixture_table},
	{"userdata", fixture_userdata},
	{"userdata_value", fixture_userdata_value},
	{"failure", fixture_failure},
	{"reference", fixture_reference},
	{"buffer", fixture_buffer},
	{"nested", fixture_nested},
	{"yield_once", fixture_yield_once},
	{NULL, NULL}
};

int luaopen_luaxfixture(lua_State* L) {
	if (luaL_newmetatable(L, "luax.fixture")) {
		lua_pushcfunction(L, fixture_finalize);
		lua_setfield(L, -2, "__gc");
	}
	lua_pop(L, 1);
	luaL_newlib(L, fixture_functions);
	return 1;
}
