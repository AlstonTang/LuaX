local count = tonumber(arg[1]) or 10000
local seed = tonumber(arg[2]) or 101
local mode = arg[3] or "yield_round_trip"
local checksum = 0

local started = os.clock()

if mode == "coroutine_create" then
    local suspended = {}
    for i = 1, count do
        suspended[i] = coroutine.create(function() coroutine.yield(i) end)
    end
    checksum = #suspended
elseif mode == "yield_round_trip" then
    local co = coroutine.create(function(value)
        for _ = 1, count do value = coroutine.yield(value + 1) end
        return value
    end)
    local ok, value = coroutine.resume(co, seed)
    checksum = value
    for i = 2, count + 1 do
        ok, value = coroutine.resume(co, value)
        if not ok then error(value) end
        checksum = checksum + value
    end
elseif mode == "nested_coroutines" then
    local outer = coroutine.create(function(value)
        local inner = coroutine.create(function(inner_value)
            for _ = 1, count do inner_value = coroutine.yield(inner_value + 1) end
            return inner_value
        end)
        local ok, current = coroutine.resume(inner, value)
        while coroutine.status(inner) ~= "dead" do
            value = coroutine.yield(current)
            ok, current = coroutine.resume(inner, value)
            if not ok then error(current) end
        end
        return current
    end)
    local ok, value = coroutine.resume(outer, seed)
    checksum = value
    while coroutine.status(outer) ~= "dead" do
        ok, value = coroutine.resume(outer, value)
        if not ok then error(value) end
        checksum = checksum + value
    end
elseif mode == "tables" then
    local value = {hot = seed}
    for i = 1, 16 do value["key" .. i] = seed + i end
    local key = "key" .. ((seed * 3) % 16 + 1)
    for _ = 1, count do
        value.hot = value.hot + 1
        checksum = checksum + value.hot + value[key]
    end
elseif mode == "closures" then
    local function make_closure(captured)
        return function(value) return captured + value end
    end
    local closure = make_closure(seed)
    for i = 1, count do checksum = checksum + closure(i) end
elseif mode == "multi_return" then
    local function values(value) return value, value + 1, value + 2, value + 3 end
    for i = 1, count do
        local a, b, c, d = values(i)
        checksum = checksum + a + b + c + d
    end
elseif mode == "allocations" then
    for i = 1, count do
        local value = {i, i + 1, key = i + seed}
        local closure = function(extra) return value.key + extra end
        checksum = checksum + closure(value[1])
    end
else
    error("unknown benchmark mode: " .. mode)
end

print("BENCH", mode, checksum, os.clock() - started)
