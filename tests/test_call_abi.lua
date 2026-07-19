local function defaults(a, b)
    return (a or 10) + (b or 20)
end

assert(defaults() == 30, "missing arguments")
assert(defaults(1) == 21, "one missing argument")
assert(defaults(1, 2) == 3, "exact arguments")
assert(defaults(1, 2, 99) == 3, "extra arguments")

local state = { discarded = 0 }
local function side_effect(a)
    state.discarded = state.discarded + a
    return a, a + 1
end
side_effect(4)
assert(state.discarded == 4, "discarded result")

local one = side_effect(5)
assert(one == 5, "single result")
local a, b, c = side_effect(6)
assert(a == 6 and b == 7 and c == nil, "result padding")
local truncated, trailing = side_effect(7), 42
assert(truncated == 7 and trailing == 42, "result truncation")

local function recurse(n)
    if n == 0 then return 1 end
    return n * recurse(n - 1)
end
assert(recurse(6) == 720, "recursion")

local function make_closure(x)
    return function(y) return x + y end
end
local closure = make_closure(3)
assert(closure(4) == 7, "closure")

local shared_counter = 0
local function increment_shared_counter(delta)
    shared_counter = shared_counter + delta
    return shared_counter
end
assert(increment_shared_counter(1) == 1, "fixed closure entry")
local increment_alias = increment_shared_counter
assert(increment_alias(2) == 3, "generic closure entry")
local counter_ok, counter_value = pcall(increment_alias, 3)
assert(counter_ok and counter_value == 6, "protected generic closure entry")

local function build_escaping_recursive()
    local function recursive_factory(n)
        if n == 0 then return 1 end
        return n * recursive_factory(n - 1)
    end
    return function() return recursive_factory(6) end
end
local escaping_recursive = build_escaping_recursive()
assert(escaping_recursive() == 720, "recursive closure lifetime")

local shadowed_value = 10
local function build_shadowed_closure()
    local before_shadow = shadowed_value
    local shadowed_value = 5
    return function() return before_shadow + shadowed_value end
end
assert(build_shadowed_closure()() == 15, "lexical closure capture")

local loop_value = 99
local function build_loop_closure()
    local result = nil
    for loop_value = 1, 1 do
        result = function() return loop_value end
    end
    return result
end
assert(build_loop_closure()() == 1 and loop_value == 99, "loop capture shadowing")

local function varargs(...)
    return select("#", ...), ...
end
local count, first, second = varargs("a", "b")
assert(count == 2 and first == "a" and second == "b", "varargs")

local ok, value = pcall(defaults, 8, 9)
assert(ok and value == 17, "pcall")

print("call ABI tests passed")
