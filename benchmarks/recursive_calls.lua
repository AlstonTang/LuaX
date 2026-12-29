-- Measure type dispatch, recursive calls and closure lifetimes separately.
local count = tonumber(arg[1]) or 100000
local mode = arg[2] or "tree"
local items = {1, "hello", {}, true}
local function tree(depth)
    if depth == 0 then return 1 end
    return tree(depth - 1) + tree(depth - 1)
end

local function walk(value)
    local state = {value}
    local function visit(depth)
        if depth == 0 then return state[1] end
        return visit(depth - 1)
    end
    return visit(4)
end

local total = 0
local start = os.clock()
if mode == "type" then
    for i = 1, count do
        if type(items[(i - 1) % 4 + 1]) == "table" then total = total + 1 end
    end
elseif mode == "tree" then
    for i = 1, count do total = total + tree(5) end
elseif mode == "walk" then
    for i = 1, count do total = total + walk(i) end
    collectgarbage("collect")
else
    error("unknown mode")
end
local elapsed = os.clock() - start
if mode == "type" then
    assert(total == math.floor((count + 1) / 4))
elseif mode == "tree" then
    assert(total == count * 32)
else
    assert(total == count * (count + 1) / 2)
end
print(mode, total, elapsed)
