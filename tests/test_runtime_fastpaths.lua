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

local sparse = setmetatable({10}, {__index = function(_, key) return key + 1 end})
local function read_integer_slots(value) return value[1], value[301] end
local array_value, sparse_value = read_integer_slots(sparse)
check(array_value == 10 and sparse_value == 302, "literal array read with __index fallback")
sparse[301] = 33
array_value, sparse_value = read_integer_slots(sparse)
check(array_value == 10 and sparse_value == 33, "literal integer read from the hash part")

-- A predicted field offset must be rechecked for every new receiver.
local function read_record(row) return row.label end
local first_record = { x = 1, y = 2, label = "last" }
local other_record = { label = "first", x = 2, y = 3 }
local fallback_record = setmetatable({ x = 1 }, { __index = { label = "inherited" } })
for pass = 1, 3 do
    check(read_record(first_record) == "last", "record offset")
    check(read_record({ x = 0, y = 0, label = "next" }) == "next", "same offset on another record")
    check(read_record(other_record) == "first", "reordered record")
    check(read_record(fallback_record) == "inherited", "inherited field after offset hit")
    check(read_record({ label = false }) == false, "inline field after inherited slot")
end
first_record.label = nil
check(read_record(first_record) == nil, "deleted predicted field")
for i = 1, 16 do other_record["extra" .. i] = i end
check(read_record(other_record) == "first", "predicted field promoted to hash")

-- Only non-reentrant tests may inspect an array value without owning it.
local tags = { "item", string.sub("xitem", 2), false, 0 }
local hits = 0
for i = 1, 5 do
    if tags[i] then hits = hits + 1 end
    check((tags[i] == "item") == (i <= 2), "integer slot string comparison")
    check(("item" ~= tags[i]) == (i > 2), "reversed comparison")
end
check(hits == 3, "truth of false, nil, zero and owned strings")
local fill = setmetatable({}, { __index = function(row, index)
    rawset(row, index, "changed")
    return "initial"
end })
check(fill[1] == "initial" and fill[1] ~= "initial", "mutating __index on comparison")
if fill[2] then hits = hits + 1 end
check(hits == 4 and fill[2] == "changed", "mutating __index on truth test")

local function read_key(obj, key) return obj[key] end
local function write_key(obj, key, value) obj[key] = value end
local keyed = {}
write_key(keyed, 400, 8)
write_key(keyed, 400.0, 9)
check(read_key(keyed, 400) == 9 and read_key(keyed, 400.0) == 9, "equivalent numeric keys")
write_key(keyed, "name", 10)
local suffix = "me"
write_key(keyed, "na" .. suffix, 11)
check(read_key(keyed, "name") == 11 and read_key(keyed, "na" .. suffix) == 11, "equal string keys")
write_key(keyed, "name", nil)
check(read_key(keyed, "name") == nil, "cached dynamic key deletion")
check(read_key({name = 12}, "name") == 12, "same key on another table")

local function field(row) return row.x end
local row = { x = 4 }
check(field(row) == 4, "inline property")
row.y = 5
row.x = 6
check(field(row) == 6, "cached property after inline storage migration")

local source = { value = 10 }
local immediate = function(n) return source.value + n end
check(immediate(2) == 12, "local closure call")
source.value = 20
check(immediate(2) == 22, "local closure still sees table writes")

-- The direct-only closure borrows the binding for its enclosing scope.
local current = { value = 7 }
local read_current = function() return current.value end
check(read_current() == 7, "initial local table capture")
current = { value = 9 }
collectgarbage("collect")
check(read_current() == 9, "local closure observes table rebinding")

local escaped = function(n) return source.value + n end
local function invoke_escaped() return escaped(3) end
check(invoke_escaped() == 23, "function used by a nested closure")
local alias = escaped
escaped = function(n) return n end
check(alias(4) == 24 and escaped(4) == 4, "function alias survives reassignment")

local function many_values() return 1, nil, 3, 4, 5, 6 end
local first, second, third = many_values()
check(first == 1 and second == nil and third == 3, "prefix of spilled results")
local function few_values() return 7 end
local only, missing = few_values()
check(only == 7 and missing == nil, "padding a short result list")

local result_state = { evaluations = 0 }
local function counted(value)
    result_state.evaluations = result_state.evaluations + 1
    return value
end
local function fixed_values(value) return value, counted(value + 1), nil end
local scalar = fixed_values(8)
check(scalar == 8 and result_state.evaluations == 1, "scalar call evaluates every return expression")
local fixed_first, fixed_second, fixed_nil, fixed_missing = fixed_values(9)
check(fixed_first == 9 and fixed_second == 10 and fixed_nil == nil and fixed_missing == nil,
    "unpacking a fixed list with nils")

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
local function read_missing(object) return object.missing end
check(read_missing(changing) == 1 and read_missing(changing) == 1, "initial and cached metamethod")
mt.__index = function() return 2 end
check(read_missing(changing) == 2, "mutated metamethod field")
changing.missing = 4
check(read_missing(changing) == 4, "own slot takes precedence over a cached metamethod")
changing.missing = nil
check(read_missing(changing) == 2, "deleting the own slot restores the metamethod")
setmetatable(changing, { __index = function() return 3 end })
check(read_missing(changing) == 3, "metatable replacement")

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

-- The original receiver must survive argument evaluation if it can change.
local function make_receiver(n)
    return { n = n, plus = function(self, x) return self.n + x end }
end
local original_receiver = make_receiver(4)
local replacement_receiver = make_receiver(10)
local function replace_receiver()
    original_receiver = replacement_receiver
    return 1
end
check(original_receiver:plus(replace_receiver()) == 5, "receiver before argument side effects")
check(make_receiver(7):plus(2) == 9, "temporary receiver stays alive")

-- Array loads keep these operands boxed across integer, float and mixed pairs.
local nums = {-7, 3, 2.5, -0.5, -140737488355328, 140737488355327}
check(nums[1] + nums[2] == -4 and nums[1] - nums[2] == -10 and nums[1] * nums[2] == -21,
    "boxed integer arithmetic")
check(nums[3] + nums[4] == 2 and nums[3] - nums[4] == 3 and nums[3] * nums[4] == -1.25,
    "boxed floating-point arithmetic")
check(nums[1] + nums[3] == -4.5 and nums[3] - nums[1] == 9.5 and nums[1] * nums[4] == 3.5,
    "mixed numeric arithmetic")
check(nums[5] + nums[6] == -1 and nums[5] * nums[2] == -422212465065984,
    "sign extension at the boxed integer boundary")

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
