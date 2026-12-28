-- Deterministic streaming formatter for generated C++.

local Formatter = {}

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
			local c = line:byte(first)
			if c ~= SPACE and c ~= TAB and c ~= CR then break end
			first = first + 1
		end
		while last >= first do
			local c = line:byte(last)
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
			local i = first
			while i <= last do
				if block_comment then
					local finish = line:find("*/", i, true)
					if not finish then break end
					block_comment = false
					i = finish + 2
				elseif quote then
					local special = line:find(quote, i)
					if not special then break end
					if line:byte(special) == BACKSLASH then
						i = special + 2
					else
						quote = nil
						i = special + 1
					end
				else
					-- Skip ordinary text in one search. Only whitespace may
					-- separate consecutive closing braces at the start.
					local pos = line:find("[{}\"'/]", i)
					if not pos then break end
					local c = line:byte(pos)
					if c == RBRACE then
						close_braces = close_braces + 1
						if at_statement_start then
							while i < pos do
								local space = line:byte(i)
								if space ~= SPACE and space ~= TAB and space ~= CR then break end
								i = i + 1
							end
							at_statement_start = i == pos
							if at_statement_start then leading_close_braces = leading_close_braces + 1 end
						end
					else
						at_statement_start = false
						if c == SLASH and pos < last then
							local following = line:byte(pos + 1)
							if following == SLASH then break end
							if following == STAR then
								block_comment = true
								pos = pos + 1
							end
						elseif c == DQUOTE then
							quote = '[\\"]'
						elseif c == SQUOTE then
							quote = "[\\']"
						elseif c == LBRACE then
							open_braces = open_braces + 1
						end
					end
					i = pos + 1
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
