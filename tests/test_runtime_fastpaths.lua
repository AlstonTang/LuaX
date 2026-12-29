local function check(value, message)
    assert(value, message)
end

-- Recursive locals can use a stack lambda only when every reference is a call.
local visit_log = {}
local function visit_tree(n, total)
    visit_log[#visit_log + 1] = n
    if n == 0 then return total, #visit_log end
    return visit_tree(n - 1, total + n)
end
local sum, visits = visit_tree(5, 0)
check(sum == 15 and visits == 6 and visit_log[6] == 0, "direct recursive multireturn")

local function recursive_scope()
    local function visit(n)
        if n == 0 then return 0 end
        return visit(n - 1) + 1
    end
    return visit(4)
end
local function other_scope()
    local function visit(n) return n + 1 end
    return visit(4)
end
check(recursive_scope() == 4 and other_scope() == 5, "same local name in different scopes")

local function count_down(n, ...)
    if n == 0 then return ... end
    return count_down(n - 1, ...)
end
local first_vararg, second_vararg, third_vararg = count_down(3, "a", nil, "c")
check(first_vararg == "a" and second_vararg == nil and third_vararg == "c", "recursive varargs")

local function make_recursive(base)
    local function recurse(n)
        if n == 0 then return base end
        return recurse(n - 1) + 1
    end
    return recurse
end
local escaped_recurse = make_recursive(30)
collectgarbage("collect")
check(escaped_recurse(4) == 34, "returned recursive closure")

local function make_nested(base)
    local function step(n)
        if n == 0 then return base end
        return step(n - 1) + n
    end
    return function(n) return step(n) end
end
local nested = make_nested(7)
collectgarbage("collect")
check(nested(3) == 13, "recursive call captured by returned closure")

local original_type = type
check(type(nil) == "nil" and type(false) == "boolean", "nil and boolean type names")
check(type(1) == "number" and type(1.5) == "number", "numeric type names")
check(type("") == "string" and type({}) == "table", "string and table type names")
check(type(print) == "function" and type(escaped_recurse) == "function", "function type names")
local function type_name(value) return type(value) end
check(type_name({}) == "table", "type multireturn")
_G.type = function(value) return "changed" end
check(type(42) == "changed" and original_type(42) == "number", "type override and alias")
_G.type = original_type

-- The iterator state and control stay live independently of the body.
local function check_iterators()
    local function factory()
        local function step(state, key)
            if key == nil then return "start", state, "extra" end
            if key == "start" then return "end", state end
        end
        return step, {17}, nil
    end
    local seen = 0
    for key, state, extra in factory() do
        seen = seen + 1
        check(state[1] == 17 and seen <= 2, "iterator state")
        if seen == 1 then
            check(key == "start" and extra == "extra", "first iterator result")
        else
            check(key == "end" and extra == nil, "iterator nil padding")
        end
        key = "changed"
        state = nil
        collectgarbage("collect")
    end
    check(seen == 2, "separate iterator control")

    local mixed = {10, 20}
    mixed[301] = 30
    mixed[-2] = 40
    mixed.k = 50
    local sum = 0
    for k, v in pairs(mixed) do
        sum = sum + v
        check(sum <= 150, "sparse integer iteration terminates")
    end
    check(sum == 150, "mixed array and hash iteration")
end

check_iterators()

-- A helper that stays in scope can borrow its enclosing bindings. A helper
-- called from a returned function must keep the captured environment alive.
local function check_captures()
    local function update(row)
        local function read(i) return row[i] end
        local before = read(1)
        row = {before + 1}
        return read(1) + before
    end
    check(update({6}) == 13, "direct helper sees rebound parameter")

    local function make_reader(row)
        local function lookup(i, j) return row[i], row[j] end
        return function(i)
            local first = lookup(i)
            local a, b, c = lookup(i, 2)
            return first, a, b, c
        end
    end
    local reader = make_reader({41, 42})
    collectgarbage("collect")
    local first, a, b, c = reader(1)
    check(first == 41 and a == 41 and b == 42 and c == nil, "captured fixed and packed calls")
end

check_captures()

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

-- A nested read borrows the row only when both subscripts hit. Missing
-- elements can invoke callbacks that remove the row or return a fresh one.
local function column(rows) return rows[1][2] end
local rows_for_lookup = {}
rows_for_lookup[1] = setmetatable({41}, {__index = function(row, key)
    rows_for_lookup[1] = nil
    collectgarbage("collect")
    return row[1] + key
end})
check(column(rows_for_lookup) == 43 and rows_for_lookup[1] == nil, "inner lookup can remove its row")
local lazy_rows = setmetatable({}, {__index = function(_, key) return {key, key * 12} end})
check(column(lazy_rows) == 12, "outer lookup returns temporary row")
rows_for_lookup[1] = {7, 42}
check(column(rows_for_lookup) == 42, "nested own array hit")
local sparse_row = {}
sparse_row[500] = 13
local index_rows = {sparse_row}
check(index_rows[1][500] == 13, "sparse nested lookup")
sparse_row[500] = 17
check(index_rows[1][500] == 17, "sparse nested mutation")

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

-- One update site must handle own numbers, inherited values, and reentrant
-- callbacks that replace the slot before the assignment.
local function bump(row)
    row.count = row.count + 2
end
local function scale(row)
    row.count = row.count * 3
    row.count = row.count - 1
end
local stats_row = {count = 3}
bump(stats_row)
bump(stats_row)
scale(stats_row)
check(stats_row.count == 20, "integer field update")
local float_row = {count = 0.5}
bump(float_row)
scale(float_row)
check(float_row.count == 6.5, "float field update")
local rebound_row = {count = 4}
rebound_row.count = rebound_row.count + 1
local first_count = rebound_row.count
rebound_row = {count = 12}
rebound_row.count = rebound_row.count * 2
check(first_count == 5 and rebound_row.count == 24, "updates across a local rebinding")
local inherited_count = setmetatable({}, {__index = {count = 14}})
bump(inherited_count)
check(rawget(inherited_count, "count") == 16, "write own field after inherited read")
local update_state = {reads = 0, writes = 0, result = 0}
local redirected_count = setmetatable({}, {
    __index = function(_, key)
        update_state.reads = update_state.reads + 1
        return 4
    end,
    __newindex = function(_, key, value)
        update_state.writes = update_state.writes + 1
        update_state.result = value
    end,
})
bump(redirected_count)
bump(redirected_count)
check(update_state.reads == 2 and update_state.writes == 2 and update_state.result == 6,
    "one read and one write per update")
local callback_row = {count = 1}
bump(callback_row)
callback_row.count = setmetatable({}, {__add = function(_, n)
    callback_row.count = nil
    for j = 1, 16 do callback_row["field" .. j] = j end
    return 30 + n
end})
bump(callback_row)
check(callback_row.count == 32 and callback_row.field16 == 16, "layout changed during __add")

-- One direct local can have native and boxed call sites. Missing arguments
-- use defaults, zero is truthy, and surplus arguments still run once.
local function weighted(a, b) return (a or 3) * 2 + (b or 7) end
local function spread(n) return n, n + 1, n * 2 end
local function tick()
    update_state.reads = update_state.reads + 1
    return 99
end
local int_arg = 4
local float_arg = 1.5
check(weighted(int_arg) == 15 and weighted(0, 0) == 0, "numeric defaults and zero")
check(weighted() == 13 and weighted(false, false) == 13, "omitted and boxed arguments")
check(weighted(float_arg, int_arg) == 7 and weighted(int_arg, float_arg) == 9.5, "mixed calls")
check(weighted(int_arg, 1, tick(), 0) == 9 and update_state.reads == 3, "surplus arguments")
local one, two, three, four = spread(int_arg)
check(one == 4 and two == 5 and three == 8 and four == nil, "packed numeric returns")
local function keep_pair()
    local left, right = spread(7)
    return function() return left + right end
end
local negative_input = -1
local negative, changed, doubled, extra = spread(negative_input)
changed = 8
check(negative and negative + changed + doubled == 5 and extra == nil, "reassigned numeric return")
check(keep_pair()() == 15, "captured numeric returns")
local wrapped = setmetatable({}, {__mul = function(_, n) return n * 4 end})
check(weighted(wrapped, 2) == 10, "boxed arithmetic fallback")

local scalar_object = setmetatable({}, {
    __sub = function(a, b)
        if type(a) == "number" then return a - 10 end
        return 10 - b
    end,
    __add = function(_, b) return b + 20 end,
    __mul = function(a, _) return a * 30 end,
})
check(scalar_object - 3 == 7 and 3 - scalar_object == -7, "integer subtraction order")
check(scalar_object - 1.5 == 8.5 and 1.5 - scalar_object == -8.5, "float subtraction order")
check(scalar_object + 1.5 == 21.5 and 1.5 * scalar_object == 45, "float arithmetic fallback")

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

local function check_bounds()
    local up, down, half = 0, 0, 0
    for i = -3, -1.2 do up = up + i end
    for i = 3, 1.2, -1 do down = down + i end
    for i = 1, 2.1, 0.5 do half = half + i end
    check(up == -5 and down == 5 and half == 4.5, "fractional loop limits and steps")
end
check_bounds()

local function read_row(rows, key) return rows[key][1] end
local rows = {plain = {10}, {20}}
rows.callback = setmetatable({value = 30}, {
    __index = function(row)
        rows.callback = nil
        collectgarbage()
        return row.value
    end,
})
check(read_row(rows, "plain") == 10 and read_row(rows, 1) == 20, "boxed row keys")
check(read_row(rows, "callback") == 30 and rows.callback == nil, "row removed during read")

local function check_fields()
    local records = {{n = 1}, {a = 10, n = 2}, {other = 3}}
    setmetatable(records[3], {__index = function(row)
        records[3] = nil
        collectgarbage()
        return row.other
    end})
    local total = 0
    for i = 1, 3 do total = total + records[i].n end
    check(total == 6 and records[3] == nil, "row field layout and removal during read")
end
check_fields()

print("runtime fast-path tests passed")
