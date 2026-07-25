collectgarbage("collect")
local baseline = collectgarbage("count")

if true then
    local table_cycle = {}
    table_cycle.self = table_cycle
end
collectgarbage("collect")
assert(collectgarbage("count") == baseline, "self-referential table leaked")

if true then
    local left = {}
    local right = {}
    setmetatable(left, right)
    setmetatable(right, left)
end
collectgarbage("collect")
assert(collectgarbage("count") == baseline, "metatable cycle leaked")

if true then
    local function recursive()
        return recursive
    end
    recursive = nil
end
collectgarbage("collect")
assert(collectgarbage("count") == baseline, "recursive closure leaked")

if true then
    local holder = {}
    local suspended = coroutine.create(function(value)
        coroutine.yield("paused")
        return value
    end)
    holder.thread = suspended
    local ok, value = coroutine.resume(suspended, holder)
    assert(ok and value == "paused")
    holder = nil
    suspended = nil
end
collectgarbage("collect")
assert(collectgarbage("count") == baseline, "suspended coroutine cycle leaked")

print("cycle collection ok")
