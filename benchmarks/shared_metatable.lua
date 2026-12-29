-- Keep the instances live while checking a shared method lookup.
local count = tonumber(arg[1]) or 120000
local methods = { weight = 3 }
local mt = { __index = methods }
local items = {}
local start = os.clock()
for i = 1, count do
    items[i] = setmetatable({i}, mt)
end
local total = 0
for pass = 1, 4 do
    methods.weight = pass
    for i = 1, count do
        local item = items[i]
        total = total + item.weight
    end
end
local elapsed = os.clock() - start
assert(total == count * 10)
print("shared", total, elapsed)
