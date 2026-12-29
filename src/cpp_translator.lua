local CppTranslator = {}
CppTranslator.__index = CppTranslator
local dynamic_require_modules = {}

function CppTranslator:mark_dynamic_module(module_name)
	dynamic_require_modules[module_name] = true
end

--------------------------------------------------------------------------------
-- C++ Reserved Keywords
--------------------------------------------------------------------------------

local cpp_keywords = {
	["operator"] = true, ["class"] = true, ["private"] = true, ["public"] = true,
	["protected"] = true, ["namespace"] = true, ["template"] = true, ["typename"] = true,
	["static"] = true, ["const"] = true, ["volatile"] = true, ["mutable"] = true,
	["auto"] = true, ["register"] = true, ["extern"] = true, ["inline"] = true,
	["virtual"] = true, ["explicit"] = true, ["friend"] = true, ["typedef"] = true,
	["union"] = true, ["enum"] = true, ["struct"] = true, ["sizeof"] = true,
	["new"] = true, ["delete"] = true, ["this"] = true,
	["nullptr"] = true, ["void"] = true,
	["int"] = true, ["char"] = true, ["short"] = true, ["long"] = true,
	["float"] = true, ["double"] = true, ["signed"] = true, ["unsigned"] = true,
	["switch"] = true, ["case"] = true, ["default"] = true,
	["using"] = true, ["try"] = true, ["catch"] = true,
	["throw"] = true, ["const_cast"] = true, ["static_cast"] = true,
	["dynamic_cast"] = true, ["reinterpret_cast"] = true,
	["_func_ret_buf"] = true, -- Reserved for internal buffer
	["args"] = true,
	["n_args"] = true,
	["out_result"] = true,
}

local function sanitize_cpp_identifier(name)
	if cpp_keywords[name] then
		return "lua_" .. name
	end
	return name
end

local function escape_cpp_string(s)
	return s:gsub('\\', '\\\\'):gsub('"', '\\"'):gsub('\n', '\\n'):gsub('\t', '\\t'):gsub('\r', '\\r')
end

local function cpp_integer_literal(value)
	local s = tostring(value)
	if s == "-9223372036854775808" then return "LLONG_MIN" end
	return s .. "LL"
end

--------------------------------------------------------------------------------
-- Global Constants
--------------------------------------------------------------------------------

local RET_BUF_NAME = "_func_ret_buf"
local empty_table = {}

--------------------------------------------------------------------------------
-- Global Lua Libraries (for special handling)
--------------------------------------------------------------------------------

local lua_global_libraries = {
	math = true, string = true, table = true, os = true,
	io = true, package = true, utf8 = true, debug = true,
	arg = true, coroutine = true
}

--------------------------------------------------------------------------------
-- TranslatorContext: Holds state during translation
--------------------------------------------------------------------------------

local TranslatorContext = {}
TranslatorContext.__index = TranslatorContext

function TranslatorContext:new(translator, for_header, current_module_object_name, is_main_script)
	local ctx = setmetatable({}, TranslatorContext)
	ctx.translator = translator
	ctx.for_header = for_header
	ctx.current_module_object_name = current_module_object_name
	ctx.is_main_script = is_main_script
	ctx.declared_variables = {}
	ctx.required_modules = {}
	ctx.required_runtime_headers = {}
	ctx.module_global_vars = {}
	ctx.current_function_fixed_params_count = 0
	ctx.lib_member_caches = {}
	ctx.string_literals = {}
	ctx.string_counts = {}        -- Content -> Number of occurrences
	ctx.strings_to_cache = {}     -- Set of strings that passed the threshold
	ctx.global_identifier_caches = {}
	ctx.member_access_caches = {}
	ctx.dynamic_access_caches = {}
	ctx.current_return_stmt = is_main_script and "goto luax_main_exit;" or "return out_result;"
	ctx.uses_ret_buf = false
	ctx.stmt_stack = {{}} 
	return ctx
end

function TranslatorContext:use_ret_buf()
	self.uses_ret_buf = true
	return RET_BUF_NAME
end

function TranslatorContext:get_unique_id()
	return self.translator:get_unique_id()
end

function TranslatorContext:save_scope()
	local saved = {}
	for k, v in pairs(self.declared_variables) do
		saved[k] = v
	end
	return saved
end

function TranslatorContext:restore_scope(saved)
	self.declared_variables = saved
end

function TranslatorContext:save_frame_roots()
	if not self.frame_root_names then return nil end
	local saved = {}
	for name in pairs(self.frame_root_names) do saved[name] = true end
	return saved
end

function TranslatorContext:restore_frame_roots(saved)
	if saved then self.frame_root_names = saved end
end

function TranslatorContext:get_cpp_name(lua_name)
	if lua_name == "_" then
		return self.current_underscore_name or "_"
	end
	return sanitize_cpp_identifier(lua_name)
end

function TranslatorContext:declare_variable(name, info)
	local final_cpp_name
	if name == "_" then
		final_cpp_name = "lua_ignored_" .. self:get_unique_id()
		self.current_underscore_name = final_cpp_name
	else
		final_cpp_name = sanitize_cpp_identifier(name)
	end

	if type(info) == "string" then
		self.declared_variables[name] = { cpp_type = info, cpp_name = final_cpp_name }
	else
		local t = info or {}
		t.cpp_name = final_cpp_name
		self.declared_variables[name] = t
	end
	if name ~= "_" and self.collect_frame_roots and self.frame_root_names then
		self.frame_root_names[name] = true
	end
	return final_cpp_name
end

function TranslatorContext:is_declared(name)
	return self.declared_variables[name]
end

function TranslatorContext:to_long_long(expr, tp)
	if tp == "long long" then return expr end
	if tp == "double" then return "static_cast<long long>(" .. expr .. ")" end
	if tp == "bool" then return "(" .. expr .. " ? 1LL : 0LL)" end
	return "get_long_long(" .. expr .. ")"
end

function TranslatorContext:to_double(expr, tp)
	if tp == "double" then return expr end
	if tp == "long long" then return "static_cast<double>(" .. expr .. ")" end
	if tp == "bool" then return "(" .. expr .. " ? 1.0 : 0.0)" end
	return "get_double(" .. expr .. ")"
end

function TranslatorContext:to_bool(expr, tp)
	if tp == "bool" then return expr end
	return "is_lua_truthy(" .. expr .. ")"
end

function TranslatorContext:to_string_view(expr, tp)
	if tp == "std::string_view" then return expr end
	if tp == "std::string" then return "std::string_view(" .. expr .. ")" end
	return "get_string_view(" .. expr .. ")"
end

function TranslatorContext:getCppType(var_name, init_tp)
	local analysis = self.var_types and self.var_types[var_name]
	if not analysis then return "LuaValue" end

	local has_int = analysis["long long"]
	local has_double = analysis["double"]
	local has_bool = analysis["bool"]
	local has_str_view = analysis["std::string_view"]
	local has_str = analysis["std::string"]
	local has_obj = analysis["LuaObject"]
	local has_other = analysis["LuaValue"]

	local types_count = 0
	for _ in pairs(analysis) do types_count = types_count + 1 end

	if types_count == 1 then
		if has_int then return "long long" end
		if has_double then return "double" end
		if has_bool then return "bool" end
		if has_str_view then return "std::string_view" end
		if has_str or has_obj or has_other then return "LuaValue" end
	end

	-- Mixing numeric types
	if not has_bool and not has_str_view and not has_str and not has_obj and not has_other then
		if has_double then return "double" end
		return "long long"
	end

	return "LuaValue"
end

function TranslatorContext:is_reassigned(name)
	return self.reassigned_vars and self.reassigned_vars[name]
end

function TranslatorContext:get_variable_cpp_type(name)
	local info = self.declared_variables[name]
	if type(info) == "table" and info.cpp_type then
		return info.cpp_type
	end
	return "LuaValue"
end

function TranslatorContext:frame_snapshot_code()
	if not self.async_mode then return "" end
	return "_frame_snapshot.clear();\n"
end

function TranslatorContext:frame_root_guard_code(name, expression)
	if not self.async_mode or name == "_" then return "" end
	local info = self.declared_variables[name]
	if type(info) ~= "table" or info.is_direct_callable or
		self:get_variable_cpp_type(name) ~= "LuaValue" then
		return ""
	end
	local value = expression or (info.is_ptr and (info.ptr_name .. "->callable") or
		(info.cpp_name or sanitize_cpp_identifier(name)))
	return self:frame_root_value_guard_code(value)
end

function TranslatorContext:frame_root_value_guard_code(expression)
	if not self.async_mode then return "" end
	return "LuaFrameRootRegistration _frame_root_" .. self:get_unique_id() ..
		"(_task_promise, " .. expression .. ");\n"
end

function TranslatorContext:add_required_module(module_name)
	self.required_modules[module_name] = true
end

function TranslatorContext:add_runtime_header(library_name)
	if library_name ~= "arg" and library_name ~= "coroutine" then
		self.required_runtime_headers[library_name] = true
	end
end

function TranslatorContext:add_module_global_var(var_name)
	self.module_global_vars[var_name] = true
end

function TranslatorContext:get_lib_cache(lib_name, member_name)
	local cache_key = lib_name .. "_" .. member_name
	if not self.lib_member_caches[cache_key] then
		self.lib_member_caches[cache_key] = "_cache_lib_" .. cache_key
		if not self.global_identifier_caches[lib_name] then
			self.global_identifier_caches[lib_name] = "_cache_global_" .. lib_name
		end
	end
	return self.lib_member_caches[cache_key]
end

function TranslatorContext:count_string(s)
	self.string_counts[s] = (self.string_counts[s] or 0) + 1
end

function TranslatorContext:get_string_expr(s)
	local count = self.string_counts[s] or 0
	
	if count > 1 then
		if not self.string_literals[s] then
			local safe_s = s:gsub("[^%a%d]", "_")
			if #safe_s > 15 then safe_s = safe_s:sub(1, 15) end
			self.string_literals[s] = "_cache_str_" .. safe_s .. "_" .. self:get_unique_id()
		end
		return self.string_literals[s], "LuaValue"
	else
		return 'std::string_view("' .. escape_cpp_string(s) .. '")', "std::string_view"
	end
end

function TranslatorContext:get_string_cache(s)
	if not self.string_literals[s] then
		local safe_s = s:gsub("[^%a%d]", "_")
		if #safe_s > 20 then safe_s = safe_s:sub(1, 20) end
		local id = self:get_unique_id()
		self.string_literals[s] = "_cache_str_" .. safe_s .. "_" .. id
	end
	return self.string_literals[s], "LuaValue"
end

function TranslatorContext:get_global_cache(name)
	local count = self.string_counts[name] or 0
	
	if count > 1 then
		if not self.global_identifier_caches[name] then
			self.global_identifier_caches[name] = "_cache_global_" .. name
		end
		return self.global_identifier_caches[name]
	else
		return "_G->get_item(" .. self:get_string_expr(name) .. ")"
	end
end

function TranslatorContext:get_member_access_cache(name)
	local index = #self.member_access_caches + 1
	self.member_access_caches[index] = name
	return "_mc[" .. (index - 1) .. "]"
end

function TranslatorContext:async_member_lookup(base, name)
	local result = "async_member_" .. self:get_unique_id()
	local receiver = result .. "_base"
	local cache = self:get_member_access_cache(name)
	self:add_statement("LuaValue " .. result .. ";\n{\n")
	self:add_statement("auto " .. receiver .. " = " .. base .. ";\n")
	self:add_statement(self:frame_snapshot_code())
	self:add_statement("if (const auto* slot = " .. cache .. ".own_slot(" .. receiver .. ")) {\n")
	self:add_statement(result .. " = *slot;\n} else {\n")
	self:add_statement(self:use_ret_buf() .. " = co_await lua_get_member_async(_call_context, " ..
		"std::move(" .. receiver .. "), " .. self:get_string_expr(name) .. ");\n")
	self:add_statement(result .. " = get_return_value(" .. self:use_ret_buf() .. ", 0);\n}\n}\n")
	return result
end

function TranslatorContext:get_dynamic_access_cache()
	local index = #self.dynamic_access_caches + 1
	self.dynamic_access_caches[index] = true
	return "_ac[" .. (index - 1) .. "]"
end

function TranslatorContext:add_statement(stmt)
	local current_list = self.stmt_stack[#self.stmt_stack]
	current_list[#current_list + 1] = stmt
end

function TranslatorContext:capture_start()
	table.insert(self.stmt_stack, {})
end

function TranslatorContext:capture_end()
	local stmts = table.remove(self.stmt_stack)
	return table.concat(stmts, "")
end

function TranslatorContext:flush_statements()
	local stmts = self.stmt_stack[#self.stmt_stack]
	local code = table.concat(stmts, "")
	self.stmt_stack[#self.stmt_stack] = {}
	return code
end

--------------------------------------------------------------------------------
-- Node Handlers Registry
--------------------------------------------------------------------------------

local NodeHandlers = {}

local function register_handler(node_type, handler)
	NodeHandlers[node_type] = handler
end

local function translate_typed_node(ctx, node, depth, opts)
	depth = depth or 0
	opts = opts or {}
	
	if depth > 1000 then
		error("Recursion limit exceeded in translate_node. Node type: " .. (node and node[1] or "nil"))
	end
	
	if not node then
		return "", "LuaValue"
	end
	
	if not node[1] then
		return "/* ERROR: Node with no type */", "LuaValue"
	end
	
	local handler = NodeHandlers[node[1]]
	if handler then
		local code, tp = handler(ctx, node, depth, opts)
		return code, tp or "LuaValue"
	else
		return "/* UNHANDLED_NODE_TYPE: " .. node[1] .. " */", "LuaValue"
	end
end

local function translate_node(ctx, node, depth, opts)
	local code, _ = translate_typed_node(ctx, node, depth, opts)
	return code
end

local function is_table_unpack_call(node)
	if node[1] == "call_expression" then
		local call_func = node[5][1]
		if call_func[1] == "member_expression" then
			local base = call_func[5][1]
			local member = call_func[5][2]
			if base[3] == "table" and member[3] == "unpack" then
				return true
			end
		elseif call_func[1] == "identifier" and call_func[3] == "unpack" then
			return true
		end
	end
	return false
end

local function is_multiret(node)
	return node[1] == "call_expression" or 
		   node[1] == "method_call_expression" or
		   node[1] == "varargs"
end

local function build_args_code(ctx, node, start_index, depth, self_arg)
	local children = node[5]
	local count = #children
	local has_complex_args = false
	
	if count >= start_index then
		local last_arg = children[count]
		if is_multiret(last_arg) or is_table_unpack_call(last_arg) then
			has_complex_args = true
		end
	end
	
	if has_complex_args then
		local vec_var = "args_vec_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValueVector " .. vec_var .. "; ")
		ctx:add_statement(vec_var .. ".reserve(" .. (count - start_index + 1 + (self_arg and 1 or 0)) .. ");\n")
		
		if self_arg then
			ctx:add_statement(vec_var .. ".push_back(" .. self_arg .. ");\n")
		end
		
		for i = start_index, count do
			local arg_node = children[i]
			if i == count and (is_multiret(arg_node) or is_table_unpack_call(arg_node)) then
				local ret_buf_name = translate_node(ctx, arg_node, depth + 1, { multiret = true })
				ctx:add_statement(vec_var .. ".insert(" .. vec_var .. ".end(), std::make_move_iterator(" .. ret_buf_name .. ".begin()), std::make_move_iterator(" .. ret_buf_name .. ".end()));\n")
			else
				local arg_val = translate_node(ctx, arg_node, depth + 1)
				ctx:add_statement(vec_var .. ".push_back(" .. arg_val .. ");\n")
			end
		end
		
		return vec_var, true, (count - start_index + 1 + (self_arg and 1 or 0)), nil
	else
		local arg_list = {}
		local arg_count = 0
		
		if self_arg then
			table.insert(arg_list, self_arg)
			arg_count = arg_count + 1
		end
		
		for i = start_index, count do
			local arg_val = translate_node(ctx, children[i], depth + 1)
			table.insert(arg_list, arg_val)
			arg_count = arg_count + 1
		end
		
		return table.concat(arg_list, ", "), false, arg_count, arg_list
	end
end

local function translate_assignment_target(ctx, var_node, value_code, depth)
	if var_node[1] == "member_expression" then
		local base_node = var_node[5][1]
		local member_node = var_node[5][2]
		local translated_base = translate_node(ctx, base_node, depth + 1)
		local member_name = member_node[3]
		if ctx.async_mode and var_node:meta().resumable_access then
			return ctx:frame_snapshot_code() .. ctx:use_ret_buf() .. " = co_await lua_set_member_async(_call_context, " ..
				translated_base .. ", " .. ctx:get_string_expr(member_name) .. ", " .. value_code .. ");\n"
		end
		local member_cache = ctx:get_member_access_cache(member_name)
		return member_cache .. ".set(" .. translated_base .. ", " .. value_code .. ");\n"
	elseif var_node[1] == "table_index_expression" then
		local base_node = var_node[5][1]
		local index_node = var_node[5][2]
		local translated_base = translate_node(ctx, base_node, depth + 1)
		local translated_index = translate_node(ctx, index_node, depth + 1)
		if ctx.async_mode and var_node:meta().resumable_access then
			return ctx:frame_snapshot_code() .. ctx:use_ret_buf() .. " = co_await lua_set_member_async(_call_context, " ..
				translated_base .. ", " .. translated_index .. ", " .. value_code .. ");\n"
		end
		local access_cache = ctx:get_dynamic_access_cache()
		return access_cache .. ".set(" .. translated_base .. ", " .. translated_index .. ", " .. value_code .. ");\n"
	else
		local var_name = var_node[3]
		local declaration_prefix = ""
		local cpp_name
		
		if not ctx:is_declared(var_name) then
			cpp_name = ctx:declare_variable(var_name)
			
			if ctx.is_main_script then
				declaration_prefix = "LuaValue "
			else
				ctx:add_module_global_var(var_name)
			end
		else
			local decl = ctx:is_declared(var_name)
			cpp_name = decl.cpp_name or sanitize_cpp_identifier(var_name)
		end
		
		return declaration_prefix .. cpp_name .. " = " .. value_code .. ";\n"
	end
end

--------------------------------------------------------------------------------
-- Literal Handlers
--------------------------------------------------------------------------------

register_handler("string", function(ctx, node, depth)
	return ctx:get_string_expr(node[2])
end)

register_handler("number", function(ctx, node, depth)
	local num_str = tostring(node[2])
	if not string.find(num_str, "%.") then
		return num_str .. "LL", "long long"
	else
		return num_str, "double"
	end
end)

register_handler("integer", function(ctx, node, depth)
	return cpp_integer_literal(node[2]), "long long"
end)

register_handler("boolean", function(ctx, node, depth)
	return (node[2] == "true" and "true" or "false"), "bool"
end)

--------------------------------------------------------------------------------
-- Identifier Handler
--------------------------------------------------------------------------------

register_handler("identifier", function(ctx, node, depth, opts)
	local decl_info = ctx:is_declared(node[3])
	if decl_info then
		if opts.numeric_operand and decl_info.numeric_result then
			return decl_info.numeric_result.code, decl_info.numeric_result.tp
		end
		local cpp_name = decl_info.cpp_name or sanitize_cpp_identifier(node[3])
		if decl_info.is_ptr then
			return decl_info.ptr_name .. "->get()", ctx:get_variable_cpp_type(node[3])
		end
		return cpp_name, ctx:get_variable_cpp_type(node[3])
	end
	
	if node[3] == "nil" then
		return "LuaValue()"
	elseif node[3] == "true" then
		return "true", "bool"
	elseif node[3] == "false" then
		return "false", "bool"
	elseif lua_global_libraries[node[3]] then
		ctx:add_runtime_header(node[3])
		if ctx.overrides and ctx.overrides[node[3]] then
			return "get_object(_G->get(" .. ctx:get_string_cache(node[3]) .. "))"
		end
		return "get_object(" .. ctx:get_global_cache(node[3]) .. ")"
	elseif node[3] == "type" or node[3] == "print" or node[3] == "error" or node[3] == "tonumber" or node[3] == "tostring" or node[3] == "setmetatable" or node[3] == "getmetatable" or node[3] == "pairs" or node[3] == "ipairs" or node[3] == "next" or node[3] == "select" or node[3] == "rawget" or node[3] == "rawset" or node[3] == "rawequal" or node[3] == "pcall" or node[3] == "xpcall" or node[3] == "require" or node[3] == "loadfile" or node[3] == "dofile" or node[3] == "load" or node[3] == "assert" or node[3] == "collectgarbage" or node[3] == "_VERSION" or node[3] == "_G" then
		return ctx:get_global_cache(node[3])
	else
		return sanitize_cpp_identifier(node[3])
	end
end)

--------------------------------------------------------------------------------
-- Root and Block Handlers
--------------------------------------------------------------------------------

local function only_local_calls(node, name, inside_function)
	local tag = node[1]
	if (tag == "identifier" or tag == "function_declaration" or tag == "method_declaration") and
		node[3] == name then return false end
	local children = node[5] or empty_table
	local first = 1
	if not inside_function and tag == "call_expression" and
		children[1][1] == "identifier" and children[1][3] == name then
		first = 2
	end
	local nested = inside_function or tag == "function_expression" or
		tag == "function_declaration" or tag == "method_declaration"
	for i = first, #children do
		if not only_local_calls(children[i], name, nested) then return false end
	end
	return true
end

local function only_called_in_scope(statements, index, name)
	for i = index + 1, #statements do
		if not only_local_calls(statements[i], name, false) then return false end
	end
	return true
end

local function local_function_expression(statements, index)
	local statement = statements[index]
	if statement[1] ~= "local_declaration" then return false end
	local variables = statement[5][1][5]
	local expressions = statement[5][2] and statement[5][2][5]
	local expression = expressions and expressions[1]
	if #variables ~= 1 or variables[1][1] ~= "identifier" or
		not expression or #expressions ~= 1 or
		not (expression[1] == "function_expression" or
			(expression[1] == "function_declaration" and not expression[3])) then
		return false
	end
	return only_called_in_scope(statements, index, variables[1][3])
end

local function translate_statement_list(ctx, node, depth, separator, parts)
	local statements = node[5] or empty_table
	for i, statement in ipairs(statements) do
		local opts
		if not ctx.async_mode and local_function_expression(statements, i) then
			opts = { direct_function_expression = true }
		elseif not ctx.async_mode and statement[1] == "function_declaration" then
			local meta = statement:meta()
			local name = statement[3]
			if meta.direct_recursion_candidate and only_called_in_scope(statements, i, name) then
				opts = { direct_recursion = true }
			elseif depth > 0 and meta.is_local and not meta.resumable and
				ctx.non_escaping_functions[name] and only_called_in_scope(statements, i, name) then
				opts = { stack_capture = true }
			end
		end
		parts[#parts + 1] = translate_node(ctx, statement, depth + 1, opts)
		if separator then parts[#parts + 1] = separator end
	end
end

register_handler("Root", function(ctx, node, depth)
	local parts = {}
	translate_statement_list(ctx, node, depth, "\n", parts)
	return table.concat(parts)
end)

register_handler("block", function(ctx, node, depth, opts)
	local parts = {}
	if not (opts and opts.no_braces) then table.insert(parts, "{\n") end
	
	local saved_scope = ctx:save_scope()
	local saved_frame_roots = ctx:save_frame_roots()
	translate_statement_list(ctx, node, depth, nil, parts)
	ctx:restore_scope(saved_scope)
	ctx:restore_frame_roots(saved_frame_roots)
	
	if not (opts and opts.no_braces) then table.insert(parts, "}\n") end
	return table.concat(parts)
end)

--------------------------------------------------------------------------------
-- Expression Handlers
--------------------------------------------------------------------------------

-- Use the type of the actual C++ local in this scope. Other expressions
-- may still produce a boxed result even when analysis predicts an integer.
local function native_integer_index(ctx, node)
	return node[1] == "integer" or
		(node[1] == "identifier" and ctx:get_variable_cpp_type(node[3]) == "long long")
end

local integer_ops = { ["+"] = "lua_int_add", ["-"] = "lua_int_sub", ["*"] = "lua_int_mul" }
local function emit_arithmetic(op, left, right, tp)
	if tp == "long long" then
		return integer_ops[op] .. "(" .. left .. ", " .. right .. ")", tp
	end
	return "(" .. left .. " " .. op .. " " .. right .. ")", tp
end

register_handler("binary_expression", function(ctx, node, depth)
	local operator = node[2]
	
	if (operator == "and" or operator == "or") then
		local left, left_type = translate_typed_node(ctx, node[5][1], depth + 1)
		local left_stmts = ctx:flush_statements()
		
		ctx:capture_start()
		local right, right_type = translate_typed_node(ctx, node[5][2], depth + 1)
		local right_stmts = ctx:capture_end()
		
		if left_stmts == "" and right_stmts == "" and left_type == "bool" and right_type == "bool" then
			return "(" .. left .. (operator == "and" and " && " or " || ") .. right .. ")", "bool"
		end
		
		local temp_var = "logic_res_" .. ctx:get_unique_id()
		ctx:add_statement(left_stmts)
		ctx:add_statement("LuaValue " .. temp_var .. " = " .. left .. ";\n")
		
		if operator == "and" then
			ctx:add_statement("if (is_lua_truthy(" .. temp_var .. ")) {\n")
		else
			ctx:add_statement("if (!is_lua_truthy(" .. temp_var .. ")) {\n")
		end
		
		ctx:add_statement(right_stmts)
		ctx:add_statement("    " .. temp_var .. " = " .. right .. ";\n")
		ctx:add_statement("}\n")
		
		return temp_var
	end

	-- Fuse a literal comparison with a synchronous array read. The runtime
	-- can inspect the slot in place because this comparison cannot call Lua.
	if operator == "==" or operator == "~=" then
		local access, literal = node[5][1], node[5][2]
		if access[1] == "string" then access, literal = literal, access end
		if access[1] == "table_index_expression" and literal[1] == "string" and
			native_integer_index(ctx, access[5][2]) and not (ctx.async_mode and access:meta().resumable_access) then
			local test = translate_node(ctx, access, depth + 1, { compare_string = literal[2] })
			return operator == "~=" and ("(!" .. test .. ")") or test, "bool"
		end
	end

	-- A string literal cannot participate in an equality metamethod. Its
	-- other operand can still suspend while being evaluated.
	if ctx.async_mode and node:meta().resumable_operation and
		not ((operator == "==" or operator == "~=") and (node[5][1][1] == "string" or node[5][2][1] == "string")) then
		local operation_names = {
			["+"]="Add", ["-"]="Sub", ["*"]="Mul", ["/"]="Div", ["//"]="IDiv",
			["%"]="Mod", ["^"]="Pow", [".."]="Concat", ["=="]="Eq", ["~="]="Ne",
			["<"]="Lt", [">"]="Gt", ["<="]="Le", [">="]="Ge",
		}
		local temp = "operation_res_" .. ctx:get_unique_id()
		local numeric_fast_path = operator == "+" or operator == "-" or operator == "*"
		if numeric_fast_path then ctx:add_statement("LuaValue " .. temp .. ";\n{\n") end
		local left = translate_node(ctx, node[5][1], depth + 1)
		if numeric_fast_path then
			ctx:add_statement("LuaValue " .. temp .. "_left = " .. left .. ";\n")
			left = temp .. "_left"
			if node[5][2][1] ~= "number" then
				ctx:add_statement(ctx:frame_root_value_guard_code(left))
			end
		end
		local right = translate_node(ctx, node[5][2], depth + 1)
		if numeric_fast_path then
			ctx:add_statement("LuaValue " .. temp .. "_right = " .. right .. ";\n")
			right = temp .. "_right"
			ctx:add_statement(ctx:frame_snapshot_code())
			ctx:add_statement("if (" .. left .. ".is_number() && " .. right .. ".is_number()) {\n")
			ctx:add_statement(temp .. " = " .. left .. " " .. operator .. " " .. right .. ";\n")
			ctx:add_statement("} else {\n")
			left = "std::move(" .. left .. ")"
			right = "std::move(" .. right .. ")"
		end
		if not numeric_fast_path then ctx:add_statement(ctx:frame_snapshot_code()) end
		ctx:add_statement(ctx:use_ret_buf() .. " = co_await lua_binary_operation_async(_call_context, " ..
			"LuaAsyncBinaryOp::" .. operation_names[operator] .. ", " .. left .. ", " .. right .. ");\n")
		ctx:add_statement((numeric_fast_path and "" or "LuaValue ") .. temp ..
			" = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		if numeric_fast_path then ctx:add_statement("}\n}\n") end
		local comparisons = { ["=="]=true, ["~="]=true, ["<"]=true, [">"]=true, ["<="]=true, [">="]=true }
		if comparisons[operator] then return "is_lua_truthy(" .. temp .. ")", "bool" end
		return temp, "LuaValue"
	end

	if node[5][1][1] == "number" and node[5][2][1] == "number" then
		local l = tonumber(node[5][1][2])
		local r = tonumber(node[5][2][2])
		if l and r then
			local both_integer = not tostring(node[5][1][2]):find("%.") and not tostring(node[5][2][2]):find("%.")
			if operator == "+" then return both_integer and cpp_integer_literal(l + r) or tostring(l + r), both_integer and "long long" or "double"
			elseif operator == "-" then return both_integer and cpp_integer_literal(l - r) or tostring(l - r), both_integer and "long long" or "double"
			elseif operator == "*" then return both_integer and cpp_integer_literal(l * r) or tostring(l * r), both_integer and "long long" or "double"
			elseif operator == "/" and r ~= 0 then return tostring(l / r), "double"
			end
		end
	elseif node[5][1][1] == "integer" and node[5][2][1] == "integer" then
		local l = tonumber(node[5][1][2])
		local r = tonumber(node[5][2][2])
		if l and r then
			if operator == "+" then return cpp_integer_literal(l + r), "long long"
			elseif operator == "-" then return cpp_integer_literal(l - r), "long long"
			elseif operator == "*" then return cpp_integer_literal(l * r), "long long"
			elseif operator == "//" and r ~= 0 then return cpp_integer_literal(math.floor(l / r)), "long long"
			elseif operator == "%" and r ~= 0 then return cpp_integer_literal(l % r), "long long"
			elseif operator == "&" then return cpp_integer_literal(l & r), "long long"
			elseif operator == "|" then return cpp_integer_literal(l | r), "long long"
			elseif operator == "~" then return cpp_integer_literal(l ~ r), "long long"
			elseif operator == "<<" then return cpp_integer_literal(l << r), "long long"
			elseif operator == ">>" then return cpp_integer_literal(l >> r), "long long"
			end
		end
	elseif operator == ".." and node[5][1][1] == "string" and node[5][2][1] == "string" then
		return ctx:get_string_cache(node[5][1][2] .. node[5][2][2])
	elseif operator == ".." then
		local chain = {}
		local current = node
		
		while current[1] == "binary_expression" and current[2] == ".." do
			table.insert(chain, current[5][1])
			current = current[5][2]
		end
		table.insert(chain, current)
		
		local all_strings = true
		local combined = ""
		for _, part in ipairs(chain) do
			if part[1] == "string" then
				combined = combined .. part[2]
			else
				all_strings = false
				break
			end
		end
		if all_strings then
			return ctx:get_string_cache(combined)
		end
	
		local translated_parts = {}
		for _, part in ipairs(chain) do
			local code, _ = translate_typed_node(ctx, part, depth + 1)
			table.insert(translated_parts, code)
		end
		
		local prev_stmts = ctx:flush_statements()
		if prev_stmts ~= "" then ctx:add_statement(prev_stmts) end
	
		return "lua_concat(" .. table.concat(translated_parts, ", ") .. ")", "LuaValue"
	end

	local operand = integer_ops[operator] and { numeric_operand = true } or nil
	local left, left_type = translate_typed_node(ctx, node[5][1], depth + 1, operand)
	local right, right_type = translate_typed_node(ctx, node[5][2], depth + 1, operand)

	local math_type = "LuaValue"
	if (left_type == "long long" or left_type == "double") and 
	   (right_type == "long long" or right_type == "double") then
		math_type = (left_type == "double" or right_type == "double") and "double" or "long long"
	end
	
	local cmp_type = "lua"
	if math_type ~= "LuaValue" or (left_type == "bool" and right_type == "bool") then
		cmp_type = "native"
	end
	
	local prev_stmts = ctx:flush_statements()
	if prev_stmts ~= "" then ctx:add_statement(prev_stmts) end
	
	local is_bitwise = (operator == "&" or operator == "|" or operator == "~" or operator == "<<" or operator == ">>")
	if is_bitwise then
		if left_type ~= "long long" then left = ctx:to_long_long(left, left_type) end
		if right_type ~= "long long" then right = ctx:to_long_long(right, right_type) end
		math_type = "long long"
	else
		if math_type == "long long" then
			left = ctx:to_long_long(left, left_type)
			right = ctx:to_long_long(right, right_type)
		elseif math_type == "double" then
			left = ctx:to_double(left, left_type)
			right = ctx:to_double(right, right_type)
		end
	end

	if integer_ops[operator] then
		return emit_arithmetic(operator, left, right, math_type)
	elseif operator == "/" then
		return "(" .. left .. " / " .. right .. ")", "double"
	elseif operator == "//" then
		return "lua_floor_div(" .. left .. ", " .. right .. ")", "long long"
	elseif operator == "%" then
		return "lua_mod(" .. left .. ", " .. right .. ")", math_type
	elseif operator == "^" then
		if math_type == "LuaValue" then return "lua_power(" .. left .. ", " .. right .. ")", "LuaValue" end
		return "std::pow(" .. left .. ", " .. right .. ")", "double"
	elseif operator == "&" then
		return "(" .. left .. " & " .. right .. ")", "long long"
	elseif operator == "|" then
		return "(" .. left .. " | " .. right .. ")", "long long"
	elseif operator == "~" then
		return "(" .. left .. " ^ " .. right .. ")", "long long"
	elseif operator == "<<" then
		return "lua_int_shl(" .. left .. ", " .. right .. ")", "long long"
	elseif operator == ">>" then
		return "lua_int_shr(" .. left .. ", " .. right .. ")", "long long"
	elseif operator == "==" or operator == "~=" then
		if cmp_type == "native" then
			return "(" .. left .. (operator == "==" and " == " or " != ") .. right .. ")", "bool"
		end
		local helper = "lua_equals"
		if left_type == "LuaValue" and right_type == "LuaValue" then
			if node[5][2][1] == "string" then
				helper = "lua_equals_interned_string"
			elseif node[5][1][1] == "string" then
				helper = "lua_equals_interned_string"
				left, right = right, left
			end
		end
		local comparison = helper .. "(" .. left .. ", " .. right .. ")"
		if operator == "~=" then comparison = "(!" .. comparison .. ")" end
		return comparison, "bool"
	elseif operator == "<" then
		if cmp_type == "native" then return "(" .. left .. " < " .. right .. ")", "bool" end
		return "lua_less_than(" .. left .. ", " .. right .. ")", "bool"
	elseif operator == ">" then
		if cmp_type == "native" then return "(" .. left .. " > " .. right .. ")", "bool" end
		return "lua_greater_than(" .. left .. ", " .. right .. ")", "bool"
	elseif operator == "<=" then
		if cmp_type == "native" then return "(" .. left .. " <= " .. right .. ")", "bool" end
		return "lua_less_equals(" .. left .. ", " .. right .. ")", "bool"
	elseif operator == ">=" then
		if cmp_type == "native" then return "(" .. left .. " >= " .. right .. ")", "bool" end
		return "lua_greater_equals(" .. left .. ", " .. right .. ")", "bool"
	else
		return left .. " " .. operator .. " " .. right, "LuaValue"
	end
end)

register_handler("unary_expression", function(ctx, node, depth)
	local operator = node[2]
	local translated_operand, op_type = translate_typed_node(ctx, node[5][1], depth + 1)
	if ctx.async_mode and node:meta().resumable_operation then
		local operation = operator == "-" and "Neg" or "Len"
		local temp = "unary_res_" .. ctx:get_unique_id()
		ctx:add_statement(ctx:frame_snapshot_code())
		ctx:add_statement(ctx:use_ret_buf() .. " = co_await lua_unary_operation_async(_call_context, " ..
			"LuaAsyncUnaryOp::" .. operation .. ", " .. translated_operand .. ");\n")
		ctx:add_statement("LuaValue " .. temp .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		if operator == "#" then return "get_long_long(" .. temp .. ")", "long long" end
		return temp, "LuaValue"
	end
	
	if operator == "-" then
		if op_type == "long long" then return "lua_int_neg(" .. translated_operand .. ")", op_type end
		if op_type == "double" then return "(-" .. translated_operand .. ")", op_type end
		return "(-" .. translated_operand .. ")", "LuaValue"
	elseif operator == "not" then
		if op_type == "bool" then return "(!" .. translated_operand .. ")", "bool" end
		return "(!is_lua_truthy(" .. translated_operand .. "))", "bool"
	elseif operator == "#" then
		return "lua_get_length_int(" .. translated_operand .. ")", "long long"
	elseif operator == "~" then
		if op_type == "long long" then return "(~" .. translated_operand .. ")", "long long" end
		return "(~" .. translated_operand .. ")", "LuaValue"
	else
		return operator .. " " .. translated_operand, "LuaValue"
	end
end)

register_handler("member_expression", function(ctx, node, depth)
	local base_node = node[5][1]
	local member_node = node[5][2]
	
	if base_node[1] == "identifier" and lua_global_libraries[base_node[3]] then
		if not (ctx.overrides and ctx.overrides[base_node[3]]) then
			if base_node[3] == "math" then
				if member_node[3] == "pi" then return "3.14159265358979323846", "double" end
				if member_node[3] == "huge" then return "std::numeric_limits<double>::infinity()", "double" end
			end
		end
	end
	
	if not ctx.async_mode and base_node[1] == "table_index_expression" and
		native_integer_index(ctx, base_node[5][2]) then
		local rows = translate_node(ctx, base_node[5][1], depth + 2)
		local row = translate_node(ctx, base_node[5][2], depth + 2)
		local outer = ctx:get_dynamic_access_cache()
		local field = ctx:get_member_access_cache(member_node[3])
		return outer .. ".get_row_field(" .. rows .. ", " .. row .. ", " .. field .. ")", "LuaValue"
	end

	local base_code, base_type = translate_typed_node(ctx, base_node, depth + 1)
	local member_name = member_node[3]
	if ctx.async_mode and node:meta().resumable_access then
		return ctx:async_member_lookup(base_code, member_name), "LuaValue"
	end
	if base_type == "LuaObject*" then
		local slots = base_node[1] == "identifier" and ctx.table_field_slots and ctx.table_field_slots[base_node[3]]
		local slot = slots and slots[member_name]
		local is_stable = base_node[1] == "identifier" and ctx.stable_tables and ctx.stable_tables[base_node[3]]
		local access
		if is_stable and slot ~= nil then
			access = base_code .. "->small_props[" .. slot .. "].second"
		else
			local cache = ctx:get_member_access_cache(member_name)
			access = cache .. ".get(" .. base_code .. ")"
		end
		if base_node[1] == "identifier" and ctx.table_field_types then
			local fields = ctx.table_field_types[base_node[3]]
			local types = fields and fields[member_name]
			if types then
				local count, only = 0, nil
				for tp, _ in pairs(types) do count = count + 1; only = tp end
				if count == 1 and only == "long long" then
					return is_stable and (access .. ".get<long long>()") or ("get_long_long(" .. access .. ")"), only
				end
				if count == 1 and only == "double" then
					return is_stable and (access .. ".get<double>()") or ("get_double(" .. access .. ")"), only
				end
				if count == 1 and only == "bool" then return "is_lua_truthy(" .. access .. ")", only end
			end
		end
		return access, "LuaValue"
	end
	
	local cache = ctx:get_member_access_cache(member_name)
	return cache .. ".get(" .. base_code .. ")", "LuaValue"
end)

register_handler("table_index_expression", function(ctx, node, depth, opts)
	local base_node = node[5][1]
	local index_node = node[5][2]
	-- A literal second subscript is independent of any __index effects
	-- during the first read. Keep the owning path for resumable lookups.
	if not ctx.async_mode and not opts.condition and not opts.compare_string and
		index_node[1] == "integer" and base_node[1] == "table_index_expression" then
		local row_node = base_node[5][2]
		local integer_key = native_integer_index(ctx, row_node)
		if integer_key or (row_node[1] == "identifier" and ctx:get_variable_cpp_type(row_node[3]) == "LuaValue") then
			local rows = translate_node(ctx, base_node[5][1], depth + 2)
			local row = translate_node(ctx, row_node, depth + 2)
			local outer = ctx:get_dynamic_access_cache()
			local inner = ctx:get_dynamic_access_cache()
			local method = integer_key and ".get_nested_integer(" or ".get_nested_key("
			return outer .. method .. rows .. ", " .. row .. ", " .. inner ..
				", " .. cpp_integer_literal(index_node[2]) .. ")"
		end
	end
	local translated_base = translate_node(ctx, base_node, depth + 1)
	local translated_index = translate_node(ctx, index_node, depth + 1)
	if ctx.async_mode and node:meta().resumable_access then
		local temp = "index_res_" .. ctx:get_unique_id()
		ctx:add_statement(ctx:frame_snapshot_code())
		ctx:add_statement(ctx:use_ret_buf() .. " = co_await lua_get_member_async(_call_context, " ..
			translated_base .. ", " .. translated_index .. ");\n")
		ctx:add_statement("LuaValue " .. temp .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		return temp
	end
	local cache = ctx:get_dynamic_access_cache()
	local args = translated_base .. ", " .. translated_index
	if native_integer_index(ctx, index_node) then
		if opts.compare_string then
			return cache .. ".equals_integer_string(" .. args .. ", " .. ctx:get_string_cache(opts.compare_string) .. ")", "bool"
		elseif opts.condition then
			return cache .. ".truthy_integer(" .. args .. ")", "bool"
		end
		return cache .. ".get_integer(" .. args .. ")"
	end
	return cache .. ".get(" .. args .. ")"
end)

register_handler("expression_list", function(ctx, node, depth)
	local return_values = {}
	for _, expr_node in ipairs(node[5] or empty_table) do
		table.insert(return_values, translate_node(ctx, expr_node, depth + 1))
	end
	return "{" .. table.concat(return_values, ", ") .. "}"
end)

register_handler("expression_statement", function(ctx, node, depth)
	local expr_node = node[5][1]
	local is_call = (expr_node[1] == "call_expression" or expr_node[1] == "method_call_expression")
	
	local code = translate_node(ctx, expr_node, depth + 1, { discard = true, multiret = is_call })
	local stmts = ctx:flush_statements()
	
	if stmts ~= "" then
		if code == ctx:use_ret_buf() or code == "LuaValue()" or code == "" then
			return stmts
		else
			return stmts .. code .. ";\n"
		end
	else
		if code == "LuaValue()" or code == "" then
			return "" 
		end
		return code .. ";\n"
	end
end)

--------------------------------------------------------------------------------
-- Varargs Handler
--------------------------------------------------------------------------------

register_handler("varargs", function(ctx, node, depth, opts)
	local start_index = ctx.current_function_fixed_params_count
	
	if opts.multiret then
		local ret_buf = ctx:use_ret_buf()
		ctx:add_statement("if (n_args > " .. start_index .. ") [[likely]] " .. ret_buf .. ".assign(args + " .. start_index .. ", args + n_args); else " .. ret_buf .. ".clear();\n")
		return ret_buf
	else
		local temp_var = "vararg_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValue " .. temp_var  .. ";\n")
		ctx:add_statement("if (n_args > " .. start_index .. ") [[likely]] " .. temp_var .. " = args[" .. start_index .. "]; else " .. temp_var .. "= LuaValue();\n")
		return temp_var
	end
end)

--------------------------------------------------------------------------------
-- Table Constructor Handler
--------------------------------------------------------------------------------

register_handler("table_constructor", function(ctx, node, depth)
	local fields = node:get_all_children_of_type("table_field")
	local temp_table_var = "temp_table_" .. ctx:get_unique_id()
	
	if #fields == 0 then
		ctx:add_statement("auto " .. temp_table_var .. " = LuaObject::create();\n")
		return temp_table_var
	end

	local props = {}
	local array = {}
	local complex_statements = {}
	local has_complex = false
	local list_index = 1

	for _, field_node in ipairs(fields) do
		local key_child = field_node[5][1]
		local value_child = field_node[5][2]

		if value_child then
			local key_part
			if key_child[1] == "identifier" then
				key_part = "{" .. ctx:get_string_cache(key_child[3]) .. ", "
			else
				key_part = "{" .. translate_node(ctx, key_child, depth + 1) .. ", "
			end
			local value_part = translate_node(ctx, value_child, depth + 1)
			table.insert(props, key_part .. value_part .. "}")
		else
			value_child = key_child
			if is_multiret(value_child) or is_table_unpack_call(value_child) then
				has_complex = true
				table.insert(complex_statements, { "multiret", value_child, list_index })
			else
				local value_part = translate_node(ctx, value_child, depth + 1)
				table.insert(array, value_part)
				list_index = list_index + 1
			end
		end
	end

	if #props > 0 and #props <= 8 and #array == 0 and not has_complex then
		ctx:add_statement("auto " .. temp_table_var .. " = LuaObject::create({" .. table.concat(props, ", ") .. "});\n")
	elseif #props == 0 and #array > 0 and #array <= 8 and not has_complex then
		ctx:add_statement("auto " .. temp_table_var .. " = LuaObject::create({}, {" .. table.concat(array, ", ") .. "});\n")
	elseif #props > 0 and #props <= 8 and #array > 0 and #array <= 8 and not has_complex then
		ctx:add_statement("auto " .. temp_table_var .. " = LuaObject::create({" .. table.concat(props, ", ") .. "}, {" .. table.concat(array, ", ") .. "});\n")
	else
		local props_str = "{" .. table.concat(props, ", ") .. "}"
		local array_str = "{" .. table.concat(array, ", ") .. "}"
		ctx:add_statement("auto " .. temp_table_var .. " = LuaObject::create(" .. props_str .. ", " .. array_str .. ");\n")
	end

	if has_complex then
		for _, stmt in ipairs(complex_statements) do
			if stmt[1] == "multiret" then
				local varargs_buf = translate_node(ctx, stmt[2], depth + 1, { multiret = true })
				ctx:add_statement("for (size_t i = 0; i < " .. varargs_buf .. ".size(); ++i) {\n")
				ctx:add_statement("  " .. temp_table_var .. "->set_item(LuaValue(static_cast<long long>(" .. stmt[3] .. " + i)), std::move(" .. varargs_buf .. "[i]));\n")
				ctx:add_statement("}\n")
			end
		end
	end
	
	return temp_table_var
end)

--------------------------------------------------------------------------------
-- Call Expression Handlers
--------------------------------------------------------------------------------

local BuiltinCallHandlers = {}

BuiltinCallHandlers["print"] = function(ctx, node, depth, opts)
	local children = node[5]
	local count = #children
	
	for i = 2, count do
		local arg_node = children[i]
		
		if i == count and (is_multiret(arg_node) or is_table_unpack_call(arg_node)) then
			local ret_buf = translate_node(ctx, arg_node, depth + 1, { multiret = true })
			ctx:add_statement("for (size_t k = 0; k < " .. ret_buf .. ".size(); ++k) { ")
				ctx:add_statement("if (k > 0) std::cout << \"\\t\"; ")
			ctx:add_statement("print_value(" .. ret_buf .. "[k]); } ")
		else
			local translated_arg = translate_node(ctx, arg_node, depth + 1)
			ctx:add_statement("print_value(" .. translated_arg .. ");")
			if i < count then
				ctx:add_statement("std::cout << \"\\t\";")
			end
		end
	end
	ctx:add_statement("std::cout << std::endl;\n")
	
	if opts.discard then
		return ""
	elseif opts.multiret then
		ctx:add_statement(ctx:use_ret_buf() .. ".clear();\n")
		return ctx:use_ret_buf()
	else
		return "std::monostate{}"
	end
end

BuiltinCallHandlers["table.insert"] = function(ctx, node, depth, opts)
	local children = node[5]
	local count = #children
	if count == 3 then
		local table_code = translate_node(ctx, children[2], depth + 1)
		local value_code = translate_node(ctx, children[3], depth + 1)
		ctx:add_statement("lua_table_insert(" .. table_code .. ", " .. value_code .. ");\n")
		
		if opts.discard then return "" end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".clear();\n")
			return ctx:use_ret_buf()
		else
			return "std::monostate{}"
		end
	elseif count == 4 then
		local table_code = translate_node(ctx, children[2], depth + 1)
		local pos_code = translate_node(ctx, children[3], depth + 1)
		local value_code = translate_node(ctx, children[4], depth + 1)
		ctx:add_statement("lua_table_insert(" .. table_code .. ", static_cast<long long>(get_double(" .. pos_code .. ")), " .. value_code .. ");\n")
		
		if opts.discard then return "" end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".clear();\n")
			return ctx:use_ret_buf()
		else
			return "std::monostate{}"
		end
	end
	return nil
end

BuiltinCallHandlers["table.unpack"] = function(ctx, node, depth, opts)
	if opts.discard then return "" end
	if not opts.multiret then return nil end
	local children = node[5]
	if #children >= 2 then
		local table_code = translate_node(ctx, children[2], depth + 1)
		ctx:add_statement(ctx:use_ret_buf() .. " = get_object(" .. table_code .. ")->array_part;\n")
		return ctx:use_ret_buf()
	end
	return nil
end

BuiltinCallHandlers["unpack"] = BuiltinCallHandlers["table.unpack"]

BuiltinCallHandlers["require"] = function(ctx, node, depth, opts)
	local module_name_node = node[5][2]
	if module_name_node and module_name_node[1] == "string" then
		local module_name = module_name_node[2]
		if dynamic_require_modules[module_name] then
			ctx:add_runtime_header("package")
			local call = "lua_require_module_value(std::string_view(\"" ..
				escape_cpp_string(module_name) .. "\"))"
			if opts.discard then
				ctx:add_statement("(void)" .. call .. ";\n")
				return ""
			elseif opts.multiret then
				ctx:add_statement(ctx:use_ret_buf() .. " = " .. call .. ";\n")
				return ctx:use_ret_buf()
			else
				return "get_return_value(" .. call .. ", 0)", "LuaValue"
			end
		end
		ctx:add_required_module(module_name)
		local sanitized_module_name = module_name:gsub("%.", "_")
		
		if opts.discard then
			ctx:add_statement(sanitized_module_name .. "::load();\n")
			return ""
		elseif opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. " = " .. sanitized_module_name .. "::load();\n")
			return ctx:use_ret_buf()
		else
			return "get_return_value(" .. sanitized_module_name .. "::load(), 0)", "LuaValue"
		end
	end
	return "/* require call with non-string argument */"
end

BuiltinCallHandlers["setmetatable"] = function(ctx, node, depth, opts)
	local table_node = node[5][2]
	local metatable_node = node[5][3]
	local translated_table = translate_node(ctx, table_node, depth + 1)
	local translated_metatable = translate_node(ctx, metatable_node, depth + 1)
	
	ctx:add_statement("get_object(" .. translated_table .. ")->set_metatable(get_object(" .. translated_metatable .. "));\n")
	
	if opts.discard then return "" end
	if opts.multiret then
		ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. translated_table .. ");\n")
		return ctx:use_ret_buf()
	else
		return translated_table
	end
end

local StringMethodHandlers = {}

local function handle_string_method(method_name, ctx, node, base_node, depth, opts)
	ctx:add_runtime_header("string")
	-- The direct runtime helpers intentionally cover only the common signatures.
	-- Keep optional arguments on the generic ABI so match/find init positions,
	-- find's plain flag, gsub's limit, and their Lua semantics are preserved.
	if (method_name == "match" or method_name == "find") and node[5][4] then return nil end
	if method_name == "gsub" and node[5][5] then return nil end
	ctx:capture_start() 
	local base_code = translate_node(ctx, base_node, depth + 1)
	local pattern_code = translate_node(ctx, node[5][3], depth + 1)
	local replacement_code = (method_name == "gsub") and translate_node(ctx, node[5][4], depth + 1) or nil
	
	local sub_statements = ctx:capture_end()
	ctx:add_statement(sub_statements)

	local call_stmt = ""
	if method_name == "match" then
		call_stmt = "lua_string_match("..base_code..", "..pattern_code..", " .. ctx:use_ret_buf() .. ");\n"
	elseif method_name == "find" then
		call_stmt = "lua_string_find("..base_code..", "..pattern_code..", " .. ctx:use_ret_buf() .. ");\n"
	elseif method_name == "gsub" then
		call_stmt = "lua_string_gsub("..base_code..", "..pattern_code..", "..replacement_code..", " .. ctx:use_ret_buf() .. ");\n"
	end
	
	ctx:add_statement(call_stmt)
	
	if opts.discard then
		return ""
	elseif opts.multiret then
		return ctx:use_ret_buf()
	else
		local temp_var = "str_res_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValue " .. temp_var .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		return temp_var
	end
end

local function get_call_args(node)
	local list_args = {}
	local children = node[5]
	if children then
		for i = 2, #children do
			table.insert(list_args, children[i])
		end
	end
	return list_args
end

StringMethodHandlers["match"] = function(ctx, node, base_node, depth, opts) return handle_string_method("match", ctx, node, base_node, depth, opts) end
StringMethodHandlers["find"] = function(ctx, node, base_node, depth, opts) return handle_string_method("find", ctx, node, base_node, depth, opts) end
StringMethodHandlers["gsub"] = function(ctx, node, base_node, depth, opts) return handle_string_method("gsub", ctx, node, base_node, depth, opts) end

-- A small direct function may be called with several signatures. Specialize
-- only a single, pure return at the call site, where the actual argument
-- representations are known. Keep boxed calls for captures and side effects.
local function numeric_return(expr, bindings)
	local tag = expr[1]
	if tag == "integer" then return cpp_integer_literal(expr[2]), "long long" end
	if tag == "identifier" then
		local param = bindings[expr[3]]
		if param then return param.code, param.tp end
	end
	if tag ~= "binary_expression" then return end
	local op = expr[2]
	local left, right = expr[5][1], expr[5][2]
	if op == "or" and left[1] == "identifier" then
		local param = bindings[left[3]]
		if not param then return end
		if param.code then return param.code, param.tp end
		return numeric_return(right, bindings)
	end
	if not integer_ops[op] then return end
	local a, at = numeric_return(left, bindings)
	if not a then return end
	local b, bt = numeric_return(right, bindings)
	if not b then return end
	local tp = (at == "long long" and bt == "long long") and "long long" or "double"
	return emit_arithmetic(op, a, b, tp)
end

local function numeric_argument_type(ctx, arg)
	if arg[1] == "integer" then return "long long" end
	if arg[1] == "identifier" then
		local tp = ctx:get_variable_cpp_type(arg[3])
		if tp == "long long" or tp == "double" then return tp end
	end
end

local function specialize_numeric_call(ctx, info, node, arguments, opts)
	if not info.simple_returns or ctx.async_mode then return end
	local bindings = {}
	for i, param in ipairs(info.parameters) do
		local arg = node[5][i + 1]
		local tp = arg and numeric_argument_type(ctx, arg)
		if arg and not tp then return end
		bindings[param[3]] = { code = arguments[i], tp = tp }
	end
	local results, types = {}, {}
	for i, expr in ipairs(info.simple_returns) do
		local code, tp = numeric_return(expr, bindings)
		if not code then return end
		results[i], types[i] = code, tp
	end
	if info.packed_return then
		if opts.unpack_locally then
			return "std::make_tuple(" .. table.concat(results, ", ") .. ")", types
		end
		return "std::array<LuaValue, " .. #results .. ">{" .. table.concat(results, ", ") .. "}"
	end
	if opts.numeric_operand then return results[1], types[1] end
	return "LuaValue(" .. results[1] .. ")"
end

register_handler("call_expression", function(ctx, node, depth, opts)
	local func_node = node[5][1]
	local coroutine_member
	
	if func_node[1] == "member_expression" then
		local base = func_node[5][1]
		local member = func_node[5][2]
		if base[1] == "identifier" and base[3] == "coroutine" then coroutine_member = member[3] end
		if base[1] == "identifier" and lua_global_libraries[base[3]] then
			ctx:add_runtime_header(base[3])
		elseif base[1] == "string" then
			ctx:add_runtime_header("string")
		end
		if base[3] == "string" or base[3] == "table" or base[3] == "math" or base[3] == "os" then
			local handler = BuiltinCallHandlers[base[3] .. "." .. member[3]]
			if handler then
				local result, result_type = handler(ctx, node, depth, opts)
				if result then return result, result_type end
			end
			if base[3] == "string" then
				local s_handler = StringMethodHandlers[member[3]]
				if s_handler then
					local s_result, s_type = s_handler(ctx, node, node[5][2], depth, opts)
					if s_result then return s_result, s_type end
				end
			end
		end
	end
	
	if func_node[1] == "identifier" then
		local handler = BuiltinCallHandlers[func_node[3]]
		if handler then
			local result, result_type = handler(ctx, node, depth, opts)
			if result then return result, result_type end
		end
	end
	
	local InlineLocalFunctions = {
		is_digit = "lua_is_digit",
		is_alpha = "lua_is_alpha",
		is_whitespace = "lua_is_whitespace",
		is_hex_digit = "lua_is_hex_digit",
		is_alnum = "lua_is_alnum"
	}
	
	if func_node[1] == "identifier" then
		local inline_func = InlineLocalFunctions[func_node[3]]
		if inline_func and ctx:is_declared(func_node[3]) then
			local arg_node = node[5][2]
			if arg_node then
				local arg_code = translate_node(ctx, arg_node, depth + 1)
				if opts.discard then
					return inline_func .. "(" .. arg_code .. ")"
				elseif opts.multiret then
					ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(LuaValue(lua_to_bool(" .. inline_func .. "(" .. arg_code .. "))));\n")
					return ctx:use_ret_buf()
				else
					return inline_func .. "(" .. arg_code .. ")"
				end
			end
		end
	end
	
	local args_code, is_vector, num_args, arg_list = build_args_code(ctx, node, 2, depth, nil)
	local translated_func_access
	local is_known_local = false
	local is_direct_callable = false
	local direct_callable_info = nil
	if func_node[1] == "identifier" then
		local decl_info = ctx:is_declared(func_node[3])
		if decl_info then
			is_known_local = type(decl_info) == "table" and decl_info.is_ptr or false
			if type(decl_info) == "table" and decl_info.is_direct_callable then
				is_direct_callable = true
				direct_callable_info = decl_info
				translated_func_access = decl_info.cpp_name or sanitize_cpp_identifier(func_node[3])
			elseif type(decl_info) == "table" and decl_info.is_ptr then
				translated_func_access = decl_info.ptr_name .. "->get()"
			else
				translated_func_access = decl_info.cpp_name or sanitize_cpp_identifier(func_node[3])
			end
		elseif func_node[3] == "insert" and ctx:is_declared("table") then
			local func_cache_var = ctx:get_string_cache(func_node[3])
			translated_func_access = "_G->get(" .. func_cache_var .. ")"
		else
			local func_cache_var = ctx:get_string_cache(func_node[3])
			translated_func_access = "_G->get(" .. func_cache_var .. ")"
		end
	else
		if ctx.async_mode and node:meta().resumable_call and func_node[1] == "member_expression" then
			local call_base = translate_node(ctx, func_node[5][1], depth + 1)
			translated_func_access = ctx:async_member_lookup(call_base, func_node[5][2][3])
		else
			translated_func_access = translate_node(ctx, func_node, depth + 1)
		end
	end

	-- A resumable call owns its argument values in the child frame before the
	-- parent can suspend. All result counts share the same small frame-local
	-- buffer, so the common zero-to-four-result path remains allocation-free.
	if ctx.async_mode and node:meta().resumable_call then
		local callable_temp = "async_callable_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValue " .. callable_temp .. " = " .. translated_func_access .. ";\n")
		local yield_candidate = coroutine_member == "yield"
		local args_pointer, args_count = "nullptr", "0"
		if is_vector then
			args_pointer, args_count = args_code .. ".data()", args_code .. ".size()"
		elseif num_args > 0 then
			args_pointer, args_count = "async_args_" .. ctx:get_unique_id(), tostring(num_args)
			ctx:add_statement((yield_candidate and "" or "const ") ..
				"LuaValue " .. args_pointer .. "[] = {" .. args_code .. "};\n")
		end
		ctx:add_statement(ctx:frame_snapshot_code())
		local guarded_call = nil
		if not is_vector and coroutine_member == "resume" and num_args == 2 then
			guarded_call = "try_coroutine_resume(" .. callable_temp .. ", " .. ctx:use_ret_buf() ..
				", " .. args_pointer .. ")"
		elseif not is_vector and coroutine_member == "status" and num_args == 1 then
			guarded_call = "try_coroutine_status(" .. callable_temp .. ", " .. ctx:use_ret_buf() ..
				", " .. args_pointer .. "[0])"
		end
		if yield_candidate then
			ctx.required_runtime_headers["coroutine"] = true
			ctx:add_statement("if (_call_context.continuation_aware && is_coroutine_yield(" .. callable_temp .. ")) {\n")
			ctx:add_statement("co_await LuaYieldAwaiter{" .. args_pointer .. ", " .. args_count .. ", " ..
				ctx:use_ret_buf() .. "};\n} else {\n")
		elseif guarded_call then
			ctx.required_runtime_headers["coroutine"] = true
			ctx:add_statement("if (!" .. guarded_call .. ") {\n")
		end
		ctx:add_statement("_frame_snapshot.push_back(" .. callable_temp .. ");\n")
		if args_pointer ~= "nullptr" then
			ctx:add_statement("for (size_t i = 0; i < " .. args_count .. "; ++i) " ..
				"_frame_snapshot.push_back(" .. args_pointer .. "[i]);\n")
		end
		ctx:add_statement(ctx:use_ret_buf() .. " = co_await lua_call_async(_call_context, " ..
			callable_temp .. ", " .. args_pointer .. ", " .. args_count .. ");\n")
		if yield_candidate or guarded_call then ctx:add_statement("}\n") end
		if opts.discard then return "" end
		if opts.multiret then return ctx:use_ret_buf() end
		local temp_var = "call_res_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValue " .. temp_var .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		return temp_var
	end
	
	-- Direct callable path: call the auto lambda directly without virtual dispatch
	if is_direct_callable then
		local packed = direct_callable_info.packed_return
		local unpack_locally = not ctx.async_mode and opts.multiret and opts.unpack_locally and packed
		if (not opts.multiret or unpack_locally) and not is_vector and direct_callable_info.has_specialized then
			-- Use the specialized lambda for single-return, small arity calls
			local specialized_args = args_code
			local actual_args = arg_list
			if num_args ~= direct_callable_info.arity then
				local evaluated = {}
				for i = 1, num_args do
					local temp = "call_arg_" .. ctx:get_unique_id()
					local tp = numeric_argument_type(ctx, node[5][i + 1]) or "LuaValue"
					ctx:add_statement(tp .. " " .. temp .. " = " .. arg_list[i] .. ";\n")
					evaluated[i] = temp
				end
				actual_args = evaluated
				local adapted = {}
				for i = 1, direct_callable_info.arity do adapted[i] = evaluated[i] or "LuaValue()" end
				specialized_args = table.concat(adapted, ", ")
			end
			local call_expr, numeric_type = specialize_numeric_call(ctx, direct_callable_info, node, actual_args, opts)
			call_expr = call_expr or (direct_callable_info.specialized_name .. "(" .. specialized_args .. ")")
			if unpack_locally then return call_expr, numeric_type or "packed_results" end
			local result_type = numeric_type or (direct_callable_info.native_signature and direct_callable_info.native_signature.return_type) or "LuaValue"
			if packed and not opts.discard then call_expr = "std::move(" .. call_expr .. "[0])" end
			if opts.no_temp then
				return call_expr, result_type
			elseif opts.discard then
				ctx:add_statement(call_expr .. ";\n")
				return ""
			else
				local temp_var = "call_res_" .. ctx:get_unique_id()
				ctx:add_statement(result_type .. " " .. temp_var .. " = " .. call_expr .. ";\n")
				return temp_var, result_type
			end
		else
			-- A recursive lambda receives itself by reference as its first argument.
			local invoke = translated_func_access .. "("
			if direct_callable_info.recursive then invoke = invoke .. translated_func_access .. ", " end
			if is_vector then
				ctx:add_statement(invoke .. args_code .. ".data(), " .. args_code .. ".size(), " .. ctx:use_ret_buf() .. ");\n")
			elseif args_code == "" then
				ctx:add_statement(invoke .. "nullptr, 0, " .. ctx:use_ret_buf() .. ");\n")
			else
				local args_arr = "args_" .. ctx:get_unique_id()
				ctx:add_statement("const LuaValue " .. args_arr .. "[] = {" .. args_code .. "};\n")
				ctx:add_statement(invoke .. args_arr .. ", " .. num_args .. ", " .. ctx:use_ret_buf() .. ");\n")
			end
			
			if opts.discard then
				return ""
			elseif opts.multiret then
				return ctx:use_ret_buf()
			else
				local temp_var = "call_res_" .. ctx:get_unique_id()
				ctx:add_statement("LuaValue " .. temp_var .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
				return temp_var
			end
		end
	end
	
	if not opts.multiret and not is_vector and num_args <= 3 then
		local call_expr
		if not opts.discard and num_args == 1 and coroutine_member == "status" then
			ctx.required_runtime_headers["coroutine"] = true
			call_expr = "lua_coroutine_status(" .. translated_func_access .. ", " .. args_code .. ")"
		elseif is_known_local then
			call_expr = "get_callable(" .. translated_func_access .. ")->call" .. num_args .. "(" .. args_code .. ")"
		else
			call_expr = "lua_call" .. num_args .. "(" .. translated_func_access .. (args_code ~= "" and (", " .. args_code) or "") .. ")"
		end
		
		if opts.no_temp then
			return call_expr, "LuaValue"
		elseif opts.discard then
			if is_known_local then
				ctx:add_statement("get_callable(" .. translated_func_access .. ")->call" .. num_args .. "_discard(" .. args_code .. ");\n")
			else
				ctx:add_statement("lua_call" .. num_args .. "_discard(" .. translated_func_access .. (args_code ~= "" and (", " .. args_code) or "") .. ");\n")
			end
			return ""
		else
			local temp_var = "call_res_" .. ctx:get_unique_id()
			ctx:add_statement("LuaValue " .. temp_var .. " = " .. call_expr .. ";\n")
			return temp_var
		end
	elseif not is_vector and num_args == 2 and coroutine_member == "resume" then
		ctx.required_runtime_headers["coroutine"] = true
		ctx:add_statement("lua_coroutine_resume(" .. translated_func_access .. ", " ..
			ctx:use_ret_buf() .. ", " .. args_code .. ");\n")
	elseif is_vector then
		if is_known_local then
			ctx:add_statement("get_callable(" .. translated_func_access .. ")->call(" .. args_code .. ".data(), " .. args_code .. ".size(), " .. ctx:use_ret_buf() .. ");\n")
		else
			ctx:add_statement("call_lua_value(" .. translated_func_access .. ", " .. args_code .. ".data(), " .. args_code .. ".size(), " .. ctx:use_ret_buf() .. ");\n")
		end
	else
		if args_code == "" then
			if is_known_local then
				ctx:add_statement("get_callable(" .. translated_func_access .. ")->call(nullptr, 0, " .. ctx:use_ret_buf() .. ");\n")
			else
				ctx:add_statement("call_lua_value(" .. translated_func_access .. ", nullptr, 0, " .. ctx:use_ret_buf() .. ");\n")
			end
		else
			if is_known_local then
				local args_arr = "args_" .. ctx:get_unique_id()
				ctx:add_statement("const LuaValue " .. args_arr .. "[] = {" .. args_code .. "};\n")
				ctx:add_statement("get_callable(" .. translated_func_access .. ")->call(" .. args_arr .. ", " .. num_args .. ", " .. ctx:use_ret_buf() .. ");\n")
			else
				ctx:add_statement("call_lua_value(" .. translated_func_access .. ", " .. ctx:use_ret_buf() .. ", " .. args_code .. ");\n")
			end
		end
	end
	
	if opts.discard then
		return ""
	elseif opts.multiret then
		return ctx:use_ret_buf()
	else
		local temp_var = "call_res_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValue " .. temp_var .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		return temp_var
	end
end)

local MethodCallHandlers = {}

MethodCallHandlers["match"] = function(ctx, node, base_node, depth, opts) return handle_string_method("match", ctx, node, base_node, depth, opts) end
MethodCallHandlers["find"] = function(ctx, node, base_node, depth, opts) return handle_string_method("find", ctx, node, base_node, depth, opts) end
MethodCallHandlers["gsub"] = function(ctx, node, base_node, depth, opts) return handle_string_method("gsub", ctx, node, base_node, depth, opts) end

StringMethodHandlers["byte"] = function(ctx, node, base_node, depth, opts) return MethodCallHandlers["byte"](ctx, node, base_node, depth, opts) end
StringMethodHandlers["sub"] = function(ctx, node, base_node, depth, opts) return MethodCallHandlers["sub"](ctx, node, base_node, depth, opts) end

MethodCallHandlers["byte"] = function(ctx, node, base_node, depth, opts)
	local arg1 = node[5][3]
	local arg2 = node[5][4]
	local arg3 = node[5][5]
	
	if not arg1 then
		local base_code = translate_node(ctx, base_node, depth + 1)
		if opts.discard then return "lua_string_byte_at_raw(" .. base_code .. ", 1LL)" end
		if opts.multiret then
			ctx:add_statement("lua_string_byte(" .. base_code .. ", 1LL, 1LL, " .. ctx:use_ret_buf() .. ");\n")
			return ctx:use_ret_buf()
		else
			return "lua_string_byte_at_raw(" .. base_code .. ", 1LL)"
		end
	elseif arg1 and not arg2 then
		local arg1_code = translate_node(ctx, arg1, depth + 1)
		local base_code = translate_node(ctx, base_node, depth + 1)
		
		if opts.discard then return "lua_string_byte_at_raw(" .. base_code .. ", " .. arg1_code .. ")" end
		if opts.multiret then
			ctx:add_statement("lua_string_byte(" .. base_code .. ", " .. arg1_code .. ", " .. arg1_code .. ", " .. ctx:use_ret_buf() .. ");\n")
			return ctx:use_ret_buf()
		else
			return "lua_string_byte_at_raw(" .. base_code .. ", " .. arg1_code .. ")"
		end
	elseif arg1 and arg2 and not arg3 then
		if arg1[1] == arg2[1] and arg1[2] == arg2[2] and (arg1[1] == "number" or arg1[1] == "integer") then
			local arg1_code = translate_node(ctx, arg1, depth + 1)
			local base_code = translate_node(ctx, base_node, depth + 1)
			
			if opts.discard then return "lua_string_byte_at_raw(" .. base_code .. ", " .. arg1_code .. ")" end
			if opts.multiret then
				ctx:add_statement("lua_string_byte(" .. base_code .. ", " .. arg1_code .. ", " .. arg1_code .. ", " .. ctx:use_ret_buf() .. ");\n")
				return ctx:use_ret_buf()
			else
				return "lua_string_byte_at_raw(" .. base_code .. ", " .. arg1_code .. ")"
			end
		end
	end
	return nil
end

MethodCallHandlers["insert"] = function(ctx, node, base_node, depth, opts)
	local arg1 = node[5][3]
	local arg2 = node[5][4]
	
	if arg1 and not arg2 then
		local base_code = translate_node(ctx, base_node, depth + 1)
		local value_code = translate_node(ctx, arg1, depth + 1)
		ctx:add_statement("lua_table_insert(" .. base_code .. ", " .. value_code .. ");\n")
		if opts.discard then return "" end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".clear();\n")
			return ctx:use_ret_buf()
		else
			return "std::monostate{}"
		end
	end
	return nil
end

MethodCallHandlers["sub"] = function(ctx, node, base_node, depth, opts)
	local arg1 = node[5][3]
	local arg2 = node[5][4]
	local arg3 = node[5][5]
	
	if arg1 and arg2 and not arg3 then
		if arg1[1] == arg2[1] and arg1[2] == arg2[2] and (arg1[1] == "number" or arg1[1] == "integer") then
			local arg1_code = translate_node(ctx, arg1, depth + 1)
			local base_code = translate_node(ctx, base_node, depth + 1)
			
			if opts.discard then return "lua_string_char_at(" .. base_code .. ", " .. arg1_code .. ")" end
			if opts.multiret then
				ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(lua_string_char_at(" .. base_code .. ", " .. arg1_code .. "));\n")
				return ctx:use_ret_buf()
			else
				return "lua_string_char_at(" .. base_code .. ", " .. arg1_code .. ")"
			end
		end

		local arg1_code = translate_node(ctx, arg1, depth + 1)
		local arg2_code = translate_node(ctx, arg2, depth + 1)
		local base_code = translate_node(ctx, base_node, depth + 1)
		if opts.discard then
			return "lua_string_sub(" .. base_code .. ", static_cast<long long>(get_double(" .. arg1_code .. ")), static_cast<long long>(get_double(" .. arg2_code .. ")))"
		elseif not opts.multiret then
			return "lua_string_sub(" .. base_code .. ", static_cast<long long>(get_double(" .. arg1_code .. ")), static_cast<long long>(get_double(" .. arg2_code .. ")))"
		end
	elseif arg1 and not arg2 then
		local arg1_code = translate_node(ctx, arg1, depth + 1)
		local base_code = translate_node(ctx, base_node, depth + 1)
		if opts.discard then
			return "lua_string_sub(" .. base_code .. ", static_cast<long long>(get_double(" .. arg1_code .. ")), -1)"
		elseif not opts.multiret then
			return "lua_string_sub(" .. base_code .. ", static_cast<long long>(get_double(" .. arg1_code .. ")), -1)"
		end
	end
	return nil
end

register_handler("method_call_expression", function(ctx, node, depth, opts)
	local base_node = node[5][1]
	local method_node = node[5][2]
	local method_name = method_node[3]
	
	local handler = MethodCallHandlers[method_name]
	if handler then
		local res = handler(ctx, node, base_node, depth, opts)
		if res then return res end
	end
	
	-- A local receiver does not prove that its method is a plain function: Lua
	-- permits callable tables through __call, so method dispatch stays generic.
	local is_known_local_base = false
	
	local base_code = translate_node(ctx, base_node, depth + 1)
	-- An immutable local already owns the receiver for the whole call.
	-- Snapshot expressions and rebindable locals before evaluating arguments.
	local receiver = base_node[1] == "identifier" and ctx:is_declared(base_node[3])
	if ctx.async_mode or not receiver or receiver.is_ptr or ctx:is_reassigned(base_node[3]) then
		local base_temp = "_mb" .. ctx:get_unique_id()
		ctx:add_statement("auto " .. base_temp .. " = " .. base_code .. ";\n")
		base_code = base_temp
	end
	local args_code, is_vector, num_args = build_args_code(ctx, node, 3, depth, base_code)
	if ctx.async_mode and node:meta().resumable_call then
		local callable_temp = ctx:async_member_lookup(base_code, method_name)
		ctx:add_statement(ctx:frame_snapshot_code())
		ctx:add_statement("_frame_snapshot.push_back(" .. callable_temp .. ");\n")
		if is_vector then
			ctx:add_statement("for (const auto& _root : " .. args_code .. ") _frame_snapshot.push_back(_root);\n")
			ctx:add_statement(ctx:use_ret_buf() .. " = co_await lua_call_async(_call_context, " ..
				callable_temp .. ", " .. args_code .. ".data(), " .. args_code .. ".size());\n")
		elseif args_code == "" then
			ctx:add_statement(ctx:use_ret_buf() .. " = co_await lua_call_async(_call_context, " ..
				callable_temp .. ", nullptr, 0);\n")
		else
			local args_arr = "async_method_args_" .. ctx:get_unique_id()
			ctx:add_statement("const LuaValue " .. args_arr .. "[] = {" .. args_code .. "};\n")
			ctx:add_statement("for (const auto& _root : " .. args_arr .. ") _frame_snapshot.push_back(_root);\n")
			ctx:add_statement(ctx:use_ret_buf() .. " = co_await lua_call_async(_call_context, " ..
				callable_temp .. ", " .. args_arr .. ", " .. num_args .. ");\n")
		end
		if opts.discard then return "" end
		if opts.multiret then return ctx:use_ret_buf() end
		local temp_var = "mcall_res_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValue " .. temp_var .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		return temp_var
	end

	local method_cache = ctx:get_member_access_cache(method_name)
	local method_lookup = method_cache .. ".get(" .. base_code .. ")"
	
	if not opts.multiret and not is_vector and num_args <= 3 then
		local call_expr
		if is_known_local_base then
			call_expr = "get_callable(" .. method_lookup .. ")->call" .. num_args .. "(" .. args_code .. ")"
		else
			call_expr = "lua_call" .. num_args .. "(" .. method_lookup .. (args_code ~= "" and (", " .. args_code) or "") .. ")"
		end
		
		if opts.no_temp then
			return call_expr, "LuaValue"
		elseif opts.discard then
			if is_known_local_base then
				ctx:add_statement("get_callable(" .. method_lookup .. ")->call" .. num_args .. "_discard(" .. args_code .. ");\n")
			else
				ctx:add_statement("lua_call" .. num_args .. "_discard(" .. method_lookup .. (args_code ~= "" and (", " .. args_code) or "") .. ");\n")
			end
			return ""
		else
			local temp_var = "mcall_res_" .. ctx:get_unique_id()
			ctx:add_statement("LuaValue " .. temp_var .. " = " .. call_expr .. ";\n")
			return temp_var
		end
	elseif is_vector then
		if is_known_local_base then
			ctx:add_statement("get_callable(" .. method_lookup .. ")->call(" .. args_code .. ".data(), " .. args_code .. ".size(), " .. ctx:use_ret_buf() .. ");\n")
		else
			ctx:add_statement("call_lua_value(" .. method_lookup .. ", " .. args_code .. ".data(), " .. args_code .. ".size(), " .. ctx:use_ret_buf() .. ");\n")
		end
	else
		if is_known_local_base then
			local args_arr = "args_" .. ctx:get_unique_id()
			ctx:add_statement("const LuaValue " .. args_arr .. "[] = {" .. args_code .. "};\n")
			ctx:add_statement("get_callable(" .. method_lookup .. ")->call(" .. args_arr .. ", " .. num_args .. ", " .. ctx:use_ret_buf() .. ");\n")
		else
			ctx:add_statement("call_lua_value(" .. method_lookup .. ", " .. ctx:use_ret_buf() .. ", " .. args_code .. ");\n")
		end
	end
	
	if opts.discard then
		return ""
	elseif opts.multiret then
		return ctx:use_ret_buf()
	else
		local temp_var = "mcall_res_" .. ctx:get_unique_id()
		ctx:add_statement("LuaValue " .. temp_var .. " = get_return_value(" .. ctx:use_ret_buf() .. ", 0);\n")
		return temp_var
	end
end)

--------------------------------------------------------------------------------
-- Declaration and Assignment Handlers
--------------------------------------------------------------------------------

register_handler("local_declaration", function(ctx, node, depth, opts)
	local var_list_node = node[5][1]
	local expr_list_node = node[5][2]
	
	local num_vars = #(var_list_node[5] or empty_table)
	local num_exprs = expr_list_node and #(expr_list_node[5] or empty_table) or 0
	
	local cpp_code = ctx:flush_statements()
	
	if num_vars == 1 and num_exprs == 1 then
		local expr_node = expr_list_node[5][1]
		local var_node = var_list_node[5][1]
		local var_name = sanitize_cpp_identifier(var_node[3])

		if opts.direct_function_expression and not BuiltinCallHandlers[var_node[3]] then
			return cpp_code .. ctx:emit_direct_local_function(expr_node, depth, var_node[3], nil, true)
		elseif expr_node[1] == "call_expression" or expr_node[1] == "method_call_expression" then
			local val, tp = translate_typed_node(ctx, expr_node, depth + 1, { multiret = false, no_temp = true })
			local stmts = ctx:flush_statements()
			
			local var_name_lua = var_node[3]
			local cpp_type = ctx:getCppType(var_name_lua, tp)
			
			if cpp_type == "long long" then
				val = ctx:to_long_long(val, tp)
			elseif cpp_type == "double" then
				val = ctx:to_double(val, tp)
			elseif cpp_type == "bool" then
				val = ctx:to_bool(val, tp)
			elseif cpp_type == "std::string_view" then
				val = ctx:to_string_view(val, tp)
			end
			
			cpp_code = cpp_code .. stmts
			cpp_code = cpp_code .. cpp_type .. " " .. var_name .. " = " .. val .. ";\n"
			ctx:declare_variable(var_name_lua, cpp_type)
			cpp_code = cpp_code .. ctx:frame_root_guard_code(var_name_lua)
			return cpp_code
		elseif expr_node[1] == "table_constructor" then
			local val, tp = translate_typed_node(ctx, expr_node, depth + 1)
			local stmts = ctx:flush_statements()
			
			local pattern = "^auto " .. val .. " = (.-);\n$"
			local init_expr = stmts:match(pattern)
			
			if init_expr and not stmts:find(";\n.", 1, true) and ctx.direct_tables and ctx.direct_tables[var_node[3]] then
				local owner_name = var_name .. "_owner_" .. ctx:get_unique_id()
				cpp_code = cpp_code .. "LuaValue " .. owner_name .. " = " .. init_expr .. ";\n"
				cpp_code = cpp_code .. "LuaObject* " .. var_name .. " = get_object(" .. owner_name .. ");\n"
				ctx:declare_variable(var_node[3], "LuaObject*")
				cpp_code = cpp_code .. ctx:frame_root_value_guard_code(owner_name)
				return cpp_code
			elseif init_expr and not stmts:find(";\n.", 1, true) then
				cpp_code = cpp_code .. "LuaValue " .. var_name .. " = " .. init_expr .. ";\n"
				ctx:declare_variable(var_node[3], "LuaValue")
				cpp_code = cpp_code .. ctx:frame_root_guard_code(var_node[3])
				return cpp_code
			else
				cpp_code = cpp_code .. stmts
				cpp_code = cpp_code .. "LuaValue " .. var_name .. " = " .. val .. ";\n"
				ctx:declare_variable(var_node[3], "LuaValue")
				cpp_code = cpp_code .. ctx:frame_root_guard_code(var_node[3])
				return cpp_code
			end
		end
	end
	
	local function_call_results_var, packed_types
	local has_function_call_expr = false
	local first_call_expr_index = -1
	
	for i = 1, num_exprs do
		local expr_node = expr_list_node[5][i]
		if (expr_node[1] == "call_expression" or expr_node[1] == "method_call_expression") and i == num_exprs and num_vars > i then
			has_function_call_expr = true
			first_call_expr_index = i
			break
		end
	end
	
	local init_values = {}
	local init_types = {}
	
	for i = 1, num_exprs do
		local expr_node = expr_list_node[5][i]
		if has_function_call_expr and i == first_call_expr_index then
			local ret_buf, result_type = translate_typed_node(ctx, expr_node, depth + 1,
				{ multiret = true, unpack_locally = true })
			local stmts = ctx:flush_statements()
			cpp_code = cpp_code .. stmts
			if result_type == "packed_results" or type(result_type) == "table" then
				if type(result_type) == "table" then packed_types = result_type end
				function_call_results_var = "packed_results_" .. ctx:get_unique_id()
				cpp_code = cpp_code .. "auto " .. function_call_results_var .. " = " .. ret_buf .. ";\n"
			else
				function_call_results_var = ret_buf
			end
		else
			local val, tp = translate_typed_node(ctx, expr_node, depth + 1)
			local stmts = ctx:flush_statements()
			cpp_code = cpp_code .. stmts
			init_values[i] = val
			init_types[i] = tp
		end
	end
	
	for i = 1, num_vars do
		local var_node = var_list_node[5][i]
		local var_name = sanitize_cpp_identifier(var_node[3])
		local initial_value_code = "std::monostate{}"
		local tp = "LuaValue"
		
		if i < first_call_expr_index or (not has_function_call_expr and i <= num_exprs) then
			initial_value_code = init_values[i]
			tp = init_types[i]
		elseif has_function_call_expr and i >= first_call_expr_index then
			local offset = i - first_call_expr_index
			if packed_types then
				if packed_types[offset + 1] then
					initial_value_code = "std::get<" .. offset .. ">(" .. function_call_results_var .. ")"
					tp = packed_types[offset + 1]
				end
			else
				initial_value_code = "get_return_value(" .. function_call_results_var .. ", " .. offset .. ")"
			end
		end

		local cpp_type = ctx:getCppType(var_node[3], tp)
		if cpp_type == "long long" then
			initial_value_code = ctx:to_long_long(initial_value_code, tp)
		elseif cpp_type == "double" then
			initial_value_code = ctx:to_double(initial_value_code, tp)
		elseif cpp_type == "bool" then
			initial_value_code = ctx:to_bool(initial_value_code, tp)
		elseif cpp_type == "std::string_view" then
			initial_value_code = ctx:to_string_view(initial_value_code, tp)
		end
		
		cpp_code = cpp_code .. cpp_type .. " " .. var_name .. " = " .. initial_value_code .. ";\n"
		-- Keep the normal local for captures and dynamic reads. Arithmetic
		-- can reuse the tuple directly while the binding is unchanged.
		if packed_types and i >= first_call_expr_index and tp ~= "LuaValue" and
			cpp_type == "LuaValue" and not ctx:is_reassigned(var_node[3]) then
			ctx:declare_variable(var_node[3], {cpp_type = cpp_type,
				numeric_result = {code = initial_value_code, tp = tp}})
		else
			ctx:declare_variable(var_node[3], cpp_type)
		end
		cpp_code = cpp_code .. ctx:frame_root_guard_code(var_node[3])
	end
	
	return cpp_code
end)

-- Match one local field read followed by a write to the same field. A
-- literal operand cannot mutate the receiver between the two operations.
local field_updates = { ["+"] = "Add", ["-"] = "Sub", ["*"] = "Mul" }
local function translate_field_update(ctx, target, expr, depth)
	if target[1] ~= "member_expression" or expr[1] ~= "binary_expression" then return end
	local operation = field_updates[expr[2]]
	local left, right = expr[5][1], expr[5][2]
	if not operation or left[1] ~= "member_expression" or right[1] ~= "integer" then return end
	local base, member = target[5][1], target[5][2][3]
	if base[1] ~= "identifier" or not ctx:is_declared(base[3]) or
		left[5][1][1] ~= "identifier" or left[5][1][3] ~= base[3] or left[5][2][3] ~= member then return end
	local receiver = translate_node(ctx, base, depth + 1)
	return ctx:get_member_access_cache(member) .. ".update_integer<LuaObject::Metamethod::" ..
		operation .. ">(" .. receiver .. ", " .. cpp_integer_literal(right[2]) .. ");\n"
end

register_handler("assignment", function(ctx, node, depth)
	local var_list_node = node[5][1]
	local expr_list_node = node[5][2]
	
	local num_vars = #(var_list_node[5] or empty_table)
	local num_exprs = #(expr_list_node[5] or empty_table)
	
	local cpp_code = ctx:flush_statements()
	
	if not ctx.async_mode and num_vars == 1 and num_exprs == 1 then
		local update = translate_field_update(ctx, var_list_node[5][1], expr_list_node[5][1], depth)
		if update then return cpp_code .. update end
	end

	local function_call_results_var = nil
	local has_function_call_expr = false
	local first_call_expr_index = -1
	
	for i = 1, num_exprs do
		local expr_node = expr_list_node[5][i]
		if (expr_node[1] == "call_expression" or expr_node[1] == "method_call_expression") and i == num_exprs and num_vars > i then
			has_function_call_expr = true
			first_call_expr_index = i
			break
		end
	end
	
	local values = {}
	local v_types = {}
	
	for i = 1, num_exprs do
		local expr_node = expr_list_node[5][i]
		if has_function_call_expr and i == first_call_expr_index then
			local ret_buf = translate_node(ctx, expr_node, depth + 1, { multiret = true })
			local stmts = ctx:flush_statements()
			cpp_code = cpp_code .. stmts
			function_call_results_var = ret_buf
		else
			local val, tp = translate_typed_node(ctx, expr_node, depth + 1)
			local stmts = ctx:flush_statements()
			cpp_code = cpp_code .. stmts
			values[i] = val
			v_types[i] = tp
		end
	end
	
	for i = 1, num_vars do
		local var_node = var_list_node[5][i]
		local value_code = "std::monostate{}"
		local tp = "LuaValue"
		
		if i < first_call_expr_index or (not has_function_call_expr and i <= num_exprs) then
			value_code = values[i]
			tp = v_types[i]
		elseif has_function_call_expr and i >= first_call_expr_index then
			local offset = i - first_call_expr_index
			value_code = "get_return_value(" .. function_call_results_var .. ", " .. offset .. ")"
		end
	
		local target_code
		if var_node[1] == "identifier" then
			local var_name = var_node[3]
			local decl = ctx:is_declared(var_name)
			
			if decl then
				local cpp_name = decl.cpp_name or sanitize_cpp_identifier(var_name)
				local cpp_type = decl.cpp_type or "LuaValue"
				
				local final_value = value_code
				if cpp_type == "long long" then
					final_value = ctx:to_long_long(value_code, tp)
				elseif cpp_type == "double" then
					final_value = ctx:to_double(value_code, tp)
				elseif cpp_type == "bool" then
					final_value = ctx:to_bool(value_code, tp)
				elseif cpp_type == "std::string_view" then
					final_value = ctx:to_string_view(value_code, tp)
				end
				
				target_code = cpp_name .. " = " .. final_value .. ";\n"
			else
				target_code = translate_assignment_target(ctx, var_node, value_code, depth)
			end
		else
			target_code = translate_assignment_target(ctx, var_node, value_code, depth)
		end
		
		local stmts = ctx:flush_statements()
		cpp_code = cpp_code .. stmts .. target_code
	end
	
	return cpp_code
end)

--------------------------------------------------------------------------------
-- Function Declaration Handlers
--------------------------------------------------------------------------------

local function copy_name_set(source)
	local copy = {}
	for name, value in pairs(source or empty_table) do copy[name] = value end
	return copy
end

local function collect_captured_names(node, scope, found, shadowed)
	local function collect_block(block, inherited_shadowed)
		local block_shadowed = copy_name_set(inherited_shadowed)
		for _, statement in ipairs(block[5] or empty_table) do
			if statement[1] == "local_declaration" then
				-- Lua initializers are evaluated before the new local bindings enter scope.
				local variables = statement[5][1]
				local expressions = statement[5][2]
				if expressions then collect_captured_names(expressions, scope, found, block_shadowed) end
				for _, variable in ipairs(variables[5] or empty_table) do
					if variable[1] == "identifier" then block_shadowed[variable[3]] = true end
				end
			elseif statement[1] == "function_declaration" and statement:meta().is_local then
				-- A local function's binding is visible in its own body.
				if statement[3] then block_shadowed[statement[3]] = true end
				collect_captured_names(statement, scope, found, block_shadowed)
			else
				collect_captured_names(statement, scope, found, block_shadowed)
			end
		end
		return block_shadowed
	end

	if type(node) ~= "table" then return end
	local tag = node[1]
	if tag == "identifier" then
		if node[3] ~= "_" and scope[node[3]] and not shadowed[node[3]] then found[node[3]] = true end
		return
	elseif tag == "block" or tag == "Root" then
		collect_block(node, shadowed)
		return
	elseif tag == "local_declaration" then
		local expressions = node[5][2]
		if expressions then collect_captured_names(expressions, scope, found, shadowed) end
		return
	elseif tag == "function_declaration" or tag == "function_expression" or tag == "method_declaration" then
		local nested_shadowed = copy_name_set(shadowed)
		if tag == "method_declaration" or node.is_method then nested_shadowed.self = true end
		local params = node[5] and node[5][1]
		for _, param in ipairs(params and params[5] or empty_table) do
			if param[1] == "identifier" then nested_shadowed[param[3]] = true end
		end
		if tag == "function_declaration" and node:meta().is_local and node[3] then
			nested_shadowed[node[3]] = true
		end
		local body = node[5] and node[5][2]
		if body then collect_captured_names(body, scope, found, nested_shadowed) end
		return
	elseif tag == "for_numeric_statement" then
		local children = node[5] or empty_table
		for index = 2, #children - 1 do collect_captured_names(children[index], scope, found, shadowed) end
		local loop_shadowed = copy_name_set(shadowed)
		if children[1] and children[1][3] then loop_shadowed[children[1][3]] = true end
		if children[#children] then collect_captured_names(children[#children], scope, found, loop_shadowed) end
		return
	elseif tag == "for_generic_statement" then
		local children = node[5] or empty_table
		collect_captured_names(children[2], scope, found, shadowed)
		local loop_shadowed = copy_name_set(shadowed)
		for _, variable in ipairs(children[1] and children[1][5] or empty_table) do
			if variable[1] == "identifier" then loop_shadowed[variable[3]] = true end
		end
		collect_captured_names(children[3], scope, found, loop_shadowed)
		return
	elseif tag == "repeat_until_statement" then
		local body = node[5] and node[5][1]
		local condition = node[5] and node[5][2]
		local repeat_shadowed = body and collect_block(body, shadowed) or shadowed
		if condition then collect_captured_names(condition, scope, found, repeat_shadowed) end
		return
	end
	for _, child in ipairs(node[5] or empty_table) do collect_captured_names(child, scope, found, shadowed) end
end

local function copy_declaration_info(info)
	local copy = {}
	for key, value in pairs(info or empty_table) do copy[key] = value end
	-- The original result tuple belongs to the enclosing stack frame.
	copy.numeric_result = nil
	return copy
end

local function translate_function_body(ctx, node, depth, native_signature, stack_capture, packed_return, recursive_name)
	local params_node = node[5][1]
	local body_node = node[5][2]
	local is_resumable = node:meta().resumable and not stack_capture
	local saved_frame_root_names = ctx.frame_root_names
	local saved_collect_frame_roots = ctx.collect_frame_roots
	local outer_scope = ctx:save_scope()
	local captured = {}
	local shadowed = {}
	if node[1] == "method_declaration" or node.is_method then shadowed.self = true end
	for _, param_node in ipairs(params_node[5] or empty_table) do
		if param_node[1] == "identifier" then shadowed[param_node[3]] = true end
	end
	if recursive_name then shadowed[node[3]] = true end
	collect_captured_names(body_node, outer_scope, captured, shadowed)
	local captured_names = {}
	for name in pairs(captured) do captured_names[#captured_names + 1] = name end
	table.sort(captured_names)

	local environment_name = nil
	local environment_owner_name = nil
	local direct_capture_names = {}
	local closure_scope = ctx:save_scope()
	if #captured_names > 0 then
		environment_name = "closure_env_" .. ctx:get_unique_id()
		environment_owner_name = environment_name .. "_owner"
		local initializers = {}
		local environment_index = 0
		local function capture_access(index)
			return "std::get<" .. index .. ">(" .. environment_name ..
				(stack_capture and ")" or "->values)")
		end
		for _, name in ipairs(captured_names) do
			local declaration = outer_scope[name]
			local cpp_name = declaration.cpp_name or sanitize_cpp_identifier(name)
			local initial = cpp_name
			if declaration.is_direct_callable then
				direct_capture_names[#direct_capture_names + 1] = cpp_name
				-- Both entry points are defined before a non-recursive direct
				-- local enters scope. Keep the adapter for expanding calls and
				-- share the same environment owner for both captured lambdas.
				local mapped = copy_declaration_info(declaration)
				if declaration.has_specialized and declaration.simple_returns then
					direct_capture_names[#direct_capture_names + 1] = declaration.specialized_name
				else
					mapped.has_specialized = false
					mapped.specialized_name = nil
				end
				if declaration.environment_owner then
					initializers[#initializers + 1] = declaration.environment_owner
					mapped.environment_owner = capture_access(environment_index)
					environment_index = environment_index + 1
				end
				closure_scope[name] = mapped
			elseif declaration.is_ptr then
				initial = declaration.ptr_name
				initializers[#initializers + 1] = initial
				local mapped = copy_declaration_info(declaration)
				local access = capture_access(environment_index)
				mapped.cpp_name = access
				mapped.ptr_name = access
				closure_scope[name] = mapped
				environment_index = environment_index + 1
			else
				initializers[#initializers + 1] = initial
				local mapped = copy_declaration_info(declaration)
				local access = capture_access(environment_index)
				mapped.cpp_name = access
				closure_scope[name] = mapped
				environment_index = environment_index + 1
			end
		end
		if #initializers > 0 and stack_capture then
			-- These calls cannot outlive their enclosing scope. The bindings
			-- and any transitive closure owners remain live until the last call.
			ctx:add_statement("auto " .. environment_name .. " = std::tie(" ..
				table.concat(initializers, ", ") .. ");\n")
			environment_owner_name = nil
		elseif #initializers > 0 then
			ctx:add_statement("auto " .. environment_owner_name .. " = make_lua_closure_environment(" ..
				table.concat(initializers, ", ") .. ");\n" ..
				"auto* " .. environment_name .. " = " .. environment_owner_name .. ".get();\n")
		else
			environment_name = nil
			environment_owner_name = nil
		end
	end

	if recursive_name then
		closure_scope[node[3]] = { is_direct_callable = true, recursive = true, cpp_name = recursive_name }
	end
	ctx:restore_scope(closure_scope)
	ctx:capture_start()
	
	local prev_param_count = ctx.current_function_fixed_params_count
	ctx.current_function_fixed_params_count = 0
	
	local saved_scope = ctx:save_scope()
	
	local params_extraction = ""
	local params_root_guards = ""
	local param_index_offset = 0
	local param_names = {}
	local function parameter_root_guard(raw_name, cpp_name)
		if not is_resumable or raw_name == "_" then return "" end
		return "    LuaFrameRootRegistration _frame_root_" .. ctx:get_unique_id() ..
			"(_task_promise, " .. cpp_name .. ");\n"
	end
	
	if node[1] == "method_declaration" or node.is_method then
		params_extraction = params_extraction .. "    LuaValue self = n_args > 0 ? args[0] : LuaValue();\n"
		ctx:declare_variable("self")
		params_root_guards = params_root_guards .. parameter_root_guard("self", "self")
		param_index_offset = 1
		table.insert(param_names, "self")
	end
	
	ctx.current_function_fixed_params_count = param_index_offset
	
	for i = 1, #(params_node[5] or empty_table) do
		local param_node = params_node[5][i]
		if param_node[1] == "identifier" then
			local param_raw_name = param_node[3]
			local cpp_name = ctx:declare_variable(param_raw_name) 
			
			local vector_idx = i + param_index_offset - 1
			params_extraction = params_extraction .. "    LuaValue " .. cpp_name ..
				" = n_args > " .. vector_idx .. " ? args[" .. vector_idx .. "] : LuaValue();\n"
			params_root_guards = params_root_guards .. parameter_root_guard(param_raw_name, cpp_name)
			
			table.insert(param_names, param_raw_name)
			ctx.current_function_fixed_params_count = ctx.current_function_fixed_params_count + 1
		end
	end
	
	local params_list = params_node[5] or empty_table
	local num_params = #params_list
	-- Varargs are not fixed parameters. Keep the ABI offset at self plus named
	-- parameters so synchronous compatibility bodies slice `...` at the same
	-- position as their generated coroutine bodies.
	local arity = #param_names
	local has_vararg = false
	if params_node[5] then
		for _, p in ipairs(params_node[5]) do if p[1] == "varargs" then has_vararg = true break end end
	end

	local saved_return_stmt = ctx.current_return_stmt
	local saved_specialized_mode = ctx.specialized_return_mode
	local saved_specialized_return_type = ctx.specialized_return_type
	local saved_packed_return = ctx.packed_return
	local saved_async_mode = ctx.async_mode
	
	local saved_uses_ret_buf = ctx.uses_ret_buf
	ctx.frame_root_names = {}
	for _, name in ipairs(captured_names) do
		if name ~= "_" then ctx.frame_root_names[name] = true end
	end
	for _, name in ipairs(param_names) do
		if name ~= "_" then ctx.frame_root_names[name] = true end
	end
	ctx.collect_frame_roots = is_resumable
	ctx.uses_ret_buf = false
	ctx.async_mode = is_resumable
	ctx.specialized_return_mode = false
	ctx.packed_return = nil
	ctx.current_return_stmt = is_resumable and "co_return out_result;" or "return;"
	local body_code = translate_node(ctx, body_node, depth + 1, { no_braces = true })
	local body_stmts = ctx:capture_end()
	
	local buffer_decl
	if is_resumable then
		buffer_decl = "    LuaSmallResults out_result; LuaSmallResults _func_ret_buf; LuaSmallResults _frame_snapshot;\n" ..
			"    auto& _task_promise = co_await LuaTask::register_roots(_owned_args, out_result, _func_ret_buf, _frame_snapshot);\n"
	elseif recursive_name then
		-- Each recursive call needs independent scratch space. A local buffer
		-- avoids a thread-local lookup and deque access at every level.
		buffer_decl = ctx.uses_ret_buf and "    LuaSmallResults _func_ret_buf;\n" or ""
	else
		buffer_decl = ctx.uses_ret_buf and
			"    LuaRetBufGuard _ret_buf_guard; LuaValueVector& _func_ret_buf = _ret_buf_guard.buf;\n" or ""
	end
	
	local combined_body = body_code .. body_stmts
	local has_terminal_return = combined_body:match("return[^;]*;%s*$")
	
	local capture_values = {}
	if environment_name then
		capture_values[#capture_values + 1] = (stack_capture and "&" or "") .. environment_name
	end
	for _, name in ipairs(direct_capture_names) do capture_values[#capture_values + 1] = name end
	local capture_clause = "[" .. table.concat(capture_values, ", ") .. "]"
	local lambda_signature
	if is_resumable then
		lambda_signature = "(LuaCallContext& _call_context, LuaSmallResults _owned_args) mutable -> LuaTask {\n" ..
			"    const LuaValue* args = _owned_args.data(); size_t n_args = _owned_args.size();\n"
	else
		local self_arg = recursive_name and ("auto& " .. recursive_name .. ", ") or ""
		lambda_signature = "(" .. self_arg .. "const LuaValue* args, size_t n_args, LuaValueVector& out_result) mutable -> void {\n"
	end
	local var_lambda = capture_clause .. lambda_signature .. buffer_decl .. params_extraction ..
		(is_resumable and params_root_guards or "") .. combined_body
	if not has_terminal_return then
		var_lambda = var_lambda .. "\n    out_result.clear();"
		if is_resumable then var_lambda = var_lambda .. " co_return out_result;" end
	end
	var_lambda = var_lambda .. "\n}"

	-- Resumable functions also keep a synchronous compatibility entry. Proven
	-- non-yielding callers use this path without allocating a coroutine frame;
	-- an actual yield through it is rejected by the runtime C-boundary rule.
	local sync_lambda = nil
	if is_resumable then
		local sync_scope = {}
		for key, value in pairs(saved_scope) do sync_scope[key] = value end
		ctx:restore_scope(sync_scope)
		ctx:capture_start()
		if node[1] == "method_declaration" or node.is_method then
			ctx:declare_variable("self")
		end
		for _, param_node in ipairs(params_node[5] or empty_table) do
			if param_node[1] == "identifier" then ctx:declare_variable(param_node[3]) end
		end
		ctx.current_function_fixed_params_count = arity
		ctx.collect_frame_roots = false
		ctx.uses_ret_buf = false
		ctx.collect_frame_roots = false
		ctx.async_mode = false
		ctx.specialized_return_mode = false
		ctx.current_return_stmt = "return;"
		local sync_body_code = translate_node(ctx, body_node, depth + 1, { no_braces = true })
		local sync_body_stmts = ctx:capture_end()
		local sync_combined = sync_body_code .. sync_body_stmts
		local sync_buffer_decl = ctx.uses_ret_buf and
			("    LuaRetBufGuard _ret_buf_guard; LuaValueVector& _func_ret_buf = _ret_buf_guard.buf;\n") or ""
		sync_lambda = capture_clause ..
			"(const LuaValue* args, size_t n_args, LuaValueVector& out_result) mutable -> void {\n" ..
			sync_buffer_decl .. params_extraction .. sync_combined
		if not sync_combined:match("return[^;]*;%s*$") then
			sync_lambda = sync_lambda .. "\n    out_result.clear();"
		end
		sync_lambda = sync_lambda .. "\n}"
	end
	
	local spec_lambda = nil
	if not recursive_name and arity <= 3 and not has_vararg then
		local spec_saved_scope = {}
		for k, v in pairs(saved_scope) do
			spec_saved_scope[k] = v
		end
		ctx:restore_scope(spec_saved_scope)
		ctx:capture_start()
		
		if node[1] == "method_declaration" or node.is_method then
			ctx:declare_variable("self")
		end

		local spec_params_list = ""
		local spec_params_extraction = ""
		for i = 1, arity do
			local p_name = param_names[i]
			local native_type = native_signature and native_signature.params[i]
			if native_type then
				local cpp_p_name = ctx:declare_variable(p_name, native_type)
				spec_params_list = spec_params_list .. (i > 1 and ", " or "") .. native_type .. " " .. cpp_p_name
			else
				local cpp_p_name = ctx:declare_variable(p_name)
				spec_params_list = spec_params_list .. (i > 1 and ", " or "") .. "const LuaValue& __a" .. i
				spec_params_extraction = spec_params_extraction .. "    LuaValue " .. cpp_p_name .. " = __a" .. i .. ";\n"
			end
		end
		
		ctx.uses_ret_buf = false
		ctx.specialized_return_mode = true
		ctx.packed_return = packed_return
		ctx.specialized_return_type = native_signature and native_signature.return_type or "LuaValue"
		ctx.current_return_stmt = "return LuaValue();"
		
		local spec_body_code = translate_node(ctx, body_node, depth + 1, { no_braces = true })
		local spec_body_stmts = ctx:capture_end()
		local spec_combined = spec_body_code .. spec_body_stmts
		
		local spec_buffer_decl = ctx.uses_ret_buf and ("    LuaRetBufGuard _ret_buf_guard; LuaValueVector& _func_ret_buf = _ret_buf_guard.buf;\n") or ""
		
		local terminal_return = ""
		if not packed_return and not spec_combined:match("return%s+[^;]+;%s*$") then
			terminal_return = "\n    return LuaValue(std::monostate{});\n"
		end
		
		local spec_return_type = packed_return and ("std::array<LuaValue, " .. packed_return .. ">") or
			(native_signature and native_signature.return_type or "LuaValue")
		spec_lambda = capture_clause .. "(" .. spec_params_list .. ") mutable -> " .. spec_return_type .. " {\n" ..
					spec_buffer_decl .. spec_params_extraction ..
					spec_combined .. 
					terminal_return .. "}"
	end

	ctx.uses_ret_buf = saved_uses_ret_buf
	ctx.specialized_return_mode = saved_specialized_mode
	ctx.specialized_return_type = saved_specialized_return_type
	ctx.packed_return = saved_packed_return
	ctx.async_mode = saved_async_mode
	ctx.frame_root_names = saved_frame_root_names
	ctx.collect_frame_roots = saved_collect_frame_roots
	ctx.current_return_stmt = saved_return_stmt
	ctx:restore_scope(outer_scope)
	ctx.current_function_fixed_params_count = prev_param_count
	
	return var_lambda, spec_lambda, arity, environment_owner_name, sync_lambda
end

register_handler("function_expression", function(ctx, node, depth)
	local var_lambda, spec_lambda, arity, environment_name, sync_lambda = translate_function_body(ctx, node, depth)
	if node:meta().resumable then
		local template = spec_lambda and ("<" .. arity .. ">") or ""
		return "make_lua_generated_async_callable" .. template .. "(" .. var_lambda .. ", " .. sync_lambda ..
			(spec_lambda and (", " .. spec_lambda) or "") ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	elseif spec_lambda then
		return "make_specialized_callable<" .. arity .. ">(" .. var_lambda .. ", " .. spec_lambda ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	else
		return "make_lua_callable(" .. var_lambda ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	end
end)

function TranslatorContext:emit_direct_local_function(node, depth, name, native_signature, stack_capture)
	local ctx = self
	local packed_return, simple_returns
	local body = node[5][2][5] or empty_table
	if #body == 1 and body[1][1] == "return_statement" and body[1][5] and body[1][5][1] then
		local values = body[1][5][1][5] or empty_table
		local count = #values
		if count >= 2 and count <= 4 and not is_multiret(values[count]) and
			not is_table_unpack_call(values[count]) then
			packed_return = count
			native_signature = nil
		end
		if count == 1 or packed_return then simple_returns = values end
	end
	local var_lambda, spec_lambda, arity, environment_name, sync_lambda =
		translate_function_body(ctx, node, depth, native_signature, stack_capture, packed_return)
	local cpp_name = sanitize_cpp_identifier(name)
	if stack_capture then cpp_name = cpp_name .. "_local_" .. ctx:get_unique_id() end
	local spec_name = cpp_name .. "_spec_" .. ctx:get_unique_id()
	local declaration = {
		is_direct_callable = true,
		simple_returns = not native_signature and simple_returns,
		parameters = node[5][1][5] or empty_table,
		has_specialized = spec_lambda ~= nil,
		packed_return = packed_return,
		specialized_name = spec_name,
		native_signature = native_signature,
		arity = arity,
		environment_owner = environment_name,
	}
	ctx:declare_variable(name, declaration)
	declaration.cpp_name = cpp_name
	local result = ctx:flush_statements() .. "auto " .. cpp_name .. " = " .. (sync_lambda or var_lambda) .. ";\n"
	if spec_lambda then
		result = result .. "auto " .. spec_name .. " = " .. spec_lambda .. ";\n"
	end
	return result
end

register_handler("function_declaration", function(ctx, node, depth, opts)
	local ptr_name = nil
	local func_name = node[3]
	local is_local = node:meta().is_local
	-- A conservative resumability mark must not pessimize a synchronous
	-- compatibility body. Non-escaping locals can stay direct there because an
	-- attempted suspension is already a C-boundary error; the generated async
	-- body still materializes a LuaCallable and reaches it through co_await.
	local is_non_escaping = is_local and func_name and not ctx.async_mode and
		not node:meta().requires_async_callable and not node:meta().references_self and
		ctx.non_escaping_functions and ctx.non_escaping_functions[func_name]
	if is_non_escaping then
		local native_signature = ctx.function_signatures and ctx.function_signatures[func_name]
		return ctx:emit_direct_local_function(node, depth, func_name, native_signature, opts.stack_capture)
	end

	if opts and opts.direct_recursion then
		local cpp_name = sanitize_cpp_identifier(func_name) .. "_recursive_" .. ctx:get_unique_id()
		local lambda = translate_function_body(ctx, node, depth, nil, true, nil, cpp_name)
		local info = { is_direct_callable = true, recursive = true }
		ctx:declare_variable(func_name, info)
		info.cpp_name = cpp_name
		return ctx:flush_statements() .. "auto " .. cpp_name .. " = " .. lambda .. ";\n"
	end

	-- Materialized locals need a cell for references to themselves.
	if is_local and func_name and node:meta().references_self then
		ptr_name = func_name .. "_ptr_" .. ctx:get_unique_id()
		local sanitized_var_name = sanitize_cpp_identifier(func_name)
		ctx:declare_variable(sanitized_var_name, { is_ptr = true, ptr_name = ptr_name })
		ctx:add_statement("auto " .. ptr_name .. " = make_lua_intrusive<LuaRecursiveCallCell>();\n")
	end
	
	local var_lambda, spec_lambda, arity, environment_name, sync_lambda = translate_function_body(ctx, node, depth)
	
	local callable_expr
	if node:meta().resumable then
		local template = spec_lambda and ("<" .. arity .. ">") or ""
		callable_expr = "make_lua_generated_async_callable" .. template .. "(" .. var_lambda .. ", " .. sync_lambda ..
			(spec_lambda and (", " .. spec_lambda) or "") ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	elseif spec_lambda then
		callable_expr = "make_specialized_callable<" .. arity .. ">(" .. var_lambda .. ", " .. spec_lambda ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	else
		callable_expr = "make_lua_callable(" .. var_lambda ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	end
	
	if is_local and func_name then
		local var_name = sanitize_cpp_identifier(func_name)
		ctx:declare_variable(func_name)
	end
	
	if node:meta().method_name  ~= nil then
		local prev_stmts = ctx:flush_statements()
		return prev_stmts .. "get_object(" .. sanitize_cpp_identifier(func_name) .. ")->set(\"" .. node:meta().method_name .. "\", " .. callable_expr .. ");\n"
	elseif func_name ~= nil then
		local prev_stmts = ctx:flush_statements()
		if is_local then
			local var_name = sanitize_cpp_identifier(func_name)
			return prev_stmts .. "LuaValue " .. var_name .. " = " .. callable_expr .. ";\n" ..
				ctx:frame_root_guard_code(func_name) ..
				(ptr_name and (ptr_name .. "->callable = " .. var_name .. ";\n") or "")
		else
			return prev_stmts .. "_G->set(\"" .. func_name .. "\", " .. callable_expr .. ");\n"
		end
	else
		return callable_expr
	end
end)

register_handler("method_declaration", function(ctx, node, depth)
	local var_lambda, spec_lambda, arity, environment_name, sync_lambda = translate_function_body(ctx, node, depth)
	local callable_expr
	if node:meta().resumable then
		local template = spec_lambda and ("<" .. arity .. ">") or ""
		callable_expr = "make_lua_generated_async_callable" .. template .. "(" .. var_lambda .. ", " .. sync_lambda ..
			(spec_lambda and (", " .. spec_lambda) or "") ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	elseif spec_lambda then
		callable_expr = "make_specialized_callable<" .. arity .. ">(" .. var_lambda .. ", " .. spec_lambda ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	else
		callable_expr = "make_lua_callable(" .. var_lambda ..
			(environment_name and (", " .. environment_name) or "") .. ")"
	end
	
	local prev_stmts = ctx:flush_statements()
	
	if node:meta().method_name ~= nil then
		return prev_stmts .. "get_object(" .. sanitize_cpp_identifier(node[3]) .. ")->set(\"" .. node:meta().method_name .. "\", " .. callable_expr .. ");\n"
	else
		return prev_stmts .. callable_expr .. "\n"
	end
end)

--------------------------------------------------------------------------------
-- Control Flow Handlers
--------------------------------------------------------------------------------

register_handler("if_statement", function(ctx, node, depth)
	local cpp_code = ctx:flush_statements()
	local open_count = 0
	
	for i, clause in ipairs(node[5] or empty_table) do
		if clause[1] == "if_clause" then
			ctx:capture_start()
			local cond, tp = translate_typed_node(ctx, clause[5][1], depth + 1, { condition = true })
			local pre = ctx:capture_end()
			local body = translate_node(ctx, clause[5][2], depth + 1, { no_braces = true })
			
			local cond_expr = (tp == "bool") and cond or ("is_lua_truthy(" .. cond .. ")")
			if pre ~= "" then
				cpp_code = cpp_code .. "{\n" .. pre .. "if (" .. cond_expr .. ") {\n" .. body .. "}"
				open_count = open_count + 1
			else
				cpp_code = cpp_code .. "if (" .. cond_expr .. ") {\n" .. body .. "}"
			end
		elseif clause[1] == "elseif_clause" then
			ctx:capture_start()
			local cond, tp = translate_typed_node(ctx, clause[5][1], depth + 1, { condition = true })
			local pre = ctx:capture_end()
			local body = translate_node(ctx, clause[5][2], depth + 1, { no_braces = true })
			
			local cond_expr = (tp == "bool") and cond or ("is_lua_truthy(" .. cond .. ")")
			if pre ~= "" then
				cpp_code = cpp_code .. " else {\n" .. pre .. "if (" .. cond_expr .. ") {\n" .. body .. "}"
				open_count = open_count + 1
			else
				cpp_code = cpp_code .. " else if (" .. cond_expr .. ") {\n" .. body .. "}"
			end
		elseif clause[1] == "else_clause" then
			local body = translate_node(ctx, clause[5][1], depth + 1, { no_braces = true })
			cpp_code = cpp_code .. " else {\n" .. body .. "}"
		end
	end
	
	for k=1, open_count do
		cpp_code = cpp_code .. "\n}"
	end
	
	return cpp_code .. "\n"
end)

register_handler("while_statement", function(ctx, node, depth)
	local prev_stmts = ctx:flush_statements()
	
	ctx:capture_start()
	local condition, tp = translate_typed_node(ctx, node[5][1], depth + 1, { condition = true })
	local pre_stmts = ctx:capture_end()
	
	local body = translate_node(ctx, node[5][2], depth + 1, { no_braces = true })
	
	if pre_stmts ~= "" then
		local cond_expr = (tp == "bool") and ("!" .. condition) or ("!is_lua_truthy(" .. condition .. ")")
		return prev_stmts .. "while (true) {\n" .. pre_stmts .. "if (" .. cond_expr .. ") break;\n" .. body .. "}\n"
	else
		local cond_expr = (tp == "bool") and condition or ("is_lua_truthy(" .. condition .. ")")
		return prev_stmts .. "while (" .. cond_expr .. ") {\n" .. body .. "}\n"
	end
end)

register_handler("repeat_until_statement", function(ctx, node, depth)
	local prev_stmts = ctx:flush_statements()
	
	local block_node = node[5][1]
	local condition_node = node[5][2]
	
	local body = translate_node(ctx, block_node, depth + 1, { no_braces = true })
	
	ctx:capture_start()
	local condition, tp = translate_typed_node(ctx, condition_node, depth + 1, { condition = true })
	local pre_stmts = ctx:capture_end()
	
	if pre_stmts ~= "" then
		local cond_expr = (tp == "bool") and condition or ("is_lua_truthy(" .. condition .. ")")
		return prev_stmts .. "do {\n" .. body .. pre_stmts .. "if (" .. cond_expr .. ") break;\n} while (true);\n"
	else
		local cond_expr = (tp == "bool") and ("!" .. condition) or ("!is_lua_truthy(" .. condition .. ")")
		return prev_stmts .. "do {\n" .. body .. "} while (" .. cond_expr .. ");\n"
	end
end)

register_handler("break_statement", function(ctx, node, depth)
	return ctx:flush_statements() .. "break;\n"
end)

register_handler("label_statement", function(ctx, node, depth)
	return ctx:flush_statements() .. node[2] .. ":;\n"
end)

register_handler("goto_statement", function(ctx, node, depth)
	return ctx:flush_statements() .. "goto " .. node[2] .. ";\n"
end)

register_handler("return_statement", function(ctx, node, depth)
	local expr_list_node = node[5] and node[5][1]
	local cpp_code = ctx:flush_statements()
	
	if expr_list_node and #(expr_list_node[5] or empty_table) > 0 then
		if ctx.packed_return then
			local values = {}
			for i, expr in ipairs(expr_list_node[5]) do
				values[i] = translate_node(ctx, expr, depth + 1)
				cpp_code = cpp_code .. ctx:flush_statements()
			end
			return cpp_code .. "return {" .. table.concat(values, ", ") .. "};\n"
		elseif ctx.specialized_return_mode then
			local expr_node = expr_list_node[5][1]
			local val, tp = translate_typed_node(ctx, expr_node, depth + 1)
			local return_type = ctx.specialized_return_type or "LuaValue"
			if return_type == "long long" then val = ctx:to_long_long(val, tp)
			elseif return_type == "double" then val = ctx:to_double(val, tp)
			elseif return_type == "bool" then val = ctx:to_bool(val, tp) end
			local stmts = ctx:flush_statements()
			return cpp_code .. stmts .. "return " .. val .. ";\n"
		else
			local values = {}
			local num_exprs = #expr_list_node[5]
			for i, expr_node in ipairs(expr_list_node[5]) do
				values[i] = translate_node(ctx, expr_node, depth + 1, { multiret = i == num_exprs })
				cpp_code = cpp_code .. ctx:flush_statements()
			end

			local expand_last = values[num_exprs] == RET_BUF_NAME
			if num_exprs == 1 then
				if expand_last then
					cpp_code = cpp_code .. "out_result = std::move(" .. RET_BUF_NAME .. ");\n"
				else
					cpp_code = cpp_code .. "out_result.assign_one(" .. values[1] .. ");\n"
				end
			elseif not expand_last and num_exprs <= 4 then
				cpp_code = cpp_code .. "out_result.assign_inline({" .. table.concat(values, ", ") .. "});\n"
			else
				if expand_last then values[num_exprs] = nil end
				cpp_code = cpp_code .. "out_result.clear();\n"
				for _, value in ipairs(values) do
					cpp_code = cpp_code .. "out_result.push_back(" .. value .. ");\n"
				end
				if expand_last then
					cpp_code = cpp_code .. "out_result.insert(out_result.end(), std::make_move_iterator(" ..
						RET_BUF_NAME .. ".begin()), std::make_move_iterator(" .. RET_BUF_NAME .. ".end()));\n"
				end
			end
		end
	else
		if not ctx.specialized_return_mode then
			cpp_code = cpp_code .. "out_result.clear();\n"
		end
	end
	return cpp_code .. ctx.current_return_stmt .. "\n"
end)

--------------------------------------------------------------------------------
-- For Loop Handlers
--------------------------------------------------------------------------------

register_handler("for_numeric_statement", function(ctx, node, depth)
	local prev_stmts = ctx:flush_statements()
	local saved_scope = ctx:save_scope()
	local saved_frame_roots = ctx:save_frame_roots()
	
	local var_raw_name = node[5][1][3]
	local start_node = node[5][2]
	local end_node = node[5][3]
	
	local step_node = nil
	local body_node = nil
	if #(node[5] or empty_table) == 5 then
		step_node = node[5][4]
		body_node = node[5][5]
	else
		body_node = node[5][4]
	end

	local start_val, start_type = translate_typed_node(ctx, start_node, depth + 1)
	local start_stmts = ctx:flush_statements()
	
	local end_val, end_type = translate_typed_node(ctx, end_node, depth + 1)
	local end_stmts = ctx:flush_statements()
	
	local step_val, step_type = "1LL", "long long"
	if step_node then
		step_val, step_type = translate_typed_node(ctx, step_node, depth + 1)
	end
	local step_stmts = ctx:flush_statements()

	local float_limit = end_type == "double" and start_type == "long long" and step_type == "long long"
	local is_integer_loop = (not step_node or step_node[1] ~= "number") and
		step_type ~= "double" and start_type ~= "double" and (end_type ~= "double" or float_limit)

	local known_step = nil
	if not step_node then 
		known_step = 1 
	elseif step_node[1] == "integer" then 
		known_step = tonumber(step_node[2]) 
	end

	local loop_id = ctx:get_unique_id()
	local stop_var = "limit_" .. loop_id
	local step_var = "step_" .. loop_id
	
	local cpp_type = is_integer_loop and "long long" or "double"
	local var_name = ctx:declare_variable(var_raw_name, cpp_type)

	local start_cpp = is_integer_loop and ctx:to_long_long(start_val, start_type) or ctx:to_double(start_val, start_type)
	local end_cpp = is_integer_loop and ctx:to_long_long(end_val, end_type) or ctx:to_double(end_val, end_type)
	local step_cpp = is_integer_loop and ctx:to_long_long(step_val, step_type) or ctx:to_double(step_val, step_type)

	local cpp_block = "{\n"
	if start_stmts ~= "" then cpp_block = cpp_block .. start_stmts end
	if end_stmts ~= "" then cpp_block = cpp_block .. end_stmts end
	if step_stmts ~= "" then cpp_block = cpp_block .. step_stmts end
	
	if float_limit then
		local raw_limit = "raw_limit_" .. loop_id
		cpp_block = cpp_block .. "    const double " .. raw_limit .. " = " .. end_val .. ";\n" ..
			"    const long long " .. step_var .. " = " .. step_cpp .. ";\n" ..
			"    if (const auto " .. stop_var .. " = lua_integer_for_limit(" .. raw_limit .. ", " .. step_var .. ")) {\n"
		stop_var = "*" .. stop_var
	else
		cpp_block = cpp_block .. "    const " .. cpp_type .. " " .. stop_var .. " = " .. end_cpp .. ";\n"
		cpp_block = cpp_block .. "    const " .. cpp_type .. " " .. step_var .. " = " .. step_cpp .. ";\n"
	end

	local comparison = ""
	if known_step then
		if known_step > 0 then
			comparison = var_name .. " <= " .. stop_var
		else
			comparison = var_name .. " >= " .. stop_var
		end
	else
		comparison = "(" .. step_var .. " >= 0 ? " .. var_name .. " <= " .. stop_var .. " : " .. var_name .. " >= " .. stop_var .. ")"
	end
	
	cpp_block = cpp_block .. "    for (" .. cpp_type .. " " .. var_name .. " = " .. start_cpp .. "; " .. comparison .. "; " .. var_name .. " += " .. step_var .. ") {\n"
	
	local inner_body = translate_node(ctx, body_node, depth + 1, { no_braces = true })
	if float_limit then
		-- A saturated limit can include the last representable integer.
		inner_body = inner_body .. "    if (" .. step_var .. " > 0 ? " .. var_name ..
			" > LLONG_MAX - " .. step_var .. " : " .. var_name .. " < LLONG_MIN - " .. step_var .. ") break;\n"
	end
	cpp_block = cpp_block .. inner_body .. "    }\n" .. (float_limit and "    }\n" or "") .. "}\n"
	ctx:restore_scope(saved_scope)
	ctx:restore_frame_roots(saved_frame_roots)
	
	return prev_stmts .. cpp_block
end)

register_handler("for_generic_statement", function(ctx, node, depth)
	local prev_stmts = ctx:flush_statements()
	local saved_scope = ctx:save_scope()
	local saved_frame_roots = ctx:save_frame_roots()
	
	local var_list_node = node[5][1]
	local expr_list_node = node[5][2]
	local body_node = node[5][3]
	local loop_vars = {}
	local loop_var_names = {}
	local function declare_loop_variables()
		for _, var_node in ipairs(var_list_node[5] or empty_table) do
			local cpp_var_name = ctx:declare_variable(var_node[3])
			table.insert(loop_vars, cpp_var_name)
			table.insert(loop_var_names, var_node[3])
		end
	end
	
	local iter_func_var = "iter_func_" .. ctx:get_unique_id()
	local iter_args_var = "iter_args_" .. ctx:get_unique_id()
	local results_var = "iter_results_" .. ctx:get_unique_id()
	local current_vals_var = "current_values_" .. ctx:get_unique_id()
	
	local parts = { prev_stmts, "{\n" }
	
	local is_ipairs = false
	local table_to_iter = nil

	if #(expr_list_node[5] or empty_table) == 1 then
		local call_node = expr_list_node[5][1]
		if call_node[1] == "call_expression" and call_node[5][1][1] == "identifier" then
			local func_name = call_node[5][1][3]
			if func_name == "ipairs" then
				if not ctx.overrides or not ctx.overrides[func_name] then
					is_ipairs = true
				end
			end
		end
	end

	if is_ipairs and #(var_list_node[5] or empty_table) <= 2 then
		local call_node = expr_list_node[5][1]
		table_to_iter = translate_node(ctx, call_node[5][2], depth + 1)
		local stmts = ctx:flush_statements()
		table.insert(parts, stmts)
		declare_loop_variables()
		
		local idx_var = "i_" .. ctx:get_unique_id()
		local t_obj = "t_obj_" .. ctx:get_unique_id()
		table.insert(parts, "auto " .. t_obj .. " = get_object(" .. table_to_iter .. ");\n")
		table.insert(parts, "for (size_t " .. idx_var .. " = 0; " .. idx_var .. " < " .. t_obj .. "->array_part.size(); ++" .. idx_var .. ") {\n")
		if #loop_vars >= 1 then
			table.insert(parts, "    LuaValue " .. loop_vars[1] .. " = static_cast<long long>(" .. idx_var .. " + 1);\n")
			table.insert(parts, "    " .. ctx:frame_root_guard_code(loop_var_names[1]))
		end
		if #loop_vars >= 2 then
			table.insert(parts, "    LuaValue " .. loop_vars[2] .. " = " .. t_obj .. "->array_part[" .. idx_var .. "];\n")
			table.insert(parts, "    " .. ctx:frame_root_guard_code(loop_var_names[2]))
		end
		table.insert(parts, "    if ((" .. (#loop_vars >= 2 and loop_vars[2] or (t_obj .. "->array_part[" .. idx_var .. "]")) .. ").is_nil()) break;\n")
		table.insert(parts, translate_node(ctx, body_node, depth + 1, { no_braces = true }))
		table.insert(parts, "\n}\n}\n")
		ctx:restore_scope(saved_scope)
		ctx:restore_frame_roots(saved_frame_roots)
		return table.concat(parts)
	end

	if #(expr_list_node[5] or empty_table) == 1 and (expr_list_node[5][1][1] == "call_expression" or expr_list_node[5][1][1] == "method_call_expression") then
		local iterator_call_buf = translate_node(ctx, expr_list_node[5][1], depth + 1, { multiret = true })
		local stmts = ctx:flush_statements()
		table.insert(parts, stmts)
		table.insert(parts, "auto&& " .. results_var .. " = " .. iterator_call_buf .. ";\n")
	else
		local iterator_values_code = translate_node(ctx, expr_list_node, depth + 1)
		local stmts = ctx:flush_statements()
		table.insert(parts, stmts)
		table.insert(parts, "LuaValueVector " .. results_var .. " = " .. iterator_values_code .. ";\n")
	end

	declare_loop_variables()
	
	-- Keep state and control in the actual argument array across calls.
	-- The body may reassign its first loop variable, so control owns a copy.
	table.insert(parts, "LuaValue " .. iter_func_var .. " = get_return_value(" .. results_var .. ", 0);\n")
	table.insert(parts, "LuaValue " .. iter_args_var .. "[2] = {get_return_value(" ..
		results_var .. ", 1), get_return_value(" .. results_var .. ", 2)};\n")
	if ctx.async_mode then
		-- The iterator no longer lives in the registered scratch results.
		table.insert(parts, ctx:frame_root_value_guard_code(iter_func_var))
		table.insert(parts, ctx:frame_root_value_guard_code(iter_args_var .. "[0]"))
		table.insert(parts, ctx:frame_root_value_guard_code(iter_args_var .. "[1]"))
	end
	table.insert(parts, "LuaValueVector " .. current_vals_var .. ";\n")
	table.insert(parts, "while (true) {\n")
	table.insert(parts, "    call_lua_value(" .. iter_func_var .. ", " .. iter_args_var .. ", 2, " .. current_vals_var .. ");\n")
	table.insert(parts, "    if (" .. current_vals_var .. ".empty() || " .. current_vals_var .. "[0].is_nil()) break;\n")
	table.insert(parts, "    " .. iter_args_var .. "[1] = " .. current_vals_var .. "[0];\n")
	for i, var_cpp_name in ipairs(loop_vars) do
		table.insert(parts, "    LuaValue " .. var_cpp_name .. " = get_return_value(" ..
			current_vals_var .. ", " .. (i - 1) .. ");\n")
		table.insert(parts, "    " .. ctx:frame_root_guard_code(loop_var_names[i]))
	end
	table.insert(parts, translate_node(ctx, body_node, depth + 1, { no_braces = true }))
	table.insert(parts, "\n}}\n")
	ctx:restore_scope(saved_scope)
	ctx:restore_frame_roots(saved_frame_roots)
	
	return table.concat(parts)
end)

--------------------------------------------------------------------------------
-- CppTranslator Class Methods
--------------------------------------------------------------------------------

local function emit_cache_declarations(ctx)
	local global_parts = {}
	local local_parts = {}

	local sorted_strings = {}
	for s, _ in pairs(ctx.string_literals) do table.insert(sorted_strings, s) end
	table.sort(sorted_strings)
	for _, s in ipairs(sorted_strings) do
		local var = ctx.string_literals[s]
		global_parts[#global_parts + 1] = "static const LuaValue " .. var .. " = std::string_view(\"" .. escape_cpp_string(s) .. "\");\n"
	end

	local sorted_globals = {}
	for name, _ in pairs(ctx.global_identifier_caches) do table.insert(sorted_globals, name) end
	table.sort(sorted_globals)
	for _, name in ipairs(sorted_globals) do
		local var = ctx.global_identifier_caches[name]
		local_parts[#local_parts + 1] = "static const LuaValue " .. var .. " = _G->get_item(\"" .. name .. "\");\n"
	end

	if #ctx.member_access_caches > 0 then
		local initializers = {}
		for i, name in ipairs(ctx.member_access_caches) do
			initializers[i] = "LuaMemberCache(\"" .. escape_cpp_string(name) .. "\")"
		end
		global_parts[#global_parts + 1] = "static thread_local LuaMemberCache _mc[] = {" .. table.concat(initializers, ", ") .. "};\n"
	end

	if #ctx.dynamic_access_caches > 0 then
		global_parts[#global_parts + 1] = "static thread_local LuaAccessCache _ac[" .. #ctx.dynamic_access_caches .. "];\n"
	end

	return table.concat(global_parts), table.concat(local_parts)
end

function CppTranslator:new()
	local instance = setmetatable({}, CppTranslator)
	instance.unique_id_counter = 0
	instance.resumability_enabled = true
	return instance
end

function CppTranslator:set_resumability_enabled(enabled)
	self.resumability_enabled = enabled ~= false
end

function CppTranslator.ast_requires_coroutines(ast)
	local function scan(node, parent, child_index)
		if type(node) ~= "table" then return false end

		-- Named table fields are data, not reads of a Lua variable. This matters
		-- for compiler tables such as `{ coroutine = true }`.
		if node[1] == "identifier" and node[3] == "coroutine" then
			if not (parent and parent[1] == "table_field" and child_index == 1) then
				return true
			end
		end

		-- A non-literal lookup through _G can recover the coroutine library even
		-- when the source never spells its name. Known non-coroutine keys remain
		-- eligible for synchronous generation.
		if node[1] == "table_index_expression" then
			local base = node[5] and node[5][1]
			local key = node[5] and node[5][2]
			if base and base[1] == "identifier" and base[3] == "_G" and
				(not key or key[1] ~= "string" or key[2] == "coroutine") then
				return true
			end
		end

		for index, child in ipairs(node[5] or empty_table) do
			if scan(child, node, index) then return true end
		end
		return false
	end

	return scan(ast, nil, nil)
end

function CppTranslator:get_unique_id()
	self.unique_id_counter = self.unique_id_counter + 1
	return tostring(self.unique_id_counter)
end

--------------------------------------------------------------------------------
-- Analysis: Override Detection
--------------------------------------------------------------------------------

-- Resumability is a property of a complete call path, not merely a function
-- containing the token `yield`. Build a conservative call graph, seed it with
-- direct/aliased yields and operations which can enter user code, then propagate
-- the property to a fixed point. Calls proven to target ordinary builtins or a
-- non-resumable local function retain the existing synchronous ABI.
local function analyze_resumability(ast)
	local functions = {}
	local named_functions = {}
	local function_tags = {
		function_declaration = true,
		function_expression = true,
		method_declaration = true,
	}

	local function collect(node)
		if type(node) ~= "table" then return end
		if function_tags[node[1]] then
			functions[#functions + 1] = node
			if node[3] then named_functions[node[3]] = node end
		end
		for _, child in ipairs(node[5] or empty_table) do collect(child) end
	end
	collect(ast)

	-- These entry points are implemented without calling a Lua value. The
	-- coroutine operations below keep a resumable path for overridden members.
	local safe_identifier_calls = {
		print=true, type=true, tonumber=true, tostring=true, error=true, assert=true,
		setmetatable=true, getmetatable=true, rawget=true, rawset=true, rawequal=true,
		next=true, select=true, collectgarbage=true, require=true, loadfile=true,
		dofile=true, load=true,
	}

	local infos = {}
	for _, fn in ipairs(functions) do
		local info = { node=fn, calls={}, call_nodes={}, aliases={}, resumable=false }
		infos[fn] = info

		local body = fn[5] and fn[5][2]
		local function coroutine_library_member(value)
			return value and value[1] == "member_expression" and value[5] and
				value[5][1] and value[5][1][1] == "identifier" and value[5][1][3] == "coroutine" and
				value[5][2] and value[5][2][3]
		end

		-- First collect simple aliases. Iterate because `local b = a` may precede
		-- or follow another alias within the same function.
		local alias_edges = {}
		local function collect_aliases(node)
			if type(node) ~= "table" then return end
			if node ~= fn and function_tags[node[1]] then return end
			if node[1] == "local_declaration" then
				local variables = node[5] and node[5][1]
				local expressions = node[5] and node[5][2]
				for index, variable in ipairs(variables and variables[5] or empty_table) do
					local value = expressions and expressions[5] and expressions[5][index]
					if variable[1] == "identifier" and value then
						if coroutine_library_member(value) == "yield" then info.aliases[variable[3]] = "yield"
						elseif value[1] == "identifier" then alias_edges[variable[3]] = value[3] end
					end
				end
			elseif node[1] == "assignment_statement" then
				local variables = node[5] and node[5][1]
				local expressions = node[5] and node[5][2]
				for index, variable in ipairs(variables and variables[5] or empty_table) do
					local value = expressions and expressions[5] and expressions[5][index]
					if variable[1] == "identifier" and value then
						if coroutine_library_member(value) == "yield" then info.aliases[variable[3]] = "yield"
						elseif value[1] == "identifier" then alias_edges[variable[3]] = value[3] end
					end
				end
			end
			for _, child in ipairs(node[5] or empty_table) do collect_aliases(child) end
		end
		collect_aliases(body)
		local changed = true
		while changed do
			changed = false
			for alias, source in pairs(alias_edges) do
				local target = info.aliases[source] or (named_functions[source] and source)
				if target and info.aliases[alias] ~= target then info.aliases[alias] = target; changed = true end
			end
		end

		local function scan(node, is_call_callee)
			if type(node) ~= "table" then return end
			if node ~= fn and function_tags[node[1]] then return end
			local tag = node[1]
			if tag == "call_expression" then
				local callee = node[5] and node[5][1]
				local target
				local may_resume = false
				local member = coroutine_library_member(callee)
				if member == "yield" or member == "resume" or member == "status" then
					may_resume = true
				elseif callee and callee[1] == "identifier" then
					local name = callee[3]
					local alias = info.aliases[name]
					if alias == "yield" then may_resume = true
					elseif alias and named_functions[alias] then target = named_functions[alias]
					elseif named_functions[name] then target = named_functions[name]
					elseif not safe_identifier_calls[name] then may_resume = true end
				elseif callee and callee[1] == "member_expression" then
					local base = callee[5] and callee[5][1]
					-- Calls through standard-library tables are native and non-yielding;
					-- an overridden/dynamic table will still be handled conservatively at runtime.
					if not (base and base[1] == "identifier" and lua_global_libraries[base[3]]) then
						may_resume = true
					end
				else
					may_resume = true
				end
				if target then info.calls[#info.calls + 1] = target end
				if may_resume then node:meta().resumable_call = true; info.resumable = true end
				info.call_nodes[#info.call_nodes + 1] = {node=node, target=target}
				for index, child in ipairs(node[5] or empty_table) do scan(child, index == 1) end
				return
			elseif tag == "method_call_expression" then
				node:meta().resumable_call = true
				info.resumable = true
			elseif tag == "binary_expression" then
				local metamethod_operators = {
					["+"]=true, ["-"]=true, ["*"]=true, ["/"]=true, ["//"]=true,
					["%"]=true, ["^"]=true, [".."]=true, ["=="]=true, ["~="]=true,
					["<"]=true, [">"]=true, ["<="]=true, [">="]=true,
				}
				if metamethod_operators[node[2]] then
					node:meta().resumable_operation = true
					info.resumable = true
				end
			elseif tag == "unary_expression" and (node[2] == "-" or node[2] == "#") then
				node:meta().resumable_operation = true
				info.resumable = true
			elseif (tag == "member_expression" or tag == "table_index_expression") and not is_call_callee then
				local base = node[5] and node[5][1]
				local base_name = base and base[1] == "identifier" and base[3]
				local proven_direct = base_name and lua_global_libraries[base_name]
				if not proven_direct then
					node:meta().resumable_access = true
					info.resumable = true
				end
			end
			for _, child in ipairs(node[5] or empty_table) do scan(child, false) end
		end
		scan(body, false)
	end

	local changed = true
	while changed do
		changed = false
		for _, info in pairs(infos) do
			if not info.resumable then
				for _, target in ipairs(info.calls) do
					if infos[target] and infos[target].resumable then
						info.resumable = true
						changed = true
						break
					end
				end
			end
		end
	end

	for fn, info in pairs(infos) do
		fn:meta().resumable = info.resumable
		if info.resumable then
			for _, target in ipairs(info.calls) do
				if target then target:meta().requires_async_callable = true end
			end
		end
		for _, call in ipairs(info.call_nodes) do
			if call.target and infos[call.target] and infos[call.target].resumable then
				call.node:meta().resumable_call = true
			end
		end
	end
end

-- Helper: Check if a subtree contains an identifier with the given name
local function tree_contains_identifier(node, name)
	if not node or type(node) ~= "table" then return false end
	if node[1] == "identifier" and node[3] == name then return true end
	local children = node[5]
	if children then
		for i = 1, #children do
			if tree_contains_identifier(children[i], name) then return true end
		end
	end
	return false
end

local function analyze_overrides(ast, ctx)
	local overrides = { math = false, string = false, os = false }
	local reassigned_vars = {}
	local var_types = {}
	local table_field_types = {}
	local table_field_slots = {}
	-- Record exclusions even for names whose declaration comes later in the tree.
	local unstable_tables = {}
	local escaped_tables = {}
	local call_result_assignments = {}
	local unknown_value_assignments = {}
	ctx.string_counts = {}

	-- Escape analysis state
	local local_functions = {}      -- name -> function_declaration node
	local escaping_functions = {}   -- name -> true
	local call_types = {}
	local recorded_calls = {}

	local function infer_node_type(node, current_var_types)
		if not node then return "LuaValue" end
		local tag = node[1]
		
		if tag == "integer" then return "long long"
		elseif tag == "number" then return "double"
		elseif tag == "boolean" then return "bool"
		elseif tag == "string" then return "std::string_view"
		elseif tag == "table_constructor" then return "LuaObject"
		elseif tag == "function_declaration" then return "LuaObject"
		elseif tag == "member_expression" then
			local base = node[5] and node[5][1]
			local member = node[5] and node[5][2]
			local fields = base and base[1] == "identifier" and table_field_types[base[3]]
			local types = fields and member and fields[member[3]]
			if types then
				local count, only = 0, nil
				for tp, _ in pairs(types) do count = count + 1; only = tp end
				if count == 1 then return only end
			end
			return "LuaValue"
		
		elseif tag == "identifier" then
			local name = node[3]
			if name == "true" or name == "false" then return "bool" end
			if name == "nil" then return "LuaValue" end

			local types = current_var_types[name]
			if types then
				local count = 0
				local last_t
				for t, _ in pairs(types) do
					count = count + 1
					last_t = t
				end
				if count == 1 then return last_t end
			end
			return "LuaValue"
	
		elseif tag == "binary_expression" then
			local op = node[2]
			if op == "==" or op == "~=" or op == "<" or op == ">" or op == "<=" or op == ">=" then
				return "bool"
			end

			local left = infer_node_type(node[5][1], current_var_types)
			local right = infer_node_type(node[5][2], current_var_types)

			if op == "and" or op == "or" then
				if left == right then return left end
				if (left == "long long" or left == "double") and (right == "long long" or right == "double") then
					return "double"
				end
				return "LuaValue"
			end
	
			if (left == "long long" or left == "double") and (right == "long long" or right == "double") then
				if op == "/" or op == "^" then return "double" end
				if left == "double" or right == "double" then return "double" end
				return "long long"
			end
			if op == ".." then return "LuaValue" end
		elseif tag == "unary_expression" then
			local op = node[2]
			if op == "not" then return "bool" end
			if op == "#" then return "long long" end
			if op == "-" or op == "~" then
				return infer_node_type(node[5][1], current_var_types)
			end
		elseif tag == "call_expression" or tag == "method_call_expression" then
			-- Some builtins we can infer
			local func_node = node[5][1]
			if func_node[1] == "member_expression" then
				local base = func_node[5][1]
				local member = func_node[5][2]
				if base[3] == "math" then
					if member[3] == "random" or member[3] == "sin" or member[3] == "cos" or member[3] == "tan" or member[3] == "sqrt" or member[3] == "log" or member[3] == "exp" then
						return "double"
					end
					if member[3] == "abs" or member[3] == "floor" or member[3] == "ceil" then
						return infer_node_type(node[5][2], current_var_types)
					end
				elseif base[3] == "string" then
					if member[3] == "len" or member[3] == "byte" then return "long long" end
					-- Dynamic string operations should return LuaValue for C++ compatibility
					if member[3] == "sub" or member[3] == "format" or member[3] == "char" then return "LuaValue" end
				end
			elseif func_node[1] == "identifier" then
				if func_node[3] == "tonumber" then return "double" end
				if func_node[3] == "tostring" then return "LuaValue" end
				if func_node[3] == "type" then return "std::string_view" end
			end
		end
		
		return "LuaValue"
	end

	-- Helper to mark an identifier as escaping if it's a tracked local function
	local function mark_if_escaping(node)
		if node and node[1] == "identifier" and local_functions[node[3]] then
			escaping_functions[node[3]] = true
		end
	end

	local function record_call(node, current_var_types)
		if not node or recorded_calls[node] or node[1] ~= "call_expression" or not node[5] then return end
		local callee = node[5][1]
		if callee[1] ~= "identifier" or not local_functions[callee[3]] then return end
		recorded_calls[node] = true
		local observed = {}
		for i = 2, #node[5] do observed[i - 1] = infer_node_type(node[5][i], current_var_types) end
		call_types[callee[3]] = call_types[callee[3]] or {}
		table.insert(call_types[callee[3]], observed)
	end

	local function mark_table_use(item, keep_direct)
		if item and item[1] == "identifier" then
			unstable_tables[item[3]] = true
			if not keep_direct then escaped_tables[item[3]] = true end
		end
	end

	local function mark_assignment(item)
		if item[1] == "identifier" then
			mark_table_use(item, false)
		elseif item[5] then
			-- Writing or reading a field invalidates slot assumptions only.
			mark_table_use(item[5][1], true)
		end
	end

	local function scan(node, current_var_types, escapes)
		if not node or type(node) ~= "table" then return end
		
		local tag = node[1]
		if tag == "string" then
			local s = node[2]
			ctx.string_counts[s] = (ctx.string_counts[s] or 0) + 1
		
		elseif tag == "identifier" then
			local name = node[3]
			if escapes then mark_table_use(node, false) end
			if not (name == "true" or name == "false" or name == "nil") then
				ctx.string_counts[name] = (ctx.string_counts[name] or 0) + 1
			end

		elseif tag == "member_expression" or tag == "method_call_expression" then
			local member_node = node[5][2]
			if member_node and member_node[3] then
				local s = member_node[3]
				ctx.string_counts[s] = (ctx.string_counts[s] or 0) + 1
			end
		
		elseif tag == "local_declaration" then
			local var_list = node[5][1][5]
			local expr_list = node[5][2] and node[5][2][5] or {}
			for _, expr in ipairs(expr_list) do
				record_call(expr, current_var_types)
				mark_if_escaping(expr)
			end
			for i, var_node in ipairs(var_list) do
				local name = var_node[3]
				local init = expr_list[i]
				local tp = "LuaValue"
				if i <= #expr_list then
					tp = infer_node_type(expr_list[i], current_var_types)
				end
				if not var_types[name] then var_types[name] = {} end
				var_types[name][tp] = true
				if tp == "LuaValue" and init and init[1] == "call_expression" and init[5][1][1] == "identifier" then
					call_result_assignments[name] = call_result_assignments[name] or {}
					call_result_assignments[name][init[5][1][3]] = true
				elseif tp == "LuaValue" then unknown_value_assignments[name] = true end
				current_var_types[name] = var_types[name]
				if init and init[1] == "table_constructor" then
					table_field_types[name] = table_field_types[name] or {}
					local property_slot = 0
					local fields = init:get_all_children_of_type("table_field")
					for _, field in ipairs(fields) do
						local key, value = field[5][1], field[5][2]
						if value and key[1] == "identifier" then
							local field_type = infer_node_type(value, current_var_types)
							table_field_types[name][key[3]] = table_field_types[name][key[3]] or {}
							table_field_types[name][key[3]][field_type] = true
							if #fields <= 8 then
								table_field_slots[name] = table_field_slots[name] or {}
								table_field_slots[name][key[3]] = property_slot
							end
							property_slot = property_slot + 1
						end
					end
				end
			end
		
		elseif tag == "assignment" then
			local var_list = node[5][1][5]
			local expr_list = node[5][2][5]
			for _, expr in ipairs(expr_list) do
				mark_assignment(expr)
				record_call(expr, current_var_types)
				mark_if_escaping(expr)
			end
			for i, var_node in ipairs(var_list) do
				mark_assignment(var_node)
				if var_node[1] == "member_expression" then
					local base = var_node[5] and var_node[5][1]
					local member = var_node[5] and var_node[5][2]
					if base and base[1] == "identifier" and overrides[base[3]] ~= nil then
						overrides[base[3]] = true
					end
					if base and member and base[1] == "identifier" and table_field_types[base[3]] then
						local field_type = i <= #expr_list and infer_node_type(expr_list[i], current_var_types) or "LuaValue"
						table_field_types[base[3]][member[3]] = table_field_types[base[3]][member[3]] or {}
						table_field_types[base[3]][member[3]][field_type] = true
					end
				end
				if var_node[1] == "identifier" then
					local name = var_node[3]
					reassigned_vars[name] = true
					local tp = "LuaValue"
					if i <= #expr_list then
						tp = infer_node_type(expr_list[i], current_var_types)
					end
					if not var_types[name] then var_types[name] = {} end
					var_types[name][tp] = true
					local assigned = i <= #expr_list and expr_list[i] or nil
					if tp == "LuaValue" and assigned and assigned[1] == "call_expression" and assigned[5][1][1] == "identifier" then
						call_result_assignments[name] = call_result_assignments[name] or {}
						call_result_assignments[name][assigned[5][1][3]] = true
					elseif tp == "LuaValue" then unknown_value_assignments[name] = true end
					current_var_types[name] = var_types[name]
				end
				-- Escape: value assigned to table member/index
				if (var_node[1] == "member_expression" or var_node[1] == "table_index_expression") and i <= #expr_list then
					mark_if_escaping(expr_list[i])
				end
			end
		end
		if tag == "call_expression" then record_call(node, current_var_types) end

		-- Escape: function_declaration tracks local functions
		if tag == "function_declaration" then
			if node[6] and node[6].is_local and node[3] then
				local name = node[3]
				local_functions[name] = node
				-- Recursion is specific to this declaration. Separate scopes may
				-- use the same name for recursive and nonrecursive functions.
				local body = node[5][2]
				if tree_contains_identifier(body, name) then
					local meta = node:meta()
					meta.references_self = true
					meta.direct_recursion_candidate = not meta.resumable and
						not meta.requires_async_callable and only_local_calls(body, name, false)
				end
			end
		end

		-- Escape: call arguments (not callee) that are local function identifiers
		if tag == "call_expression" and node[5] then
			local callee = node[5][1]
			local keep_direct = callee[1] == "identifier" and
				(callee[3] == "setmetatable" or callee[3] == "rawget" or callee[3] == "rawset")
			for i = 2, #node[5] do
				mark_table_use(node[5][i], keep_direct)
				mark_if_escaping(node[5][i])
			end
		end
		if tag == "method_call_expression" and node[5] then
			mark_table_use(node[5][1], false)
			for i = 3, #node[5] do
				mark_if_escaping(node[5][i])
			end
		end

		-- Escape: return statement values
		if tag == "return_statement" and node[5] then
			local expr_list = node[5][1]
			if expr_list and expr_list[5] then
				for _, expr in ipairs(expr_list[5]) do
					mark_if_escaping(expr)
				end
			end
		end

		-- Escape: table field values
		if tag == "table_field" and node[5] then
			local value_node = node[5][2] or node[5][1]
			mark_if_escaping(value_node)
		end

		local children = node[5]
		if children then
			-- All identifiers in these subtrees can refer to escaping tables.
			local child_escapes = escapes or tag == "function_declaration" or
				tag == "function_expression" or tag == "method_declaration" or
				tag == "return_statement" or tag == "table_field"
			for i = 1, #children do
				scan(children[i], current_var_types, child_escapes)
			end
		end
	end

	scan(ast, {}, false)

	local stable_tables = {}
	local direct_tables = {}
	for name in pairs(table_field_types) do
		stable_tables[name] = not unstable_tables[name]
		direct_tables[name] = not escaped_tables[name]
	end

	-- Build non_escaping_functions: local functions that don't escape and aren't self-recursive
	local non_escaping_functions = {}
	for name, func_node in pairs(local_functions) do
		if not escaping_functions[name] and not reassigned_vars[name] and
			not func_node:meta().references_self then
			non_escaping_functions[name] = true
		end
	end

	-- Infer native signatures only for direct local functions whose fixed-arity
	-- call sites agree. A final single-value return keeps the specialization
	-- conservative; every other shape retains the generic LuaValue ABI.
	local native_types = { ["long long"] = true, ["double"] = true, ["bool"] = true }
	local function_signatures = {}
	for name, func_node in pairs(local_functions) do
		local calls = call_types[name]
		local params_node = func_node[5] and func_node[5][1]
		local body_node = func_node[5] and func_node[5][2]
		local params = params_node and params_node[5] or {}
		local body = body_node and body_node[5] or {}
		local final_stmt = body[#body]
		if non_escaping_functions[name] and calls and #calls > 0 and final_stmt and final_stmt[1] == "return_statement" then
			local signature = { params = {} }
			local valid = true
			for i = 1, #params do
				if params[i][1] ~= "identifier" then valid = false break end
				local agreed = calls[1][i]
				if not native_types[agreed] then valid = false break end
				for j = 2, #calls do if calls[j][i] ~= agreed then valid = false break end end
				if not valid then break end
				signature.params[i] = agreed
			end
			for _, call in ipairs(calls) do if #call ~= #params then valid = false break end end

			local expr_list = final_stmt[5] and final_stmt[5][1]
			if not expr_list or #(expr_list[5] or empty_table) ~= 1 then valid = false end
			if valid then
				local env = {}
				for k, v in pairs(var_types) do env[k] = v end
				for i, param in ipairs(params) do env[param[3]] = { [signature.params[i]] = true } end
				signature.return_type = infer_node_type(expr_list[5][1], env)
				if native_types[signature.return_type] then function_signatures[name] = signature end
			end
		end
	end

	for var_name, callees in pairs(call_result_assignments) do
		if not unknown_value_assignments[var_name] then
			local agreed = nil
			for callee, _ in pairs(callees) do
				local signature = function_signatures[callee]
				if not signature or (agreed and agreed ~= signature.return_type) then agreed = false break end
				agreed = signature.return_type
			end
			if agreed and var_types[var_name] then
				var_types[var_name]["LuaValue"] = nil
				var_types[var_name][agreed] = true
			end
		end
	end

	ctx.overrides = overrides
	ctx.reassigned_vars = reassigned_vars
	ctx.var_types = var_types
	ctx.non_escaping_functions = non_escaping_functions
	ctx.function_signatures = function_signatures
	ctx.table_field_types = table_field_types
	ctx.table_field_slots = table_field_slots
	ctx.stable_tables = stable_tables
	ctx.direct_tables = direct_tables
end

--------------------------------------------------------------------------------
-- Math Library Inlining
--------------------------------------------------------------------------------

local MathHandlers = {
	abs = "std::abs", ceil = "std::ceil", floor = "std::floor",
	sin = "std::sin", cos = "std::cos", tan = "std::tan",
	asin = "std::asin", acos = "std::acos", atan = "std::atan",
	exp = "std::exp", log = "std::log", sqrt = "std::sqrt",
	deg = function(arg) return "(" .. arg .. " * 180.0 / 3.14159265358979323846)" end,
	rad = function(arg) return "(" .. arg .. " * 3.14159265358979323846 / 180.0)" end
}

for name, cpp_func in pairs(MathHandlers) do
	BuiltinCallHandlers["math." .. name] = function(ctx, node, depth, opts)
		if ctx.overrides and ctx.overrides.math then return nil end
		
		local call_args = get_call_args(node)
		if #call_args == 1 then
			local arg_code, arg_type = translate_typed_node(ctx, call_args[1], depth + 1)
			local expr
			if type(cpp_func) == "function" then
				expr = cpp_func(ctx:to_double(arg_code, arg_type))
			else
				expr = cpp_func .. "(" .. ctx:to_double(arg_code, arg_type) .. ")"
			end
			
			if opts.discard then return expr end
			if opts.multiret then
				ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
				return ctx:use_ret_buf()
			else
				return expr, "double"
			end
		end
		return nil
	end
end

BuiltinCallHandlers["math.random"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.math then return nil end
	local call_args = get_call_args(node)
	if #call_args == 0 then
		local expr = "(static_cast<double>(std::rand()) / RAND_MAX)"
		
		if opts.discard then return expr end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
			return ctx:use_ret_buf()
		else
			return expr, "double"
		end
	end
	return nil
end

BuiltinCallHandlers["math.max"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.math then return nil end
	local call_args = get_call_args(node)
	if #call_args == 2 then
		local a, at = translate_typed_node(ctx, call_args[1], depth + 1)
		local b, bt = translate_typed_node(ctx, call_args[2], depth + 1)
		local da = ctx:to_double(a, at)
		local db = ctx:to_double(b, bt)
		local expr = "(" .. da .. " > " .. db .. " ? " .. da .. " : " .. db .. ")"
		
		if opts.discard then return expr end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
			return ctx:use_ret_buf()
		else
			return expr, "double"
		end
	end
	return nil
end

BuiltinCallHandlers["math.min"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.math then return nil end
	local call_args = get_call_args(node)
	if #call_args == 2 then
		local a, at = translate_typed_node(ctx, call_args[1], depth + 1)
		local b, bt = translate_typed_node(ctx, call_args[2], depth + 1)
		local da = ctx:to_double(a, at)
		local db = ctx:to_double(b, bt)
		local expr = "(" .. da .. " < " .. db .. " ? " .. da .. " : " .. db .. ")"
		
		if opts.discard then return expr end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
			return ctx:use_ret_buf()
		else
			return expr, "double"
		end
	end
	return nil
end

--------------------------------------------------------------------------------
-- String Library Inlining
--------------------------------------------------------------------------------

BuiltinCallHandlers["string.byte"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.string then return nil end
	local call_args = get_call_args(node)
	if #call_args == 1 then
		local str = translate_node(ctx, call_args[1], depth + 1)
		local expr = "lua_string_byte_at_raw(" .. str .. ", 1)"
		
		if opts.discard then return expr end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".clear();\n")
			ctx:add_statement("{\n    long long _b = " .. expr .. ";\n")
			ctx:add_statement("    if (_b != -1) " .. ctx:use_ret_buf() .. ".push_back(static_cast<double>(_b));\n")
			ctx:add_statement("}\n")
			return ctx:use_ret_buf()
		else
			return "lua_string_byte_at(" .. str .. ", 1)"
		end
	end
	return nil
end

BuiltinCallHandlers["string.len"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.string then return nil end
	local call_args = get_call_args(node)
	if #call_args == 1 then
		local str = translate_node(ctx, call_args[1], depth + 1)
		local expr = "lua_get_length_int(" .. str .. ")"
		
		if opts.discard then return expr end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
			return ctx:use_ret_buf()
		else
			return expr
		end
	end
	return nil
end

BuiltinCallHandlers["string.char"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.string then return nil end
	local call_args = get_call_args(node)
	if #call_args == 1 then
		local arg = translate_node(ctx, call_args[1], depth + 1)
		local expr = "LuaValue(std::string(1, static_cast<char>(get_double(" .. arg .. "))))"
		
		if opts.discard then return expr end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
			return ctx:use_ret_buf()
		else
			return expr
		end
	end
	return nil
end

--------------------------------------------------------------------------------
-- OS Library Inlining
--------------------------------------------------------------------------------

BuiltinCallHandlers["os.clock"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.os then return nil end
	local expr = "(static_cast<double>(std::clock()) / CLOCKS_PER_SEC)"
	if opts.discard then return expr end
	if opts.multiret then
		ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
		return ctx:use_ret_buf()
	else
		return expr
	end
end

BuiltinCallHandlers["os.time"] = function(ctx, node, depth, opts)
	if ctx.overrides and ctx.overrides.os then return nil end
	local call_args = get_call_args(node)
	if #call_args == 0 then
		local expr = "static_cast<long long>(std::time(nullptr))"
		if opts.discard then return expr end
		if opts.multiret then
			ctx:add_statement(ctx:use_ret_buf() .. ".assign_one(" .. expr .. ");\n")
			return ctx:use_ret_buf()
		else
			return expr
		end
	end
	return nil
end

--------------------------------------------------------------------------------
-- Helpers
--------------------------------------------------------------------------------

function CppTranslator:translate_recursive(ast_root, file_name, for_header, current_module_object_name, is_main_script)
	self.unique_id_counter = 0
	local ctx = TranslatorContext:new(self, for_header, current_module_object_name, is_main_script)
	
	if not for_header then
		if self.resumability_enabled then analyze_resumability(ast_root) end
		analyze_overrides(ast_root, ctx)
	end

	local generated_code = translate_node(ctx, ast_root, 0)
	
	local remaining_stmts = ctx:flush_statements()
	generated_code = remaining_stmts .. generated_code
	
	local header = "#include <iostream>\n#include <vector>\n#include <string>\n#include <map>\n#include <memory>\n#include <variant>\n#include <functional>\n#include <cmath>\n#include <ctime>\n#include <cstdlib>\n#include <limits>\n#include \"lua_object.hpp\"\n\n"
	
	local required_modules = {}
	for module_name in pairs(ctx.required_modules) do required_modules[#required_modules + 1] = module_name end
	table.sort(required_modules)
	for _, module_name in ipairs(required_modules) do
		local sanitized_module_name = module_name:gsub("%.", "_")
		header = header .. "#include \"" .. sanitized_module_name .. ".hpp\"\n"
	end
	local runtime_headers = {}
	for library_name in pairs(ctx.required_runtime_headers) do
		runtime_headers[#runtime_headers + 1] = library_name
	end
	table.sort(runtime_headers)
	for _, library_name in ipairs(runtime_headers) do
		header = header .. "#include \"" .. library_name .. ".hpp\"\n"
	end
	if is_main_script then header = header .. "#include \"init.hpp\"\n" end
	
	if is_main_script then
		if for_header then
			return header .. "\n// Main script header\n", ctx
		else
			local global_cache_decls, local_cache_decls = emit_cache_declarations(ctx)
			local buffer_decl = "    LuaValueVector out_result;\n    LuaRetBufGuard _ret_buf_guard; LuaValueVector& _func_ret_buf = _ret_buf_guard.buf;\n"
			local main_function_start = "int main(int argc, char* argv[]) {\n" ..
											"init_G(argc, argv);\n{\n" .. local_cache_decls .. buffer_decl
			local main_function_end = "\n    goto luax_main_exit;\n}\nluax_main_exit:\n    luax_cleanup();\n    return 0;\n}"
			return header .. global_cache_decls .. main_function_start .. generated_code .. main_function_end, ctx
		end
	else
		local namespace_start = "namespace " .. file_name .. " {\n"
		local namespace_end = "\n} // namespace " .. file_name .. "\n"
		
		if for_header then
			local hpp_header = "#ifndef LUAX_" .. string.upper(file_name) .. "_HPP\n#define LUAX_" .. string.upper(file_name) .. "_HPP\n\n#include \"lua_object.hpp\"\n\n"
			local hpp_load_function_declaration = "LuaValueVector load();\n"
			local global_var_extern_declarations = ""
			local global_names = {}
			for var_name in pairs(ctx.module_global_vars) do global_names[#global_names + 1] = var_name end
			table.sort(global_names)
			for _, var_name in ipairs(global_names) do
				global_var_extern_declarations = global_var_extern_declarations .. "extern LuaValue " .. var_name .. ";\n"
			end
			return hpp_header .. global_var_extern_declarations .. namespace_start .. hpp_load_function_declaration .. namespace_end .. "#endif\n", ctx
		else
			local cpp_header = "#include \"" .. file_name .. ".hpp\"\n"
			local global_var_definitions = ""
			local global_names = {}
			for var_name in pairs(ctx.module_global_vars) do global_names[#global_names + 1] = var_name end
			table.sort(global_names)
			for _, var_name in ipairs(global_names) do
				global_var_definitions = global_var_definitions .. "LuaValue " .. var_name .. ";\n"
			end
			
			local module_identifier = ""
			local explicit_return_found = false
			
			for _, child in ipairs(ast_root[5] or empty_table) do
				if child[1] == "local_declaration" and #(child[5] or empty_table) >= 2 and child[5][1][1] == "variable" and child[5][2][1] == "table_constructor" then
					module_identifier = child[5][1][3]
				elseif child[1] == "return_statement" then
					explicit_return_found = true
				end
			end
			
			local load_function_body = generated_code
			
			if not explicit_return_found then
				if module_identifier ~= "" then
					load_function_body = load_function_body .. "    out_result.assign_one(" .. sanitize_cpp_identifier(module_identifier) .. ");\n"
				else
					load_function_body = load_function_body .. "    out_result.assign_one(LuaObject::create());\n"
				end
				load_function_body = load_function_body .. "    return out_result;\n"
			end
			
			local global_cache_decls, local_cache_decls = emit_cache_declarations(ctx)
			local buffer_decl = "    LuaValueVector out_result;\n    LuaRetBufGuard _ret_buf_guard; LuaValueVector& _func_ret_buf = _ret_buf_guard.buf;\n"
			local load_function_definition = "LuaValueVector load() {\n" .. local_cache_decls .. buffer_decl .. load_function_body .. "}\n"
			return header .. cpp_header .. global_cache_decls .. global_var_definitions .. namespace_start .. load_function_definition .. namespace_end, ctx
		end
	end
end

function CppTranslator:generate_hpp_from_context(ctx, file_name, is_main_script)
	local header = "#include <iostream>\n#include <vector>\n#include <string>\n#include <map>\n#include <memory>\n#include <variant>\n#include <functional>\n#include <cmath>\n#include <ctime>\n#include <cstdlib>\n#include <limits>\n#include \"lua_object.hpp\"\n\n"
	
	local required_modules = {}
	for module_name in pairs(ctx.required_modules) do required_modules[#required_modules + 1] = module_name end
	table.sort(required_modules)
	for _, module_name in ipairs(required_modules) do
		local sanitized_module_name = module_name:gsub("%.", "_")
		header = header .. "#include \"" .. sanitized_module_name .. ".hpp\"\n"
	end
	local runtime_headers = {}
	for library_name in pairs(ctx.required_runtime_headers) do
		runtime_headers[#runtime_headers + 1] = library_name
	end
	table.sort(runtime_headers)
	for _, library_name in ipairs(runtime_headers) do
		header = header .. "#include \"" .. library_name .. ".hpp\"\n"
	end
	if is_main_script then header = header .. "#include \"init.hpp\"\n" end

	if is_main_script then
		return header .. "\n// Main script header\n"
	else
		local namespace_start = "namespace " .. file_name .. " {\n"
		local namespace_end = "\n} // namespace " .. file_name .. "\n"
		local hpp_header = "#ifndef LUAX_" .. string.upper(file_name) .. "_HPP\n#define LUAX_" .. string.upper(file_name) .. "_HPP\n\n#include \"lua_object.hpp\"\n\n"
		local hpp_load_function_declaration = "LuaValueVector load();\n"
		local global_var_extern_declarations = ""
		local global_names = {}
		for var_name in pairs(ctx.module_global_vars) do global_names[#global_names + 1] = var_name end
		table.sort(global_names)
		for _, var_name in ipairs(global_names) do
			global_var_extern_declarations = global_var_extern_declarations .. "extern LuaValue " .. var_name .. ";\n"
		end
		return hpp_header .. global_var_extern_declarations .. namespace_start .. hpp_load_function_declaration .. namespace_end .. "#endif\n"
	end
end

return CppTranslator
