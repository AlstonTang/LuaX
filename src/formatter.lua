-- Deterministic streaming formatter for generated C++.

local Formatter = {}

local byte = string.byte
local sub = string.sub
local concat = table.concat
local rep = string.rep

local BACKSLASH, DQUOTE, SQUOTE = 92, 34, 39
local LBRACE, RBRACE = 123, 125
local SLASH, STAR = 47, 42
local SPACE, TAB, CR = 32, 9, 13

function Formatter.format_cpp_code(code)
	local output = {}
	local output_count = 0
	local indent_level = 0
	local block_comment = false

	-- Stream lines instead of materializing line bytes or statement records.
	for line in (code .. "\n"):gmatch("([^\n]*)\n") do
		local first = 1
		local last = #line
		while first <= last do
			local c = byte(line, first)
			if c ~= SPACE and c ~= TAB and c ~= CR then break end
			first = first + 1
		end
		while last >= first do
			local c = byte(line, last)
			if c ~= SPACE and c ~= TAB and c ~= CR then break end
			last = last - 1
		end

		if first > last then
			output_count = output_count + 1
			output[output_count] = ""
		else
			local open_braces = 0
			local close_braces = 0
			local leading_close_braces = 0
			local at_statement_start = true
			local quote = nil
			local escaped = false

			-- Most generated lines contain no lexical delimiter. Let the native
			-- string scanner skip those lines without creating a byte array.
			if block_comment or line:find("[{}\"'/]") then
				local i = first
				while i <= last do
					local c = byte(line, i)
					if block_comment then
						if c == STAR and i < last and byte(line, i + 1) == SLASH then
							block_comment = false
							i = i + 1
						end
					elseif quote then
						if escaped then
							escaped = false
						elseif c == BACKSLASH then
							escaped = true
						elseif c == quote then
							quote = nil
						end
					else
						if c == SLASH and i < last and byte(line, i + 1) == SLASH then
							break
						elseif c == SLASH and i < last and byte(line, i + 1) == STAR then
							block_comment = true
							i = i + 1
							at_statement_start = false
						elseif c == DQUOTE or c == SQUOTE then
							quote = c
							at_statement_start = false
						elseif c == LBRACE then
							open_braces = open_braces + 1
							at_statement_start = false
						elseif c == RBRACE then
							close_braces = close_braces + 1
							if at_statement_start then leading_close_braces = leading_close_braces + 1 end
						elseif c ~= SPACE and c ~= TAB and c ~= CR then
							at_statement_start = false
						end
					end
					i = i + 1
				end
			end

			indent_level = math.max(0, indent_level - leading_close_braces)
			output_count = output_count + 1
			output[output_count] = rep("\t", indent_level) .. sub(line, first, last)
			indent_level = math.max(0, indent_level + open_braces - (close_braces - leading_close_braces))
		end
	end

	return concat(output, "\n")
end

return Formatter
