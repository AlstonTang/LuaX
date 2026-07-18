local function direct_yield_cases()
    local co = coroutine.create(function(value)
        local resumed = coroutine.yield("direct", value)
        return resumed + 1
    end)
    local ok, label, value = coroutine.resume(co, 7)
    print("CASE", "direct-yield", ok, label, value)
    ok, value = coroutine.resume(co, 9)
    print("CASE", "resume-value", ok, value, coroutine.status(co))
end
direct_yield_cases()

local function aliased_yield_cases()
    local yield_alias = coroutine.yield
    local co = coroutine.create(function() return yield_alias("aliased") end)
    local ok, value = coroutine.resume(co)
    print("CASE", "aliased-yield", ok, value)
    ok, value = coroutine.resume(co, "returned")
    print("CASE", "aliased-return", ok, value)
end
aliased_yield_cases()

local function nested_cases()
    local outer = coroutine.create(function()
        local inner = coroutine.create(function()
            coroutine.yield("inner-yield")
            return "inner-done"
        end)
        local ok, value = coroutine.resume(inner)
        coroutine.yield(ok, value)
        return coroutine.resume(inner)
    end)
    local ok, inner_ok, value = coroutine.resume(outer)
    print("CASE", "nested-yield", ok, inner_ok, value)
    ok, inner_ok, value = coroutine.resume(outer)
    print("CASE", "nested-return", ok, inner_ok, value)
end
nested_cases()

local function metamethod_cases()
    local meta = {__index = function(_, key)
        coroutine.yield("metamethod-yield")
        return key
    end}
    -- Keep the receiver rooted explicitly across the yield. The temporary-table
    -- lifetime bug is tracked for the call/closure foundation package.
    local target = setmetatable({}, meta)
    local co = coroutine.create(function() return target.missing end)
    local ok, value = coroutine.resume(co)
    print("CASE", "metamethod-yield", ok, value)
    ok, value = coroutine.resume(co)
    print("CASE", "metamethod-return", ok, value)
end
metamethod_cases()

local function failure_cases()
    local co = coroutine.create(function() error("differential-marker") end)
    local ok, message = coroutine.resume(co)
    print("CASE", "error", ok, string.find(message, "differential-marker", 1, true) ~= nil, coroutine.status(co))
    ok, message = coroutine.resume(co)
    print("CASE", "dead", ok, string.find(message, "dead") ~= nil)
end
failure_cases()

local function wrap_cases()
    local wrapped = coroutine.wrap(function(value)
        coroutine.yield(value + 1)
        return value + 2
    end)
    print("CASE", "wrap-yield", wrapped(10))
    print("CASE", "wrap-return", wrapped())
end
wrap_cases()
