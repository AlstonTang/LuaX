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

local function varargs(...)
    return select("#", ...), ...
end
local count, first, second = varargs("a", "b")
assert(count == 2 and first == "a" and second == "b", "varargs")

local ok, value = pcall(defaults, 8, 9)
assert(ok and value == 17, "pcall")

print("call ABI tests passed")
