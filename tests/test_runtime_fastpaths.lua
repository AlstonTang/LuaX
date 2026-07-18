local function check(value, message)
    assert(value, message)
end

-- Own slots remain cached across value changes, but not deletion/reinsertion.
local t = { x = 1 }
check(t.x == 1, "initial own field")
t.x = 2
check(t.x == 2, "own value mutation")
t.x = nil
check(t.x == nil, "own deletion")
t.x = 3
check(t.x == 3, "own reinsertion")

-- Exercise array growth/shrink and the small-table/hash-table transition.
for i = 1, 40 do t[i] = i * 2 end
for i = 40, 10, -1 do t[i] = nil end
for i = 1, 16 do t["k" .. i] = i end
for i = 1, 8 do t["k" .. i] = nil end
check(t[9] == 18 and t.k16 == 16, "array/hash transitions")

local inherited = { answer = 41 }
local indexed = setmetatable({}, { __index = inherited })
check(indexed.answer == 41, "table __index")
inherited.answer = 42
check(indexed.answer == 42, "mutated inherited slot")
inherited.answer = nil
check(indexed.answer == nil, "deleted inherited slot")

local chained = setmetatable({}, { __index = setmetatable({}, { __index = { deep = 7 } }) })
check(chained.deep == 7, "chained __index")

local read_state = { count = 0 }
local functional = setmetatable({}, { __index = function(_, key)
    read_state.count = read_state.count + 1
    return key .. read_state.count
end })
check(functional.a == "a1" and functional.a == "a2" and read_state.count == 2, "functional __index invocation")

local writes = {}
local redirected = setmetatable({}, { __newindex = function(_, key, value)
    writes[key] = value
end })
redirected.a = 11
redirected.a = 12
check(rawget(redirected, "a") == nil and writes.a == 12, "functional __newindex invocation")

local mt = { __index = function() return 1 end }
local changing = setmetatable({}, mt)
check(changing.missing == 1, "initial metamethod")
mt.__index = function() return 2 end
check(changing.missing == 2, "mutated metamethod field")
setmetatable(changing, { __index = function() return 3 end })
check(changing.missing == 3, "metatable replacement")

local call_state = { count = 0 }
local callable_mt = { __call = function(self, value)
    call_state.count = call_state.count + 1
    return self.base + value
end }
local callable = setmetatable({ base = 5 }, callable_mt)
check(callable(2) == 7 and callable(3) == 8 and call_state.count == 2, "callable table")
callable_mt.__call = function(self, value) return self.base * value end
check(callable(4) == 20, "mutated __call")

local methods = { value = 2, add = function(self, n) return self.value + n end }
check(methods:add(3) == 5, "method lookup")
methods.add = function(self, n) return self.value * n end
check(methods:add(3) == 6, "mutated method")

local arithmetic_state = { calls = 0 }
local arithmetic_mt = {
    __add = function(a, b) arithmetic_state.calls = arithmetic_state.calls + 1; return a.n + b.n end,
    __sub = function(a, b) return a.n - b.n end,
    __mul = function(a, b) return a.n * b.n end,
    __div = function(a, b) return a.n / b.n end,
    __idiv = function(a, b) return a.n // b.n end,
    __mod = function(a, b) return a.n % b.n end,
    __pow = function(a, b) return a.n ^ b.n end,
    __unm = function(a) return -a.n end,
    __len = function(a) return a.n + 10 end,
    __concat = function(a, b) return tostring(a.n) .. ":" .. tostring(b.n) end,
    __lt = function(a, b) return a.n < b.n end,
    __le = function(a, b) return a.n <= b.n end,
}
arithmetic_mt.__eq = function(a, b) return a.n == b.n end
local a = setmetatable({ n = 8 }, arithmetic_mt)
local b = setmetatable({ n = 2 }, arithmetic_mt)
check(a + b == 10 and a + b == 10 and arithmetic_state.calls == 2, "__add invoked each time")
check(a - b == 6 and a * b == 16 and a / b == 4, "arithmetic metamethods")
check(a // b == 4 and a % b == 0 and a ^ b == 64 and -a == -8, "remaining arithmetic metamethods")
check(#a == 18 and (b < a) and (b <= a), "length/comparison metamethods")
check((a .. b) == "8:2", "concat metamethod")
check(a == setmetatable({ n = 8 }, arithmetic_mt), "equality metamethod")
check(setmetatable({}, { __eq = function() return true end }) ==
      setmetatable({}, { __eq = function() return false end }), "left equality metamethod")
check(setmetatable({}, {}) == setmetatable({}, { __eq = function() return true end }),
      "right equality metamethod")
arithmetic_mt.__add = function(x, y) return x.n * 100 + y.n end
check(a + b == 802, "mutated arithmetic metamethod")

print("runtime fast-path tests passed")
