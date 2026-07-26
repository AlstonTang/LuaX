#ifndef PACKAGE_HPP
#define PACKAGE_HPP

#include "lua_object.hpp"
#include <memory>

LuaObject* create_package_library();
void lua_require_module(const LuaValue* args, size_t n_args, LuaValueVector& out);
LuaSmallResults lua_require_module_value(std::string_view module_name);
extern LuaObject* package_loaded_table;
extern LuaObject* package_preload_table;
extern LuaObject* package_searchers_table;
void ensure_package_tables();

#endif // PACKAGE_HPP
