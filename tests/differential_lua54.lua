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

local function yield_dispatch_cases()
    local builtin = coroutine.yield
    local co = coroutine.create(function()
        local a, b, c, d, e, f = coroutine.yield(1, nil, 3, 4, 5, 6)
        return a, b, c, d, e, f
    end)
    print("CASE", "wide-yield", coroutine.resume(co))
    print("CASE", "wide-resume", coroutine.resume(co, 7, 8, nil, 10, 11, 12))

    coroutine.yield = function(value) return builtin("override", value) end
    co = coroutine.create(function() return coroutine.yield(13) end)
    print("CASE", "overridden-yield", coroutine.resume(co))
    print("CASE", "overridden-resume", coroutine.resume(co, 14))

    coroutine.yield = builtin
    local api = coroutine
    local coroutine = setmetatable({create = api.create, resume = api.resume}, {__index = function(_, key)
        if key == "yield" then
            builtin("lookup")
            return builtin
        end
    end})
    co = coroutine.create(function() return coroutine.yield(15) end)
    print("CASE", "yield-lookup", coroutine.resume(co))
    print("CASE", "yield-after-lookup", coroutine.resume(co))
    print("CASE", "resume-after-lookup", coroutine.resume(co, 16))
end
yield_dispatch_cases()

local function status_dispatch_cases()
    local builtin = coroutine.status
    local co = coroutine.create(function() coroutine.yield() end)
    local function status() return coroutine.status(co) end
    print("CASE", "builtin-status", status())
    coroutine.status = function(thread) return thread == co and "override" end
    print("CASE", "overridden-status", status())
    coroutine.status = builtin
    coroutine.resume(co)
    coroutine.resume(co)
    print("CASE", "restored-status", status())
end
status_dispatch_cases()

local function resume_dispatch_cases()
    local builtin = coroutine.resume
    local co = coroutine.create(function(value) return value + 1 end)
    local function resume(value) return coroutine.resume(co, value) end
    coroutine.resume = function(thread, value) return thread == co, value + 2 end
    print("CASE", "overridden-resume-call", resume(17))
    coroutine.resume = builtin
    print("CASE", "restored-resume-call", resume(17))
end
resume_dispatch_cases()

local function aliased_yield_cases()
    local yield_alias = coroutine.yield
    local co = coroutine.create(function() return yield_alias("aliased") end)
    local ok, value = coroutine.resume(co)
    print("CASE", "aliased-yield", ok, value)
    ok, value = coroutine.resume(co, "returned")
    print("CASE", "aliased-return", ok, value)
end
aliased_yield_cases()

local function propagated_yield_cases()
    local function leaf(value)
        return coroutine.yield("propagated", value)
    end
    local function middle(value)
        return leaf(value)
    end
    local co = coroutine.create(middle)
    local ok, label, value = coroutine.resume(co, 17)
    print("CASE", "propagated-yield", ok, label, value)
    ok, value = coroutine.resume(co, 23)
    print("CASE", "propagated-return", ok, value)
end
propagated_yield_cases()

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

local function nested_dispatch_cases()
    local resume, status = coroutine.resume, coroutine.status
    local child = coroutine.create(function(value) return value + 2 end)
    local parent = coroutine.create(function(value)
        local state = coroutine.status(child) == "suspended"
        local ok, result = coroutine.resume(child, value)
        return state, ok, result
    end)

    coroutine.status = function(thread)
        coroutine.yield("status override")
        return status(thread)
    end
    coroutine.resume = function(thread, value)
        coroutine.yield("resume override")
        return resume(thread, value)
    end
    print("CASE", "nested-status-override", resume(parent, 20))
    print("CASE", "nested-resume-override", resume(parent))
    print("CASE", "nested-override-return", resume(parent))
    coroutine.status, coroutine.resume = status, resume
end
nested_dispatch_cases()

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

local function metamethod_operation_cases()
    local add_meta = {__add = function(left, right)
        coroutine.yield("add-yield")
        return left.value + right.value
    end}
    local left = setmetatable({value = 4}, add_meta)
    local right = setmetatable({value = 6}, add_meta)
    local add_co = coroutine.create(function() return left + right end)
    local ok, value = coroutine.resume(add_co)
    print("CASE", "add-yield", ok, value)
    ok, value = coroutine.resume(add_co)
    print("CASE", "add-return", ok, value)

    local newindex_meta = {__newindex = function(target, key, assigned)
        coroutine.yield("newindex-yield")
        rawset(target, key, assigned)
    end}
    local target = setmetatable({}, newindex_meta)
    local set_co = coroutine.create(function()
        target.answer = 42
        return target.answer
    end)
    ok, value = coroutine.resume(set_co)
    print("CASE", "newindex-yield", ok, value)
    ok, value = coroutine.resume(set_co)
    print("CASE", "newindex-return", ok, value)

    local len_target = setmetatable({}, {__len = function()
        coroutine.yield("len-yield")
        return 5
    end})
    local len_co = coroutine.create(function() return #len_target end)
    ok, value = coroutine.resume(len_co)
    print("CASE", "len-yield", ok, value)
    ok, value = coroutine.resume(len_co)
    print("CASE", "len-return", ok, value)
end
metamethod_operation_cases()

local function dynamic_call_cases()
    local receiver = {}
    receiver.run = function(self, value)
        coroutine.yield("method-yield", self == receiver)
        return value
    end
    local method_co = coroutine.create(function() return receiver:run(31) end)
    local ok, label, same = coroutine.resume(method_co)
    print("CASE", "method-yield", ok, label, same)
    ok, label = coroutine.resume(method_co)
    print("CASE", "method-return", ok, label)

    local callable = setmetatable({}, {__call = function(_, value)
        coroutine.yield("call-yield")
        return value
    end})
    local call_co = coroutine.create(function() return callable(37) end)
    ok, label = coroutine.resume(call_co)
    print("CASE", "call-yield", ok, label)
    ok, label = coroutine.resume(call_co)
    print("CASE", "call-return", ok, label)
end
dynamic_call_cases()

local function failure_cases()
    local co = coroutine.create(function() error("differential-marker") end)
    local ok, message = coroutine.resume(co)
    print("CASE", "error", ok, string.find(message, "differential-marker", 1, true) ~= nil, coroutine.status(co))
    ok, message = coroutine.resume(co)
    print("CASE", "dead", ok, string.find(message, "dead") ~= nil)
end
failure_cases()

local function c_boundary_cases()
    local co = coroutine.create(function()
        table.sort({2, 1}, function(a, b)
            coroutine.yield("prohibited")
            return a < b
        end)
    end)
    local ok, message = coroutine.resume(co)
    print("CASE", "c-boundary", ok,
        type(message) == "string" and string.find(message, "yield", 1, true) ~= nil)
end
c_boundary_cases()

local function running_cases()
    local co = coroutine.create(function()
        local current, is_main = coroutine.running()
        return coroutine.status(current), is_main
    end)
    local ok, status, is_main = coroutine.resume(co)
    print("CASE", "running", ok, status, is_main)
end
running_cases()

local function wrap_cases()
    local wrapped = coroutine.wrap(function(value)
        coroutine.yield(value + 1)
        return value + 2
    end)
    print("CASE", "wrap-yield", wrapped(10))
    print("CASE", "wrap-return", wrapped())
end
wrap_cases()

local function table_key_cases()
    local equal_meta = {__eq = function() return true end}
    local first = setmetatable({}, equal_meta)
    local second = setmetatable({}, equal_meta)
    local values = {}
    values[first] = 11
    values[second] = 22
    values[false] = 33
    values[0] = 44
    values[""] = 55
    for index = 1, 24 do values["key-" .. index] = index end
    local key = string.format("key-%d", 19)
    values[key] = values["key-19"] + 1
    print("CASE", "raw-table-keys", first == second, values[first], values[second], values[false], values[0])
    print("CASE", "string-table-keys", key == "key-19", values[key], values["key-19"], values[""])

    local nan = math.sqrt(-1)
    local numbers = {nan, -0.0, 0}
    print("CASE", "number-equality", type(numbers[1]), numbers[1] == numbers[1], numbers[2] == numbers[3],
        rawequal(numbers[2], numbers[3]), rawequal(first, second))
end
table_key_cases()

local function float_array_key_cases()
    local function get(t, k) return t[k] end
    local t = {42, 18}
    local key = 1.0
    local initial = get(t, key)
    t[key] = 43
    t[1.5] = "fractional"
    t[1000.0] = "sparse"
    print("CASE", "float-array-keys", initial, get(t, key), t[1], get(t, 1.5), get(t, 1000), rawget(t, key))

    setmetatable(t, {__index = function(_, k)
        coroutine.yield("missing-index")
        return k == 3
    end})
    local co = coroutine.create(function()
        local existing = t[key]
        local missing = t[3.0]
        return existing, missing
    end)
    local ok, result = coroutine.resume(co)
    print("CASE", "float-index-yield", ok, result)
    local missing
    ok, result, missing = coroutine.resume(co)
    print("CASE", "float-index-return", ok, result, missing)
end
float_array_key_cases()
