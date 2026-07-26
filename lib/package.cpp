#include "package.hpp"
#include "luax_capi.hpp"
#include "lua_object.hpp"
#include <string>
#include <algorithm>
#include <sstream>
#include <fstream>
#include <numeric>
#include <vector>
#include <stdexcept>
#include <filesystem>

// package.searchpath
void package_searchpath(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	std::string name = to_cpp_string(args[0]);
	std::string path = to_cpp_string(args[1]);
	std::string sep = ".";
	if (n_args >= 3) {
		switch (args[2].index()) {
			case INDEX_STRING: sep = args[2].get<std::string_view>(); break;
			default: break;
		}
	}
	std::string rep = "/";
	if (n_args >= 4) {
		switch (args[3].index()) {
			case INDEX_STRING: rep = args[3].get<std::string_view>(); break;
			default: break;
		}
	}

	// Replace dots in name with replacement string
	std::string filename = name;
	size_t start_pos = 0;
	while ((start_pos = filename.find(sep, start_pos)) != std::string::npos) {
		filename.replace(start_pos, sep.length(), rep);
		start_pos += rep.length();
	}

	std::string current_path_entry;
	std::stringstream ss(path);
	std::vector<std::string> tried_paths;

	while (std::getline(ss, current_path_entry, ';')) {
		std::string search_file = current_path_entry;
		size_t q_pos = search_file.find("?");
		if (q_pos != std::string::npos) {
			search_file.replace(q_pos, 1, filename);
		}
		else {
			search_file += "/" + filename; // Default if no '?'
		}

		// Check if file exists (simplified check for now)
		std::ifstream f(search_file);
		if (f.good()) {
			out.assign({search_file});
			return;
		}
		tried_paths.push_back(search_file);
	}

	// If not found, return nil and a message with tried paths
	std::string error_msg = "no file '" + name + "' in path:\n\t" +
		std::accumulate(tried_paths.begin(), tried_paths.end(), std::string(),
		                [](const std::string& a, const std::string& b) {
			                return a + "\t" + b + "\n";
		                });
	out.assign({LuaValue(), error_msg});
	return; // Return nil, error message would be second return value in Lua
}

// package.loadlib
void package_loadlib(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 2) {
		throw std::runtime_error("bad argument #1 to 'loadlib' (string expected)");
	}
	std::string error;
	LuaValue loader = luax_capi_loadlib(
		to_cpp_string(args[0]), to_cpp_string(args[1]), error);
	if (loader.is_nil()) {
		out.assign({LuaValue(), LuaValue(error), LuaValue("open")});
		return;
	}
	out.assign({loader});
}

// Global tables for package.loaded and package.preload
// Keep these constant-initialized and construct the tables on first use.
// LTO is otherwise free to reorder dynamic initializers across translation
// units, including before the initial global environment asks for package.
LuaObject* package_loaded_table = nullptr;
LuaObject* package_preload_table = nullptr;
LuaObject* package_searchers_table = nullptr;

void ensure_package_tables() {
	if (!package_loaded_table) package_loaded_table = new LuaObject();
	if (!package_preload_table) package_preload_table = new LuaObject();
	if (!package_searchers_table) package_searchers_table = new LuaObject();
}

void package_preload_searcher(
	const LuaValue* args, size_t n_args, LuaValueVector& out) {
	ensure_package_tables();
	if (n_args == 0) {
		out.assign({LuaValue("\n\tno module name")});
		return;
	}
	const std::string name = to_cpp_string(args[0]);
	LuaValue loader = package_preload_table->get_item(name);
	if (loader.is_nil()) {
		out.assign({LuaValue("\n\tno field package.preload['" + name + "']")});
		return;
	}
	out.assign({loader, LuaValue(":preload:")});
}

void package_c_searcher(
	const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args == 0) {
		out.assign({LuaValue("\n\tno module name")});
		return;
	}
	const std::string name = to_cpp_string(args[0]);
	std::string transformed = name;
	std::replace(transformed.begin(), transformed.end(), '.', '/');
	std::string symbol = "luaopen_" + name;
	std::replace(symbol.begin(), symbol.end(), '.', '_');
	const std::string cpath = to_cpp_string(
		create_package_library()->get_item("cpath"));
	std::stringstream paths(cpath);
	std::string pattern;
	std::string failures;
	while (std::getline(paths, pattern, ';')) {
		const auto marker = pattern.find('?');
		if (marker != std::string::npos)
			pattern.replace(marker, 1, transformed);
		if (!std::filesystem::exists(pattern)) {
			failures += "\n\tno file '" + pattern + "'";
			continue;
		}
		std::string error;
		LuaValue loader = luax_capi_loadlib(pattern, symbol, error);
		if (!loader.is_nil()) {
			out.assign({loader, LuaValue(pattern)});
			return;
		}
		failures += "\n\t" + error;
	}
	out.assign({LuaValue(failures)});
}

void lua_require_module(
	const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args == 0)
		throw std::runtime_error("bad argument #1 to 'require' (string expected)");
	out = luax_capi_require(to_cpp_string(args[0]));
}

LuaSmallResults lua_require_module_value(std::string_view module_name) {
	return luax_capi_require(std::string(module_name));
}

LuaObject* create_package_library() {
	static LuaObject* package_lib;
	if (package_lib) return package_lib;
	ensure_package_tables();

	package_lib = new LuaObject();
	package_lib->set("config", std::string("/\n;\n?\n!\n-\n"));
#if defined(__linux__)
	package_lib->set("cpath", std::string("/usr/local/lib/lua/5.4/?.so;/usr/lib/x86_64-linux-gnu/lua/5.4/?.so;/usr/lib/lua/5.4/?.so;/usr/local/lib/lua/5.4/loadall.so;./?.so"));
#elif defined(_WIN32)
	package_lib->set("cpath", std::string(".\\?.dll;!.\\?.dll;!.\\loadall.dll"));
#else
	package_lib->set("cpath", std::string("/?.so"));
#endif
	package_lib->set("loaded", package_loaded_table);
	package_lib->set("loadlib", LUA_C_FUNC(package_loadlib));
#if defined(__linux__)
	package_lib->set("path", std::string("/usr/local/share/lua/5.4/?.lua;/usr/local/share/lua/5.4/?/init.lua;/usr/local/lib/lua/5.4/?.lua;/usr/local/lib/lua/5.4/?/init.lua;/usr/share/lua/5.4/?.lua;/usr/share/lua/5.4/?/init.lua;./?.lua;./?/init.lua"));
#elif defined(_WIN32)
	package_lib->set("path", std::string(".;.\\?.lua;!\\lua\\?.lua;!\\lua\\?\\init.lua;C:\\Program Files\\Lua\\5.4\\?.lua;C:\\Program Files\\Lua\\5.4\\?\\init.lua"));
#else
	package_lib->set("path", std::string("./?.lua;./?/init.lua"));
#endif
	package_lib->set("preload", package_preload_table);
	package_lib->set("searchers", package_searchers_table);
	package_lib->set("searchpath", LUA_C_FUNC(package_searchpath));
	if (package_searchers_table->array_part.empty()) {
		package_searchers_table->set_item(
			1LL, LUA_C_FUNC(package_preload_searcher));
		package_searchers_table->set_item(
			2LL, LUA_C_FUNC(package_c_searcher));
	}

	return package_lib;
}
