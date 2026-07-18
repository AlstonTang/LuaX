local count = tonumber(arg[1]) or 200000
local seed = tonumber(arg[2]) or 17
local mode = arg[3] or "mixed"
local selector = (seed % 7) + 1
local checksum = 0

local function direct(a, b) return a * 3 + b end
local function adapted(a, b) return (a or 1) + (b or 2) end
function benchmark_dynamic_one(a, b) return a * 3 + b end
function benchmark_dynamic_two(a, b) return a - b * 2 end
local dynamic_name = (selector % 2 == 0) and "benchmark_dynamic_one" or "benchmark_dynamic_two"
local direct_target = _G[dynamic_name]

local table_value = { hot = selector, method = function(self, n) return self.hot + n end }
for i = 1, 16 do table_value["key" .. i] = i + selector end
local dynamic_key = "key" .. ((selector * 3) % 16 + 1)

local meta_state = { calls = 0 }
local meta = {
    __index = function(_, key) meta_state.calls = meta_state.calls + 1; return #key + selector end,
    __newindex = function(self, key, value) rawset(self, key, value + 1) end,
    __add = function(a, b) meta_state.calls = meta_state.calls + 1; return a.n + b.n end,
}
local missing = setmetatable({}, meta)
local ma = setmetatable({ n = selector }, meta)
local mb = setmetatable({ n = selector + 1 }, meta)

local started = os.clock()
if mode == "calls" then
    for i = 1, count do
        checksum = checksum + direct(i, selector) + direct_target(i, selector)
        checksum = checksum + adapted(i) + adapted(i, selector, i + seed)
    end
elseif mode == "tables" then
    for i = 1, count do
        table_value.hot = table_value.hot + 1
        checksum = checksum + table_value.hot + table_value[dynamic_key]
    end
elseif mode == "methods" then
    for i = 1, count do checksum = checksum + table_value:method(i % 11) end
elseif mode == "metatables" then
    for i = 1, count do checksum = checksum + missing.absent end
else
    for i = 1, count do
        table_value.hot = table_value.hot + 1
        checksum = checksum + direct_target(i, selector) + adapted(i) + adapted(i, selector, i + seed)
        checksum = checksum + table_value.hot + table_value[dynamic_key]
        checksum = checksum + table_value:method(i % 11) + missing.absent + (ma + mb)
    end
end

print(mode, checksum + meta_state.calls, os.clock() - started)
