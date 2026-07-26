#include "luax_capi.hpp"

#include "lauxlib.h"
#include "lualib.h"
#include "package.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

struct LuaCAPIError : std::runtime_error {
	LuaValue value;
	explicit LuaCAPIError(LuaValue error)
		: std::runtime_error(to_cpp_string(error)), value(std::move(error)) {}
};

struct LuaCAPIYield {
	LuaSmallResults values;
	lua_KContext context{};
	lua_KFunction continuation{};
};

struct LuaCClosure;

struct LuaInvocationScope {
	lua_State* state;
	std::vector<LuaValue> saved_stack;
	LuaCClosure* saved_closure;
	bool saved_yieldable;
	LuaInvocationScope(
		lua_State* value, LuaCClosure* closure,
		const LuaValue* args, std::size_t count, bool yieldable);
	~LuaInvocationScope();
};

void* default_alloc(void*, void* pointer, std::size_t, std::size_t size) {
	if (size == 0) {
		std::free(pointer);
		return nullptr;
	}
	return std::realloc(pointer, size);
}

} // namespace

struct lua_State final : LuaRefCounted {
	static void* operator new(std::size_t size) {
		auto* allocation = static_cast<unsigned char*>(
			LuaObjectPool::allocate(size + LuaObjectPool::ALIGNMENT));
		auto* state = allocation + LuaObjectPool::ALIGNMENT;
		std::memset(state - sizeof(void*), 0, sizeof(void*));
		return state;
	}
	static void operator delete(void* pointer) noexcept {
		if (!pointer) return;
		LuaObjectPool::deallocate(
			static_cast<unsigned char*>(pointer) - LuaObjectPool::ALIGNMENT);
	}
	explicit lua_State(lua_Alloc allocator = nullptr, void* allocator_data = nullptr)
		: globals(LuaObject::create()), registry(LuaObject::create()),
		  alloc(allocator), alloc_data(allocator_data) {
		luax_gc_register(this);
		registry.get<LuaObject*>()->set_item(
			static_cast<long long>(LUA_RIDX_GLOBALS), globals);
	}
	lua_State(lua_State& parent)
		: globals(parent.globals), registry(parent.registry),
		  alloc(parent.alloc), alloc_data(parent.alloc_data) {
		luax_gc_register(this);
	}
	~lua_State() override = default;

	bool gc_is_container() const noexcept override { return true; }
	void gc_trace(LuaGCVisitor visitor, void* context) const override {
		luax_gc_visit_value(globals, visitor, context);
		luax_gc_visit_value(registry, visitor, context);
		for (const auto& value : stack) luax_gc_visit_value(value, visitor, context);
		for (const auto& [_, value] : pointer_values)
			luax_gc_visit_value(value, visitor, context);
		for (const auto& value : userdata_roots)
			luax_gc_visit_value(value, visitor, context);
	}
	void gc_clear() override {
		stack.clear();
		pointer_values.clear();
		userdata_roots.clear();
		globals = LuaValue();
		registry = LuaValue();
	}

	std::vector<LuaValue> stack;
	LuaValue globals;
	LuaValue registry;
	std::unordered_map<const void*, LuaValue> pointer_values;
	std::vector<LuaValue> userdata_roots;
	std::vector<std::unique_ptr<lua_State>> child_states;
	std::vector<void*> module_handles;
	LuaCClosure* active_closure{nullptr};
	lua_CFunction panic_function{nullptr};
	lua_Alloc alloc{nullptr};
	void* alloc_data{nullptr};
	lua_WarnFunction warn_function{nullptr};
	void* warn_data{nullptr};
	int next_reference{1};
	int status{LUA_OK};
	bool yieldable{false};
	bool closed{false};
	std::thread::id owner_thread{std::this_thread::get_id()};
};

namespace {

void check_state_owner(lua_State* state) {
	if (state && state->owner_thread != std::this_thread::get_id())
		throw LuaCAPIError(LuaValue(
			"lua_State is already owned by another thread"));
}

struct LuaCClosure final : LuaCallable {
	LuaCClosure(lua_State* owner, lua_CFunction value, std::vector<LuaValue> captures);
	void trace(LuaClosureEnvironment::TraceVisitor visitor, void* context) const override;
	void gc_trace(LuaGCVisitor visitor, void* context) const override;
	void gc_clear() override;
	int invoke(bool yieldable);
	void call(const LuaValue* args, std::size_t count, LuaSmallResults& output) override;
	LuaTask run_async(LuaSmallResults args);
	LuaTask start(
		LuaCallContext& context_value, const LuaValue* args,
		std::size_t count) override;

	lua_State* state;
	lua_CFunction function;
	std::vector<LuaValue> upvalues;
};

lua_State*& main_state_storage();
int normalize_index(lua_State* state, int index);
LuaValue* indexed_value(lua_State* state, int index);
LuaObject* checked_object(lua_State* state, int index);
LuaValue raw_get(LuaObject* object, const LuaValue& key);
void raw_set(LuaObject* object, const LuaValue& key, const LuaValue& value);
LuaValue pointer_value(lua_State* state, const void* pointer, LuaUserdata::Kind kind);
int capi_type(const LuaValue* value);
void adjust_results(lua_State* state, LuaSmallResults results, int requested);
LuaSmallResults invoke_stack_call(lua_State* state, int arguments);
std::string format_message(const char* format, va_list arguments);
LuaValue* luax_capi_upvalue(LuaCClosure* closure, int index);
void finalize_userdata(lua_State* state);
LuaObject* table_at(lua_State* state, int index);
int push_value(lua_State* state, LuaValue value);
void unsupported(lua_State* state, const char* operation);

} // namespace

extern "C" {

const char lua_ident[] =
	"$LuaVersion: Lua 5.4 compatible LuaX runtime $";

lua_State* lua_newstate(lua_Alloc allocator, void* data) {
	try {
		return new lua_State(
			allocator ? allocator : default_alloc, data);
	} catch (...) {
		return nullptr;
	}
}

void lua_close(lua_State* state) {
	if (!state || state->closed) return;
	check_state_owner(state);
	state->closed = true;
	finalize_userdata(state);
	for (void* handle : state->module_handles) {
		if (handle) dlclose(handle);
	}
	state->module_handles.clear();
	if (main_state_storage() == state) main_state_storage() = nullptr;
	delete state;
}

lua_State* lua_newthread(lua_State* state) {
	if (!state) return nullptr;
	check_state_owner(state);
	auto child = std::make_unique<lua_State>(*state);
	auto* result = child.get();
	state->child_states.push_back(std::move(child));
	state->stack.push_back(pointer_value(state, result, LuaUserdata::Kind::Thread));
	return result;
}

int lua_closethread(lua_State* state, lua_State*) {
	if (!state) return LUA_ERRRUN;
	state->stack.clear();
	state->status = LUA_OK;
	return LUA_OK;
}

int lua_resetthread(lua_State* state) {
	return lua_closethread(state, nullptr);
}

lua_CFunction lua_atpanic(lua_State* state, lua_CFunction function) {
	if (!state) return nullptr;
	auto previous = state->panic_function;
	state->panic_function = function;
	return previous;
}

lua_Number lua_version(lua_State*) { return LUA_VERSION_NUM; }

int lua_absindex(lua_State* state, int index) {
	if (index > 0 || index <= LUA_REGISTRYINDEX) return index;
	return static_cast<int>(state->stack.size()) + index + 1;
}

int lua_gettop(lua_State* state) {
	check_state_owner(state);
	return state ? static_cast<int>(state->stack.size()) : 0;
}

void lua_settop(lua_State* state, int index) {
	if (!state) return;
	check_state_owner(state);
	int target = index >= 0 ? index :
		static_cast<int>(state->stack.size()) + index + 1;
	if (target < 0) throw LuaCAPIError(LuaValue("invalid stack index"));
	state->stack.resize(static_cast<std::size_t>(target));
}

void lua_pushvalue(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	state->stack.push_back(value ? *value : LuaValue());
}

void lua_rotate(lua_State* state, int index, int amount) {
	if (!state || state->stack.empty()) return;
	const int start = normalize_index(state, index);
	const int count = static_cast<int>(state->stack.size()) - start;
	if (start < 0 || count <= 0) return;
	int normalized = amount % count;
	if (normalized < 0) normalized += count;
	std::rotate(
		state->stack.begin() + start,
		state->stack.end() - normalized,
		state->stack.end());
}

void lua_copy(lua_State* state, int from, int to) {
	auto* source = indexed_value(state, from);
	auto* destination = indexed_value(state, to);
	if (!source || !destination)
		throw LuaCAPIError(LuaValue("invalid stack index"));
	*destination = *source;
}

int lua_checkstack(lua_State* state, int) {
	check_state_owner(state);
	return 1;
}

void lua_xmove(lua_State* from, lua_State* to, int count) {
	check_state_owner(from);
	check_state_owner(to);
	if (!from || !to || count < 0 ||
		static_cast<std::size_t>(count) > from->stack.size())
		return;
	const auto first = from->stack.end() - count;
	to->stack.insert(
		to->stack.end(),
		std::make_move_iterator(first),
		std::make_move_iterator(from->stack.end()));
	from->stack.erase(first, from->stack.end());
}

int lua_type(lua_State* state, int index) {
	return capi_type(indexed_value(state, index));
}

const char* lua_typename(lua_State*, int type) {
	static constexpr const char* names[] = {
		"nil", "boolean", "userdata", "number", "string",
		"table", "function", "userdata", "thread"
	};
	return type >= LUA_TNIL && type < LUA_NUMTYPES ? names[type] : "no value";
}

int lua_isnumber(lua_State* state, int index) {
	int valid = 0;
	(void)lua_tonumberx(state, index, &valid);
	return valid;
}

int lua_isstring(lua_State* state, int index) {
	const int type = lua_type(state, index);
	return type == LUA_TSTRING || type == LUA_TNUMBER;
}

int lua_iscfunction(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value) return 0;
	if (value->index() == INDEX_CFUNCTION) return 1;
	return value->index() == INDEX_FUNCTION &&
		dynamic_cast<LuaCClosure*>(value->get<LuaCallable*>()) != nullptr;
}

int lua_isinteger(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	return value && value->index() == INDEX_INTEGER;
}

int lua_isuserdata(lua_State* state, int index) {
	const int type = lua_type(state, index);
	return type == LUA_TUSERDATA || type == LUA_TLIGHTUSERDATA;
}

lua_Number lua_tonumberx(lua_State* state, int index, int* is_number) {
	auto* value = indexed_value(state, index);
	try {
		if (!value) throw std::runtime_error("none");
		const double result = get_double(*value);
		if (is_number) *is_number = 1;
		return result;
	} catch (...) {
		if (is_number) *is_number = 0;
		return 0;
	}
}

lua_Integer lua_tointegerx(lua_State* state, int index, int* is_number) {
	auto* value = indexed_value(state, index);
	try {
		if (!value) throw std::runtime_error("none");
		long long result = 0;
		if (value->index() == INDEX_INTEGER) {
			result = value->get<long long>();
		} else {
			const double number = get_double(*value);
			if (!std::isfinite(number) || std::floor(number) != number)
				throw std::runtime_error("not integral");
			result = static_cast<long long>(number);
		}
		if (is_number) *is_number = 1;
		return static_cast<lua_Integer>(result);
	} catch (...) {
		if (is_number) *is_number = 0;
		return 0;
	}
}

int lua_toboolean(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	return value && is_lua_truthy(*value);
}

const char* lua_tolstring(lua_State* state, int index, size_t* length) {
	auto* value = indexed_value(state, index);
	if (!value) {
		if (length) *length = 0;
		return nullptr;
	}
	if (value->index() == INDEX_INTEGER || value->index() == INDEX_DOUBLE)
		*value = LuaValue(to_cpp_string(*value));
	if (value->index() != INDEX_STRING) {
		if (length) *length = 0;
		return nullptr;
	}
	const auto text = value->get<std::string_view>();
	if (length) *length = text.size();
	return text.data();
}

lua_Unsigned lua_rawlen(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value) return 0;
	if (value->index() == INDEX_STRING)
		return static_cast<lua_Unsigned>(value->get<std::string_view>().size());
	if (value->index() == INDEX_OBJECT) {
		auto* object = value->get<LuaObject*>();
		if (auto* userdata = dynamic_cast<LuaUserdata*>(object);
			userdata && userdata->kind == LuaUserdata::Kind::Full)
			return static_cast<lua_Unsigned>(userdata->size());
		return static_cast<lua_Unsigned>(object->array_part.size());
	}
	return 0;
}

lua_CFunction lua_tocfunction(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value) return nullptr;
	if (value->index() == INDEX_FUNCTION) {
		if (auto* closure = dynamic_cast<LuaCClosure*>(value->get<LuaCallable*>()))
			return closure->function;
	}
	return nullptr;
}

void* lua_touserdata(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value || value->index() != INDEX_OBJECT) return nullptr;
	auto* userdata = dynamic_cast<LuaUserdata*>(value->get<LuaObject*>());
	if (!userdata || userdata->kind == LuaUserdata::Kind::Thread) return nullptr;
	return userdata->data();
}

lua_State* lua_tothread(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value || value->index() != INDEX_OBJECT) return nullptr;
	auto* userdata = dynamic_cast<LuaUserdata*>(value->get<LuaObject*>());
	return userdata && userdata->kind == LuaUserdata::Kind::Thread
		? static_cast<lua_State*>(userdata->external_pointer) : nullptr;
}

const void* lua_topointer(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value) return nullptr;
	switch (value->index()) {
		case INDEX_OBJECT: return value->get<LuaObject*>();
		case INDEX_FUNCTION: return value->get<LuaCallable*>();
		case INDEX_COROUTINE: return value->get<LuaCoroutine*>();
		case INDEX_STRING: return value->get<std::string_view>().data();
		default: return nullptr;
	}
}

void lua_pushnil(lua_State* state) {
	check_state_owner(state);
	state->stack.emplace_back();
}
void lua_pushnumber(lua_State* state, lua_Number value) {
	check_state_owner(state);
	state->stack.emplace_back(static_cast<double>(value));
}
void lua_pushinteger(lua_State* state, lua_Integer value) {
	check_state_owner(state);
	state->stack.emplace_back(static_cast<long long>(value));
}

const char* lua_pushlstring(lua_State* state, const char* string, size_t length) {
	check_state_owner(state);
	if (!string) {
		state->stack.emplace_back();
		return nullptr;
	}
	state->stack.emplace_back(std::string(string, length));
	return state->stack.back().get<std::string_view>().data();
}

const char* lua_pushstring(lua_State* state, const char* string) {
	return string ? lua_pushlstring(state, string, std::strlen(string))
		: (state->stack.emplace_back(), nullptr);
}

const char* lua_pushvfstring(lua_State* state, const char* format, va_list arguments) {
	auto result = format_message(format, arguments);
	return lua_pushlstring(state, result.data(), result.size());
}

const char* lua_pushfstring(lua_State* state, const char* format, ...) {
	va_list arguments;
	va_start(arguments, format);
	const char* result = lua_pushvfstring(state, format, arguments);
	va_end(arguments);
	return result;
}

void lua_pushcclosure(lua_State* state, lua_CFunction function, int count) {
	check_state_owner(state);
	if (!state || count < 0 || static_cast<std::size_t>(count) > state->stack.size())
		throw LuaCAPIError(LuaValue("invalid upvalue count"));
	std::vector<LuaValue> upvalues;
	if (count != 0) {
		auto first = state->stack.end() - count;
		upvalues.assign(
			std::make_move_iterator(first),
			std::make_move_iterator(state->stack.end()));
		state->stack.erase(first, state->stack.end());
	}
	state->stack.emplace_back(new LuaCClosure(state, function, std::move(upvalues)));
}

void lua_pushboolean(lua_State* state, int value) {
	check_state_owner(state);
	state->stack.emplace_back(value != 0);
}

void lua_pushlightuserdata(lua_State* state, void* pointer) {
	check_state_owner(state);
	state->stack.push_back(pointer_value(state, pointer, LuaUserdata::Kind::Light));
}

int lua_pushthread(lua_State* state) {
	check_state_owner(state);
	state->stack.push_back(pointer_value(state, state, LuaUserdata::Kind::Thread));
	return state == main_state_storage();
}

void lua_arith(lua_State* state, int operation) {
	if (!state || state->stack.empty())
		throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue right = std::move(state->stack.back());
	state->stack.pop_back();
	if (operation == LUA_OPUNM || operation == LUA_OPBNOT) {
		state->stack.push_back(operation == LUA_OPUNM ? -right : ~right);
		return;
	}
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue left = std::move(state->stack.back());
	state->stack.pop_back();
	switch (operation) {
		case LUA_OPADD: state->stack.push_back(left + right); break;
		case LUA_OPSUB: state->stack.push_back(left - right); break;
		case LUA_OPMUL: state->stack.push_back(left * right); break;
		case LUA_OPMOD: state->stack.push_back(lua_mod(left, right)); break;
		case LUA_OPPOW: state->stack.push_back(lua_power(left, right)); break;
		case LUA_OPDIV: state->stack.push_back(left / right); break;
		case LUA_OPIDIV: state->stack.push_back(lua_floor_div(left, right)); break;
		case LUA_OPBAND: state->stack.push_back(left & right); break;
		case LUA_OPBOR: state->stack.push_back(left | right); break;
		case LUA_OPBXOR: state->stack.push_back(left ^ right); break;
		case LUA_OPSHL: state->stack.push_back(left << right); break;
		case LUA_OPSHR: state->stack.push_back(left >> right); break;
		default: throw LuaCAPIError(LuaValue("invalid arithmetic operation"));
	}
}

int lua_rawequal(lua_State* state, int first, int second) {
	auto* left = indexed_value(state, first);
	auto* right = indexed_value(state, second);
	if (!left || !right) return 0;
	if (left->index() != right->index()) {
		const bool both_numbers =
			(left->index() == INDEX_INTEGER || left->index() == INDEX_DOUBLE) &&
			(right->index() == INDEX_INTEGER || right->index() == INDEX_DOUBLE);
		return both_numbers && get_double(*left) == get_double(*right);
	}
	if (left->index() == INDEX_OBJECT)
		return left->get<LuaObject*>() == right->get<LuaObject*>();
	if (left->index() == INDEX_FUNCTION)
		return left->get<LuaCallable*>() == right->get<LuaCallable*>();
	return *left == *right;
}

int lua_compare(lua_State* state, int first, int second, int operation) {
	auto* left = indexed_value(state, first);
	auto* right = indexed_value(state, second);
	if (!left || !right) return 0;
	switch (operation) {
		case LUA_OPEQ: return lua_equals(*left, *right);
		case LUA_OPLT: return lua_less_than(*left, *right);
		case LUA_OPLE: return lua_less_equals(*left, *right);
		default: return 0;
	}
}

int lua_getglobal(lua_State* state, const char* name) {
	return push_value(state, state->globals.get<LuaObject*>()->get_item(name));
}

int lua_gettable(lua_State* state, int index) {
	auto* table = checked_object(state, index);
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue key = std::move(state->stack.back());
	state->stack.pop_back();
	return push_value(state, table->get_item(key));
}

int lua_getfield(lua_State* state, int index, const char* key) {
	auto* table = table_at(state, index);
	return push_value(state, table->get_item(key ? key : ""));
}

int lua_geti(lua_State* state, int index, lua_Integer key) {
	auto* table = table_at(state, index);
	return push_value(state, table->get_item(static_cast<long long>(key)));
}

int lua_rawget(lua_State* state, int index) {
	auto* table = table_at(state, index);
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue key = std::move(state->stack.back());
	state->stack.pop_back();
	return push_value(state, raw_get(table, key));
}

int lua_rawgeti(lua_State* state, int index, lua_Integer key) {
	auto* table = table_at(state, index);
	return push_value(state, raw_get(table, LuaValue(static_cast<long long>(key))));
}

int lua_rawgetp(lua_State* state, int index, const void* key) {
	auto* table = table_at(state, index);
	return push_value(state, raw_get(
		table, pointer_value(state, key, LuaUserdata::Kind::Light)));
}

void lua_createtable(lua_State* state, int array_count, int property_count) {
	check_state_owner(state);
	auto* table = LuaObject::create();
	if (array_count > 0) table->array_part.reserve(static_cast<std::size_t>(array_count));
	if (property_count > static_cast<int>(LuaObject::SMALL_TABLE_THRESHOLD))
		table->properties = std::make_unique<LuaObject::PropMap>();
	state->stack.emplace_back(table);
}

void* lua_newuserdatauv(lua_State* state, size_t size, int user_values) {
	check_state_owner(state);
	if (!state || user_values < 0)
		throw LuaCAPIError(LuaValue("invalid user value count"));
	auto* userdata = new LuaUserdata(size, static_cast<std::size_t>(user_values));
	LuaValue value(userdata);
	state->stack.push_back(value);
	state->userdata_roots.push_back(value);
	return userdata->data();
}

int lua_getmetatable(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value || value->index() != INDEX_OBJECT) return 0;
	auto* object = value->get<LuaObject*>();
	if (!object || !object->metatable) return 0;
	state->stack.emplace_back(object->metatable);
	return 1;
}

int lua_getiuservalue(lua_State* state, int index, int slot) {
	auto* value = indexed_value(state, index);
	if (!value || value->index() != INDEX_OBJECT) {
		state->stack.emplace_back();
		return LUA_TNONE;
	}
	auto* userdata = dynamic_cast<LuaUserdata*>(value->get<LuaObject*>());
	if (!userdata || userdata->kind != LuaUserdata::Kind::Full ||
		slot <= 0 || static_cast<std::size_t>(slot) > userdata->user_values.size()) {
		state->stack.emplace_back();
		return LUA_TNONE;
	}
	return push_value(state, userdata->user_values[static_cast<std::size_t>(slot - 1)]);
}

void lua_setglobal(lua_State* state, const char* name) {
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue value = std::move(state->stack.back());
	state->stack.pop_back();
	state->globals.get<LuaObject*>()->set_item(name ? name : "", value);
}

void lua_settable(lua_State* state, int index) {
	auto* table = table_at(state, index);
	if (state->stack.size() < 2) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue value = std::move(state->stack.back());
	state->stack.pop_back();
	LuaValue key = std::move(state->stack.back());
	state->stack.pop_back();
	table->set_item(key, value);
}

void lua_setfield(lua_State* state, int index, const char* key) {
	auto* table = table_at(state, index);
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue value = std::move(state->stack.back());
	state->stack.pop_back();
	table->set_item(key ? key : "", value);
}

void lua_seti(lua_State* state, int index, lua_Integer key) {
	auto* table = table_at(state, index);
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue value = std::move(state->stack.back());
	state->stack.pop_back();
	table->set_item(static_cast<long long>(key), value);
}

void lua_rawset(lua_State* state, int index) {
	auto* table = table_at(state, index);
	if (state->stack.size() < 2) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue value = std::move(state->stack.back());
	state->stack.pop_back();
	LuaValue key = std::move(state->stack.back());
	state->stack.pop_back();
	raw_set(table, key, value);
}

void lua_rawseti(lua_State* state, int index, lua_Integer key) {
	auto* table = table_at(state, index);
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue value = std::move(state->stack.back());
	state->stack.pop_back();
	raw_set(table, LuaValue(static_cast<long long>(key)), value);
}

void lua_rawsetp(lua_State* state, int index, const void* key) {
	auto* table = table_at(state, index);
	if (state->stack.empty()) throw LuaCAPIError(LuaValue("stack underflow"));
	LuaValue value = std::move(state->stack.back());
	state->stack.pop_back();
	raw_set(table, pointer_value(state, key, LuaUserdata::Kind::Light), value);
}

int lua_setmetatable(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value || value->index() != INDEX_OBJECT || state->stack.empty()) return 0;
	LuaValue metatable = std::move(state->stack.back());
	state->stack.pop_back();
	if (!metatable.is_nil() && metatable.index() != INDEX_OBJECT)
		throw LuaCAPIError(LuaValue("table expected"));
	value->get<LuaObject*>()->set_metatable(
		metatable.is_nil() ? nullptr : metatable.get<LuaObject*>());
	return 1;
}

int lua_setiuservalue(lua_State* state, int index, int slot) {
	auto* value = indexed_value(state, index);
	if (!value || value->index() != INDEX_OBJECT || state->stack.empty()) return 0;
	auto* userdata = dynamic_cast<LuaUserdata*>(value->get<LuaObject*>());
	if (!userdata || userdata->kind != LuaUserdata::Kind::Full ||
		slot <= 0 || static_cast<std::size_t>(slot) > userdata->user_values.size()) {
		state->stack.pop_back();
		return 0;
	}
	userdata->user_values[static_cast<std::size_t>(slot - 1)] =
		std::move(state->stack.back());
	state->stack.pop_back();
	return 1;
}

void lua_callk(
	lua_State* state, int arguments, int results,
	lua_KContext, lua_KFunction) {
	check_state_owner(state);
	auto returned = invoke_stack_call(state, arguments);
	adjust_results(state, std::move(returned), results);
}

int lua_pcallk(
	lua_State* state, int arguments, int results, int error_function,
	lua_KContext, lua_KFunction) {
	check_state_owner(state);
	const int absolute_error = error_function == 0
		? 0 : lua_absindex(state, error_function);
	try {
		lua_callk(state, arguments, results, 0, nullptr);
		return LUA_OK;
	} catch (const LuaCAPIYield&) {
		throw;
	} catch (const LuaCAPIError& error) {
		LuaValue value = error.value;
		if (absolute_error != 0) {
			if (auto* handler = indexed_value(state, absolute_error)) {
				try {
					LuaSmallResults handled;
					call_lua_value(*handler, &value, 1, handled);
					if (!handled.empty()) value = std::move(handled[0]);
				} catch (...) {
					state->stack.push_back(LuaValue("error in error handling"));
					return LUA_ERRERR;
				}
			}
		}
		state->stack.push_back(std::move(value));
		return LUA_ERRRUN;
	} catch (const std::exception& error) {
		state->stack.emplace_back(std::string(error.what()));
		return LUA_ERRRUN;
	} catch (...) {
		state->stack.emplace_back("unknown error");
		return LUA_ERRRUN;
	}
}

int lua_load(
	lua_State* state, lua_Reader, void*, const char*, const char*) {
	state->stack.emplace_back(
		"runtime source and bytecode loading are unsupported by LuaX");
	return LUA_ERRSYNTAX;
}

int lua_dump(lua_State*, lua_Writer, void*, int) {
	return 1;
}

int lua_yieldk(
	lua_State* state, int results, lua_KContext context,
	lua_KFunction continuation) {
	if (!state || !state->yieldable)
		throw LuaCAPIError(LuaValue("attempt to yield across a C-call boundary"));
	if (results < 0 || static_cast<std::size_t>(results) > state->stack.size())
		throw LuaCAPIError(LuaValue("invalid yield result count"));
	LuaCAPIYield yielded;
	yielded.context = context;
	yielded.continuation = continuation;
	yielded.values.assign(state->stack.end() - results, state->stack.end());
	throw yielded;
}

int lua_resume(lua_State* state, lua_State*, int, int* results) {
	if (results) *results = 0;
	if (!state) return LUA_ERRRUN;
	state->stack.emplace_back(
		"lua_resume on C API-created threads is unsupported by LuaX");
	state->status = LUA_ERRRUN;
	return LUA_ERRRUN;
}

int lua_status(lua_State* state) {
	return state ? state->status : LUA_ERRRUN;
}

int lua_isyieldable(lua_State* state) {
	return state && state->yieldable;
}

void lua_setwarnf(lua_State* state, lua_WarnFunction function, void* data) {
	if (!state) return;
	state->warn_function = function;
	state->warn_data = data;
}

void lua_warning(lua_State* state, const char* message, int continuation) {
	if (state && state->warn_function)
		state->warn_function(state->warn_data, message ? message : "", continuation);
}

int lua_gc(lua_State*, int operation, ...) {
	switch (operation) {
		case LUA_GCSTOP: luax_gc_set_running(false); return 0;
		case LUA_GCRESTART: luax_gc_set_running(true); return 0;
		case LUA_GCCOLLECT: return static_cast<int>(luax_gc_collect());
		case LUA_GCCOUNT:
			return static_cast<int>(LuaObjectPool::reserved_bytes() / 1024);
		case LUA_GCCOUNTB:
			return static_cast<int>(LuaObjectPool::reserved_bytes() % 1024);
		case LUA_GCSTEP: return static_cast<int>(luax_gc_step());
		case LUA_GCISRUNNING: return luax_gc_is_running();
		case LUA_GCGEN:
		case LUA_GCINC:
			return 0;
		default: return -1;
	}
}

int lua_error(lua_State* state) {
	LuaValue error = state && !state->stack.empty()
		? state->stack.back() : LuaValue("error");
	throw LuaCAPIError(std::move(error));
}

int lua_next(lua_State* state, int index) {
	auto* table = table_at(state, index);
	LuaValue key = state->stack.empty()
		? LuaValue() : std::move(state->stack.back());
	if (!state->stack.empty()) state->stack.pop_back();
	LuaSmallResults arguments{LuaValue(table), key};
	LuaSmallResults result;
	::lua_next(arguments.data(), arguments.size(), result);
	if (result.empty()) return 0;
	state->stack.insert(state->stack.end(), result.begin(), result.end());
	return 1;
}

void lua_concat(lua_State* state, int count) {
	if (!state || count < 0 || static_cast<std::size_t>(count) > state->stack.size())
		throw LuaCAPIError(LuaValue("invalid concat count"));
	if (count == 0) {
		state->stack.emplace_back("");
		return;
	}
	const auto first = state->stack.size() - static_cast<std::size_t>(count);
	LuaValue result = lua_concat_multiple(state->stack.data() + first, count);
	state->stack.resize(first);
	state->stack.push_back(std::move(result));
}

void lua_len(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value) throw LuaCAPIError(LuaValue("invalid stack index"));
	state->stack.push_back(lua_get_length(*value));
}

size_t lua_stringtonumber(lua_State* state, const char* string) {
	if (!string) return 0;
	char* end = nullptr;
	errno = 0;
	const long long integer = std::strtoll(string, &end, 0);
	if (end != string && errno == 0) {
		while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
		if (*end == '\0') {
			state->stack.emplace_back(integer);
			return std::strlen(string) + 1;
		}
	}
	errno = 0;
	const double number = std::strtod(string, &end);
	if (end == string || errno != 0) return 0;
	while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
	if (*end != '\0') return 0;
	state->stack.emplace_back(number);
	return std::strlen(string) + 1;
}

lua_Alloc lua_getallocf(lua_State* state, void** data) {
	if (!state) return nullptr;
	if (data) *data = state->alloc_data;
	return state->alloc;
}

void lua_setallocf(lua_State* state, lua_Alloc allocator, void* data) {
	if (!state) return;
	state->alloc = allocator;
	state->alloc_data = data;
}

void lua_toclose(lua_State* state, int) {
	unsupported(state, "to-be-closed variables");
}

void lua_closeslot(lua_State* state, int) {
	unsupported(state, "to-be-closed variables");
}

int lua_getstack(lua_State*, int, lua_Debug*) { return 0; }
int lua_getinfo(lua_State*, const char*, lua_Debug*) { return 0; }
const char* lua_getlocal(lua_State*, const lua_Debug*, int) { return nullptr; }
const char* lua_setlocal(lua_State*, const lua_Debug*, int) { return nullptr; }
const char* lua_getupvalue(lua_State* state, int function_index, int index) {
	auto* value = indexed_value(state, function_index);
	if (!value || value->index() != INDEX_FUNCTION) return nullptr;
	auto* closure = dynamic_cast<LuaCClosure*>(value->get<LuaCallable*>());
	auto* upvalue = luax_capi_upvalue(closure, index);
	if (!upvalue) return nullptr;
	state->stack.push_back(*upvalue);
	return "";
}
const char* lua_setupvalue(lua_State* state, int function_index, int index) {
	auto* value = indexed_value(state, function_index);
	if (!value || value->index() != INDEX_FUNCTION || state->stack.empty()) return nullptr;
	auto* closure = dynamic_cast<LuaCClosure*>(value->get<LuaCallable*>());
	auto* upvalue = luax_capi_upvalue(closure, index);
	if (!upvalue) return nullptr;
	*upvalue = std::move(state->stack.back());
	state->stack.pop_back();
	return "";
}
void* lua_upvalueid(lua_State* state, int function_index, int index) {
	auto* value = indexed_value(state, function_index);
	if (!value || value->index() != INDEX_FUNCTION) return nullptr;
	auto* closure = dynamic_cast<LuaCClosure*>(value->get<LuaCallable*>());
	return luax_capi_upvalue(closure, index);
}
void lua_upvaluejoin(lua_State*, int, int, int, int) {}
void lua_sethook(lua_State*, lua_Hook, int, int) {}
lua_Hook lua_gethook(lua_State*) { return nullptr; }
int lua_gethookmask(lua_State*) { return 0; }
int lua_gethookcount(lua_State*) { return 0; }
int lua_setcstacklimit(lua_State*, unsigned int) { return 0; }

void luaL_checkversion_(lua_State* state, lua_Number version, size_t integer_size) {
	if (static_cast<int>(version) != LUA_VERSION_NUM ||
		integer_size != sizeof(lua_Integer))
		luaL_error(state, "Lua version mismatch");
}

int luaL_getmetafield(lua_State* state, int object_index, const char* event) {
	if (!lua_getmetatable(state, object_index)) return LUA_TNIL;
	lua_getfield(state, -1, event);
	lua_remove(state, -2);
	if (lua_isnil(state, -1)) {
		lua_pop(state, 1);
		return LUA_TNIL;
	}
	return lua_type(state, -1);
}

int luaL_callmeta(lua_State* state, int object_index, const char* event) {
	const int absolute = lua_absindex(state, object_index);
	if (luaL_getmetafield(state, absolute, event) == LUA_TNIL) return 0;
	lua_pushvalue(state, absolute);
	lua_call(state, 1, 1);
	return 1;
}

const char* luaL_tolstring(lua_State* state, int index, size_t* length) {
	const int absolute = lua_absindex(state, index);
	if (luaL_callmeta(state, absolute, "__tostring"))
		return lua_tolstring(state, -1, length);
	auto* value = indexed_value(state, absolute);
	const std::string text = value ? to_cpp_string(*value) : "nil";
	return lua_pushlstring(state, text.data(), text.size());
}

int luaL_argerror(lua_State* state, int argument, const char* message) {
	return luaL_error(
		state, "bad argument #%d (%s)", argument, message ? message : "");
}

int luaL_typeerror(lua_State* state, int argument, const char* type_name) {
	return luaL_argerror(
		state, argument,
		(std::string(type_name ? type_name : "value") + " expected").c_str());
}

const char* luaL_checklstring(lua_State* state, int argument, size_t* length) {
	const char* result = lua_tolstring(state, argument, length);
	if (!result) luaL_typeerror(state, argument, "string");
	return result;
}

const char* luaL_optlstring(
	lua_State* state, int argument, const char* fallback, size_t* length) {
	if (lua_isnoneornil(state, argument)) {
		if (length) *length = fallback ? std::strlen(fallback) : 0;
		return fallback;
	}
	return luaL_checklstring(state, argument, length);
}

lua_Number luaL_checknumber(lua_State* state, int argument) {
	int valid = 0;
	const auto result = lua_tonumberx(state, argument, &valid);
	if (!valid) luaL_typeerror(state, argument, "number");
	return result;
}

lua_Number luaL_optnumber(
	lua_State* state, int argument, lua_Number fallback) {
	return lua_isnoneornil(state, argument)
		? fallback : luaL_checknumber(state, argument);
}

lua_Integer luaL_checkinteger(lua_State* state, int argument) {
	int valid = 0;
	const auto result = lua_tointegerx(state, argument, &valid);
	if (!valid) luaL_typeerror(state, argument, "integer");
	return result;
}

lua_Integer luaL_optinteger(
	lua_State* state, int argument, lua_Integer fallback) {
	return lua_isnoneornil(state, argument)
		? fallback : luaL_checkinteger(state, argument);
}

void luaL_checkstack(lua_State* state, int size, const char* message) {
	if (!lua_checkstack(state, size))
		luaL_error(state, "stack overflow%s%s",
			message ? " (" : "", message ? message : "");
}

void luaL_checktype(lua_State* state, int argument, int type) {
	if (lua_type(state, argument) != type)
		luaL_typeerror(state, argument, lua_typename(state, type));
}

void luaL_checkany(lua_State* state, int argument) {
	if (lua_type(state, argument) == LUA_TNONE)
		luaL_argerror(state, argument, "value expected");
}

int luaL_newmetatable(lua_State* state, const char* type_name) {
	lua_getfield(state, LUA_REGISTRYINDEX, type_name);
	if (!lua_isnil(state, -1)) return 0;
	lua_pop(state, 1);
	lua_newtable(state);
	lua_pushstring(state, type_name);
	lua_setfield(state, -2, "__name");
	lua_pushvalue(state, -1);
	lua_setfield(state, LUA_REGISTRYINDEX, type_name);
	return 1;
}

void luaL_setmetatable(lua_State* state, const char* type_name) {
	luaL_getmetatable(state, type_name);
	lua_setmetatable(state, -2);
}

void* luaL_testudata(lua_State* state, int index, const char* type_name) {
	void* pointer = lua_touserdata(state, index);
	if (!pointer || !lua_getmetatable(state, index)) return nullptr;
	luaL_getmetatable(state, type_name);
	const int equal = lua_rawequal(state, -1, -2);
	lua_pop(state, 2);
	return equal ? pointer : nullptr;
}

void* luaL_checkudata(lua_State* state, int index, const char* type_name) {
	void* result = luaL_testudata(state, index, type_name);
	if (!result) luaL_typeerror(state, index, type_name);
	return result;
}

void luaL_where(lua_State* state, int) {
	lua_pushliteral(state, "");
}

int luaL_error(lua_State* state, const char* format, ...) {
	va_list arguments;
	va_start(arguments, format);
	lua_pushvfstring(state, format, arguments);
	va_end(arguments);
	return lua_error(state);
}

int luaL_checkoption(
	lua_State* state, int argument, const char* fallback,
	const char* const options[]) {
	const char* value = luaL_optstring(state, argument, fallback);
	for (int index = 0; options && options[index]; ++index) {
		if (std::strcmp(value, options[index]) == 0) return index;
	}
	return luaL_argerror(state, argument, "invalid option");
}

int luaL_fileresult(lua_State* state, int success, const char* filename) {
	if (success) {
		lua_pushboolean(state, 1);
		return 1;
	}
	lua_pushnil(state);
	lua_pushfstring(
		state, "%s: %s", filename ? filename : "", std::strerror(errno));
	lua_pushinteger(state, errno);
	return 3;
}

int luaL_execresult(lua_State* state, int status_value) {
	if (status_value == 0) {
		lua_pushboolean(state, 1);
		lua_pushliteral(state, "exit");
		lua_pushinteger(state, 0);
	} else {
		lua_pushnil(state);
		lua_pushliteral(state, "exit");
		lua_pushinteger(state, status_value);
	}
	return 3;
}

int luaL_ref(lua_State* state, int table_index) {
	if (state->stack.empty()) return LUA_NOREF;
	const int table = lua_absindex(state, table_index);
	if (lua_isnil(state, -1)) {
		lua_pop(state, 1);
		return LUA_REFNIL;
	}
	const int reference = state->next_reference++;
	lua_rawseti(state, table, reference);
	return reference;
}

void luaL_unref(lua_State* state, int table_index, int reference) {
	if (reference < 0) return;
	const int table = lua_absindex(state, table_index);
	lua_pushnil(state);
	lua_rawseti(state, table, reference);
}

int luaL_loadfilex(
	lua_State* state, const char*, const char*) {
	state->stack.emplace_back(
		"runtime source loading is unsupported by LuaX");
	return LUA_ERRFILE;
}

int luaL_loadbufferx(
	lua_State* state, const char*, size_t, const char*, const char*) {
	state->stack.emplace_back(
		"runtime source and bytecode loading are unsupported by LuaX");
	return LUA_ERRSYNTAX;
}

int luaL_loadstring(lua_State* state, const char* string) {
	return luaL_loadbufferx(
		state, string, string ? std::strlen(string) : 0, string, nullptr);
}

lua_State* luaL_newstate(void) {
	return lua_newstate(default_alloc, nullptr);
}

lua_Integer luaL_len(lua_State* state, int index) {
	lua_len(state, index);
	int valid = 0;
	const auto result = lua_tointegerx(state, -1, &valid);
	lua_pop(state, 1);
	if (!valid) luaL_error(state, "object length is not an integer");
	return result;
}

void luaL_setfuncs(lua_State* state, const luaL_Reg* functions, int upvalues) {
	if (upvalues < 0 || static_cast<std::size_t>(upvalues + 1) > state->stack.size())
		luaL_error(state, "invalid upvalue count");
	const int table = lua_absindex(state, -(upvalues + 1));
	for (const auto* entry = functions; entry && entry->name; ++entry) {
		for (int index = 0; index < upvalues; ++index)
			lua_pushvalue(state, -upvalues);
		lua_pushcclosure(state, entry->func, upvalues);
		lua_setfield(state, table, entry->name);
	}
	lua_pop(state, upvalues);
}

int luaL_getsubtable(lua_State* state, int index, const char* field) {
	if (lua_getfield(state, index, field) == LUA_TTABLE) return 1;
	lua_pop(state, 1);
	lua_newtable(state);
	lua_pushvalue(state, -1);
	lua_setfield(state, index, field);
	return 0;
}

void luaL_traceback(
	lua_State* state, lua_State*, const char* message, int) {
	lua_pushstring(state, message ? message : "");
}

void luaL_requiref(
	lua_State* state, const char* module_name,
	lua_CFunction open_function, int global) {
	luaL_getsubtable(state, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
	lua_getfield(state, -1, module_name);
	if (!lua_toboolean(state, -1)) {
		lua_pop(state, 1);
		lua_pushcfunction(state, open_function);
		lua_pushstring(state, module_name);
		lua_call(state, 1, 1);
		lua_pushvalue(state, -1);
		lua_setfield(state, -3, module_name);
	}
	lua_remove(state, -2);
	if (global) {
		lua_pushvalue(state, -1);
		lua_setglobal(state, module_name);
	}
}

void luaL_buffinit(lua_State* state, luaL_Buffer* buffer) {
	std::memset(buffer, 0, sizeof(*buffer));
	buffer->L = state;
}

char* luaL_prepbuffsize(luaL_Buffer* buffer, size_t additional) {
	const std::size_t needed = buffer->n + additional;
	if (needed <= buffer->size) return buffer->b + buffer->n;
	std::size_t capacity = std::max<std::size_t>(
		needed, buffer->size ? buffer->size * 2 : LUAL_BUFFERSIZE);
	char* memory = static_cast<char*>(std::realloc(buffer->b, capacity));
	if (!memory) luaL_error(buffer->L, "not enough memory");
	buffer->b = memory;
	buffer->size = capacity;
	return buffer->b + buffer->n;
}

void luaL_addlstring(luaL_Buffer* buffer, const char* string, size_t length) {
	char* output = luaL_prepbuffsize(buffer, length);
	if (length != 0) std::memcpy(output, string, length);
	buffer->n += length;
}

void luaL_addstring(luaL_Buffer* buffer, const char* string) {
	luaL_addlstring(buffer, string, string ? std::strlen(string) : 0);
}

void luaL_addvalue(luaL_Buffer* buffer) {
	size_t length = 0;
	const char* value = luaL_checklstring(buffer->L, -1, &length);
	luaL_addlstring(buffer, value, length);
	lua_pop(buffer->L, 1);
}

void luaL_pushresult(luaL_Buffer* buffer) {
	lua_pushlstring(buffer->L, buffer->b ? buffer->b : "", buffer->n);
	std::free(buffer->b);
	buffer->b = nullptr;
	buffer->size = 0;
	buffer->n = 0;
}

void luaL_pushresultsize(luaL_Buffer* buffer, size_t size) {
	buffer->n += size;
	luaL_pushresult(buffer);
}

char* luaL_buffinitsize(lua_State* state, luaL_Buffer* buffer, size_t size) {
	luaL_buffinit(state, buffer);
	return luaL_prepbuffsize(buffer, size);
}

void luaL_addgsub(
	luaL_Buffer* buffer, const char* source,
	const char* pattern, const char* replacement) {
	if (!source || !pattern || !*pattern) {
		luaL_addstring(buffer, source);
		return;
	}
	const std::size_t pattern_size = std::strlen(pattern);
	const char* cursor = source;
	while (const char* found = std::strstr(cursor, pattern)) {
		luaL_addlstring(buffer, cursor, static_cast<std::size_t>(found - cursor));
		luaL_addstring(buffer, replacement);
		cursor = found + pattern_size;
	}
	luaL_addstring(buffer, cursor);
}

const char* luaL_gsub(
	lua_State* state, const char* source,
	const char* pattern, const char* replacement) {
	luaL_Buffer buffer;
	luaL_buffinit(state, &buffer);
	luaL_addgsub(&buffer, source, pattern, replacement);
	luaL_pushresult(&buffer);
	return lua_tostring(state, -1);
}

int luaopen_base(lua_State* state) {
	state->globals = LuaValue(_G);
	state->registry.get<LuaObject*>()->set_item(
		static_cast<long long>(LUA_RIDX_GLOBALS), state->globals);
	state->stack.push_back(state->globals);
	return 1;
}

int luaopen_coroutine(lua_State* state) {
	return push_value(state, _G->get_item("coroutine")), 1;
}
int luaopen_table(lua_State* state) {
	return push_value(state, _G->get_item("table")), 1;
}
int luaopen_io(lua_State* state) {
	return push_value(state, _G->get_item("io")), 1;
}
int luaopen_os(lua_State* state) {
	return push_value(state, _G->get_item("os")), 1;
}
int luaopen_string(lua_State* state) {
	return push_value(state, _G->get_item("string")), 1;
}
int luaopen_utf8(lua_State* state) {
	return push_value(state, _G->get_item("utf8")), 1;
}
int luaopen_math(lua_State* state) {
	return push_value(state, _G->get_item("math")), 1;
}
int luaopen_debug(lua_State* state) {
	return push_value(state, _G->get_item("debug")), 1;
}
int luaopen_package(lua_State* state) {
	return push_value(state, _G->get_item("package")), 1;
}

void luaL_openlibs(lua_State* state) {
	static const struct {
		const char* name;
		lua_CFunction function;
	} libraries[] = {
		{LUA_GNAME, luaopen_base},
		{LUA_LOADLIBNAME, luaopen_package},
		{LUA_COLIBNAME, luaopen_coroutine},
		{LUA_TABLIBNAME, luaopen_table},
		{LUA_IOLIBNAME, luaopen_io},
		{LUA_OSLIBNAME, luaopen_os},
		{LUA_STRLIBNAME, luaopen_string},
		{LUA_MATHLIBNAME, luaopen_math},
		{LUA_UTF8LIBNAME, luaopen_utf8},
		{LUA_DBLIBNAME, luaopen_debug},
	};
	for (const auto& library : libraries) {
		luaL_requiref(state, library.name, library.function, 1);
		lua_pop(state, 1);
	}
}

} // extern "C"

lua_State* luax_capi_main_state() {
	auto*& state = main_state_storage();
	if (state) return state;
	ensure_package_tables();
	state = luaL_newstate();
	if (!state) throw std::bad_alloc();
	state->globals = LuaValue(_G);
	auto* registry = state->registry.get<LuaObject*>();
	registry->set_item(static_cast<long long>(LUA_RIDX_GLOBALS), state->globals);
	registry->set_item(LUA_LOADED_TABLE, LuaValue(package_loaded_table));
	registry->set_item(LUA_PRELOAD_TABLE, LuaValue(package_preload_table));
	return state;
}

void luax_capi_shutdown() noexcept {
	auto* state = main_state_storage();
	if (!state) return;
	try {
		lua_close(state);
	} catch (...) {
		main_state_storage() = nullptr;
	}
}

LuaValue luax_capi_loadlib(
	const std::string& path, const std::string& symbol, std::string& error) {
	auto* state = luax_capi_main_state();
	dlerror();
	void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		const char* message = dlerror();
		error = message ? message : "unable to load shared library";
		return LuaValue();
	}
	dlerror();
	void* address = dlsym(handle, symbol.c_str());
	const char* lookup_error = dlerror();
	if (lookup_error || !address) {
		error = lookup_error ? lookup_error : "symbol not found";
		dlclose(handle);
		return LuaValue();
	}
	state->module_handles.push_back(handle);
	auto function = reinterpret_cast<lua_CFunction>(address);
	return LuaValue(new LuaCClosure(state, function, {}));
}

LuaSmallResults luax_capi_require(const std::string& module_name) {
	ensure_package_tables();
	LuaValue loaded = package_loaded_table->get_item(module_name);
	if (!loaded.is_nil()) return LuaSmallResults{loaded};

	LuaValue preload = package_preload_table->get_item(module_name);
	if (!preload.is_nil()) {
		LuaSmallResults result;
		LuaValue name(module_name);
		call_lua_value(preload, &name, 1, result);
		LuaValue module = result.empty() || result[0].is_nil()
			? LuaValue(true) : result[0];
		package_loaded_table->set_item(module_name, module);
		return LuaSmallResults{module};
	}

	const LuaValue cpath_value = create_package_library()->get_item("cpath");
	const std::string cpath = to_cpp_string(cpath_value);
	std::string transformed = module_name;
	std::replace(transformed.begin(), transformed.end(), '.', '/');
	std::string symbol = "luaopen_" + module_name;
	std::replace(symbol.begin(), symbol.end(), '.', '_');

	std::stringstream paths(cpath);
	std::string pattern;
	std::vector<std::string> failures;
	while (std::getline(paths, pattern, ';')) {
		std::string candidate = pattern;
		const auto marker = candidate.find('?');
		if (marker != std::string::npos)
			candidate.replace(marker, 1, transformed);
		if (!std::filesystem::exists(candidate)) {
			failures.push_back("no file '" + candidate + "'");
			continue;
		}
		std::string error;
		LuaValue loader = luax_capi_loadlib(candidate, symbol, error);
		if (loader.is_nil()) {
			failures.push_back(error);
			continue;
		}
		LuaValue arguments[] = {LuaValue(module_name), LuaValue(candidate)};
		LuaSmallResults result;
		call_lua_value(loader, arguments, 2, result);
		LuaValue module = result.empty() || result[0].is_nil()
			? LuaValue(true) : result[0];
		package_loaded_table->set_item(module_name, module);
		return LuaSmallResults{module};
	}

	std::string message = "module '" + module_name + "' not found:";
	for (const auto& failure : failures) message += "\n\t" + failure;
	throw std::runtime_error(message);
}

namespace {

LuaInvocationScope::LuaInvocationScope(
	lua_State* value, LuaCClosure* closure,
	const LuaValue* args, std::size_t count, bool yieldable)
	: state(value), saved_stack(std::move(value->stack)),
	  saved_closure(value->active_closure), saved_yieldable(value->yieldable) {
	state->active_closure = closure;
	state->yieldable = yieldable;
	state->stack.clear();
	if (count != 0) state->stack.assign(args, args + count);
}

LuaInvocationScope::~LuaInvocationScope() {
	state->stack = std::move(saved_stack);
	state->active_closure = saved_closure;
	state->yieldable = saved_yieldable;
}

lua_State*& main_state_storage() {
	static lua_State* state = nullptr;
	return state;
}

int normalize_index(lua_State* state, int index) {
	if (index > 0) return index - 1;
	if (index > LUA_REGISTRYINDEX)
		return static_cast<int>(state->stack.size()) + index;
	return index;
}

LuaValue* stack_value(lua_State* state, int index) {
	if (!state) return nullptr;
	if (index == LUA_REGISTRYINDEX) return &state->registry;
	if (index < LUA_REGISTRYINDEX) return nullptr;
	const int normalized = normalize_index(state, index);
	if (normalized < 0 || normalized >= static_cast<int>(state->stack.size()))
		return nullptr;
	return &state->stack[static_cast<std::size_t>(normalized)];
}

const LuaValue* stack_value(const lua_State* state, int index) {
	return stack_value(const_cast<lua_State*>(state), index);
}

LuaValue* indexed_value(lua_State* state, int index);

LuaObject* checked_object(lua_State* state, int index) {
	auto* value = indexed_value(state, index);
	if (!value || value->index() != INDEX_OBJECT)
		throw LuaCAPIError(LuaValue("table expected"));
	return value->get<LuaObject*>();
}

LuaValue raw_get(LuaObject* object, const LuaValue& key) {
	LuaSmallResults args{LuaValue(object), key};
	LuaSmallResults result;
	::lua_rawget(args.data(), args.size(), result);
	return result.empty() ? LuaValue() : std::move(result[0]);
}

void raw_set(LuaObject* object, const LuaValue& key, const LuaValue& value) {
	LuaSmallResults args{LuaValue(object), key, value};
	LuaSmallResults result;
	::lua_rawset(args.data(), args.size(), result);
}

LuaValue* indexed_value(lua_State* state, int index) {
	if (index <= LUA_REGISTRYINDEX - 1) {
		const int upvalue = LUA_REGISTRYINDEX - index;
		if (!state || !state->active_closure || upvalue <= 0) return nullptr;
		return luax_capi_upvalue(state->active_closure, upvalue);
	}
	return stack_value(state, index);
}

LuaValue pointer_value(lua_State* state, const void* pointer, LuaUserdata::Kind kind) {
	const auto found = state->pointer_values.find(pointer);
	if (found != state->pointer_values.end()) return found->second;
	auto* userdata = new LuaUserdata(0, 0);
	userdata->kind = kind;
	userdata->external_pointer = const_cast<void*>(pointer);
	LuaValue value(userdata);
	state->pointer_values.emplace(pointer, value);
	return value;
}

int capi_type(const LuaValue* value) {
	if (!value) return LUA_TNONE;
	switch (value->index()) {
		case INDEX_NIL: return LUA_TNIL;
		case INDEX_BOOLEAN: return LUA_TBOOLEAN;
		case INDEX_DOUBLE:
		case INDEX_INTEGER: return LUA_TNUMBER;
		case INDEX_STRING: return LUA_TSTRING;
		case INDEX_FUNCTION:
		case INDEX_CFUNCTION: return LUA_TFUNCTION;
		case INDEX_COROUTINE: return LUA_TTHREAD;
		case INDEX_OBJECT: {
			auto* object = value->get<LuaObject*>();
			auto* userdata = dynamic_cast<LuaUserdata*>(object);
			if (!userdata) return LUA_TTABLE;
			switch (userdata->kind) {
				case LuaUserdata::Kind::Light: return LUA_TLIGHTUSERDATA;
				case LuaUserdata::Kind::Thread: return LUA_TTHREAD;
				default: return LUA_TUSERDATA;
			}
		}
		default: return LUA_TNONE;
	}
}

void adjust_results(
	lua_State* state, LuaSmallResults results, int requested) {
	if (requested == LUA_MULTRET) {
		state->stack.insert(
			state->stack.end(),
			std::make_move_iterator(results.begin()),
			std::make_move_iterator(results.end()));
		return;
	}
	for (int index = 0; index < requested; ++index) {
		state->stack.push_back(
			static_cast<std::size_t>(index) < results.size()
				? std::move(results[static_cast<std::size_t>(index)])
				: LuaValue());
	}
}

LuaSmallResults invoke_stack_call(lua_State* state, int arguments) {
	if (arguments < 0 ||
		static_cast<std::size_t>(arguments + 1) > state->stack.size())
		throw LuaCAPIError(LuaValue("invalid call stack"));
	const auto function_index = state->stack.size() -
		static_cast<std::size_t>(arguments) - 1;
	LuaValue function = state->stack[function_index];
	LuaSmallResults args;
	if (arguments != 0) {
		args.assign(
			state->stack.begin() + static_cast<std::ptrdiff_t>(function_index + 1),
			state->stack.end());
	}
	state->stack.resize(function_index);
	LuaSmallResults results;
	call_lua_value(function, args.data(), args.size(), results);
	return results;
}

std::string format_message(const char* format, va_list arguments) {
	if (!format) return {};
	va_list copy;
	va_copy(copy, arguments);
	const int needed = std::vsnprintf(nullptr, 0, format, copy);
	va_end(copy);
	if (needed < 0) return format;
	std::string output(static_cast<std::size_t>(needed), '\0');
	std::vsnprintf(output.data(), output.size() + 1, format, arguments);
	return output;
}

LuaCClosure::LuaCClosure(
	lua_State* owner, lua_CFunction value, std::vector<LuaValue> captures)
	: state(owner), function(value), upvalues(std::move(captures)) {}

void LuaCClosure::trace(
	LuaClosureEnvironment::TraceVisitor visitor, void* context) const {
	for (const auto& value : upvalues) visitor(value, context);
}

void LuaCClosure::gc_trace(LuaGCVisitor visitor, void* context) const {
	for (const auto& value : upvalues)
		luax_gc_visit_value(value, visitor, context);
}

void LuaCClosure::gc_clear() { upvalues.clear(); }

int LuaCClosure::invoke(bool can_yield) {
	if (!function) throw LuaCAPIError(LuaValue("null C function"));
	state->status = LUA_OK;
	state->yieldable = can_yield;
	const int count = function(state);
	if (count < 0 || static_cast<std::size_t>(count) > state->stack.size())
		throw LuaCAPIError(LuaValue("invalid result count from C function"));
	return count;
}

void LuaCClosure::call(
	const LuaValue* args, std::size_t count, LuaSmallResults& output) {
	LuaInvocationScope scope(state, this, args, count, false);
	try {
		const int results = invoke(false);
		output.assign(state->stack.end() - results, state->stack.end());
	} catch (const LuaCAPIYield&) {
		throw std::runtime_error("attempt to yield across a C-call boundary");
	}
}

LuaTask LuaCClosure::run_async(LuaSmallResults args) {
	LuaSmallResults output;
	LuaSmallResults scratch;
	LuaSmallResults transients;
	auto& promise = co_await LuaTask::register_roots(
		args, output, scratch, transients);
	(void)promise;
	LuaInvocationScope scope(state, this, args.data(), args.size(), true);
	lua_KFunction continuation = nullptr;
	lua_KContext context = 0;
	for (;;) {
		bool did_yield = false;
		LuaSmallResults yielded_values;
		try {
			const int count = continuation
				? continuation(state, LUA_YIELD, context)
				: invoke(true);
			if (count < 0 || static_cast<std::size_t>(count) > state->stack.size())
				throw LuaCAPIError(LuaValue("invalid result count from C continuation"));
			output.assign(state->stack.end() - count, state->stack.end());
			state->status = LUA_OK;
			co_return output;
		} catch (LuaCAPIYield& yielded) {
			continuation = yielded.continuation;
			context = yielded.context;
			state->status = LUA_YIELD;
			yielded_values = std::move(yielded.values);
			did_yield = true;
		}
		if (did_yield) {
			auto resumed = co_await LuaTask::make_yield(std::move(yielded_values));
			state->stack.assign(resumed.begin(), resumed.end());
			if (!continuation) {
				state->status = LUA_OK;
				co_return resumed;
			}
		}
	}
}

LuaTask LuaCClosure::start(
	LuaCallContext& context_value, const LuaValue* args,
	std::size_t count) {
	if (!context_value.continuation_aware)
		return LuaCallable::start(context_value, args, count);
	LuaSmallResults owned;
	if (count != 0) owned.assign(args, args + count);
	return run_async(std::move(owned));
}

LuaValue* luax_capi_upvalue(LuaCClosure* closure, int index) {
	if (!closure || index <= 0 ||
		static_cast<std::size_t>(index) > closure->upvalues.size()) return nullptr;
	return &closure->upvalues[static_cast<std::size_t>(index - 1)];
}

void finalize_userdata(lua_State* state) {
	for (auto iterator = state->userdata_roots.rbegin();
		iterator != state->userdata_roots.rend(); ++iterator) {
		if (iterator->index() != INDEX_OBJECT) continue;
		auto* object = iterator->get<LuaObject*>();
		if (!object || !object->metatable) continue;
		LuaValue finalizer = object->metatable->get_prop("__gc");
		if (finalizer.is_nil()) continue;
		try {
			LuaSmallResults result;
			call_lua_value(finalizer, &*iterator, 1, result);
		} catch (...) {
			// Lua ignores errors raised while closing a state after the warning
			// opportunity. The shim keeps shutdown deterministic.
		}
	}
	state->userdata_roots.clear();
}

LuaObject* table_at(lua_State* state, int index) {
	if (index == LUA_REGISTRYINDEX)
		return state->registry.get<LuaObject*>();
	return checked_object(state, index);
}

int push_value(lua_State* state, LuaValue value) {
	const int type = capi_type(&value);
	state->stack.push_back(std::move(value));
	return type;
}

void unsupported(lua_State* state, const char* operation) {
	state->stack.emplace_back(std::string(operation) + " is unsupported by LuaX");
	throw LuaCAPIError(state->stack.back());
}

} // namespace
