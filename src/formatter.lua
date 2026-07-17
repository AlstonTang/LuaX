-- Simple C++ Code Formatter
-- Provides basic formatting for generated C++ code without external dependencies
-- Optimized: uses string.byte() for character inspection to avoid temporary string allocations

local Formatter = {}

-- Pre-computed byte constants
local BYTE_BACKSLASH = 92   -- byte('\\')
local BYTE_DQUOTE    = 34   -- byte('"')
local BYTE_SQUOTE    = 39   -- byte("'")
local BYTE_SEMICOLON = 59   -- byte(';')
local BYTE_LBRACE    = 123  -- byte('{')
local BYTE_RBRACE    = 125  -- byte('}')
local BYTE_SPACE     = 32   -- byte(' ')
local BYTE_TAB       = 9    -- byte('\t')

local byte = string.byte
local sub = string.sub
local concat = table.concat
local rep = string.rep

-- Format C++ code by splitting multi-statement lines and adding proper indentation
function Formatter.format_cpp_code(code)
	local formatted_lines = {}
	local formatted_count = 0
	local indent_level = 0
	local indent_str = "\t"
	
	-- Process lines as they are found instead of first copying the entire input
	-- into a second table. Generated files can contain tens of thousands of lines.
	for line in (code .. "\n"):gmatch("([^\n]*)\n") do
		-- Trim whitespace
		local trimmed = line:match("^%s*(.-)%s*$")
		
		if trimmed ~= "" then
			local trimmed_len = #trimmed
			-- Check if this line contains multiple statements (multiple semicolons)
			local statements = {}
			local statement_count = 0
			local in_string = false
			local in_char = false
			local escape_next = false
			local stmt_start = 1
			local open_braces = 0
			local close_braces = 0
			local leading_close_braces = 0
			local at_statement_start = true
			local trimmed_bytes = { byte(trimmed, 1, trimmed_len) }

			for i = 1, trimmed_len do
				local b = trimmed_bytes[i]
				
				if escape_next then
					escape_next = false
				elseif b == BYTE_BACKSLASH then
					escape_next = true
				elseif b == BYTE_DQUOTE and not in_char then
					in_string = not in_string
				elseif b == BYTE_SQUOTE and not in_string then
					in_char = not in_char
				elseif not in_string and not in_char then
					if b == BYTE_LBRACE then
						open_braces = open_braces + 1
						at_statement_start = false
					elseif b == BYTE_RBRACE then
						close_braces = close_braces + 1
						if at_statement_start then
							leading_close_braces = leading_close_braces + 1
						end
					elseif b ~= BYTE_SPACE and b ~= BYTE_TAB then
						at_statement_start = false
					end

					if b == BYTE_SEMICOLON then
						statement_count = statement_count + 1
						local statement_offset = (statement_count - 1) * 4
						statements[statement_offset + 1] = sub(trimmed, stmt_start, i)
						statements[statement_offset + 2] = open_braces
						statements[statement_offset + 3] = close_braces
						statements[statement_offset + 4] = leading_close_braces
						stmt_start = i + 1
						open_braces = 0
						close_braces = 0
						leading_close_braces = 0
						at_statement_start = true
					end
				end
			end
			
			-- Add any remaining content
			if stmt_start <= trimmed_len then
				local remaining = sub(trimmed, stmt_start)
				if remaining:match("%S") then
					statement_count = statement_count + 1
					local statement_offset = (statement_count - 1) * 4
					statements[statement_offset + 1] = remaining
					statements[statement_offset + 2] = open_braces
					statements[statement_offset + 3] = close_braces
					statements[statement_offset + 4] = leading_close_braces
				end
			end
			
			-- Process each statement
			for statement_index = 1, statement_count do
				local statement_offset = (statement_index - 1) * 4
				local stmt = statements[statement_offset + 1]
				local stmt_trimmed = stmt:match("^%s*(.-)%s*$")
				local statement_leading_close = statements[statement_offset + 4]
				
				indent_level = math.max(0, indent_level - statement_leading_close)
				
				-- Add the formatted statement
				local formatted_stmt = rep(indent_str, indent_level) .. stmt_trimmed
				formatted_count = formatted_count + 1
				formatted_lines[formatted_count] = formatted_stmt
				
				-- Adjust indent level for next line (account for non-leading braces)
				indent_level = math.max(0, indent_level + statements[statement_offset + 2]
					- (statements[statement_offset + 3] - statement_leading_close))
			end
		else
			-- Preserve empty lines
			formatted_count = formatted_count + 1
			formatted_lines[formatted_count] = ""
		end
	end
	
	return concat(formatted_lines, "\n")
end

return Formatter
