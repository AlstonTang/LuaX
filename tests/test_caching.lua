-- Performance test for library function caching
local thing = 1
for i=1, 100000 do
    thing = thing + math.sin(i)
end
print(thing)

-- Also test other library functions
local str = "hello world"
local result = string.sub(str, 1, 5)
print(result)

-- Test multiple library accesses in same scope
local x = math.floor(3.7) + math.ceil(2.3)
print(x)

-- Codegen specialization and cache-invalidation regressions
local function add(a, b)
    return a + b
end

local total = 0
for _ = 1, 100 do
    total = add(total, 1)
end
assert(total == 100)

local function make_counter()
    local value = 0
    return function()
        value = value + 1
        return value
    end
end

local counter = make_counter()
assert(counter() == 1 and counter() == 2)

local function multiple()
    return 10, 20, 30
end
local a, b, c = multiple()
assert(a == 10 and b == 20 and c == 30)

local wrapped = 9223372036854775807 + 1
assert(wrapped == ~9223372036854775807)
assert((1 << 65) == 0)
assert((8 >> -1) == 16)

local mutable = { value = 1, other = 2 }
assert(mutable.value == 1)
mutable.value = 7
assert(mutable.value == 7)
mutable.value = nil
assert(mutable.value == nil)
mutable.value = 9
assert(mutable.value == 9)

local fallback = { inherited = 42 }
setmetatable(mutable, { __index = fallback })
mutable.inherited = nil
assert(mutable.inherited == 42)

local redirected = {}
local proxy = setmetatable({}, {
    __index = function(_, key)
        return redirected[key]
    end,
    __newindex = function(_, key, value)
        redirected[key] = value
    end,
})
proxy.answer = 42
assert(proxy.answer == 42)

print("codegen optimization tests passed")
