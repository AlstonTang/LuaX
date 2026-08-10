--[[ This script automates the translation and compilation of LuaX projects. ]]

local script_path = arg[0]
local script_dir = "/usr/lib/LuaX/"
package.path = package.path .. ";" .. script_dir .. "../?.lua;" .. script_dir .. "../?/init.lua"

local cpp_translator = require("src.cpp_translator")
local translator = require("src.translator")
local formatter = require("src.formatter")
local is_running_native = (_G._VERSION:find("LuaX") ~= nil)

-- Configuration Defaults
local BUILD_DIR = "build"
local CXX = "clang++"
local keep_files = false
local do_compile = true
local input_lua_file = nil
local path_to_out_file = nil
local no_format = false
local optimization_level = "3"
local enable_lto = false
local native_arch = false
local enable_alloc_stats = false
local enable_sanitizers = false
local use_static_runtime = false

-- Argument Parsing
local function print_usage()
	local cmd = is_running_native and "luax" or "lua5.4 src/luax.lua"
	print(string.format([[
%s [options] <input_file.lua>

Options:
  -o, --output <file>    Path/name of the resulting executable (default: input name)
  -b, --build-dir <dir>  Directory for intermediate files (default: "build")
  -t, --translate-only   Only generate C++ files, do not compile.
  -r, --raw              Do not format C++ files.
  -k, --keep             Preserve generated source/object files after compilation.
  -O, --opt-level <0|2|3> C++ optimization level (default: 3).
      --lto              Enable link-time optimization.
      --native           Enable architecture-specific tuning (-march=native).
      --alloc-stats      Compile opt-in LUAX_ALLOC_STATS allocation telemetry.
      --sanitize         Compile and link with AddressSanitizer and UBSan.
      --static-runtime   Link the cached runtime statically while retaining
                         the Lua 5.4 module shim beside the executable.
  -h, --help             Show this help message.
]], cmd))
	os.exit(0)
end

local i = 1
while i <= #arg do
	local a = arg[i]
	if a == "-k" or a == "--keep" then
		keep_files = true
	elseif a == "-t" or a == "--translate-only" then
		do_compile = false
		keep_files = true -- Implicitly keep if we aren't compiling
	elseif a == "-o" or a == "--output" then
		path_to_out_file = arg[i+1]
		i = i + 1
	elseif a == "-b" or a == "--build-dir" then
		BUILD_DIR = arg[i+1]
		i = i + 1
	elseif a == "-r" or a == "--raw" then
		no_format = true
	elseif a == "-O" or a == "--opt-level" then
		optimization_level = arg[i+1]
		i = i + 1
		if optimization_level ~= "0" and optimization_level ~= "2" and optimization_level ~= "3" then
			error("Optimization level must be 0, 2, or 3.")
		end
	elseif a == "--lto" then
		enable_lto = true
	elseif a == "--native" then
		native_arch = true
	elseif a == "--alloc-stats" then
		enable_alloc_stats = true
	elseif a == "--sanitize" then
		enable_sanitizers = true
	elseif a == "--static-runtime" then
		use_static_runtime = true
	elseif a == "-h" or a == "--help" then
		print_usage()
	elseif not input_lua_file then
		input_lua_file = a
	end
	i = i + 1
end

if not input_lua_file then
	print("Error: No input file specified.")
	print_usage()
end

-- Default output name logic
if not path_to_out_file then
	path_to_out_file = input_lua_file:gsub("%.lua$", ""):gsub(".*/", "")
end

-- Helper: Get current working directory (Unix specific)
local function get_cwd()
	local p = io.popen("pwd")
	local cwd = p:read("*l")
	p:close()
	return cwd
end

-- Helper: Convert path to absolute path
local function get_abs_path(path)
	if path:sub(1, 1) == "/" then return path end
	return get_cwd() .. "/" .. path
end

local function run_command(command_str, error_message)
	print("Executing: " .. command_str)
	local result, _, exit_code = os.execute(command_str)
	local success
	if type(result) == "number" then
		success = (result == 0)
	else
		success = (result == true) and
			(exit_code == nil or exit_code == 0)
	end
	if not success then
		error(error_message or ("Command failed: " .. command_str))
	end
	return success
end

local function is_uptodate(src, dst)
	local cmd = "test -e " .. dst .. " && test " .. dst .. " -nt " .. src
	local success, _, exit_code = os.execute(cmd)
	if type(success) == "boolean" then return success and (exit_code == 0) end
	return success == 0
end

local function parse_file(lua_file_path)
	print("Transpiling " .. lua_file_path .. " at " .. os.clock() .. "...")
	local file = io.open(lua_file_path, "r")
	if not file then error("Could not open " .. lua_file_path) end
	local lua_code = file:read("*all")
	file:close()
	return translator.translate(lua_code, lua_file_path)
end

local function translate_file(
	lua_file_path, ast, output_file_name, is_main_entry, should_format,
	resumability_enabled)
	local translate_object = cpp_translator:new()
	translate_object:set_resumability_enabled(resumability_enabled)

	-- Single pass: generate cpp code and collect context for hpp
	print("Generating C++ code for " .. lua_file_path .. " at " .. os.clock() .. "...")
	local cpp_code, ctx
	if is_main_entry then
		cpp_code, ctx = translate_object:translate_recursive(ast, output_file_name, false, nil, true)
	else
		cpp_code, ctx = translate_object:translate_recursive(ast, output_file_name, false, output_file_name, false)
	end
	print("Done Generating C++ code for " .. lua_file_path .. " at " .. os.clock() .. "...")

	-- Generate hpp from already-collected context (no second AST traversal)
	print("Generating hpp code for " .. lua_file_path .. " at " .. os.clock() .. "...")
	local hpp_code = translate_object:generate_hpp_from_context(ctx, output_file_name, is_main_entry)
	print("Done Generating hpp code for " .. lua_file_path .. " at " .. os.clock() .. "...")

	local cpp_output_path = BUILD_DIR .. "/" .. output_file_name .. ".cpp"
	local hpp_output_path = BUILD_DIR .. "/" .. output_file_name .. ".hpp"

	if should_format then
		print("Formatting C++ Code for " .. lua_file_path .. " at " .. os.clock() .. "...")
		cpp_code = formatter.format_cpp_code(cpp_code)
		print("Done Formatting C++ Code for " .. lua_file_path .. " at " .. os.clock() .. "...")
		print("Formatting hpp Code for " .. lua_file_path .. " at " .. os.clock() .. "...")
		hpp_code = formatter.format_cpp_code(hpp_code)
		print("Done Formatting hpp Code for " .. lua_file_path .. " at " .. os.clock() .. "...")
	end

	local function write_file(path, content)
		local f = io.open(path, "w")
		if not f then error("Could not write to " .. path) end
		f:write(content)
		f:close()
	end

	print("Writing transpiled output for " .. lua_file_path .. " at " .. os.clock() .. "...")
	write_file(cpp_output_path, cpp_code)
	write_file(hpp_output_path, hpp_code)
	print("Done writing and done transpiling " .. lua_file_path .. " at " .. os.clock() .. "...")

	return lua_file_path
end

local function find_dependencies(lua_file_path)
	local dependencies = {}
	local file = io.open(lua_file_path, "r")
	if not file then return dependencies end

	local current_dir = lua_file_path:match("(.*/)") or ""

	local builtins = {math=true, table=true, string=true, os=true, io=true, package=true, utf8=true, coroutine=true, debug=true}
	for line in file:lines() do
		if not line:match("^%s*%-%-") then
			local module_name = line:match('require%s*%s*[\'"]([%w%._-]+)[\'"]') or line:match('require%s*%([\'"]([%w%._-]+)[\'"]%)')
			if module_name and not builtins[module_name] then
				local rel_path = module_name:gsub("%.", "/") .. ".lua"
				local path_from_current = current_dir .. rel_path
				local current_handle = io.open(path_from_current, "r")
				local root_handle = not current_handle and io.open(rel_path, "r") or nil
				if current_handle then
					current_handle:close()
					table.insert(dependencies, {path = path_from_current, name = module_name})
				elseif root_handle then
					root_handle:close()
					table.insert(dependencies, {path = rel_path, name = module_name})
				else
					cpp_translator:mark_dynamic_module(module_name)
				end
			end
		end
	end
	file:close()
	return dependencies
end

local function generate_cmake(output_path, generated_basenames)
	local cmake_path = BUILD_DIR .. "/CMakeLists.txt"
	local luax_root = get_abs_path(script_dir)
	local abs_target = get_abs_path(output_path)
	local target_dir = abs_target:match("(.*/)") or "./"
	local target_name = abs_target:match(".*/(.*)") or abs_target
	local function on_off(value) return value and "ON" or "OFF" end
	local cache_key = "o" .. optimization_level ..
		"-stats" .. (enable_alloc_stats and "1" or "0") ..
		"-san" .. (enable_sanitizers and "1" or "0") ..
		"-native" .. (native_arch and "1" or "0") ..
		"-lto" .. (enable_lto and "1" or "0")
	local runtime_cache = luax_root .. ".luax-cache/runtime-" .. cache_key
	local runtime_static = runtime_cache .. "/libluax_runtime.a"
	local runtime_shared = runtime_cache .. "/liblua5.4.so.0.0.0"

	local gen_srcs = {}
	for _, basename in ipairs(generated_basenames) do table.insert(gen_srcs, '"' .. basename .. ".cpp" .. '"') end

	local compile_opts = "-O" .. optimization_level
	if native_arch then compile_opts = compile_opts .. " -march=native" end
	if enable_lto then compile_opts = compile_opts .. " -flto" end
	if enable_sanitizers then
		compile_opts = compile_opts .. " -fsanitize=address,undefined -fno-omit-frame-pointer"
	end

	local cmake_content = {
		"cmake_minimum_required(VERSION 3.16)",
		"project(LuaX_Generated_Project LANGUAGES CXX)",
		"set(CMAKE_CXX_STANDARD 20)",
		"add_compile_options(" .. compile_opts .. ")",
		enable_alloc_stats and "add_compile_definitions(LUAX_ALLOC_STATS=1)" or "",
		"include_directories(\"" .. luax_root .. "include\")",
		"execute_process(COMMAND \"${CMAKE_COMMAND}\" -S \"" .. luax_root .. "\" -B \"" .. runtime_cache .. "\" \"-DLUAX_OPT_LEVEL=" .. optimization_level .. "\" \"-DLUAX_ALLOC_STATS=" .. on_off(enable_alloc_stats) .. "\" \"-DLUAX_SANITIZE=" .. on_off(enable_sanitizers) .. "\" \"-DLUAX_NATIVE=" .. on_off(native_arch) .. "\" \"-DLUAX_LTO=" .. on_off(enable_lto) .. "\" RESULT_VARIABLE LUAX_CACHE_CONFIGURE)",
		"if(NOT LUAX_CACHE_CONFIGURE EQUAL 0)\n  message(FATAL_ERROR \"LuaX runtime cache configuration failed\")\nendif()",
		"execute_process(COMMAND \"${CMAKE_COMMAND}\" --build \"" .. runtime_cache .. "\" --target luax_runtime luax_lua54 -j RESULT_VARIABLE LUAX_CACHE_BUILD)",
		"if(NOT LUAX_CACHE_BUILD EQUAL 0)\n  message(FATAL_ERROR \"LuaX runtime cache build failed\")\nendif()",
		"set(GEN_SOURCES " .. table.concat(gen_srcs, "\n    ") .. ")",
		"add_executable(" .. target_name .. " ${GEN_SOURCES})",
		"if(CMAKE_CXX_COMPILER_ID STREQUAL \"GNU\")\n  target_compile_options(" .. target_name .. " PRIVATE \"--param=max-inline-insns-auto=80\" \"--param=inline-unit-growth=60\")\nendif()",
		enable_lto and ("set_property(TARGET " .. target_name .. " PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)") or "",
		enable_sanitizers and ("target_link_options(" .. target_name .. " PRIVATE -fsanitize=address,undefined)") or "",
		use_static_runtime and ("target_link_options(" .. target_name .. " PRIVATE \"-Wl,--export-dynamic\" \"-Wl,--version-script=" .. luax_root .. "tooling/lua54.map\")") or "",
		use_static_runtime and
			("target_link_libraries(" .. target_name .. " PRIVATE \"-Wl,--whole-archive\" \"" .. runtime_static .. "\" \"-Wl,--no-whole-archive\" \"-Wl,--no-as-needed\" \"" .. runtime_shared .. "\" \"-Wl,--as-needed\" stdc++fs dl pthread)") or
			("target_link_libraries(" .. target_name .. " PRIVATE \"" .. runtime_shared .. "\" stdc++fs dl pthread)"),
		"add_custom_command(TARGET " .. target_name .. " POST_BUILD COMMAND \"${CMAKE_COMMAND}\" -E copy_if_different \"" .. runtime_shared .. "\" \"" .. target_dir .. "liblua5.4.so.0\")",
		"set_target_properties(" .. target_name .. " PROPERTIES RUNTIME_OUTPUT_DIRECTORY \"" .. target_dir .. "\" BUILD_RPATH \"\\$ORIGIN\" INSTALL_RPATH \"\\$ORIGIN\")"
	}

	local file = io.open(cmake_path, "w")
	file:write(table.concat(cmake_content, "\n"))
	file:close()
end

local function run_cmake()
	run_command("cmake -S " .. BUILD_DIR .. " -B " .. BUILD_DIR, "CMake configuration failed.")
	run_command("cmake --build " .. BUILD_DIR .. " -j", "Compilation failed.")
end

-- ============================================================================
-- MAIN EXECUTION
-- ============================================================================

run_command("mkdir -p " .. BUILD_DIR)

local queue = {input_lua_file}
local visited = {}
local parsed_asts = {}
visited[input_lua_file] = true
local main_basename = path_to_out_file:match("([^/]+)$") or "main"
local output_names = {}
output_names[input_lua_file] = main_basename

local head = 1
while head <= #queue do
	local current_file = queue[head]
	head = head + 1
	parsed_asts[current_file] = parse_file(current_file)
	local deps = find_dependencies(current_file)
	for _, dep in ipairs(deps) do
		if not visited[dep.path] then
			visited[dep.path] = true
			output_names[dep.path] = dep.name:gsub("%.", "_")
			table.insert(queue, dep.path)
		end
	end
end

local resumability_enabled = false
for _, file_path in ipairs(queue) do
	if cpp_translator.ast_requires_coroutines(parsed_asts[file_path]) then
		resumability_enabled = true
		break
	end
end

local mode_path = BUILD_DIR .. "/.luax-resumability"
local previous_mode
local mode_file = io.open(mode_path, "r")
if mode_file then
	previous_mode = mode_file:read("*l")
	mode_file:close()
end
local current_mode = resumability_enabled and "enabled" or "disabled"
local mode_changed = previous_mode ~= current_mode

local generated_basenames = {}

for _, file_path in ipairs(queue) do
	local output_name = output_names[file_path]
	generated_basenames[#generated_basenames + 1] = output_name
	local cpp_out = BUILD_DIR .. "/" .. output_name .. ".cpp"

	if not mode_changed and is_uptodate(file_path, cpp_out) then
		print("Up to date: " .. output_name)
	else
		local is_main_entry = (file_path == input_lua_file)
		translate_file(
			file_path, parsed_asts[file_path], output_name, is_main_entry,
			keep_files and (not no_format), resumability_enabled)
	end
end

mode_file = io.open(mode_path, "w")
if not mode_file then error("Could not write " .. mode_path) end
mode_file:write(current_mode, "\n")
mode_file:close()

generate_cmake(path_to_out_file, generated_basenames)

if do_compile then
	run_cmake()
	if not keep_files then
            run_command("rm -rf " .. BUILD_DIR)
            print("Cleaned up intermediate files.")
	end
	print("Compilation complete: " .. path_to_out_file)
else
	print("Transpilation complete. C++ files located in: " .. BUILD_DIR)
end
