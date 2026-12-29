-- Generic iteration and a fixed-arity helper called from a nested function.
local count = tonumber(arg[1]) or 100000
local mode = arg[2] or "pairs"
local fields = {}
local keys = {}
for i = 1, 32 do
    keys[i] = "key" .. i
    fields[keys[i]] = { i }
end

local function read(state)
    return state[1][state[2]]
end

local function scan(state, n)
    local sum = 0
    for i = 1, n do
        state[2] = (i - 1) % 32 + 1
        local key = read(state)
        sum = sum + fields[key][1]
    end
    return sum
end

local function weighted(row, factor)
    local function value(i)
        return row[i] * factor
    end
    return value(1) + value(2)
end

local function entries(t)
    local function step(state, k)
        local i = (k or 0) + 1
        if i <= #state then return i, state[i] end
    end
    return step, t, nil
end

local total = 0
local start = os.clock()
if mode == "pairs" then
    for i = 1, count do
        for k, v in pairs(fields) do total = total + v[1] end
    end
elseif mode == "custom" then
    for i = 1, count do
        for k, v in entries(keys) do total = total + fields[v][1] end
    end
elseif mode == "capture" then
    local row = {200, 64}
    for i = 1, count do total = total + weighted(row, 2) end
elseif mode == "helper" then
    total = scan({keys, 1}, count * 32)
else
    error("unknown mode")
end
local elapsed = os.clock() - start
assert(total == count * 528)
print(mode, total, elapsed)
